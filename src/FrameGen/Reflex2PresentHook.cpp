#include "Reflex2PresentHook.h"
#include "D3D12Helpers.h"
#if defined(TRP_REFLEX2_STANDALONE)
#include <spdlog/spdlog.h>
namespace logger = spdlog;
#else
#include <PCH.h>
#endif

#include <d3dcompiler.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <format>
#include <mutex>
#include <unordered_map>

namespace TheosRenderPipeline::Reflex2
{
    namespace
    {
        using Microsoft::WRL::ComPtr;
        using D3D12Helpers::BarrierBatch;

        struct alignas(16) CleanHudlessCB
        {
            std::uint32_t width{};
            std::uint32_t height{};
            std::uint32_t hasCleanScene{};
            std::uint32_t compositedUI{};
        };
        constexpr UINT kCleanCBAlignedSize = (sizeof(CleanHudlessCB) + 255u) & ~255u;

        // SWAP_SOURCE HUD removal (matching chasmlol/reflex2-framewarp-reshade):
        // Keeps live FG generated world pixels everywhere outside the HUD (a <= 0.005),
        // and substitutes Skyrim's clean HUD-less scene under the HUD (never leaving
        // black/blurred holes behind opaque bars or letting HUD ghost into the warp).
        constexpr char kCleanHudlessShader[] = R"(
cbuffer CleanConstants : register(b0)
{
    uint Width;
    uint Height;
    uint HasCleanScene;
    uint CompositedUI;
};

Texture2D<float4> BackbufferTex : register(t0);
Texture2D<float4> UITex : register(t1);
Texture2D<float4> CleanSceneTex : register(t2);
RWTexture2D<float4> CleanOut : register(u0);

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= Width || id.y >= Height) return;

    const float4 bb = BackbufferTex.Load(int3(id.xy, 0));
    const float4 ui = UITex.Load(int3(id.xy, 0));
    if (CompositedUI != 0) {
        // Compare the two real images, never the generated flip against the
        // real scene. Only replace the pixels that CompositeUI will restore.
        const float4 clean = CleanSceneTex.Load(int3(id.xy, 0));
        CleanOut[id.xy] = any(abs(ui.rgb - clean.rgb) > 0.001) ? clean : bb;
        return;
    }
    const float a = saturate(ui.a);

    if (a <= 0.005) {
        CleanOut[id.xy] = bb;
        return;
    }

    if (HasCleanScene != 0) {
        const float3 clean = CleanSceneTex.Load(int3(id.xy, 0)).rgb;
        const float3 unblended = max(0.0, (bb.rgb - ui.rgb) / max(1.0 - a, 0.15));
        const float3 outRgb = lerp(unblended, clean, smoothstep(0.45, 0.85, a));
        CleanOut[id.xy] = float4(outRgb, 1.0);
        return;
    }

    if (a < 0.85) {
        const float3 world = max(0.0, (bb.rgb - ui.rgb) / max(1.0 - a, 0.15));
        CleanOut[id.xy] = float4(world, 1.0);
        return;
    }

    static const int2 dirs[8] = {
        int2(1, 0), int2(-1, 0), int2(0, 1), int2(0, -1),
        int2(1, 1), int2(-1, 1), int2(1, -1), int2(-1, -1)
    };
    const int2 maxCoord = int2(int(Width) - 1, int(Height) - 1);
    float3 sumColor = float3(0.0, 0.0, 0.0);
    float sumWeight = 0.0;

    [unroll]
    for (int d = 0; d < 8; ++d) {
        for (int step = 1; step <= 24; step += (step < 4 ? 1 : 2)) {
            const int2 p = clamp(int2(id.xy) + dirs[d] * step, int2(0, 0), maxCoord);
            const float4 nui = UITex.Load(int3(p, 0));
            const float na = saturate(nui.a);
            if (na < 0.5) {
                const float4 nbb = BackbufferTex.Load(int3(p, 0));
                const float3 nworld = (na > 0.005)
                    ? max(0.0, (nbb.rgb - nui.rgb) / max(1.0 - na, 0.5))
                    : nbb.rgb;
                const float w = (1.0 - na) / float(step * step);
                sumColor += nworld * w;
                sumWeight += w;
                break;
            }
        }
    }

    const float3 filled = (sumWeight > 0.0) ? (sumColor / sumWeight) : bb.rgb;
    CleanOut[id.xy] = float4(filled, 1.0);
}
)";

        // ---- Passive USER32!GetRawInputData / GetRawInputBuffer observer ------------------------
        using FnGetRawInputData = UINT(WINAPI*)(HRAWINPUT, UINT, LPVOID, PUINT, UINT);
        using FnGetRawInputBuffer = UINT(WINAPI*)(PRAWINPUT, PUINT, UINT);

        std::atomic<FnGetRawInputData> gOrigGetRawInputData{ nullptr };
        std::atomic<FnGetRawInputBuffer> gOrigGetRawInputBuffer{ nullptr };

        UINT WINAPI HookGetRawInputData(
            HRAWINPUT hRawInput, UINT uiCommand, LPVOID pData, PUINT pcbSize, UINT cbSizeHeader)
        {
            const auto orig = gOrigGetRawInputData.load(std::memory_order_acquire);
            const UINT res = orig
                ? orig(hRawInput, uiCommand, pData, pcbSize, cbSizeHeader)
                : static_cast<UINT>(-1);
            if (res != static_cast<UINT>(-1) && uiCommand == RID_INPUT && pData != nullptr &&
                res >= sizeof(RAWINPUTHEADER) + sizeof(RAWMOUSE)) {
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
            const auto orig = gOrigGetRawInputBuffer.load(std::memory_order_acquire);
            const UINT count = orig
                ? orig(pData, pcbSize, cbSizeHeader)
                : static_cast<UINT>(-1);
            if (count > 0 && count != static_cast<UINT>(-1) && pData != nullptr) {
                PRAWINPUT cur = pData;
                for (UINT i = 0; i < count; ++i) {
                    if (cur->header.dwSize < sizeof(RAWINPUTHEADER)) { break; }
                    if (cur->header.dwType == RIM_TYPEMOUSE &&
                        cur->header.dwSize >= sizeof(RAWINPUTHEADER) + sizeof(RAWMOUSE) &&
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

        thread_local NativeSwapChainCaptureScope* tCaptureScope = nullptr;
        thread_local bool tInPresentHook = false;

        struct PresentRecursionGuard
        {
            bool owns{};
            PresentRecursionGuard() noexcept
            {
                if (!tInPresentHook) {
                    tInPresentHook = true;
                    owns = true;
                }
            }
            ~PresentRecursionGuard() noexcept
            {
                if (owns) { tInPresentHook = false; }
            }
        };

        using FnFactoryCreate = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
        using FnFactoryCreateHwnd = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, HWND,
            const DXGI_SWAP_CHAIN_DESC1*, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);

        struct PatchedFactoryVtable
        {
            VtableHookSlot create;
            VtableHookSlot createHwnd;
        };

        std::mutex gFactoryVtableMutex;
        std::unordered_map<void**, PatchedFactoryVtable> gPatchedFactoryVtables;

        PatchedFactoryVtable FindPatchedFactory(void** vtable)
        {
            std::scoped_lock lock(gFactoryVtableMutex);
            const auto it = gPatchedFactoryVtables.find(vtable);
            return it != gPatchedFactoryVtables.end() ? it->second : PatchedFactoryVtable{};
        }

        using FnPresent = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
        using FnPresent1 = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);

        struct PatchedSwapChainVtable
        {
            VtableHookSlot present{};
            VtableHookSlot present1{};
            FnPresent origPresent() const noexcept { return reinterpret_cast<FnPresent>(present.original); }
            FnPresent1 origPresent1() const noexcept { return reinterpret_cast<FnPresent1>(present1.original); }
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
            case DXGI_FORMAT_R16G16B16A16_UNORM:
                return DXGI_FORMAT_R16G16B16A16_UNORM;
            case DXGI_FORMAT_R16G16B16A16_TYPELESS:
            case DXGI_FORMAT_R16G16B16A16_FLOAT:
                return DXGI_FORMAT_R16G16B16A16_FLOAT;
            default:
                return DXGI_FORMAT_UNKNOWN;
            }
        }
    }

#if !defined(TRP_REFLEX2_STANDALONE)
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
                    gOrigGetRawInputData.store(reinterpret_cast<FnGetRawInputData>(orig), std::memory_order_release);
                    dataOk = true;
                }
            }
            if (auto* fnBuf = reinterpret_cast<void*>(::GetProcAddress(user32, "GetRawInputBuffer"))) {
                const auto orig = HookSafety::InstallEntryDetour(
                    reinterpret_cast<std::uintptr_t>(fnBuf),
                    reinterpret_cast<std::uintptr_t>(&HookGetRawInputBuffer));
                if (orig) {
                    gOrigGetRawInputBuffer.store(reinterpret_cast<FnGetRawInputBuffer>(orig), std::memory_order_release);
                    bufOk = true;
                }
            }
            if (dataOk || bufOk) {
                RawMouseInput::Get().MarkObserverActive();
            }
            logger::info("[Reflex2] raw mouse observer installed (GetRawInputData={} GetRawInputBuffer={})", dataOk, bufOk);
        });
    }

