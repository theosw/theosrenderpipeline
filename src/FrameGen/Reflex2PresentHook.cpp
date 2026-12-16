#include "Reflex2PresentHook.h"
#include "D3D12Helpers.h"
#include <PCH.h>

#include <algorithm>
#include <cmath>
#include <unordered_map>

namespace TheosRenderPipeline::Reflex2
{
    namespace
    {
        using Microsoft::WRL::ComPtr;
        using D3D12Helpers::BarrierBatch;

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
        publishedSlot_ = -1;
        presentIndexInFrame_ = 0;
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
        ID3D12Resource* depth, ID3D12Resource* ui, ID3D12Resource* hudless)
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
        if (hudless) {
            const auto hudDesc = hudless->GetDesc();
            if (!SameTexDesc(s.hudless.Get(), hudDesc)) {
                if (s.lastReadFenceValue) { WaitForFenceValue(s.lastReadFenceValue); }
                s.hudless.Reset();
                const HRESULT hr = D3D12Helpers::CreateDefaultTexture2D(
                    device, hudDesc.Width, hudDesc.Height, hudDesc.Format, D3D12_RESOURCE_FLAG_NONE, &s.hudless);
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
            ::WaitForSingleObject(fenceEvent_, 2000);
        }
    }

    int PostFgPresentHook::RecordFrameSnapshot(ID3D12Device* device, ID3D12GraphicsCommandList* list,
        const PostFgFrameParams& params)
    {
        if (!device || !list || !params.depth || !Attached()) { return -1; }
        std::scoped_lock lock(mutex_);
        if (!activeChain_.load(std::memory_order_acquire)) { return -1; }

        // Pick a snapshot slot not currently published and retired by our present queue.
        int chosen = -1;
        const UINT64 completed = fence_ ? fence_->GetCompletedValue() : UINT64_MAX;
        for (std::size_t attempt = 0; attempt < kSnapshotSlots; ++attempt) {
            const std::size_t candidate = (recordCursor_ + attempt) % kSnapshotSlots;
            if (static_cast<int>(candidate) == publishedSlot_) { continue; }
            if (snapshots_[candidate].lastReadFenceValue != 0 &&
                completed != UINT64_MAX && completed < snapshots_[candidate].lastReadFenceValue) {
                continue;
            }
            chosen = static_cast<int>(candidate);
            recordCursor_ = (candidate + 1) % kSnapshotSlots;
            break;
        }
        if (chosen < 0) { return -1; }

        if (FAILED(EnsureSnapshotTextures(device, static_cast<std::size_t>(chosen),
                params.depth, params.ui, params.hudless))) {
            return -1;
        }

        auto& s = snapshots_[static_cast<std::size_t>(chosen)];
        BarrierBatch enter(list);
        enter.Add(params.depth, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        enter.Add(s.depth.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        if (params.ui && s.ui) {
            enter.Add(params.ui, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
            enter.Add(s.ui.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        }
        if (params.hudless && s.hudless) {
            enter.Add(params.hudless, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
            enter.Add(s.hudless.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        }
        enter.Flush();

        list->CopyResource(s.depth.Get(), params.depth);
        if (params.ui && s.ui) { list->CopyResource(s.ui.Get(), params.ui); }
        if (params.hudless && s.hudless) { list->CopyResource(s.hudless.Get(), params.hudless); }

        BarrierBatch exit(list);
        exit.Add(params.depth, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        exit.Add(s.depth.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        if (params.ui && s.ui) {
            exit.Add(params.ui, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
            exit.Add(s.ui.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        }
        if (params.hudless && s.hudless) {
            exit.Add(params.hudless, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
            exit.Add(s.hudless.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        }
        exit.Flush();

        s.params = params;
        s.params.depth = nullptr;
        s.params.ui = nullptr;
        s.params.hudless = nullptr;
        s.hasUI = (params.ui && s.ui);
        s.hasHudless = (params.hudless && s.hudless);
        s.valid = false; // Becomes valid on PublishFrameSnapshot.
        return chosen;
    }

    void PostFgPresentHook::PublishFrameSnapshot(int snapshotSlot, ID3D12Fence* readyFence, UINT64 readyFenceValue)
    {
        if (snapshotSlot < 0 || snapshotSlot >= static_cast<int>(kSnapshotSlots)) { return; }
        std::scoped_lock lock(mutex_);
        auto& s = snapshots_[static_cast<std::size_t>(snapshotSlot)];
        s.readyFence = readyFence;
        s.readyFenceValue = readyFenceValue;
        s.valid = true;
        publishedSlot_ = snapshotSlot;
        presentIndexInFrame_ = 0;
        warpArmed_.store(true, std::memory_order_release);
    }

    void PostFgPresentHook::Pause(const char* reason)
    {
        warpArmed_.store(false, std::memory_order_release);
        std::scoped_lock lock(mutex_);
        publishedSlot_ = -1;
        presentIndexInFrame_ = 0;
        telemetry_.activeLastPresent = false;
        if (reason) { telemetry_.status = reason; }
    }

    void PostFgPresentHook::Drain()
    {
        warpArmed_.store(false, std::memory_order_release);
        std::scoped_lock lock(mutex_);
        publishedSlot_ = -1;
        presentIndexInFrame_ = 0;
        WaitForFenceValue(fenceValue_);
    }

    void PostFgPresentHook::Detach()
    {
        warpArmed_.store(false, std::memory_order_release);
        activeChain_.store(nullptr, std::memory_order_release);
        std::scoped_lock lock(mutex_);
        publishedSlot_ = -1;
        presentIndexInFrame_ = 0;
        WaitForFenceValue(fenceValue_);
        pass_.ResetAfterRetirement();
        for (auto& s : snapshots_) {
            s.depth.Reset();
            s.ui.Reset();
            s.hudless.Reset();
            s.readyFence.Reset();
            s.valid = false;
            s.lastReadFenceValue = 0;
        }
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

        std::scoped_lock lock(mutex_);
        if (chain != activeChain_.load(std::memory_order_acquire) ||
            publishedSlot_ < 0 || !device_ || !queue_) {
            return;
        }
        auto& snap = snapshots_[static_cast<std::size_t>(publishedSlot_)];
        if (!snap.valid || !snap.depth) { return; }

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

        // Compute phase for generated vs real present within this rendered frame.
        const unsigned k = presentIndexInFrame_++;
        const unsigned mult = (std::max)(1u, snap.params.expectedMultiplier);
        const bool isGenerated = (mult > 1u && k + 1u < mult && snap.params.prevCameraValid);
        const float phase = isGenerated ? (static_cast<float>(k + 1u) / static_cast<float>(mult)) : 1.0f;

        const sl::Constants renderedConst = isGenerated
            ? InterpolateCameraConstants(snap.params.prevCamera, snap.params.curCamera, phase)
            : snap.params.curCamera;

        const auto counts = RawMouseInput::Get().Snapshot();
        const std::int64_t lateDx = snap.params.overlayVisible ? 0 : (counts.totalX - snap.params.polledX);
        const std::int64_t lateDy = snap.params.overlayVisible ? 0 : (counts.totalY - snap.params.polledY);

        const auto& settings = snap.params.settings;
        const auto& cal = snap.params.calibration;
        float lateYaw = static_cast<float>(lateDx) * cal.radPerCountX * settings.strength;
        float latePitch = static_cast<float>(lateDy) * cal.radPerCountY * settings.strength;
        if (!std::isfinite(lateYaw)) { lateYaw = 0.0f; }
        if (!std::isfinite(latePitch)) { latePitch = 0.0f; }

        float genToCurYaw = 0.0f;
        float genToCurPitch = 0.0f;
        if (isGenerated) {
            if (MeasureCameraRotation(renderedConst, snap.params.curCamera, genToCurYaw, genToCurPitch)) {
                genToCurYaw *= settings.strength;
                genToCurPitch *= settings.strength;
            }
        }

        float totalYaw = genToCurYaw + lateYaw;
        float totalPitch = genToCurPitch + latePitch;
        const float maxRad = std::clamp(settings.maxWarpDegrees, 0.5f, 25.0f) * kDegToRad;
        const float mag = std::hypot(totalYaw, totalPitch);
        if (mag > maxRad && mag > 1e-6f) {
            const float scale = maxRad / mag;
            totalYaw *= scale;
            totalPitch *= scale;
        }
        totalYaw += settings.testYawDegrees * kDegToRad;
        totalPitch += settings.testPitchDegrees * kDegToRad;

        const auto renderedCam = ReconstructCameraRelativeMatrices(renderedConst);
        const auto targetCam = BuildRotatedCamera(renderedConst, totalYaw, totalPitch);
        if (!renderedCam.valid || !targetCam.valid) {
            ++telemetry_.skippedPresents;
            return;
        }

        const std::size_t slot = slotCursor_ % SourceDLSSG::kCommandSlots;
        ++slotCursor_;
        if (slotFenceValues_[slot] != 0) {
            WaitForFenceValue(slotFenceValues_[slot]);
        }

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
        ID3D12Resource* hudlessTex = backbufferCopy_.Get();
        if (!isGenerated && snap.hasHudless && snap.hudless) {
            const auto hd = snap.hudless->GetDesc();
            if (hd.Width == dstDesc.Width && hd.Height == dstDesc.Height &&
                TypedColorFormat(hd.Format) == TypedColorFormat(dstDesc.Format)) {
                hudlessTex = snap.hudless.Get();
            }
        }

        WarpInputs inputs{};
        inputs.backbuffer = backbufferCopy_.Get();
        inputs.hudless = hudlessTex;
        inputs.ui = uiTex;
        inputs.depth = snap.depth.Get();
        inputs.destination = backbuffer.Get();
        inputs.depthInverted = renderedCam.depthInverted;
        inputs.premultipliedUI = true;
        inputs.useMatrixBuffer = settings.useMatrixBuffer;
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

        // Wait on the GPU for the render thread's private snapshot copies before reading them.
        if (snap.readyFence && snap.readyFenceValue != 0) {
            queue_->Wait(snap.readyFence.Get(), snap.readyFenceValue);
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
                BackendModeName(usedBackend), width, height, uiTex != nullptr, mult,
                settings.useMatrixBuffer, inputs.noWarpDistance);
        }
    }
}
