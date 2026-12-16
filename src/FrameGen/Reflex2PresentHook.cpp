#include "Reflex2PresentHook.h"
#include "D3D12Helpers.h"
#include <PCH.h>

#include <algorithm>
#include <cmath>
#include <mutex>
#include <unordered_map>

namespace TheosRenderPipeline::Reflex2
{
    namespace
    {
        using Microsoft::WRL::ComPtr;
        using D3D12Helpers::BarrierBatch;

        // ---- Passive USER32!GetRawInputData / GetRawInputBuffer observer ------------------------
        using FnGetRawInputData = UINT(WINAPI*)(HRAWINPUT, UINT, LPVOID, PUINT, UINT);
        using FnGetRawInputBuffer = UINT(WINAPI*)(PRAWINPUT, PUINT, UINT);

        FnGetRawInputData gOrigGetRawInputData = nullptr;
        FnGetRawInputBuffer gOrigGetRawInputBuffer = nullptr;

        UINT WINAPI HookGetRawInputData(
            HRAWINPUT hRawInput, UINT uiCommand, LPVOID pData, PUINT pcbSize, UINT cbSizeHeader)
        {
            const UINT res = gOrigGetRawInputData
                ? gOrigGetRawInputData(hRawInput, uiCommand, pData, pcbSize, cbSizeHeader)
                : static_cast<UINT>(-1);
            if (res != static_cast<UINT>(-1) && uiCommand == RID_INPUT && pData != nullptr &&
                res >= sizeof(RAWINPUTHEADER)) {
                const auto* raw = static_cast<const RAWINPUT*>(pData);
                if (raw->header.dwType == RIM_TYPEMOUSE &&
                    (raw->data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE) == 0) {
                    RawMouseInput::Get().ObserveRawMouseHandle(
                        hRawInput,
                        static_cast<std::int64_t>(raw->data.mouse.lLastX),
                        static_cast<std::int64_t>(raw->data.mouse.lLastY));
                }
            }
            return res;
        }

        UINT WINAPI HookGetRawInputBuffer(PRAWINPUT pData, PUINT pcbSize, UINT cbSizeHeader)
        {
            const UINT count = gOrigGetRawInputBuffer
                ? gOrigGetRawInputBuffer(pData, pcbSize, cbSizeHeader)
                : static_cast<UINT>(-1);
            if (count > 0 && count != static_cast<UINT>(-1) && pData != nullptr) {
                PRAWINPUT cur = pData;
                for (UINT i = 0; i < count; ++i) {
                    if (cur->header.dwType == RIM_TYPEMOUSE &&
                        (cur->data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE) == 0) {
                        RawMouseInput::Get().ObserveRawMouseDelta(
                            static_cast<std::int64_t>(cur->data.mouse.lLastX),
                            static_cast<std::int64_t>(cur->data.mouse.lLastY));
                    }
                    const auto advance = (static_cast<std::uintptr_t>(cur->header.dwSize) + 7u) & ~static_cast<std::uintptr_t>(7u);
                    if (advance == 0) { break; }
                    cur = reinterpret_cast<PRAWINPUT>(reinterpret_cast<std::uintptr_t>(cur) + advance);
                }
            }
            return count;
        }

        constexpr std::size_t kFactoryCreateSwapChainSlot = 10;
        constexpr std::size_t kFactoryCreateSwapChainForHwndSlot = 15;
        constexpr std::size_t kSwapChainPresentSlot = 8;
        constexpr std::size_t kSwapChainPresent1Slot = 22;

        bool PatchVtableSlot(void** vtable, std::size_t slot, void* replacement, void** outOriginal) noexcept
        {
            if (!vtable) { return false; }
            DWORD oldProtect = 0;
            if (!::VirtualProtect(&vtable[slot], sizeof(void*), PAGE_READWRITE, &oldProtect)) {
                return false;
            }
            if (outOriginal) { *outOriginal = vtable[slot]; }
            vtable[slot] = replacement;
            DWORD ignored = 0;
            ::VirtualProtect(&vtable[slot], sizeof(void*), oldProtect, &ignored);
            return true;
        }

        thread_local NativeSwapChainCaptureScope* tCaptureScope = nullptr;
        thread_local bool tInPresentHook = false;

        using FnPresent = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
        using FnPresent1 = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);

        struct PatchedSwapChainVtable
        {
            FnPresent origPresent{};
            FnPresent1 origPresent1{};
        };