#endif

    // ---- NativeSwapChainCaptureScope ------------------------------------------------------------

    NativeSwapChainCaptureScope::NativeSwapChainCaptureScope(IDXGIFactory* factory)
    {
        if (!factory) { return; }
        vtable_ = *reinterpret_cast<void***>(factory);
        if (!vtable_) { return; }

        std::scoped_lock flock(gFactoryVtableMutex);
        auto& entry = gPatchedFactoryVtables[vtable_];
        hookedCreate_ = entry.create.Attach(vtable_, kFactoryCreateSwapChainSlot,
            reinterpret_cast<void*>(&HookCreateSwapChain));
        ComPtr<IDXGIFactory2> factory2;
        if (SUCCEEDED(factory->QueryInterface(IID_PPV_ARGS(&factory2))) && factory2 &&
            *reinterpret_cast<void***>(factory2.Get()) == vtable_) {
            hookedCreateForHwnd_ = entry.createHwnd.Attach(vtable_, kFactoryCreateSwapChainForHwndSlot,
                reinterpret_cast<void*>(&HookCreateSwapChainForHwnd));
        }
        tCaptureScope = this;
    }

    NativeSwapChainCaptureScope::~NativeSwapChainCaptureScope()
    {
        if (tCaptureScope == this) { tCaptureScope = nullptr; }
        if (vtable_) {
            std::scoped_lock flock(gFactoryVtableMutex);
            auto& entry = gPatchedFactoryVtables.at(vtable_);
            if (hookedCreateForHwnd_) {
                entry.createHwnd.Detach(vtable_, kFactoryCreateSwapChainForHwndSlot,
                    reinterpret_cast<void*>(&HookCreateSwapChainForHwnd));
            }
            if (hookedCreate_) {
                entry.create.Detach(vtable_, kFactoryCreateSwapChainSlot,
                    reinterpret_cast<void*>(&HookCreateSwapChain));
            }
        }
    }

    HRESULT STDMETHODCALLTYPE NativeSwapChainCaptureScope::HookCreateSwapChain(
        IDXGIFactory* self, IUnknown* pDevice, DXGI_SWAP_CHAIN_DESC* pDesc, IDXGISwapChain** ppSwapChain)
    {
        auto* scope = tCaptureScope;
        const auto patched = FindPatchedFactory(*reinterpret_cast<void***>(self));
        const auto orig = reinterpret_cast<FnFactoryCreate>(patched.create.original);
        if (!orig) { return E_UNEXPECTED; }
        const HRESULT hr = orig(self, pDevice, pDesc, ppSwapChain);
        if (scope && SUCCEEDED(hr) && ppSwapChain && *ppSwapChain && pDevice) {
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
        const auto patched = FindPatchedFactory(*reinterpret_cast<void***>(self));
        const auto orig = reinterpret_cast<FnFactoryCreateHwnd>(patched.createHwnd.original);
        if (!orig) { return E_UNEXPECTED; }
        const HRESULT hr = orig(self, pDevice, hWnd, pDesc, pFullscreenDesc, pRestrictToOutput, ppSwapChain);
        if (scope && SUCCEEDED(hr) && ppSwapChain && *ppSwapChain && pDevice) {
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

    bool PostFgPresentHook::SetEnabled(bool enabled, ID3D12Device* device, IDXGISwapChain* realChain,
        ID3D12CommandQueue* realQueue)
    {
        if (retirementFault_.load(std::memory_order_acquire)) { return false; }
        if (!enabled) { return !Attached() || Detach(); }
        if (!device || !realChain || !realQueue) { return false; }
        if (Attached()) {
            // Only ReleasePresenter may replace the owner.
            return activeChain_.load(std::memory_order_acquire) == realChain && queue_.Get() == realQueue;
        }
        ComPtr<ID3D12Device> queueDevice;
        if (FAILED(realQueue->GetDevice(IID_PPV_ARGS(&queueDevice))) || queueDevice.Get() != device) {
            return false;
        }
        // Publish a fully initialized fence with the chain. The producer must
        // never race the Present thread's first command list allocation.
        ComPtr<ID3D12Fence> fence;
        if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) { return false; }
        if (!fenceEvent_) {
            fenceEvent_ = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (!fenceEvent_) { return false; }
        }

        void** vtable = *reinterpret_cast<void***>(realChain);
        if (!vtable) { return false; }

        ComPtr<IDXGISwapChain1> sc1;
        const bool hasSc1 = SUCCEEDED(realChain->QueryInterface(IID_PPV_ARGS(&sc1))) && sc1 != nullptr;
        void** vtable1 = hasSc1 ? *reinterpret_cast<void***>(sc1.Get()) : nullptr;

        {
            std::scoped_lock vlock(gVtableMutex);
            auto& entry = gPatchedSwapChainVtables[vtable];
            if (!entry.present.Attach(vtable, kSwapChainPresentSlot, reinterpret_cast<void*>(&HookPresent))) {
                logger::warn("[Reflex2] failed to hook native swapchain Present vtable");
                return false;
            }
            if (hasSc1 && vtable1 == vtable) {
                entry.present1.Attach(vtable, kSwapChainPresent1Slot, reinterpret_cast<void*>(&HookPresent1));
            }
            attachedVtable_ = vtable;
        }

        LARGE_INTEGER freq{};
        ::QueryPerformanceFrequency(&freq);

        {
            std::scoped_lock glock(gpuMutex_);
            std::scoped_lock flock(fifoMutex_);
            device_ = device;
            queue_ = realQueue;
            fence_ = std::move(fence);
            pass_.ConfigureRuntime(probe_, logDir_);
            batchFifo_.clear();
            activeBatchSlot_ = -1;
            lastCompletedSlot_ = -1;
            prevRealSlot_ = -1;
            flipInBatch_ = 0;
            nextSnapshotSeq_ = 0;
            loggedFirstActive_ = false;
            loggedFirstFailure_ = false;
            failWindowMask_ = 0;
            circuitBreakUntilQpc_ = 0;
            qpcFreq_ = freq.QuadPart;
            providerAllowsBurst_.store(true, std::memory_order_release);
            cadence_.Reset();
            pacedClock_.Reset();
            totalNativePresents_ = 0;
            qpcBurstLogged_ = 0;
            qpcBurstLine_.clear();
            telAttached_.store(true, std::memory_order_release);
            telActiveLast_.store(false, std::memory_order_release);
            activeChain_.store(realChain, std::memory_order_release);
        }
        logger::info("[Reflex2] post-FG native Present hook attached (chain={} queue={} present1={})",
            static_cast<void*>(realChain), static_cast<void*>(realQueue), hasSc1);
        return true;
    }

    void PostFgPresentHook::ConfigureRuntime(const RuntimeProbeResult& probe, const std::filesystem::path& logDir)
    {
        std::scoped_lock glock(gpuMutex_);
        probe_ = probe;
        logDir_ = logDir;
        pass_.ConfigureRuntime(probe, logDir);
    }

    HRESULT PostFgPresentHook::EnsureCommandRing(ID3D12Device* device)
    {
        if (list_ && fence_ && fenceEvent_) {
            return S_OK;
        }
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
        return S_OK;
    }

    HRESULT PostFgPresentHook::EnsureBackbufferTargets(ID3D12Device* device, UINT width, UINT height, DXGI_FORMAT format)
    {
        const DXGI_FORMAT typed = TypedColorFormat(format);
        if (typed == DXGI_FORMAT_UNKNOWN) { return DXGI_ERROR_UNSUPPORTED; }
        if (backbufferCopy_ && cleanHudless_ && copyWidth_ == width && copyHeight_ == height && copyFormat_ == typed) {
            return S_OK;
        }
        if (!WaitForFenceValue(fence_.Get(), fenceValue_)) { return DXGI_ERROR_DEVICE_HUNG; }
        backbufferCopy_.Reset();
        cleanHudless_.Reset();
        copyWidth_ = 0;
        copyHeight_ = 0;
        copyFormat_ = DXGI_FORMAT_UNKNOWN;
        HRESULT hr = D3D12Helpers::CreateDefaultTexture2D(
            device, width, height, typed, D3D12_RESOURCE_FLAG_NONE, &backbufferCopy_);
        if (FAILED(hr)) { return hr; }
        hr = D3D12Helpers::CreateDefaultTexture2D(
            device, width, height, typed, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, &cleanHudless_);
        if (FAILED(hr)) { backbufferCopy_.Reset(); return hr; }
        copyWidth_ = width;
        copyHeight_ = height;
        copyFormat_ = typed;
        return S_OK;
    }

    HRESULT PostFgPresentHook::EnsureCleanHudlessPipeline(ID3D12Device* device)
    {
        if (cleanRoot_ && cleanPso_) { return S_OK; }

        ComPtr<ID3DBlob> csBlob;
        ComPtr<ID3DBlob> errBlob;
        HRESULT hr = ::D3DCompile(kCleanHudlessShader, std::strlen(kCleanHudlessShader),
            "TRP_Reflex2CleanHudless.hlsl", nullptr, nullptr, "main", "cs_5_0",
            D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &csBlob, &errBlob);
        if (FAILED(hr)) { return hr; }

        D3D12_DESCRIPTOR_RANGE srvRange{};
        srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srvRange.NumDescriptors = 3; // t0..t2 (backbuffer, ui, cleanScene)
        srvRange.BaseShaderRegister = 0;

        D3D12_DESCRIPTOR_RANGE uavRange{};
        uavRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        uavRange.NumDescriptors = 1; // u0
        uavRange.BaseShaderRegister = 0;

        std::array<D3D12_ROOT_PARAMETER, 3> params{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        params[0].Descriptor.ShaderRegister = 0;
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable = { 1, &srvRange };
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[2].DescriptorTable = { 1, &uavRange };
        params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        D3D12_ROOT_SIGNATURE_DESC rsDesc{};
        rsDesc.NumParameters = static_cast<UINT>(params.size());
        rsDesc.pParameters = params.data();

        ComPtr<ID3DBlob> sigBlob;
        hr = ::D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &sigBlob, &errBlob);
        if (FAILED(hr)) { return hr; }
        hr = device->CreateRootSignature(0, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(),
            IID_PPV_ARGS(&cleanRoot_));
        if (FAILED(hr)) { return hr; }

        D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
        psoDesc.pRootSignature = cleanRoot_.Get();
        psoDesc.CS = { csBlob->GetBufferPointer(), csBlob->GetBufferSize() };
        hr = device->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&cleanPso_));
        if (FAILED(hr)) { cleanRoot_.Reset(); return hr; }

        auto cleanupSlots = [&] {
            const D3D12_RANGE emptyRange{ 0, 0 };
            for (std::size_t j = 0; j < kCommandRingSlots; ++j) {
                if (cleanCBs_[j] && cleanCBMapped_[j]) {
                    cleanCBs_[j]->Unmap(0, &emptyRange);
                    cleanCBMapped_[j] = nullptr;
                }
                cleanCBs_[j].Reset();
                cleanHeaps_[j].Reset();
            }
            cleanPso_.Reset();
            cleanRoot_.Reset();
        };

        for (std::size_t i = 0; i < kCommandRingSlots; ++i) {
            D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
            heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            heapDesc.NumDescriptors = 4; // 3 SRVs + 1 UAV
            heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            hr = device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&cleanHeaps_[i]));
            if (FAILED(hr)) { cleanupSlots(); return hr; }

            D3D12_HEAP_PROPERTIES uploadHeap{};
            uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
            D3D12_RESOURCE_DESC cbDesc{};
            cbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            cbDesc.Width = kCleanCBAlignedSize;
            cbDesc.Height = 1;
            cbDesc.DepthOrArraySize = 1;
            cbDesc.MipLevels = 1;
            cbDesc.SampleDesc.Count = 1;
            cbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            hr = device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &cbDesc,
                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&cleanCBs_[i]));
            if (FAILED(hr)) { cleanupSlots(); return hr; }
            D3D12_RANGE readRange{ 0, 0 };
            hr = cleanCBs_[i]->Map(0, &readRange, &cleanCBMapped_[i]);
            if (FAILED(hr)) { cleanupSlots(); return hr; }
        }
        return S_OK;
    }

    HRESULT PostFgPresentHook::RecordCleanHudless(ID3D12Device* device, ID3D12GraphicsCommandList* list,
        std::size_t slot, ID3D12Resource* backbufferCopy, ID3D12Resource* uiTex,
        ID3D12Resource* cleanSceneTex, bool compositedUI, UINT width, UINT height)
    {
        if (!backbufferCopy || !uiTex || !cleanHudless_) { return E_INVALIDARG; }
        if (compositedUI && !LatewarpPass::CanCompareUI(uiTex, cleanSceneTex, backbufferCopy)) {
            return DXGI_ERROR_UNSUPPORTED;
        }
        const DXGI_FORMAT uiFmt = TypedColorFormat(uiTex->GetDesc().Format);
        if (uiFmt == DXGI_FORMAT_UNKNOWN) { return DXGI_ERROR_UNSUPPORTED; }
        ID3D12Resource* validClean = nullptr;
        DXGI_FORMAT cleanFmt = DXGI_FORMAT_UNKNOWN;
        if (cleanSceneTex) {
            const auto cd = cleanSceneTex->GetDesc();
            cleanFmt = TypedColorFormat(cd.Format);
            if (cd.Width == width && cd.Height == height && cleanFmt != DXGI_FORMAT_UNKNOWN) {
                validClean = cleanSceneTex;
            }
        }
        HRESULT hr = EnsureCleanHudlessPipeline(device);
        if (FAILED(hr)) { return hr; }

        CleanHudlessCB cb{};
        cb.width = width;
        cb.height = height;
        cb.hasCleanScene = validClean ? 1u : 0u;
        cb.compositedUI = compositedUI ? 1u : 0u;
        std::memcpy(cleanCBMapped_[slot], &cb, sizeof(cb));

        const UINT stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        const auto cpuBase = cleanHeaps_[slot]->GetCPUDescriptorHandleForHeapStart();
        const auto gpuBase = cleanHeaps_[slot]->GetGPUDescriptorHandleForHeapStart();
        const auto cpuAt = [&](UINT idx) { return D3D12_CPU_DESCRIPTOR_HANDLE{ cpuBase.ptr + static_cast<SIZE_T>(idx) * stride }; };
        const auto gpuAt = [&](UINT idx) { return D3D12_GPU_DESCRIPTOR_HANDLE{ gpuBase.ptr + static_cast<UINT64>(idx) * stride }; };

        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Texture2D.MipLevels = 1;
        srv.Format = copyFormat_;
        device->CreateShaderResourceView(backbufferCopy, &srv, cpuAt(0));
        srv.Format = uiFmt;
        device->CreateShaderResourceView(uiTex, &srv, cpuAt(1));
        srv.Format = validClean ? cleanFmt : copyFormat_;
        device->CreateShaderResourceView(validClean, &srv, cpuAt(2));

        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
        uav.Format = copyFormat_;
        uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        device->CreateUnorderedAccessView(cleanHudless_.Get(), nullptr, &uav, cpuAt(3));

        BarrierBatch enter(list);
        enter.Add(backbufferCopy, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        enter.Add(uiTex, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        if (validClean) {
            enter.Add(validClean, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        enter.Add(cleanHudless_.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        enter.Flush();

        ID3D12DescriptorHeap* heaps[] = { cleanHeaps_[slot].Get() };
        list->SetDescriptorHeaps(1, heaps);
        list->SetComputeRootSignature(cleanRoot_.Get());
        list->SetPipelineState(cleanPso_.Get());
        list->SetComputeRootConstantBufferView(0, cleanCBs_[slot]->GetGPUVirtualAddress());
        list->SetComputeRootDescriptorTable(1, gpuAt(0));
        list->SetComputeRootDescriptorTable(2, gpuAt(3));
        list->Dispatch((width + 7u) / 8u, (height + 7u) / 8u, 1u);

        BarrierBatch exit(list);
        exit.Add(backbufferCopy, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        exit.Add(uiTex, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        if (validClean) {
            exit.Add(validClean, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        }
        exit.Add(cleanHudless_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
        exit.Flush();

        return S_OK;
    }

    HRESULT PostFgPresentHook::EnsureSnapshotTextures(ID3D12Device* device, std::size_t idx,
        ID3D12Resource* depth, ID3D12Resource* ui, ID3D12Resource* clean, ID3D12Resource* objects)
    {
        auto& s = snapshots_[idx];
        auto ensureCopy = [&](ID3D12Resource* src, ComPtr<ID3D12Resource>& dst) -> HRESULT {
            if (!src) { return S_OK; }
            const auto desc = src->GetDesc();
            if (SameTexDesc(dst.Get(), desc)) { return S_OK; }
            // RecordFrameSnapshot reserved this slot only after both fences
            // completed. The shared wait event belongs to the GPU lock.
            dst.Reset();
            return D3D12Helpers::CreateDefaultTexture2D(
                device, desc.Width, desc.Height, desc.Format, D3D12_RESOURCE_FLAG_NONE, &dst);
        };
        HRESULT hr = ensureCopy(depth, s.depth);
        if (FAILED(hr)) { return hr; }
        hr = ensureCopy(ui, s.ui);
        if (FAILED(hr)) { return hr; }
        hr = ensureCopy(clean, s.clean);
        if (FAILED(hr)) { return hr; }
        return ensureCopy(objects, s.objects);
    }

    bool PostFgPresentHook::WaitForFenceValue(ID3D12Fence* fence, UINT64 target)
    {
        if (retirementFault_.load(std::memory_order_acquire)) { return false; }
        if (!target) { return true; }
        UINT64 done = fence ? fence->GetCompletedValue() : UINT64_MAX;
        if (done != UINT64_MAX && done >= target) { return true; }
        if (done != UINT64_MAX && fenceEvent_ &&
            SUCCEEDED(fence->SetEventOnCompletion(target, fenceEvent_)) &&
            ::WaitForSingleObject(fenceEvent_, 500) == WAIT_OBJECT_0) {
            done = fence->GetCompletedValue();
            if (done != UINT64_MAX && done >= target) { return true; }
        }
        retirementFault_.store(true, std::memory_order_release);
        logger::error("[Reflex2] GPU retirement failed target={} completed={}; retaining presenter", target, done);
        return false;
    }

    std::size_t PostFgPresentHook::AllocatedHudSnapshots() const noexcept
    {
        return std::count_if(snapshots_.begin(), snapshots_.end(), [](const auto& s) { return s.ui != nullptr; });
    }

    int PostFgPresentHook::RecordFrameSnapshot(ID3D12Device* device, ID3D12GraphicsCommandList* list,
        const PostFgFrameParams& params)
    {
        if (!device || !list || !params.depth || !Attached() ||
            (params.compositedUI && (!params.ui || !params.clean)) ||
            retirementFault_.load(std::memory_order_acquire)) {
            return -1;
        }

        int chosen = -1;
        SnapshotSlot* idle = nullptr;
        {
            std::scoped_lock flock(fifoMutex_);
            if (!activeChain_.load(std::memory_order_acquire)) { return -1; }

            if (resetFifoPending_.exchange(false, std::memory_order_acq_rel)) {
                batchFifo_.clear();
                activeBatchSlot_ = -1;
                lastCompletedSlot_ = -1;
                prevRealSlot_ = -1;
                flipInBatch_ = 0;
                for (auto& s : snapshots_) { s.valid = false; }
            }

            while (batchFifo_.size() >= 3) {
                batchFifo_.pop_front();
            }

            const int pinnedRead = readingSlot_.load(std::memory_order_acquire);
            const int pinnedPrev = readingPrevSlot_.load(std::memory_order_acquire);
            // A failed queue signal publishes the fault before dropping the
            // read pins. Never recycle those textures without a retirement fence.
            if (retirementFault_.load(std::memory_order_acquire)) { return -1; }
            auto slotInUse = [&](int idx) {
                if (idx == activeBatchSlot_ || idx == lastCompletedSlot_ || idx == prevRealSlot_ ||
                    idx == pinnedRead || idx == pinnedPrev) { return true; }
                for (int q : batchFifo_) {
                    if (q == idx) { return true; }
                }
                return false;
            };

            const UINT64 presentCompleted = fence_ ? fence_->GetCompletedValue() : UINT64_MAX;
            auto reusable = [&](std::size_t candidate) {
                if (slotInUse(static_cast<int>(candidate))) { return false; }
                const auto& s = snapshots_[candidate];
                const UINT64 readVal = s.lastReadFenceValue.load(std::memory_order_acquire);
                if (readVal != 0 && (presentCompleted == UINT64_MAX || presentCompleted < readVal)) {
                    return false;
                }
                if (s.readyFence) {
                    const UINT64 readyDone = s.readyFence->GetCompletedValue();
                    if (readyDone == UINT64_MAX || readyDone < s.readyFenceValue) { return false; }
                }
                return true;
            };
            // Untagged flips only use the FIFO and pinned history. Fill from the
            // front so a steady stream reuses its textures before growing the pool.
            // Tagged flips can still look up older sources outside the FIFO.
            const bool compact = params.compositedUI && !params.tagged;
            const auto first = compact ? 0 : recordCursor_;
            for (std::size_t attempt = 0; attempt < kSnapshotSlots; ++attempt) {
                const std::size_t candidate = (first + attempt) % kSnapshotSlots;
                if (!reusable(candidate)) { continue; }
                chosen = static_cast<int>(candidate);
                recordCursor_ = (candidate + 1) % kSnapshotSlots;
                snapshots_[candidate].valid = false;
                break;
            }

            // A brief backlog needn't keep extra full-resolution pairs resident
            // all session. Check one slot per publication and give it 300 real
            // frames of disuse before releasing it, under the same fence rules.
            if (compact && chosen >= 0) {
                const auto idx = nextSnapshotSeq_ % kSnapshotSlots;
                auto& s = snapshots_[idx];
                if (idx != static_cast<std::size_t>(chosen) && s.depth && s.params.compositedUI &&
                    !s.params.tagged && nextSnapshotSeq_ - s.seq >= 300 && reusable(idx)) {
                    s.valid = false;
                    idle = &s;
                }
            }
        }
        if (chosen < 0) { return -1; }
        // The invalidated slot is no longer selectable. Keep driver calls out
        // of the critical section shared with the present thread.
        if (idle) { idle->ReleaseTextures(); }

        if (FAILED(EnsureSnapshotTextures(device, static_cast<std::size_t>(chosen),
                params.depth, params.ui, params.clean, params.objects))) {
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
        if (params.clean && s.clean) {
            enter.Add(params.clean, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
            enter.Add(s.clean.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        }
        if (params.objects && s.objects) {
            enter.Add(params.objects, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
            enter.Add(s.objects.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        }
        enter.Flush();

        list->CopyResource(s.depth.Get(), params.depth);
        if (params.ui && s.ui) { list->CopyResource(s.ui.Get(), params.ui); }
        if (params.clean && s.clean) { list->CopyResource(s.clean.Get(), params.clean); }
        if (params.objects && s.objects) { list->CopyResource(s.objects.Get(), params.objects); }

        BarrierBatch exit(list);
        exit.Add(params.depth, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        exit.Add(s.depth.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        if (params.ui && s.ui) {
            exit.Add(params.ui, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
            exit.Add(s.ui.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        }
        if (params.clean && s.clean) {
            exit.Add(params.clean, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
            exit.Add(s.clean.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        }
        if (params.objects && s.objects) {
            exit.Add(params.objects, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
            exit.Add(s.objects.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        }
        exit.Flush();

        s.params = params;
        s.params.depth = nullptr;
        s.params.ui = nullptr;
        s.params.clean = nullptr;
        s.params.objects = nullptr;
        s.hasUI = (params.ui && s.ui);
        s.hasClean = (params.clean && s.clean);
        s.hasObjects = (params.objects && s.objects);
        return chosen;
    }

    void PostFgPresentHook::PublishFrameSnapshot(int snapshotSlot, ID3D12Fence* readyFence, UINT64 readyFenceValue)
    {
        if (snapshotSlot < 0 || snapshotSlot >= static_cast<int>(kSnapshotSlots)) { return; }
        std::scoped_lock flock(fifoMutex_);
        auto& s = snapshots_[static_cast<std::size_t>(snapshotSlot)];
        s.readyFence = readyFence;
        s.readyFenceValue = readyFenceValue;
        // Keep the copy fence for retirement even if a menu opened during
        // recording. Publishing that snapshot would re-arm a paused hook.
        if (resetFifoPending_.load(std::memory_order_acquire)) { return; }
        s.seq = ++nextSnapshotSeq_;
        s.valid = true;
        providerAllowsBurst_.store(s.params.allowBurstMode, std::memory_order_release);
        batchFifo_.push_back(snapshotSlot);
        warpArmed_.store(true, std::memory_order_release);
    }

    bool PostFgPresentHook::Drain()
    {
        warpArmed_.store(false, std::memory_order_release);
        resetFifoPending_.store(true, std::memory_order_release);
        std::scoped_lock glock(gpuMutex_);
        {
            std::scoped_lock flock(fifoMutex_);
            batchFifo_.clear();
            activeBatchSlot_ = -1;
            lastCompletedSlot_ = -1;
            prevRealSlot_ = -1;
            flipInBatch_ = 0;
            for (auto& s : snapshots_) { s.valid = false; }
        }
        pacedClock_.Reset();
        if (!WaitForFenceValue(fence_.Get(), fenceValue_)) { return false; }
        // A live disable may precede the host queue drain. Even an unread or
        // invalidated snapshot can still be the destination of a producer copy.
        for (const auto& s : snapshots_) {
            if (!WaitForFenceValue(s.readyFence.Get(), s.readyFenceValue)) { return false; }
        }
        return true;
    }

    bool PostFgPresentHook::Detach()
    {
        // On failure the process-lifetime singleton keeps the entire generation
        // intact, including the pass, descriptors, fences and outstanding slots.
        if (!Drain()) { return false; }
        activeChain_.store(nullptr, std::memory_order_release);
        {
            // Restore native DXGI swapchain vtable slots before any replacement presenter
            // calls CreateSwapChain / CreateSwapChainForHwnd. Third-party overlays such as
            // Steam's gameoverlayrenderer64.dll inspect and re-hook CDXGISwapChain::Present
            // and Present1 on each swapchain creation; leaving our hook in the vtable causes
            // them to record our hook as their original, forming an infinite recursion cycle
            // (0xC00000FD stack overflow) on the first Present after switching providers.
            std::scoped_lock vlock(gVtableMutex);
            if (attachedVtable_) {
                const auto it = gPatchedSwapChainVtables.find(attachedVtable_);
                if (it != gPatchedSwapChainVtables.end()) {
                    auto& entry = it->second;
                    entry.present.Detach(attachedVtable_, kSwapChainPresentSlot, reinterpret_cast<void*>(&HookPresent));
                    entry.present1.Detach(attachedVtable_, kSwapChainPresent1Slot, reinterpret_cast<void*>(&HookPresent1));
                }
                attachedVtable_ = nullptr;
            }
        }
        std::scoped_lock glock(gpuMutex_);
        {
            std::scoped_lock flock(fifoMutex_);
            batchFifo_.clear();
            activeBatchSlot_ = -1;
            lastCompletedSlot_ = -1;
            prevRealSlot_ = -1;
            flipInBatch_ = 0;
            for (auto& s : snapshots_) {
                s.ReleaseTextures();
                s.readyFence.Reset();
                s.readyFenceValue = 0;
                s.valid = false;
                s.seq = 0;
                s.lastReadFenceValue.store(0, std::memory_order_release);
            }
            nextSnapshotSeq_ = 0;
        }
        pass_.ResetAfterRetirement();
        backbufferCopy_.Reset();
        cleanHudless_.Reset();
        copyWidth_ = copyHeight_ = 0;
        copyFormat_ = DXGI_FORMAT_UNKNOWN;
        const D3D12_RANGE emptyRange{ 0, 0 };
        for (std::size_t i = 0; i < cleanCBs_.size(); ++i) {
            if (cleanCBs_[i] && cleanCBMapped_[i]) {
                cleanCBs_[i]->Unmap(0, &emptyRange);
                cleanCBMapped_[i] = nullptr;
            }
            cleanCBs_[i].Reset();
            cleanHeaps_[i].Reset();
        }
        cleanPso_.Reset();
        cleanRoot_.Reset();
        list_.Reset();
        for (auto& a : allocators_) { a.Reset(); }
        fence_.Reset();
        fenceValue_ = 0;
        pacedClock_.Reset();
        slotFenceValues_.fill(0);
        queue_.Reset();
        device_.Reset();
        telAttached_.store(false, std::memory_order_release);
        telActiveLast_.store(false, std::memory_order_release);
        telNvidiaReady_.store(false, std::memory_order_release);
        return true;
    }

    PostFgTelemetry PostFgPresentHook::Telemetry() const
    {
        PostFgTelemetry t{};
        t.attached = telAttached_.load(std::memory_order_acquire);
        t.activeLastPresent = telActiveLast_.load(std::memory_order_acquire);
        t.nvidiaRuntimeReady = telNvidiaReady_.load(std::memory_order_acquire);
        t.retirementFault = retirementFault_.load(std::memory_order_acquire);
        t.activeBackend = static_cast<BackendMode>(telBackend_.load(std::memory_order_acquire));
        t.warpedPresents = telWarped_.load(std::memory_order_relaxed);
        t.skippedPresents = telSkipped_.load(std::memory_order_relaxed);
        t.skipLock = telSkipLock_.load(std::memory_order_relaxed);
        t.skipNoSnapshot = telSkipNoSnap_.load(std::memory_order_relaxed);
        t.skipSlotBusy = telSkipSlotBusy_.load(std::memory_order_relaxed);
        t.skipPassFailed = telSkipPassFail_.load(std::memory_order_relaxed);
        t.lastYawDegrees = telLastYawDeg_.load(std::memory_order_relaxed);
        t.lastPitchDegrees = telLastPitchDeg_.load(std::memory_order_relaxed);
        t.lastLateRawX = telLastLateX_.load(std::memory_order_relaxed);
        t.lastLateRawY = telLastLateY_.load(std::memory_order_relaxed);
        {
            std::scoped_lock slock(statusMutex_);
            t.status = telStatus_;
        }
        return t;
    }

    HRESULT STDMETHODCALLTYPE PostFgPresentHook::HookPresent(IDXGISwapChain* self, UINT syncInterval, UINT flags)
    {
        void** vtable = self ? *reinterpret_cast<void***>(self) : nullptr;
        const auto patched = vtable ? FindPatchedVtable(vtable) : PatchedSwapChainVtable{};
        PresentRecursionGuard guard;
        if (guard.owns && self && (flags & DXGI_PRESENT_TEST) == 0) {
            Get().OnBeforeNativePresent(self, flags);
        }
        const auto orig = patched.origPresent();
        return orig ? orig(self, syncInterval, flags) : E_UNEXPECTED;
    }

    HRESULT STDMETHODCALLTYPE PostFgPresentHook::HookPresent1(IDXGISwapChain1* self, UINT syncInterval, UINT flags,
        const DXGI_PRESENT_PARAMETERS* presentParams)
    {
        void** vtable = self ? *reinterpret_cast<void***>(self) : nullptr;
        const auto patched = vtable ? FindPatchedVtable(vtable) : PatchedSwapChainVtable{};
        PresentRecursionGuard guard;
        if (guard.owns && self && (flags & DXGI_PRESENT_TEST) == 0) {
            Get().OnBeforeNativePresent(self, flags);
        }
        const auto orig = patched.origPresent1();
        return orig ? orig(self, syncInterval, flags, presentParams) : E_UNEXPECTED;
    }

    void PostFgPresentHook::OnBeforeNativePresent(IDXGISwapChain* chain, UINT)
    {
        if (chain != activeChain_.load(std::memory_order_acquire) ||
            !warpArmed_.load(std::memory_order_acquire) ||
            retirementFault_.load(std::memory_order_acquire)) {
            return;
        }

        LARGE_INTEGER nowQpc{};
        ::QueryPerformanceCounter(&nowQpc);

        // Acquire pacer GPU lock with try_to_lock (only contends with Drain/Detach/ConfigureRuntime).
        std::unique_lock glock(gpuMutex_, std::try_to_lock);
        if (!glock.owns_lock()) {
            telSkipped_.fetch_add(1, std::memory_order_relaxed);
            telSkipLock_.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        if (chain != activeChain_.load(std::memory_order_acquire) ||
            !warpArmed_.load(std::memory_order_acquire) ||
            !device_ || !queue_) {
            return;
        }
        if (circuitBreakUntilQpc_ > 0) {
            if (nowQpc.QuadPart < circuitBreakUntilQpc_) {
                telSkipped_.fetch_add(1, std::memory_order_relaxed);
                telSkipPassFail_.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            circuitBreakUntilQpc_ = 0;
            failWindowMask_ = 0;
        }

        const std::uint64_t flipNum = ++totalNativePresents_;

        const OutputTag* tag = ScopedOutput::Current();
        if (tag && !tag->Valid()) {
            return;
        }

        // Cadence classification for untagged providers (DLSS-G / XeFG):
        // RTX 50 DLSS-G HFM bursts Present1(k=1..N-1) within < 2.2 ms then pauses 8-100 ms;
        // XeFG (with or without Flip Metering) and DLSS-G HFM OFF pace every flip >= 3.5 ms
        // apart and must advance k = 0 -> 1 -> ... -> mult-1 cleanly without entering burst mode.
        double dtMs = 0.0;
        bool burstStart = false;
        bool inBurstMode = false;
        if (!tag) {
            const bool allowBurst = providerAllowsBurst_.load(std::memory_order_acquire);
            const auto cadenceRes = cadence_.Observe(nowQpc.QuadPart, qpcFreq_, allowBurst);
            dtMs = cadenceRes.dtMs;
            burstStart = cadenceRes.burstStart;
            inBurstMode = cadenceRes.inBurstMode;
        }

        // Short lock on fifoMutex_ ONLY to select & pin the active + previous GPU-completed snapshots.
        int chosenSlot = -1;
        int prevDonorSlot = -1;
        unsigned k = 0;
        unsigned mult = 1;
        {
            std::scoped_lock flock(fifoMutex_);
            auto isSlotReady = [&](int idx) -> bool {
                if (idx < 0 || idx >= static_cast<int>(kSnapshotSlots)) { return false; }
                const auto& cs = snapshots_[static_cast<std::size_t>(idx)];
                if (!cs.valid || !cs.depth) { return false; }
                if (!cs.readyFence) { return true; }
                const UINT64 done = cs.readyFence->GetCompletedValue();
                return done != UINT64_MAX && done >= cs.readyFenceValue;
            };

            if (tag) {
                // A tagged flip must use its own guides or pass through unchanged.
                int bestSlot = -1;
                for (std::size_t i = 0; i < kSnapshotSlots; ++i) {
                    if (!isSlotReady(static_cast<int>(i))) { continue; }
                    if (snapshots_[i].params.source == tag->source) {
                        bestSlot = static_cast<int>(i);
                        break;
                    }
                }
                if (bestSlot >= 0) {
                    if (lastCompletedSlot_ >= 0 && lastCompletedSlot_ != bestSlot && isSlotReady(lastCompletedSlot_)) {
                        prevRealSlot_ = lastCompletedSlot_;
                    }
                    chosenSlot = bestSlot;
                    lastCompletedSlot_ = bestSlot;
                    k = tag->index;
                    mult = (std::max)(1u, tag->count);
                    if (k + 1u >= mult) {
                        while (!batchFifo_.empty() && snapshots_[static_cast<std::size_t>(batchFifo_.front())].seq <= snapshots_[static_cast<std::size_t>(bestSlot)].seq) {
                            batchFifo_.pop_front();
                        }
                    }
                }
            } else {
                // Untagged DLSS-G / XeFG path: on burst start (or when starting a new batch),
                // jump straight to the freshest GPU-completed snapshot and drop superseded ones.
                if (burstStart || activeBatchSlot_ < 0) {
                    int freshest = -1;
                    while (!batchFifo_.empty()) {
                        const int front = batchFifo_.front();
                        if (!snapshots_[static_cast<std::size_t>(front)].valid || !snapshots_[static_cast<std::size_t>(front)].depth) {
                            batchFifo_.pop_front();
                            continue;
                        }
                        if (isSlotReady(front)) {
                            freshest = front;
                            batchFifo_.pop_front();
                        } else {
                            break;
                        }
                    }
                    if (freshest >= 0) {
                        if (lastCompletedSlot_ >= 0 && lastCompletedSlot_ != freshest && isSlotReady(lastCompletedSlot_)) {
                            prevRealSlot_ = lastCompletedSlot_;
                        }
                        activeBatchSlot_ = freshest;
                        lastCompletedSlot_ = freshest;
                        flipInBatch_ = 0;
                    } else if (burstStart && lastCompletedSlot_ >= 0 && isSlotReady(lastCompletedSlot_)) {
                        activeBatchSlot_ = lastCompletedSlot_;
                        flipInBatch_ = 0;
                    }
                }
                if (activeBatchSlot_ >= 0) {
                    chosenSlot = activeBatchSlot_;
                    mult = (std::max)(1u, snapshots_[static_cast<std::size_t>(chosenSlot)].params.expectedMultiplier);
                    k = (std::min)(flipInBatch_, mult - 1u);
                    ++flipInBatch_;
                    if (!inBurstMode && k + 1u >= mult) {
                        activeBatchSlot_ = -1;
                        flipInBatch_ = 0;
                    }
                } else if (lastCompletedSlot_ >= 0 && isSlotReady(lastCompletedSlot_)) {
                    chosenSlot = lastCompletedSlot_;
                    mult = (std::max)(1u, snapshots_[static_cast<std::size_t>(chosenSlot)].params.expectedMultiplier);
                    k = mult - 1u;
                }
            }
            if (chosenSlot >= 0) {
                readingSlot_.store(chosenSlot, std::memory_order_release);
                const std::uint64_t chosenSeq = snapshots_[static_cast<std::size_t>(chosenSlot)].seq;
                if (prevRealSlot_ >= 0 && prevRealSlot_ != chosenSlot && isSlotReady(prevRealSlot_) &&
                    snapshots_[static_cast<std::size_t>(prevRealSlot_)].seq < chosenSeq) {
                    prevDonorSlot = prevRealSlot_;
                    readingPrevSlot_.store(prevDonorSlot, std::memory_order_release);
                }
            }
        }
        struct ReleaseReadPins
        {
            std::atomic<int>& pin;
            std::atomic<int>& prevPin;
            ~ReleaseReadPins()
            {
                pin.store(-1, std::memory_order_release);
                prevPin.store(-1, std::memory_order_release);
            }
        } readPins{ readingSlot_, readingPrevSlot_ };

        if (chosenSlot < 0) {
            telSkipped_.fetch_add(1, std::memory_order_relaxed);
            telSkipNoSnap_.fetch_add(1, std::memory_order_relaxed);
            telActiveLast_.store(false, std::memory_order_release);
            return;
        }

        auto& snap = snapshots_[static_cast<std::size_t>(chosenSlot)];
        if (!snap.depth) {
            telSkipped_.fetch_add(1, std::memory_order_relaxed);
            telSkipNoSnap_.fetch_add(1, std::memory_order_relaxed);
            telActiveLast_.store(false, std::memory_order_release);
            return;
        }

        const double guideAgeMs = (snap.params.captureQpc > 0 && qpcFreq_ > 0)
            ? (static_cast<double>(nowQpc.QuadPart - snap.params.captureQpc) * 1000.0 / static_cast<double>(qpcFreq_))
            : 0.0;
        if (snap.params.captureQpc > 0 && !FreshGuides(guideAgeMs)) {
            telSkipped_.fetch_add(1, std::memory_order_relaxed);
            telSkipNoSnap_.fetch_add(1, std::memory_order_relaxed);
            telActiveLast_.store(false, std::memory_order_release);
            return;
        }

        const bool isGenerated = (mult > 1u && k + 1u < mult);
        const float phase = isGenerated
            ? (static_cast<float>(k + 1u) / static_cast<float>(mult))
            : 1.0f;

        const auto& settings = snap.params.settings;
        const auto& cal = snap.params.calibration;

        const auto counts = RawMouseInput::Get().Snapshot();
        double sampleX = static_cast<double>(counts.totalX);
        double sampleY = static_cast<double>(counts.totalY);
        // Combine optional user InputDelayMs, Flip Metering PLL / HFM burst staggering, and
        // per-axis lag-aligned MaxLeadMs (1P) / ThirdPersonLeadMs (3P) caps using linearly
        // interpolated 1000 Hz mouse samples (eliminates integer stair-stepping on 5120x1440).
        const std::int64_t floorQpcX = (isGenerated && snap.params.prevPolledValidX && snap.params.prevPolledQpcX > 0 &&
            snap.params.polledQpcX >= snap.params.prevPolledQpcX)
            ? (snap.params.prevPolledQpcX + ((snap.params.polledQpcX - snap.params.prevPolledQpcX) * static_cast<std::int64_t>(k + 1u)) / static_cast<std::int64_t>(mult))
            : snap.params.polledQpcX;
        const std::int64_t floorQpcY = (isGenerated && snap.params.prevPolledValidY && snap.params.prevPolledQpcY > 0 &&
            snap.params.polledQpcY >= snap.params.prevPolledQpcY)
            ? (snap.params.prevPolledQpcY + ((snap.params.polledQpcY - snap.params.prevPolledQpcY) * static_cast<std::int64_t>(k + 1u)) / static_cast<std::int64_t>(mult))
            : snap.params.polledQpcY;
        std::int64_t baseSampleQpc = nowQpc.QuadPart;
        if (!inBurstMode && !tag && snap.params.flipMeteringActive && qpcFreq_ > 0) {
            // XeFG with NVIDIA Flip Metering ON: smooth out uneven CPU submit timing
            // (e.g. 7.1 / 7.9 / 9.3 / 2.2 ms) into uniform scanout-paced real mouse timestamps.
            baseSampleQpc = pacedClock_.Advance(nowQpc.QuadPart, qpcFreq_);
        } else {
            pacedClock_.Reset();
        }
        std::int64_t totalBackQpc = 0;
        if (settings.inputDelayMs > 0 && qpcFreq_ > 0) {
            totalBackQpc += (qpcFreq_ * static_cast<std::int64_t>(settings.inputDelayMs)) / 1000;
        }
        // On RTX 50 DLSS-G HFM bursts, anchor k=0..N-1 to lastBurstStartQpc with exact
        // smoothedBurst / mult spacing so motion stays uniform across burst boundaries.
        std::int64_t targetSampleQpc = baseSampleQpc - totalBackQpc;
        if (inBurstMode && !tag && cadence_.smoothedBurstQpc > 0 &&
            cadence_.lastBurstStartQpc > 0) {
            const std::int64_t burstAnchor = (std::min)(cadence_.lastBurstStartQpc, nowQpc.QuadPart);
            const std::int64_t staggerBack = isGenerated
                ? ((cadence_.smoothedBurstQpc * static_cast<std::int64_t>(mult - 1u - k)) / static_cast<std::int64_t>(mult))
                : 0;
            targetSampleQpc = burstAnchor - staggerBack - totalBackQpc;
        }
        const int activeLeadMs = snap.params.inFirstPerson ? settings.maxLeadMs : settings.thirdPersonLeadMs;
        const std::int64_t targetSampleQpcX = (activeLeadMs > 0 && qpcFreq_ > 0 && floorQpcX > 0)
            ? ClampLeadQpc(targetSampleQpc, floorQpcX, activeLeadMs, qpcFreq_)
            : targetSampleQpc;
        const std::int64_t targetSampleQpcY = (activeLeadMs > 0 && qpcFreq_ > 0 && floorQpcY > 0)
            ? ClampLeadQpc(targetSampleQpc, floorQpcY, activeLeadMs, qpcFreq_)
            : targetSampleQpc;
        if (targetSampleQpcX < nowQpc.QuadPart) {
            double ignoredY = 0.0;
            RawMouseInput::Get().SampleAtQpcInterp(targetSampleQpcX, floorQpcX, sampleX, ignoredY);
        }
        if (targetSampleQpcY < nowQpc.QuadPart) {
            double ignoredX = 0.0;
            RawMouseInput::Get().SampleAtQpcInterp(targetSampleQpcY, floorQpcY, ignoredX, sampleY);
        }

        double lateDx = 0.0;
        double lateDy = 0.0;
        if (!snap.params.overlayVisible) {
            double dummy = 0.0;
            ComputeMouseOnlyFgDelta(sampleX, 0.0, snap.params.prevPolledX, 0, snap.params.prevPolledValidX,
                snap.params.polledX, 0, phase, lateDx, dummy);
            ComputeMouseOnlyFgDelta(0.0, sampleY, 0, snap.params.prevPolledY, snap.params.prevPolledValidY,
                0, snap.params.polledY, phase, dummy, lateDy);
        }

        float totalYaw = 0.0f;
        float totalPitch = 0.0f;
        if (cal.calibratedX && std::isfinite(lateDx)) {
            totalYaw = static_cast<float>(lateDx * static_cast<double>(cal.radPerCountX) * static_cast<double>(settings.strength));
        }
        if (cal.calibratedY && std::isfinite(lateDy)) {
            totalPitch = static_cast<float>(lateDy * static_cast<double>(cal.radPerCountY) * static_cast<double>(settings.strength));
        }
        if (!std::isfinite(totalYaw)) { totalYaw = 0.0f; }
        if (!std::isfinite(totalPitch)) { totalPitch = 0.0f; }

        const float maxRad = std::clamp(settings.fgMaxWarpDegrees, 0.5f, 25.0f) * kDegToRad;
        const float mag = std::hypot(totalYaw, totalPitch);
        if (mag > maxRad && mag > 1e-6f) {
            const float scale = maxRad / mag;
            totalYaw *= scale;
            totalPitch *= scale;
        }
        totalYaw += settings.testYawDegrees * kDegToRad;
        totalPitch += settings.testPitchDegrees * kDegToRad;

        // Compact per-Present QPC spacing trace (debug-level) to verify burst alignment,
        // guide freshness, and mouse deltas.
        if ((flipNum <= 32 || (flipNum % 2400) < 16) && qpcBurstLogged_ < 16) {
            const double pktAgeMs = (counts.lastPacketQpc > 0 && qpcFreq_ > 0)
                ? (static_cast<double>(nowQpc.QuadPart - counts.lastPacketQpc) * 1000.0 / static_cast<double>(qpcFreq_))
                : -1.0;
            if (!qpcBurstLine_.empty()) { qpcBurstLine_ += " | "; }
            qpcBurstLine_ += std::format("dt={:.2f}ms k={}/{} b={} g={:.1f}ms d=({:+.0f},{:+.0f}) deg=({:+.2f},{:+.2f}) age={:.1f}ms",
                dtMs, k, mult, inBurstMode ? 1 : 0, guideAgeMs, lateDx, lateDy, totalYaw * kRadToDeg, totalPitch * kRadToDeg, pktAgeMs);
            ++qpcBurstLogged_;
            if (qpcBurstLogged_ == 16) {
                logger::debug("[Reflex2 QPC] {}", qpcBurstLine_);
                qpcBurstLine_.clear();
            }
        } else if (flipNum > 32 && (flipNum % 2400) == 16) {
            qpcBurstLogged_ = 0;
        }

        // Zero-angle fast bypass: when no mouse warp is needed (standing still, strafing,
        // controller rotation, or calibration not yet confident), leave FG untouched.
        if (std::abs(totalYaw) < 0.0002f && std::abs(totalPitch) < 0.0002f) {
            telLastYawDeg_.store(0.0f, std::memory_order_relaxed);
            telLastPitchDeg_.store(0.0f, std::memory_order_relaxed);
            telLastLateX_.store(static_cast<std::int64_t>(std::llround(lateDx)), std::memory_order_relaxed);
            telLastLateY_.store(static_cast<std::int64_t>(std::llround(lateDy)), std::memory_order_relaxed);
            return;
        }

        const sl::Constants renderedConst = (isGenerated && snap.params.prevCameraValid)
            ? InterpolateCameraConstants(snap.params.prevCamera, snap.params.curCamera, phase)
            : snap.params.curCamera;
        const OrbitArm activeArm = (isGenerated && snap.params.prevCameraValid)
            ? InterpolateOrbitArm(snap.params.prevOrbitArm, snap.params.curOrbitArm, phase)
            : snap.params.curOrbitArm;
        const auto renderedCam = ReconstructCameraRelativeMatrices(renderedConst);
        const auto targetCam = BuildRotatedCamera(renderedConst, totalYaw, totalPitch, activeArm);
        if (!renderedCam.valid || !targetCam.valid) {
            telSkipped_.fetch_add(1, std::memory_order_relaxed);
            telSkipPassFail_.fetch_add(1, std::memory_order_relaxed);
            return;
        }

        ComPtr<IDXGISwapChain3> sc3;
        if (FAILED(chain->QueryInterface(IID_PPV_ARGS(&sc3))) || !sc3) {
            telSkipped_.fetch_add(1, std::memory_order_relaxed);
            telSkipPassFail_.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        const UINT backIdx = sc3->GetCurrentBackBufferIndex();
        ComPtr<ID3D12Resource> backbuffer;
        if (FAILED(sc3->GetBuffer(backIdx, IID_PPV_ARGS(&backbuffer))) || !backbuffer) {
            telSkipped_.fetch_add(1, std::memory_order_relaxed);
            telSkipPassFail_.fetch_add(1, std::memory_order_relaxed);
            return;
        }

        const auto dstDesc = backbuffer->GetDesc();
        const UINT width = static_cast<UINT>(dstDesc.Width);
        const UINT height = dstDesc.Height;
        if (!width || !height) { return; }

        if (FAILED(EnsureCommandRing(device_.Get())) ||
            FAILED(EnsureBackbufferTargets(device_.Get(), width, height, dstDesc.Format))) {
            telSkipped_.fetch_add(1, std::memory_order_relaxed);
            telSkipPassFail_.fetch_add(1, std::memory_order_relaxed);
            return;
        }

        const std::size_t slot = slotCursor_ % kCommandRingSlots;
        if (slotFenceValues_[slot] != 0) {
            const UINT64 completed = fence_->GetCompletedValue();
            if (completed == UINT64_MAX || completed < slotFenceValues_[slot]) {
                telSkipped_.fetch_add(1, std::memory_order_relaxed);
                telSkipSlotBusy_.fetch_add(1, std::memory_order_relaxed);
                return;
            }
        }
        ++slotCursor_;

        if (FAILED(allocators_[slot]->Reset()) ||
            FAILED(list_->Reset(allocators_[slot].Get(), nullptr))) {
            telSkipped_.fetch_add(1, std::memory_order_relaxed);
            telSkipPassFail_.fetch_add(1, std::memory_order_relaxed);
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

        // Allow different-format UI (e.g. HDR10 R16G16B16A16_UNORM UI with R10G10B10A2 backbuffer).
        ID3D12Resource* uiTex = snap.hasUI ? snap.ui.Get() : nullptr;
        ID3D12Resource* hudlessForWarp = backbufferCopy_.Get();
        ID3D12Resource* cleanSceneTex = (snap.hasClean && snap.clean) ? snap.clean.Get() : nullptr;
        if (uiTex) {
            const auto uiDesc = uiTex->GetDesc();
            if (uiDesc.Width != width || uiDesc.Height != height ||
                RecordCleanHudless(device_.Get(), list_.Get(), slot,
                    backbufferCopy_.Get(), uiTex, cleanSceneTex, snap.params.compositedUI, width, height) != S_OK) {
                // Never warp a baked-in HUD and composite it a second time.
                list_->Close();
                telSkipped_.fetch_add(1, std::memory_order_relaxed);
                telSkipPassFail_.fetch_add(1, std::memory_order_relaxed);
                telActiveLast_.store(false, std::memory_order_release);
                return;
            }
            hudlessForWarp = cleanHudless_.Get();
        }

        WarpInputs inputs{};
        inputs.hudless = hudlessForWarp;
        inputs.ui = uiTex;
        inputs.uiReference = snap.params.compositedUI ? cleanSceneTex : nullptr;
        inputs.depth = snap.depth.Get();
        inputs.objects = (snap.hasObjects && snap.objects) ? snap.objects.Get() : nullptr;
        inputs.objectMaskGroup = snap.params.inFirstPerson ? 1u : 2u;
        inputs.destination = backbuffer.Get();
        inputs.depthInverted = renderedCam.depthInverted;
        inputs.premultipliedUI = true;
        inputs.edgeBlend = settings.edgeBlend;
        inputs.fillEdgesAndHoles = settings.fillEdgesAndHoles;
        inputs.debugView = settings.debugView;
        inputs.useMatrixBuffer = settings.useMatrixBuffer;
        inputs.snapshotSeq = snap.seq;
        inputs.noWarpDistance = snap.params.inFirstPerson ? settings.noWarpDistance : 0.0f;
        inputs.maskMarginPx = settings.maskMarginPx;
        inputs.renderedCamera = renderedConst;
        inputs.renderedWorldToView = renderedCam.worldToView;
        inputs.renderedViewToClip = renderedCam.viewToClip;
        inputs.targetWorldToView = targetCam.worldToView;
        inputs.targetViewToClip = targetCam.viewToClip;
        if (isGenerated && snap.params.prevCameraValid) {
            const float fwdDot =
                snap.params.prevCamera.cameraFwd.x * snap.params.curCamera.cameraFwd.x +
                snap.params.prevCamera.cameraFwd.y * snap.params.curCamera.cameraFwd.y +
                snap.params.prevCamera.cameraFwd.z * snap.params.curCamera.cameraFwd.z;
            if (fwdDot < 0.999985f) {
                const auto depthSrcCam = ReconstructCameraRelativeMatrices(snap.params.curCamera);
                if (depthSrcCam.valid) {
                    inputs.reprojectDepthFromSource = true;
                    inputs.depthSourceWorldToView = depthSrcCam.worldToView;
                    inputs.depthSourceViewToClip = depthSrcCam.viewToClip;
                }
            }
        }
        bool usedPrevDonor = false;
        if (settings.fillEdgesAndHoles) {
            // Update rolling unoccluded background cache once per new real snapshot (curCamera).
            // Outside the held mask it equals snap.clean (NextReal); inside the held mask it
            // carries strictly deeper unoccluded background across multiple frames.
            if (snap.hasClean && snap.clean && snap.depth && snap.seq > 0) {
                inputs.bgSourceColor = snap.clean.Get();
                inputs.bgSourceDepth = snap.depth.Get();
                inputs.bgSourceCamera = snap.params.curCamera;
                inputs.bgSourceSeq = snap.seq;
                inputs.hasBgSource = true;
            }
            if (isGenerated && snap.hasClean && snap.clean && snap.depth &&
                BuildClipToDonorMatrix(renderedConst, targetCam, snap.params.curCamera, inputs.targetToNext)) {
                inputs.nextRealColor = snap.clean.Get();
                inputs.nextRealDepth = snap.depth.Get();
                inputs.hasNextReal = true;
            }
            if (prevDonorSlot >= 0) {
                auto& prevSnap = snapshots_[static_cast<std::size_t>(prevDonorSlot)];
                const double prevAgeMs = (prevSnap.params.captureQpc > 0 && qpcFreq_ > 0)
                    ? (static_cast<double>(nowQpc.QuadPart - prevSnap.params.captureQpc) * 1000.0 / static_cast<double>(qpcFreq_))
                    : 0.0;
                if (prevSnap.hasClean && prevSnap.clean && prevSnap.depth && prevAgeMs <= 160.0 &&
                    BuildClipToDonorMatrix(renderedConst, targetCam, prevSnap.params.curCamera, inputs.targetToPrev)) {
                    inputs.prevRealColor = prevSnap.clean.Get();
                    inputs.prevRealDepth = prevSnap.depth.Get();
                    inputs.hasPrevReal = true;
                    usedPrevDonor = true;
                }
            }
        }

        BackendMode usedBackend = BackendMode::BuiltinShader;
        std::string passStatus;
        const HRESULT hr = pass_.Record(device_.Get(), list_.Get(), slot, settings.backend, inputs,
            &usedBackend, &passStatus);
        failWindowMask_ = (failWindowMask_ << 1) | (hr != S_OK ? 1u : 0u);
        if (hr != S_OK) {
            pass_.DiscardRecording();
            list_->Close();
            telSkipped_.fetch_add(1, std::memory_order_relaxed);
            telSkipPassFail_.fetch_add(1, std::memory_order_relaxed);
            telActiveLast_.store(false, std::memory_order_release);
            if (std::popcount(failWindowMask_) >= 6 && qpcFreq_ > 0) {
                circuitBreakUntilQpc_ = nowQpc.QuadPart + qpcFreq_;
                failWindowMask_ = 0;
                logger::warn("[Reflex2] 6 post-FG warp failures in 32 frames; pausing warp for 1 s to prevent flicker");
            }
            const std::string errStr = passStatus.empty() ? "Post-FG warp pass failed" : passStatus;
            {
                std::scoped_lock slock(statusMutex_);
                telStatus_ = errStr;
            }
            if (!loggedFirstFailure_) {
                loggedFirstFailure_ = true;
                logger::warn("[Reflex2] post-FG warp skipped hr=0x{:08X} status={}",
                    static_cast<std::uint32_t>(hr), errStr);
            }
            return;
        }

        if (FAILED(list_->Close())) {
            pass_.DiscardRecording();
            telActiveLast_.store(false, std::memory_order_release);
            telSkipped_.fetch_add(1, std::memory_order_relaxed);
            telSkipPassFail_.fetch_add(1, std::memory_order_relaxed);
            return;
        }

        ID3D12CommandList* lists[] = { list_.Get() };
        queue_->ExecuteCommandLists(1, lists);
        const UINT64 signalVal = ++fenceValue_;
        const HRESULT sigHr = queue_->Signal(fence_.Get(), signalVal);
        if (FAILED(sigHr)) {
            // Never reuse this allocator or free referenced textures after a failed signal.
            retirementFault_.store(true, std::memory_order_release);
            warpArmed_.store(false, std::memory_order_release);
            telActiveLast_.store(false, std::memory_order_release);
            logger::error("[Reflex2] post-FG fence Signal failed (0x{:08X}); retaining presenter until exit",
                static_cast<std::uint32_t>(sigHr));
            return;
        }
        slotFenceValues_[slot] = signalVal;
        snap.lastReadFenceValue.store(signalVal, std::memory_order_release);
        if (usedPrevDonor && prevDonorSlot >= 0) {
            snapshots_[static_cast<std::size_t>(prevDonorSlot)].lastReadFenceValue.store(signalVal, std::memory_order_release);
        }

        telActiveLast_.store(true, std::memory_order_release);
        telNvidiaReady_.store(pass_.NvidiaReady(), std::memory_order_release);
        telBackend_.store(static_cast<int>(usedBackend), std::memory_order_release);
        telLastYawDeg_.store(totalYaw * kRadToDeg, std::memory_order_relaxed);
        telLastPitchDeg_.store(totalPitch * kRadToDeg, std::memory_order_relaxed);
        telLastLateX_.store(static_cast<std::int64_t>(std::llround(lateDx)), std::memory_order_relaxed);
        telLastLateY_.store(static_cast<std::int64_t>(std::llround(lateDy)), std::memory_order_relaxed);
        telWarped_.fetch_add(1, std::memory_order_relaxed);
        {
            std::scoped_lock slock(statusMutex_);
            telStatus_ = passStatus.empty() ? "Active (post-FG)" : passStatus;
        }

        if (!loggedFirstActive_) {
            loggedFirstActive_ = true;
            logger::info("[Reflex2] post-FG Frame Warp active: backend={} {}x{} ui={} compositedUI={} cleanHudless={} mult=x{} fgCap={:.2f}deg maskDist={:.0f} objects={} group={}",
                BackendModeName(usedBackend), width, height, uiTex != nullptr, snap.params.compositedUI,
                hudlessForWarp == cleanHudless_.Get(), mult,
                settings.fgMaxWarpDegrees, inputs.noWarpDistance, inputs.objects != nullptr, inputs.objectMaskGroup);
        }
    }
}