        std::mutex gVtableMutex;
        std::unordered_map<void**, PatchedSwapChainVtable> gPatchedSwapChainVtables;

        PatchedSwapChainVtable FindPatchedVtable(void** vtable)
        {
            std::scoped_lock lock(gVtableMutex);
            const auto it = gPatchedSwapChainVtables.find(vtable);
            return it != gPatchedSwapChainVtables.end() ? it->second : PatchedSwapChainVtable{};
        }

        bool SameTexDesc(ID3D12Resource* existing, const D3D12_RESOURCE_DESC& want) noexcept
        {
            if (!existing) { return false; }
            const auto cur = existing->GetDesc();
            return cur.Width == want.Width && cur.Height == want.Height && cur.Format == want.Format;
        }

        DXGI_FORMAT TypedColorFormat(DXGI_FORMAT fmt) noexcept
        {
            switch (fmt) {
            case DXGI_FORMAT_R8G8B8A8_TYPELESS:
            case DXGI_FORMAT_R8G8B8A8_UNORM:
            case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
                return DXGI_FORMAT_R8G8B8A8_UNORM;
            case DXGI_FORMAT_B8G8R8A8_TYPELESS:
            case DXGI_FORMAT_B8G8R8A8_UNORM:
            case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
                return DXGI_FORMAT_B8G8R8A8_UNORM;
            case DXGI_FORMAT_R10G10B10A2_TYPELESS:
            case DXGI_FORMAT_R10G10B10A2_UNORM:
                return DXGI_FORMAT_R10G10B10A2_UNORM;
            case DXGI_FORMAT_R16G16B16A16_TYPELESS:
            case DXGI_FORMAT_R16G16B16A16_FLOAT:
                return DXGI_FORMAT_R16G16B16A16_FLOAT;
            default:
                return fmt;
            }
        }
    }

    void EnsureRawInputObserverInstalled()
    {
        static std::once_flag once;
        std::call_once(once, [] {
            HMODULE user32 = ::GetModuleHandleW(L"user32.dll");
            if (!user32) { user32 = ::LoadLibraryW(L"user32.dll"); }
            if (!user32) { return; }

            bool dataOk = false;
            bool bufOk = false;
            if (auto* fnData = reinterpret_cast<void*>(::GetProcAddress(user32, "GetRawInputData"))) {
                const auto orig = HookSafety::InstallEntryDetour(
                    reinterpret_cast<std::uintptr_t>(fnData),
                    reinterpret_cast<std::uintptr_t>(&HookGetRawInputData));
                if (orig) {
                    gOrigGetRawInputData = reinterpret_cast<FnGetRawInputData>(orig);
                    dataOk = true;
                }
            }
            if (auto* fnBuf = reinterpret_cast<void*>(::GetProcAddress(user32, "GetRawInputBuffer"))) {
                const auto orig = HookSafety::InstallEntryDetour(
                    reinterpret_cast<std::uintptr_t>(fnBuf),
                    reinterpret_cast<std::uintptr_t>(&HookGetRawInputBuffer));
                if (orig) {
                    gOrigGetRawInputBuffer = reinterpret_cast<FnGetRawInputBuffer>(orig);
                    bufOk = true;
                }
            }
            if (dataOk || bufOk) {
                RawMouseInput::Get().MarkObserverActive();
            }
            logger::info("[Reflex2] raw mouse observer installed (GetRawInputData={} GetRawInputBuffer={})", dataOk, bufOk);
        });
    }

    // ---- NativeSwapChainCaptureScope ------------------------------------------------------------

    NativeSwapChainCaptureScope::NativeSwapChainCaptureScope(IDXGIFactory* factory)
    {
        if (!factory) { return; }
        vtable_ = *reinterpret_cast<void***>(factory);
        if (!vtable_) { return; }

        void* origCreate = nullptr;
        if (PatchVtableSlot(vtable_, kFactoryCreateSwapChainSlot,
                reinterpret_cast<void*>(&HookCreateSwapChain), &origCreate)) {
            origCreateSwapChain_ = reinterpret_cast<FnCreateSwapChain>(origCreate);
            hookedCreate_ = true;
        }

        ComPtr<IDXGIFactory2> factory2;
        if (SUCCEEDED(factory->QueryInterface(IID_PPV_ARGS(&factory2))) && factory2) {
            void** vtable2 = *reinterpret_cast<void***>(factory2.Get());
            if (vtable2 == vtable_) {
                void* origHwnd = nullptr;
                if (PatchVtableSlot(vtable_, kFactoryCreateSwapChainForHwndSlot,
                        reinterpret_cast<void*>(&HookCreateSwapChainForHwnd), &origHwnd)) {
                    origCreateSwapChainForHwnd_ = reinterpret_cast<FnCreateSwapChainForHwnd>(origHwnd);
                    hookedCreateForHwnd_ = true;
                }
            }
        }
        tCaptureScope = this;
    }

    NativeSwapChainCaptureScope::~NativeSwapChainCaptureScope()
    {
        if (tCaptureScope == this) { tCaptureScope = nullptr; }
        if (vtable_) {
            if (hookedCreateForHwnd_ && origCreateSwapChainForHwnd_) {
                PatchVtableSlot(vtable_, kFactoryCreateSwapChainForHwndSlot,
                    reinterpret_cast<void*>(origCreateSwapChainForHwnd_), nullptr);
            }
            if (hookedCreate_ && origCreateSwapChain_) {
                PatchVtableSlot(vtable_, kFactoryCreateSwapChainSlot,
                    reinterpret_cast<void*>(origCreateSwapChain_), nullptr);
            }
        }
    }

    HRESULT STDMETHODCALLTYPE NativeSwapChainCaptureScope::HookCreateSwapChain(
        IDXGIFactory* self, IUnknown* pDevice, DXGI_SWAP_CHAIN_DESC* pDesc, IDXGISwapChain** ppSwapChain)
    {
        auto* scope = tCaptureScope;
        if (!scope || !scope->origCreateSwapChain_) { return E_UNEXPECTED; }
        const HRESULT hr = scope->origCreateSwapChain_(self, pDevice, pDesc, ppSwapChain);
        if (SUCCEEDED(hr) && ppSwapChain && *ppSwapChain && pDevice) {
            ComPtr<ID3D12CommandQueue> queue;
            if (SUCCEEDED(pDevice->QueryInterface(IID_PPV_ARGS(&queue))) && queue) {
                scope->capturedChain_ = *ppSwapChain;
                scope->capturedQueue_ = queue;
            }
        }
        return hr;
    }

    HRESULT STDMETHODCALLTYPE NativeSwapChainCaptureScope::HookCreateSwapChainForHwnd(
        IDXGIFactory2* self, IUnknown* pDevice, HWND hWnd, const DXGI_SWAP_CHAIN_DESC1* pDesc,
        const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pFullscreenDesc, IDXGIOutput* pRestrictToOutput,
        IDXGISwapChain1** ppSwapChain)
    {
        auto* scope = tCaptureScope;
        if (!scope || !scope->origCreateSwapChainForHwnd_) { return E_UNEXPECTED; }
        const HRESULT hr = scope->origCreateSwapChainForHwnd_(
            self, pDevice, hWnd, pDesc, pFullscreenDesc, pRestrictToOutput, ppSwapChain);
        if (SUCCEEDED(hr) && ppSwapChain && *ppSwapChain && pDevice) {
            ComPtr<ID3D12CommandQueue> queue;
            if (SUCCEEDED(pDevice->QueryInterface(IID_PPV_ARGS(&queue))) && queue) {
                scope->capturedChain_ = *ppSwapChain;
                scope->capturedQueue_ = queue;
            }
        }
        return hr;
    }

    // ---- PostFgPresentHook ----------------------------------------------------------------------

    PostFgPresentHook& PostFgPresentHook::Get()
    {
        static auto* instance = new PostFgPresentHook;
        return *instance;
    }

    PostFgPresentHook::~PostFgPresentHook()
    {
        Detach();
        if (fenceEvent_) {
            ::CloseHandle(fenceEvent_);
            fenceEvent_ = nullptr;
        }
    }

    bool PostFgPresentHook::Attach(ID3D12Device* device, IDXGISwapChain* realChain, ID3D12CommandQueue* realQueue,
        const RuntimeProbeResult& probe, const std::filesystem::path& logDir)
    {
        Detach();
        if (!device || !realChain || !realQueue) { return false; }

        void** vtable = *reinterpret_cast<void***>(realChain);
        if (!vtable) { return false; }

        ComPtr<IDXGISwapChain1> sc1;
        const bool hasSc1 = SUCCEEDED(realChain->QueryInterface(IID_PPV_ARGS(&sc1))) && sc1 != nullptr;
        void** vtable1 = hasSc1 ? *reinterpret_cast<void***>(sc1.Get()) : nullptr;

        {
            std::scoped_lock vlock(gVtableMutex);
            auto& entry = gPatchedSwapChainVtables[vtable];
            if (!entry.origPresent) {
                void* origP = nullptr;
                if (!PatchVtableSlot(vtable, kSwapChainPresentSlot,
                        reinterpret_cast<void*>(&HookPresent), &origP)) {
                    logger::warn("[Reflex2] failed to hook native swapchain Present vtable");
                    return false;
                }
                entry.origPresent = reinterpret_cast<FnPresent>(origP);
            }
            if (hasSc1 && vtable1 == vtable && !entry.origPresent1) {
                void* origP1 = nullptr;
                if (PatchVtableSlot(vtable, kSwapChainPresent1Slot,
                        reinterpret_cast<void*>(&HookPresent1), &origP1)) {
                    entry.origPresent1 = reinterpret_cast<FnPresent1>(origP1);
                }
            }
        }

        std::scoped_lock lock(mutex_);
        device_ = device;
        queue_ = realQueue;
        probe_ = probe;
        logDir_ = logDir;
        pass_.ConfigureRuntime(probe, logDir);
        nextSnapshotSeq_ = 0;
        loggedFirstActive_ = false;
        loggedFirstFailure_ = false;
        telemetry_.attached = true;
        telemetry_.activeLastPresent = false;
        activeChain_.store(realChain, std::memory_order_release);
        logger::info("[Reflex2] post-FG native Present hook attached (chain={} queue={} present1={})",
            static_cast<void*>(realChain), static_cast<void*>(realQueue), hasSc1);
        return true;
    }

    void PostFgPresentHook::ConfigureRuntime(const RuntimeProbeResult& probe, const std::filesystem::path& logDir)
    {
        std::scoped_lock lock(mutex_);
        probe_ = probe;
        logDir_ = logDir;
        pass_.ConfigureRuntime(probe, logDir);
    }

    HRESULT PostFgPresentHook::EnsureCommandRing(ID3D12Device* device)
    {
        if (list_ && fence_ && fenceEvent_) { return S_OK; }
        for (std::size_t i = 0; i < allocators_.size(); ++i) {
            if (!allocators_[i]) {
                const HRESULT hr = device->CreateCommandAllocator(
                    D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocators_[i]));
                if (FAILED(hr)) { return hr; }
            }
        }
        if (!list_) {
            const HRESULT hr = device->CreateCommandList(
                0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators_[0].Get(), nullptr, IID_PPV_ARGS(&list_));
            if (FAILED(hr)) { return hr; }
            list_->Close();
        }
        if (!fence_) {
            const HRESULT hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_));
            if (FAILED(hr)) { return hr; }
            fenceValue_ = 0;
            slotFenceValues_.fill(0);
        }
        if (!fenceEvent_) {
            fenceEvent_ = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (!fenceEvent_) { return HRESULT_FROM_WIN32(::GetLastError()); }
        }
        return S_OK;
    }

    HRESULT PostFgPresentHook::EnsureBackbufferCopy(ID3D12Device* device, UINT width, UINT height, DXGI_FORMAT format)
    {
        const DXGI_FORMAT typed = TypedColorFormat(format);
        if (backbufferCopy_ && copyWidth_ == width && copyHeight_ == height && copyFormat_ == typed) {
            return S_OK;
        }
        WaitForFenceValue(fenceValue_);
        backbufferCopy_.Reset();
        copyWidth_ = 0;
        copyHeight_ = 0;
        copyFormat_ = DXGI_FORMAT_UNKNOWN;
        const HRESULT hr = D3D12Helpers::CreateDefaultTexture2D(
            device, width, height, typed, D3D12_RESOURCE_FLAG_NONE, &backbufferCopy_);
        if (FAILED(hr)) { return hr; }
        copyWidth_ = width;
        copyHeight_ = height;
        copyFormat_ = typed;
        return S_OK;
    }

    HRESULT PostFgPresentHook::EnsureSnapshotTextures(ID3D12Device* device, std::size_t idx,
        ID3D12Resource* depth, ID3D12Resource* ui)
    {
        auto& s = snapshots_[idx];
        const auto depthDesc = depth->GetDesc();
        if (!SameTexDesc(s.depth.Get(), depthDesc)) {
            if (s.lastReadFenceValue) { WaitForFenceValue(s.lastReadFenceValue); }
            s.depth.Reset();
            const HRESULT hr = D3D12Helpers::CreateDefaultTexture2D(
                device, depthDesc.Width, depthDesc.Height, depthDesc.Format, D3D12_RESOURCE_FLAG_NONE, &s.depth);
            if (FAILED(hr)) { return hr; }
        }
        if (ui) {
            const auto uiDesc = ui->GetDesc();
            if (!SameTexDesc(s.ui.Get(), uiDesc)) {
                if (s.lastReadFenceValue) { WaitForFenceValue(s.lastReadFenceValue); }
                s.ui.Reset();
                const HRESULT hr = D3D12Helpers::CreateDefaultTexture2D(
                    device, uiDesc.Width, uiDesc.Height, uiDesc.Format, D3D12_RESOURCE_FLAG_NONE, &s.ui);
                if (FAILED(hr)) { return hr; }
            }
        }
        return S_OK;
    }

    void PostFgPresentHook::WaitForFenceValue(UINT64 target)
    {
        if (!fence_ || target == 0) { return; }
        const UINT64 completed = fence_->GetCompletedValue();
        if (completed == UINT64_MAX || completed >= target) { return; }
        if (fenceEvent_ && SUCCEEDED(fence_->SetEventOnCompletion(target, fenceEvent_))) {
            ::WaitForSingleObject(fenceEvent_, 500);
        }
    }

    int PostFgPresentHook::RecordFrameSnapshot(ID3D12Device* device, ID3D12GraphicsCommandList* list,
        const PostFgFrameParams& params)
    {
        if (!device || !list || !params.depth || !Attached()) { return -1; }
        std::scoped_lock lock(mutex_);
        if (!activeChain_.load(std::memory_order_acquire)) { return -1; }

        // Keep the newest GPU-completed slot intact so the async pacer thread always has a ready slot.
        int newestCompleted = -1;
        std::uint64_t bestSeq = 0;
        for (std::size_t i = 0; i < kSnapshotSlots; ++i) {
            const auto& s = snapshots_[i];
            if (!s.valid) { continue; }
            const bool done = !s.readyFence ||
                (s.readyFence->GetCompletedValue() != UINT64_MAX &&
                 s.readyFence->GetCompletedValue() >= s.readyFenceValue);
            if (done && s.seq > bestSeq) {
                bestSeq = s.seq;
                newestCompleted = static_cast<int>(i);
            }
        }

        // Pick a slot that is not the newest completed slot and has retired from both queues.
        int chosen = -1;
        const UINT64 presentCompleted = fence_ ? fence_->GetCompletedValue() : UINT64_MAX;
        for (std::size_t attempt = 0; attempt < kSnapshotSlots; ++attempt) {
            const std::size_t candidate = (recordCursor_ + attempt) % kSnapshotSlots;
            if (static_cast<int>(candidate) == newestCompleted) { continue; }
            const auto& s = snapshots_[candidate];
            if (s.lastReadFenceValue != 0 && presentCompleted != UINT64_MAX &&
                presentCompleted < s.lastReadFenceValue) {
                continue;
            }
            if (s.valid && s.readyFence &&
                s.readyFence->GetCompletedValue() != UINT64_MAX &&
                s.readyFence->GetCompletedValue() < s.readyFenceValue) {
                continue;
            }
            chosen = static_cast<int>(candidate);
            recordCursor_ = (candidate + 1) % kSnapshotSlots;
            break;
        }
        if (chosen < 0) { return -1; }

        if (FAILED(EnsureSnapshotTextures(device, static_cast<std::size_t>(chosen),
                params.depth, params.ui))) {
            return -1;
        }

        auto& s = snapshots_[static_cast<std::size_t>(chosen)];
        s.valid = false;
        BarrierBatch enter(list);
        enter.Add(params.depth, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        enter.Add(s.depth.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        if (params.ui && s.ui) {
            enter.Add(params.ui, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
            enter.Add(s.ui.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        }
        enter.Flush();

        list->CopyResource(s.depth.Get(), params.depth);
        if (params.ui && s.ui) { list->CopyResource(s.ui.Get(), params.ui); }

        BarrierBatch exit(list);
        exit.Add(params.depth, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        exit.Add(s.depth.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        if (params.ui && s.ui) {
            exit.Add(params.ui, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
            exit.Add(s.ui.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        }
        exit.Flush();

        s.params = params;
        s.params.depth = nullptr;
        s.params.ui = nullptr;
        s.hasUI = (params.ui && s.ui);
        return chosen;
    }

    void PostFgPresentHook::PublishFrameSnapshot(int snapshotSlot, ID3D12Fence* readyFence, UINT64 readyFenceValue)
    {
        if (snapshotSlot < 0 || snapshotSlot >= static_cast<int>(kSnapshotSlots)) { return; }
        std::scoped_lock lock(mutex_);
        auto& s = snapshots_[static_cast<std::size_t>(snapshotSlot)];
        s.readyFence = readyFence;
        s.readyFenceValue = readyFenceValue;
        s.seq = ++nextSnapshotSeq_;
        s.valid = true;
        warpArmed_.store(true, std::memory_order_release);
    }

    void PostFgPresentHook::Drain()
    {
        warpArmed_.store(false, std::memory_order_release);
        std::scoped_lock lock(mutex_);
        for (auto& s : snapshots_) { s.valid = false; }
        WaitForFenceValue(fenceValue_);
    }

    void PostFgPresentHook::Detach()
    {
        warpArmed_.store(false, std::memory_order_release);
        activeChain_.store(nullptr, std::memory_order_release);
        std::scoped_lock lock(mutex_);
        WaitForFenceValue(fenceValue_);
        pass_.ResetAfterRetirement();
        for (auto& s : snapshots_) {
            s.depth.Reset();
            s.ui.Reset();
            s.readyFence.Reset();
            s.valid = false;
            s.seq = 0;
            s.lastReadFenceValue = 0;
        }
        nextSnapshotSeq_ = 0;
        backbufferCopy_.Reset();
        copyWidth_ = copyHeight_ = 0;
        copyFormat_ = DXGI_FORMAT_UNKNOWN;
        list_.Reset();
        for (auto& a : allocators_) { a.Reset(); }
        fence_.Reset();
        fenceValue_ = 0;
        slotFenceValues_.fill(0);
        queue_.Reset();
        device_.Reset();
        telemetry_.attached = false;
        telemetry_.activeLastPresent = false;
    }

    PostFgTelemetry PostFgPresentHook::Telemetry() const
    {
        std::scoped_lock lock(mutex_);
        auto t = telemetry_;
        t.nvidiaRuntimeReady = pass_.NvidiaReady();
        return t;
    }

    HRESULT STDMETHODCALLTYPE PostFgPresentHook::HookPresent(IDXGISwapChain* self, UINT syncInterval, UINT flags)
    {
        void** vtable = self ? *reinterpret_cast<void***>(self) : nullptr;
        const auto patched = vtable ? FindPatchedVtable(vtable) : PatchedSwapChainVtable{};
        if (!tInPresentHook && self && (flags & DXGI_PRESENT_TEST) == 0) {
            tInPresentHook = true;
            Get().OnBeforeNativePresent(self, flags);
            tInPresentHook = false;
        }
        return patched.origPresent ? patched.origPresent(self, syncInterval, flags) : E_UNEXPECTED;
    }

    HRESULT STDMETHODCALLTYPE PostFgPresentHook::HookPresent1(IDXGISwapChain1* self, UINT syncInterval, UINT flags,
        const DXGI_PRESENT_PARAMETERS* presentParams)
    {
        void** vtable = self ? *reinterpret_cast<void***>(self) : nullptr;
        const auto patched = vtable ? FindPatchedVtable(vtable) : PatchedSwapChainVtable{};
        if (!tInPresentHook && self && (flags & DXGI_PRESENT_TEST) == 0) {
            tInPresentHook = true;
            Get().OnBeforeNativePresent(self, flags);
            tInPresentHook = false;
        }
        return patched.origPresent1 ? patched.origPresent1(self, syncInterval, flags, presentParams) : E_UNEXPECTED;
    }

    void PostFgPresentHook::OnBeforeNativePresent(IDXGISwapChain* chain, UINT)
    {
        if (chain != activeChain_.load(std::memory_order_acquire) ||
            !warpArmed_.load(std::memory_order_acquire)) {
            return;
        }

        // Never stall Streamline's / XeFG's / ANR's pacing thread if the render thread
        // currently holds mutex_ (e.g. during Alt-Tab Drain or RecordFrameSnapshot).
        std::unique_lock lock(mutex_, std::try_to_lock);
        if (!lock.owns_lock()) { return; }
        if (chain != activeChain_.load(std::memory_order_acquire) ||
            !warpArmed_.load(std::memory_order_acquire) ||
            !device_ || !queue_) {
            return;
        }

        // Pick the newest snapshot whose GPU copies have ALREADY completed on the GPU.
        // This guarantees zero queue->Wait() calls and makes GPU fence deadlocks impossible.
        int bestIdx = -1;
        std::uint64_t bestSeq = 0;
        for (std::size_t i = 0; i < kSnapshotSlots; ++i) {
            const auto& s = snapshots_[i];
            if (!s.valid || !s.depth) { continue; }
            if (s.readyFence) {
                const UINT64 done = s.readyFence->GetCompletedValue();
                if (done == UINT64_MAX || done < s.readyFenceValue) { continue; }
            }
            if (s.seq > bestSeq) {
                bestSeq = s.seq;
                bestIdx = static_cast<int>(i);
            }
        }
        if (bestIdx < 0) { return; }
        auto& snap = snapshots_[static_cast<std::size_t>(bestIdx)];

        const auto counts = RawMouseInput::Get().Snapshot();
        const std::int64_t lateDx = snap.params.overlayVisible ? 0 : (counts.totalX - snap.params.polledX);
        const std::int64_t lateDy = snap.params.overlayVisible ? 0 : (counts.totalY - snap.params.polledY);

        const auto& settings = snap.params.settings;
        const auto& cal = snap.params.calibration;
        float totalYaw = static_cast<float>(lateDx) * cal.radPerCountX * settings.strength;
        float totalPitch = static_cast<float>(lateDy) * cal.radPerCountY * settings.strength;
        if (!std::isfinite(totalYaw)) { totalYaw = 0.0f; }
        if (!std::isfinite(totalPitch)) { totalPitch = 0.0f; }

        const float maxRad = std::clamp(settings.maxWarpDegrees, 0.5f, 25.0f) * kDegToRad;
        const float mag = std::hypot(totalYaw, totalPitch);
        if (mag > maxRad && mag > 1e-6f) {
            const float scale = maxRad / mag;
            totalYaw *= scale;
            totalPitch *= scale;
        }
        totalYaw += settings.testYawDegrees * kDegToRad;
        totalPitch += settings.testPitchDegrees * kDegToRad;

        // Zero-angle fast bypass: when the camera is not rotating (standing still or
        // strafing without mouse movement), skip all GPU work so FG pacing stays untouched.
        if (std::abs(totalYaw) < 0.0002f && std::abs(totalPitch) < 0.0002f) {
            telemetry_.lastYawDegrees = 0.0f;
            telemetry_.lastPitchDegrees = 0.0f;
            telemetry_.lastLateRawX = lateDx;
            telemetry_.lastLateRawY = lateDy;
            return;
        }

        const auto renderedCam = ReconstructCameraRelativeMatrices(snap.params.curCamera);
        const auto targetCam = BuildRotatedCamera(snap.params.curCamera, totalYaw, totalPitch);
        if (!renderedCam.valid || !targetCam.valid) {
            ++telemetry_.skippedPresents;
            return;
        }

        ComPtr<IDXGISwapChain3> sc3;
        if (FAILED(chain->QueryInterface(IID_PPV_ARGS(&sc3))) || !sc3) {
            ++telemetry_.skippedPresents;
            return;
        }
        const UINT backIdx = sc3->GetCurrentBackBufferIndex();
        ComPtr<ID3D12Resource> backbuffer;
        if (FAILED(sc3->GetBuffer(backIdx, IID_PPV_ARGS(&backbuffer))) || !backbuffer) {
            ++telemetry_.skippedPresents;
            return;
        }

        const auto dstDesc = backbuffer->GetDesc();
        const UINT width = static_cast<UINT>(dstDesc.Width);
        const UINT height = dstDesc.Height;
        if (!width || !height) { return; }

        if (FAILED(EnsureCommandRing(device_.Get())) ||
            FAILED(EnsureBackbufferCopy(device_.Get(), width, height, dstDesc.Format))) {
            ++telemetry_.skippedPresents;
            return;
        }

        const std::size_t slot = slotCursor_ % kCommandRingSlots;
        // Never stall the pacer thread if this allocator slot is still in flight on the GPU.
        if (slotFenceValues_[slot] != 0) {
            const UINT64 completed = fence_->GetCompletedValue();
            if (completed == UINT64_MAX || completed < slotFenceValues_[slot]) {
                ++telemetry_.skippedPresents;
                return;
            }
        }
        ++slotCursor_;

        if (FAILED(allocators_[slot]->Reset()) ||
            FAILED(list_->Reset(allocators_[slot].Get(), nullptr))) {
            ++telemetry_.skippedPresents;
            return;
        }

        // Copy current swapchain backbuffer (PRESENT == COMMON) into backbufferCopy_.
        BarrierBatch copyEnter(list_.Get());
        copyEnter.Add(backbuffer.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        copyEnter.Add(backbufferCopy_.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        copyEnter.Flush();

        list_->CopyResource(backbufferCopy_.Get(), backbuffer.Get());

        BarrierBatch copyExit(list_.Get());
        copyExit.Add(backbuffer.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        copyExit.Add(backbufferCopy_.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        copyExit.Flush();

        ID3D12Resource* uiTex = nullptr;
        if (snap.hasUI && snap.ui) {
            const auto ud = snap.ui->GetDesc();
            if (ud.Width == dstDesc.Width && ud.Height == dstDesc.Height &&
                TypedColorFormat(ud.Format) == TypedColorFormat(dstDesc.Format)) {
                uiTex = snap.ui.Get();
            }
        }

        // Always source both Backbuffer and HudlessColor from backbufferCopy_ (the exact
        // frame being flipped) so delta-blend never mixes pixels across different frames.
        WarpInputs inputs{};
        inputs.backbuffer = backbufferCopy_.Get();
        inputs.hudless = backbufferCopy_.Get();
        inputs.ui = uiTex;
        inputs.depth = snap.depth.Get();
        inputs.destination = backbuffer.Get();
        inputs.depthInverted = renderedCam.depthInverted;
        inputs.premultipliedUI = true;
        // Post-FG runs immediately before native Present, so pointer matrices give the
        // same latency while letting nvngx_latewarp.dll use its lower-noise gather kernel (< 2 deg).
        inputs.useMatrixBuffer = false;
        inputs.noWarpDistance = snap.params.inFirstPerson ? settings.noWarpDistance : 0.0f;
        inputs.renderedWorldToView = renderedCam.worldToView;
        inputs.renderedViewToClip = renderedCam.viewToClip;
        inputs.targetWorldToView = targetCam.worldToView;
        inputs.targetViewToClip = targetCam.viewToClip;

        BackendMode usedBackend = BackendMode::BuiltinShader;
        std::string passStatus;
        const HRESULT hr = pass_.Record(device_.Get(), list_.Get(), slot, settings.backend, inputs,
            &usedBackend, &passStatus);
        if (hr != S_OK) {
            list_->Close();
            ++telemetry_.skippedPresents;
            telemetry_.activeLastPresent = false;
            telemetry_.status = passStatus.empty() ? "Post-FG warp pass failed" : passStatus;
            if (!loggedFirstFailure_) {
                loggedFirstFailure_ = true;
                logger::warn("[Reflex2] post-FG warp skipped hr=0x{:08X} status={}",
                    static_cast<std::uint32_t>(hr), telemetry_.status);
            }
            return;
        }

        if (FAILED(list_->Close())) {
            ++telemetry_.skippedPresents;
            return;
        }

        ID3D12CommandList* lists[] = { list_.Get() };
        queue_->ExecuteCommandLists(1, lists);
        const UINT64 signalVal = ++fenceValue_;
        if (SUCCEEDED(queue_->Signal(fence_.Get(), signalVal))) {
            slotFenceValues_[slot] = signalVal;
            snap.lastReadFenceValue = signalVal;
        }

        telemetry_.activeLastPresent = true;
        telemetry_.activeBackend = usedBackend;
        telemetry_.status = passStatus.empty() ? "Active (post-FG)" : passStatus;
        telemetry_.lastYawDegrees = totalYaw * kRadToDeg;
        telemetry_.lastPitchDegrees = totalPitch * kRadToDeg;
        telemetry_.lastLateRawX = lateDx;
        telemetry_.lastLateRawY = lateDy;
        ++telemetry_.warpedPresents;

        if (!loggedFirstActive_) {
            loggedFirstActive_ = true;
            logger::info("[Reflex2] post-FG Frame Warp active: backend={} {}x{} ui={} mult=x{} matrixBuffer={} maskDist={:.0f}",
                BackendModeName(usedBackend), width, height, uiTex != nullptr, snap.params.expectedMultiplier,
                settings.useMatrixBuffer, inputs.noWarpDistance);
        }
    }
}
