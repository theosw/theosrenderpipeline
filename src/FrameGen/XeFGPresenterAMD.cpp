// Experimental AMD FSR frame generation in the XeFG presenter slot.
//
// The host contract is unchanged (see XeFGPresenter.h): Create returns the
// presenting swapchain, BeforePresent records this frame's inputs on the host's
// command list, and Present runs on the returned proxy. Here the proxy is AMD's
// FidelityFX SDK 2.4 frame-generation swapchain, and generation is dispatched by
// that swapchain through frameGenerationCallback at Present.
//
// Inputs that AMD reads after this frame's submission (the HUD-less colour) are
// copied into presenter-owned textures, because the host may overwrite its
// shared producer textures as soon as its own submission retires. Depth and
// motion are consumed by Prepare on the host's command list, like XeFG ONLY_NOW.
#include "XeFGPresenter.h"
#include "../PluginPaths.h"
#include "../VideoMemoryTelemetry.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <string>

namespace TheosRenderPipeline
{
    namespace
    {
        std::atomic<bool> amdRequested{false};

        // ---- Diagnostics (one AMD presenter exists at a time) -------------------
        // Per-stage CPU timings of every frame, a ring of recent frames dumped on a
        // hitch, a 600-present summary, VRAM state, AMD's own GPU memory use, and
        // AMD runtime warnings/errors. Logging only: nothing here changes behaviour.
        using Clock = std::chrono::steady_clock;
        double Ms(Clock::time_point a, Clock::time_point b) { return std::chrono::duration<double, std::milli>(b - a).count(); }
        enum Stage : unsigned { kCopy, kConfigure, kPrepare, kBefore, kPresent, kInterval, kStageCount };
        constexpr const char* kStageNames[kStageCount]{"copy", "configure", "prepare", "before", "present", "interval"};
        constexpr double kHitchMs = 40.0;       // before/present stage over this = hitch
        constexpr double kHitchIntervalMs = 60.0;
        constexpr unsigned kMaxHitchDumps = 60;
        struct FrameTiming
        {
            std::uint32_t frameId{};
            bool generate{}, reset{};
            float frameTimeDelta{};
            float ms[kStageCount]{};
            float fgCallbackMs{};
        };
        struct Instrumentation
        {
            std::array<FrameTiming, 32> ring{};
            unsigned next{}, filled{};
            FrameTiming current{};
            Clock::time_point beforeEnd{}, lastDump{};
            double sum[kStageCount]{}, max[kStageCount]{};
            std::uint32_t frames{}, windowHitches{};
            std::uint64_t hitches{}, dumps{}, toggles{}, resets{};
            bool lastGenerate{};
        };
        Instrumentation inst;
        std::atomic<std::uint64_t> fgCalls{0}, fgUsTotal{0}, fgUsMax{0}, fgUsLast{0}, fgFailures{0};
        std::atomic<void (*)(const char*)> amdLog{nullptr};
        std::atomic<std::uint64_t> amdMessages{0};

        void AmdMessage(uint32_t type, const wchar_t* message)
        {
            const auto n = amdMessages.fetch_add(1);
            const auto log = amdLog.load();
            if (!log || !message || n >= 300) { return; }
            std::string text = type == FFX_API_MESSAGE_TYPE_ERROR ? "[FSRFG] AMD error: " : "[FSRFG] AMD warning: ";
            const int length = WideCharToMultiByte(CP_UTF8, 0, message, -1, nullptr, 0, nullptr, nullptr);
            if (length > 1) {
                std::string narrow(static_cast<size_t>(length - 1), '\0');
                WideCharToMultiByte(CP_UTF8, 0, message, -1, narrow.data(), length, nullptr, nullptr);
                text += narrow;
            }
            if (n == 299) { text += " (further AMD messages suppressed)"; }
            log(text.c_str());
        }

        void EnableAmdMessages(PfnFfxConfigure configure, ffxContext* context, std::uint64_t effect, const char* name, void (*log)(const char*))
        {
            if (!configure || !context || !*context) { return; }
            ffxConfigureDescGlobalDebug debug{};
            debug.header.type = FFX_API_CONFIGURE_DESC_TYPE_GLOBALDEBUG;
            debug.effectId = effect;
            debug.fpMessage = &AmdMessage;
            debug.debugLevel = FFX_API_CONFIGURE_GLOBALDEBUG_LEVEL_WARNINGS;
            auto result = configure(context, &debug.header);
            const char* used = "GlobalDebug";
            if (result != FFX_API_RETURN_OK) {
#pragma warning(push)
#pragma warning(disable : 4996)
                ffxConfigureDescGlobalDebug1 legacy{};
                legacy.header.type = FFX_API_CONFIGURE_DESC_TYPE_GLOBALDEBUG1;
                legacy.fpMessage = &AmdMessage;
                legacy.debugLevel = FFX_API_CONFIGURE_GLOBALDEBUG_LEVEL_WARNINGS;
                result = configure(context, &legacy.header);
                used = "GlobalDebug1";
#pragma warning(pop)
            }
            if (log) {
                const auto text = std::string("[FSRFG] AMD debug messages ") + name + " via " + used + " result=" + std::to_string(result);
                log(text.c_str());
            }
        }

        std::string VideoMemoryText()
        {
            const auto& s = VideoMemoryTelemetry::GetSingleton()->GetSnapshot();
            if (!s.available) { return "vram=unavailable"; }
            constexpr double mb = 1024.0 * 1024.0;
            char text[256];
            std::snprintf(text, sizeof(text), "vram usage=%.0fMB budget=%.0fMB resident=%.0fMB/%.0fMB committed=%.0fMB demoted=%.0fMB",
                s.currentUsage / mb, s.budget / mb, s.adapterResident / mb, s.adapterLimit / mb, s.processCommitted / mb, s.processDemoted / mb);
            return text;
        }

        std::string FrameText(const FrameTiming& f)
        {
            char text[256];
            std::snprintf(text, sizeof(text), "f%u%s%s copy=%.2f cfg=%.2f prep=%.2f before=%.2f present=%.2f interval=%.2f fgcb=%.2f dt=%.1f",
                f.frameId, f.generate ? "" : "(pass)", f.reset ? "(reset)" : "", f.ms[kCopy], f.ms[kConfigure], f.ms[kPrepare], f.ms[kBefore],
                f.ms[kPresent], f.ms[kInterval], f.fgCallbackMs, f.frameTimeDelta);
            return text;
        }
        constexpr D3D12_RESOURCE_STATES kRead =
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;

        D3D12_RESOURCE_BARRIER Transition(ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
        {
            D3D12_RESOURCE_BARRIER barrier{};
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Transition.pResource = resource;
            barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            barrier.Transition.StateBefore = before;
            barrier.Transition.StateAfter = after;
            return barrier;
        }
    }

    namespace
    {
        // Written once at startup (before any presenter exists), read on the render thread.
        XeFGPresenter::AMDTuning amdTuning{};
        FfxApiSwapchainFramePacingTuning amdPacing{}; // AMD may keep the pointer; lives for the process.
    }

    void XeFGPresenter::RequestAMDBackend(bool requested) { amdRequested.store(requested); }
    void XeFGPresenter::RequestAMDTuning(const AMDTuning& tuning) { amdTuning = tuning; }
    bool XeFGPresenter::AMDBackendRequested() { return amdRequested.load(); }

    HRESULT XeFGPresenter::FX(ffxReturnCode_t result, const char* operation)
    {
        if (result == FFX_API_RETURN_OK) { return S_OK; }
        status_ = std::string(operation) + " FSR FG result=" + std::to_string(result);
        if (log_) { log_(status_.c_str()); }
        return result == FFX_API_RETURN_ERROR_MEMORY ? E_OUTOFMEMORY : E_FAIL;
    }

    HRESULT XeFGPresenter::AmdProbe(ID3D12Device* device)
    {
        if (!device) { return E_POINTER; }
        const auto directory = PluginPaths::AMDDirectory();
        if (!ffxModule_) {
            const auto loader = directory / L"amd_fidelityfx_loader_dx12.dll";
            ffxModule_ = GetModuleHandleW(L"amd_fidelityfx_loader_dx12.dll");
            if (ffxModule_ && !PluginPaths::EqualPath(PluginPaths::ModulePath(ffxModule_), loader)) {
                ffxModule_ = nullptr;
                status_ = "another owner loaded amd_fidelityfx_loader_dx12.dll";
                return E_UNEXPECTED;
            }
            if (!ffxModule_) {
                ffxModule_ = LoadLibraryExW(loader.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
            }
            if (!ffxModule_) { status_ = "load AMD/amd_fidelityfx_loader_dx12.dll"; return HRESULT_FROM_WIN32(GetLastError()); }
            ffxCreate_ = reinterpret_cast<PfnFfxCreateContext>(GetProcAddress(ffxModule_, "ffxCreateContext"));
            ffxDestroy_ = reinterpret_cast<PfnFfxDestroyContext>(GetProcAddress(ffxModule_, "ffxDestroyContext"));
            ffxConfigure_ = reinterpret_cast<PfnFfxConfigure>(GetProcAddress(ffxModule_, "ffxConfigure"));
            ffxDispatch_ = reinterpret_cast<PfnFfxDispatch>(GetProcAddress(ffxModule_, "ffxDispatch"));
            ffxQuery_ = reinterpret_cast<PfnFfxQuery>(GetProcAddress(ffxModule_, "ffxQuery"));
            if (!ffxCreate_ || !ffxDestroy_ || !ffxConfigure_ || !ffxDispatch_ || !ffxQuery_) {
                status_ = "missing FidelityFX API exports"; return E_NOINTERFACE;
            }
        }
        std::error_code error;
        if (!std::filesystem::is_regular_file(directory / L"amd_fidelityfx_framegeneration_dx12.dll", error)) {
            status_ = "AMD/amd_fidelityfx_framegeneration_dx12.dll missing";
            return DXGI_ERROR_UNSUPPORTED;
        }
        ffxQueryDescGetVersions query{};
        query.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
        query.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
        query.device = device;
        std::uint64_t count = 0;
        query.outputCount = &count;
        if (ffxQuery_(nullptr, &query.header) != FFX_API_RETURN_OK || !count || count > 64) {
            status_ = "AMD runtime offers no frame generation"; return DXGI_ERROR_UNSUPPORTED;
        }
        std::vector<std::uint64_t> ids(count);
        std::vector<const char*> names(count);
        query.versionIds = ids.data(); query.versionNames = names.data();
        std::string offered;
        if (ffxQuery_(nullptr, &query.header) == FFX_API_RETURN_OK) {
            for (std::uint64_t i = 0; i < count; ++i) { offered += (i ? ", " : "") + std::string(names[i] ? names[i] : "?"); }
        }
        status_ = "AMD FSR frame generation available: " + offered;
        if (log_) { log_(status_.c_str()); }
        return S_OK;
    }

    HRESULT XeFGPresenter::AmdCreate(ID3D12Device* device, ID3D12CommandQueue* queue, IDXGIFactory* factory,
        const DXGI_SWAP_CHAIN_DESC& desc, bool inverted, IDXGISwapChain** swapchain, std::uint32_t lastApplicationFrame,
        IDXGISwapChain* existingNative)
    {
        if (!swapchain) { return E_POINTER; }
        *swapchain = nullptr;
        if (!ffxModule_ || initialized_ || ffxSwap_ || ffxFg_ || !device || !queue || !factory || !SupportsFormat(desc.BufferDesc.Format)) {
            return E_INVALIDARG;
        }
        DXGI_SWAP_CHAIN_DESC1 native{};
        native.Width = desc.BufferDesc.Width; native.Height = desc.BufferDesc.Height;
        native.Format = desc.BufferDesc.Format; native.SampleDesc = desc.SampleDesc;
        native.BufferUsage = desc.BufferUsage; native.BufferCount = (std::max)(2u, desc.BufferCount);
        native.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        native.Scaling = DXGI_SCALING_STRETCH;
        native.AlphaMode = DXGI_ALPHA_MODE_UNSPECIFIED;
        native.Flags = desc.Flags & ~DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
        Microsoft::WRL::ComPtr<IDXGIFactory2> factory2;
        auto hr = factory->QueryInterface(IID_PPV_ARGS(&factory2));
        if (FAILED(hr)) { return hr; }
        Trace(existingNative ? "initialize FSR FG swapchain with retained native HWND owner" : "initialize FSR FG swapchain from descriptor");
        factoryCapture_.Attach(new PresenterFactory(factory2.Get(), existingNative));
        IDXGISwapChain4* proxy{};
        ffxCreateContextDescFrameGenerationSwapChainForHwndDX12 create{};
        create.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_FOR_HWND_DX12;
        create.swapchain = &proxy;
        create.hwnd = desc.OutputWindow;
        create.desc = &native;
        create.fullscreenDesc = nullptr; // Windowed: TRP presents borderless.
        create.dxgiFactory = factoryCapture_.Get();
        create.gameQueue = queue;
        ffxCreateContextDescFrameGenerationSwapChainVersionDX12 version{};
        version.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_VERSION_DX12;
        version.version = FFX_FRAMEGENERATION_SWAPCHAIN_DX12_VERSION;
        create.header.pNext = &version.header;
        if (FAILED(hr = FX(ffxCreate_(&ffxSwap_, &create.header, nullptr), "create frame-generation swapchain"))) {
            ffxSwap_ = nullptr;
            return hr;
        }
        if (!proxy) { status_ = "AMD returned no frame-generation swapchain"; return E_UNEXPECTED; }
        ffxProxy_ = proxy; // Owned reference from AMD's creation.
        if (FAILED(hr = proxy->QueryInterface(IID_PPV_ARGS(swapchain)))) { return hr; }
        amdLog.store(log_);
        inst = {};
        fgCalls = fgUsTotal = fgUsMax = fgUsLast = fgFailures = 0;
        EnableAmdMessages(ffxConfigure_, &ffxSwap_, FFX_API_EFFECT_ID_FRAMEGENERATIONSWAPCHAIN, "swapchain", log_);
        {
            amdPacing = {};
            amdPacing.safetyMarginInMs = amdTuning.safetyMarginMs;
            amdPacing.varianceFactor = amdTuning.varianceFactor;
            amdPacing.allowHybridSpin = amdTuning.hybridSpin;
            amdPacing.hybridSpinTime = 2;
            amdPacing.allowWaitForSingleObjectOnFence = amdTuning.waitOnFence;
            ffxConfigureDescFrameGenerationSwapChainKeyValueDX12 pacing{};
            pacing.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_KEYVALUE_DX12;
            pacing.key = FFX_API_CONFIGURE_FG_SWAPCHAIN_KEY_FRAMEPACINGTUNING;
            pacing.ptr = &amdPacing;
            const auto result = ffxConfigure_(&ffxSwap_, &pacing.header);
            if (log_) {
                char text[256];
                std::snprintf(text, sizeof(text),
                    "[FSRFG] tuning async=%d pacing safetyMarginMs=%.2f varianceFactor=%.2f hybridSpin=%d waitOnFence=%d result=%d",
                    amdTuning.async, amdPacing.safetyMarginInMs, amdPacing.varianceFactor, amdPacing.allowHybridSpin,
                    amdPacing.allowWaitForSingleObjectOnFence, static_cast<int>(result));
                log_(text);
            }
        }
        if (log_) {
            char text[256];
            std::snprintf(text, sizeof(text), "[FSRFG] swapchain %ux%u format=%d buffers=%u (game asked %u) flags=0x%x gameFlags=0x%x retainedNative=%d",
                native.Width, native.Height, static_cast<int>(native.Format), native.BufferCount, desc.BufferCount, native.Flags, desc.Flags,
                existingNative != nullptr);
            log_(text);
            FfxApiEffectMemoryUsage usage{};
            ffxQueryFrameGenerationSwapChainGetGPUMemoryUsageDX12 query{};
            query.header.type = FFX_API_QUERY_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_GPU_MEMORY_USAGE_DX12;
            query.gpuMemoryUsageFrameGenerationSwapchain = &usage;
            const auto result = ffxQuery_(&ffxSwap_, &query.header);
            std::snprintf(text, sizeof(text), "[FSRFG] swapchain GPU memory total=%.1fMB aliasable=%.1fMB result=%d; %s",
                usage.totalUsageInBytes / 1048576.0, usage.aliasableUsageInBytes / 1048576.0, static_cast<int>(result), VideoMemoryText().c_str());
            log_(text);
        }
        // No UI texture: AMD extracts the UI from the back buffer against HUDLessColor.
        ffxConfigureDescFrameGenerationSwapChainRegisterUiResourceDX12 ui{};
        ui.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_REGISTERUIRESOURCE_DX12;
        (void)FX(ffxConfigure_(&ffxSwap_, &ui.header), "register no UI resource");
        ffxDevice_ = device; ffxFormat_ = desc.BufferDesc.Format;
        ffxWidth_ = desc.BufferDesc.Width; ffxHeight_ = desc.BufferDesc.Height;
        ffxInverted_ = inverted; ffxFgFailed_ = false; ffxConfigured_ = ffxGenerating_ = false;
        initialized_ = true; snapshot_.invertedDepth = inverted; snapshot_.enabled = false;
        snapshot_.frameLimitUs = 0; snapshot_.framesPresented = 0; snapshot_.prepared = false; ++snapshot_.epoch;
        snapshot_.maxGeneratedFrames = snapshot_.generatedFrames = 1;
        snapshot_.experimentalMFG = snapshot_.unlockReady = false;
        snapshot_.tensorModel = snapshot_.tensorActive = false;
        unlockStatus_ = "AMD FSR frame generation: x2";
        needsReset_ = true;
        debugOnlyGenerated_ = debugTagGenerated_ = false;
        snapshot_.onlyGenerated = snapshot_.tagGenerated = false;
        lastFrameBegin_ = {}; frameIntervalMs_ = 0; snapshot_.frameTimeMs = 0;
        snapshot_.frameId = (std::max)(snapshot_.frameId, lastApplicationFrame);
        status_ = "AMD FSR frame generation x2 ready; waiting for world inputs";
        if (log_) { log_(status_.c_str()); }
        return BeginFrame();
    }

    HRESULT XeFGPresenter::AmdFrameGeneration(ID3D12Resource* depth, ID3D12Resource* motion, DXGI_FORMAT hudlessFormat)
    {
        if (ffxFg_) { return S_OK; }
        if (ffxFgFailed_) { return E_FAIL; }
        const auto d = depth->GetDesc(), m = motion->GetDesc();
        // Motion at display size while depth is at render size: display-resolution vectors.
        ffxDisplayMotion_ = (m.Width != d.Width || m.Height != d.Height) && m.Width == ffxWidth_ && m.Height == ffxHeight_;
        ffxBackend_ = {}; ffxBackend_.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12; ffxBackend_.device = ffxDevice_;
        ffxFgVersion_ = {}; ffxFgVersion_.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION;
        ffxFgVersion_.version = FFX_FRAMEGENERATION_VERSION;
        ffxHudlessDesc_ = {}; ffxHudlessDesc_.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_HUDLESS;
        ffxHudlessDesc_.hudlessBackBufferFormat = ffxApiGetSurfaceFormatDX12(hudlessFormat);
        ffxFgDesc_ = {}; ffxFgDesc_.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
        ffxFgDesc_.flags = (ffxInverted_ ? FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED : 0u) |
            (ffxDisplayMotion_ ? FFX_FRAMEGENERATION_ENABLE_DISPLAY_RESOLUTION_MOTION_VECTORS : 0u);
        if (ffxFormat_ == DXGI_FORMAT_R10G10B10A2_UNORM) { ffxFgDesc_.flags |= FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE; }
        ffxFgDesc_.displaySize = {ffxWidth_, ffxHeight_};
        ffxFgDesc_.maxRenderSize = {ffxWidth_, ffxHeight_};
        ffxFgDesc_.backBufferFormat = ffxApiGetSurfaceFormatDX12(ffxFormat_);
        ffxFgDesc_.header.pNext = &ffxBackend_.header;
        ffxBackend_.header.pNext = &ffxFgVersion_.header;
        ffxFgVersion_.header.pNext = &ffxHudlessDesc_.header;
        ffxHudlessFormat_ = hudlessFormat;
        const auto hr = FX(ffxCreate_(&ffxFg_, &ffxFgDesc_.header, nullptr), "create frame-generation context");
        if (FAILED(hr)) { ffxFg_ = nullptr; ffxFgFailed_ = true; return hr; }
        ffxQueryGetProviderVersion version{}; version.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
        const bool named = ffxQuery_(&ffxFg_, &version.header) == FFX_API_RETURN_OK && version.versionName;
        const auto text = std::string("[FSRFG] context provider=") + (named ? version.versionName : "unknown") +
            " render=" + std::to_string(d.Width) + "x" + std::to_string(d.Height) +
            " motion=" + std::to_string(m.Width) + "x" + std::to_string(m.Height) +
            " display=" + std::to_string(ffxWidth_) + "x" + std::to_string(ffxHeight_) +
            " displayMotion=" + std::to_string(ffxDisplayMotion_) + " inverted=" + std::to_string(ffxInverted_) +
            " format=" + std::to_string(static_cast<int>(ffxFormat_)) + " hudless=" + std::to_string(static_cast<int>(hudlessFormat));
        if (log_) { log_(text.c_str()); }
        EnableAmdMessages(ffxConfigure_, &ffxFg_, FFX_API_EFFECT_ID_FRAMEGENERATION, "framegeneration", log_);
        if (log_) {
            FfxApiEffectMemoryUsage usage{};
            ffxQueryDescFrameGenerationGetGPUMemoryUsage query{};
            query.header.type = FFX_API_QUERY_DESC_TYPE_FRAMEGENERATION_GPU_MEMORY_USAGE;
            query.gpuMemoryUsageFrameGeneration = &usage;
            const auto result = ffxQuery_(&ffxFg_, &query.header);
            char line[256];
            std::snprintf(line, sizeof(line), "[FSRFG] framegeneration GPU memory total=%.1fMB aliasable=%.1fMB result=%d flags=0x%x; %s",
                usage.totalUsageInBytes / 1048576.0, usage.aliasableUsageInBytes / 1048576.0, static_cast<int>(result), ffxFgDesc_.flags,
                VideoMemoryText().c_str());
            log_(line);
        }
        return S_OK;
    }

    HRESULT XeFGPresenter::AmdCopy(ID3D12GraphicsCommandList* list, ID3D12Resource* source, Microsoft::WRL::ComPtr<ID3D12Resource>& target)
    {
        const auto source_desc = source->GetDesc();
        if (!target || target->GetDesc().Width != source_desc.Width || target->GetDesc().Height != source_desc.Height ||
            target->GetDesc().Format != source_desc.Format) {
            target.Reset();
            D3D12_RESOURCE_DESC desc{};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            desc.Width = source_desc.Width; desc.Height = source_desc.Height;
            desc.DepthOrArraySize = 1; desc.MipLevels = 1; desc.Format = source_desc.Format;
            desc.SampleDesc.Count = 1; desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN; desc.Flags = D3D12_RESOURCE_FLAG_NONE;
            D3D12_HEAP_PROPERTIES heap{}; heap.Type = D3D12_HEAP_TYPE_DEFAULT;
            const auto hr = ffxDevice_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, kRead, nullptr, IID_PPV_ARGS(&target));
            if (FAILED(hr)) { status_ = "create FSR FG HUD-less copy"; return hr; }
            target->SetName(L"TRP FSR FG HUD-less");
        }
        const std::array before{Transition(source, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE),
            Transition(target.Get(), kRead, D3D12_RESOURCE_STATE_COPY_DEST)};
        list->ResourceBarrier(static_cast<UINT>(before.size()), before.data());
        list->CopyResource(target.Get(), source);
        const std::array after{Transition(source, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON),
            Transition(target.Get(), D3D12_RESOURCE_STATE_COPY_DEST, kRead)};
        list->ResourceBarrier(static_cast<UINT>(after.size()), after.data());
        return S_OK;
    }

    HRESULT XeFGPresenter::AmdConfigure(bool generate, ID3D12Resource* hudless)
    {
        if (!ffxFg_ || !ffxProxy_) { return S_OK; }
        ffxConfigureDescFrameGeneration config{};
        config.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
        config.swapChain = ffxProxy_;
        config.presentCallback = nullptr;
        config.presentCallbackUserContext = nullptr;
        config.frameGenerationCallback = [](ffxDispatchDescFrameGeneration* params, void* user) -> ffxReturnCode_t {
            auto* self = static_cast<XeFGPresenter*>(user);
            const auto start = Clock::now();
            const auto result = self->ffxDispatch_(&self->ffxFg_, &params->header);
            const auto us = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count());
            fgCalls.fetch_add(1); fgUsTotal.fetch_add(us); fgUsLast.store(us);
            for (auto seen = fgUsMax.load(); us > seen && !fgUsMax.compare_exchange_weak(seen, us);) {}
            if (result != FFX_API_RETURN_OK) { fgFailures.fetch_add(1); }
            return result;
        };
        config.frameGenerationCallbackUserContext = this;
        config.frameGenerationEnabled = generate;
        config.allowAsyncWorkloads = amdTuning.async;
        config.HUDLessColor = generate && hudless ? ffxApiGetResourceDX12(hudless, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ) : FfxApiResource{};
        config.flags = debugTagGenerated_ ? FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_TEAR_LINES : 0u;
        config.onlyPresentGenerated = debugOnlyGenerated_;
        config.generationRect = {0, 0, static_cast<int32_t>(ffxWidth_), static_cast<int32_t>(ffxHeight_)};
        config.frameID = snapshot_.frameId;
        const auto hr = FX(ffxConfigure_(&ffxFg_, &config.header), generate ? "configure generation" : "configure passthrough");
        if (SUCCEEDED(hr)) { ffxConfigured_ = true; }
        return hr;
    }

    HRESULT XeFGPresenter::AmdBeforePresent(ID3D12GraphicsCommandList* list, ID3D12Resource* motion, ID3D12Resource* depth,
        ID3D12Resource* hudless, bool enabled)
    {
        if (!frameBegun_ || presentPending_) { return E_UNEXPECTED; }
        const auto beforeStart = Clock::now();
        inst.current = {};
        inst.current.frameId = snapshot_.frameId;
        bool generate = enabled && snapshot_.prepared && motion && depth && hudless && list;
        if (generate && hudless->GetDesc().Format != ffxFormat_) { generate = false; }
        if (generate && (ffxFgFailed_ || FAILED(AmdFrameGeneration(depth, motion, hudless->GetDesc().Format)))) { generate = false; }
        if (generate && hudless->GetDesc().Format != ffxHudlessFormat_) { generate = false; }
        ID3D12Resource* copy{};
        auto mark = Clock::now();
        if (generate) {
            auto& slot = ffxHudless_[snapshot_.frameId % kFfxHudlessRing];
            if (FAILED(AmdCopy(list, hudless, slot))) { generate = false; } // Passthrough this frame.
            else { copy = slot.Get(); }
        }
        inst.current.ms[kCopy] = static_cast<float>(Ms(mark, Clock::now()));
        mark = Clock::now();
        // AMD's order: configure this frame, then prepare it. A refused configure
        // degrades to passthrough (and stops further attempts) instead of a fault.
        if (ffxFg_ && (generate || ffxGenerating_ || (!ffxConfigured_ && !ffxFgFailed_))) {
            if (FAILED(AmdConfigure(generate, copy))) {
                const bool wasGenerating = generate;
                generate = false; copy = nullptr;
                if (!wasGenerating || FAILED(AmdConfigure(false, nullptr))) {
                    ffxFgFailed_ = true;
                    if (log_) { log_("[FSRFG] configure refused; frame generation stays off for this presenter"); }
                }
            }
        }
        inst.current.ms[kConfigure] = static_cast<float>(Ms(mark, Clock::now()));
        mark = Clock::now();
        if (generate) {
            const auto d = depth->GetDesc(), m = motion->GetDesc();
            const std::array before{Transition(depth, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
                Transition(motion, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)};
            list->ResourceBarrier(static_cast<UINT>(before.size()), before.data());
            const auto& c = ffxCamera_;
            ffxDispatchDescFrameGenerationPrepareV2 prepare{};
            prepare.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
            prepare.frameID = snapshot_.frameId;
            prepare.flags = debugTagGenerated_ ? FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_TEAR_LINES : 0u;
            prepare.commandList = list;
            prepare.renderSize = {static_cast<std::uint32_t>(d.Width), d.Height};
            prepare.jitterOffset = {c.jitterOffset.x, c.jitterOffset.y};
            prepare.motionVectorScale = ffxDisplayMotion_ ? FfxApiFloatCoords2D{static_cast<float>(ffxWidth_), static_cast<float>(ffxHeight_)}
                                                          : FfxApiFloatCoords2D{static_cast<float>(m.Width), static_cast<float>(m.Height)};
            prepare.frameTimeDelta = frameIntervalMs_ > 0 && frameIntervalMs_ <= 250 ? frameIntervalMs_ : 16.6667f;
            prepare.reset = needsReset_ || c.reset == sl::eTrue;
            inst.current.reset = prepare.reset;
            inst.current.frameTimeDelta = prepare.frameTimeDelta;
            if (prepare.reset) { ++inst.resets; }
            const bool sane = std::isfinite(c.cameraNear) && std::isfinite(c.cameraFar) && c.cameraNear > 0 && c.cameraFar > c.cameraNear;
            prepare.cameraNear = sane ? c.cameraNear : 5.0f;
            prepare.cameraFar = sane ? c.cameraFar : 100000.0f;
            prepare.cameraFovAngleVertical = std::isfinite(c.cameraFOV) && c.cameraFOV > 0 && c.cameraFOV < 3.14159265f ? c.cameraFOV : 1.04719755f;
            prepare.viewSpaceToMetersFactor = 0.0142875f; // Skyrim units to metres, as FSR upscaling.
            prepare.depth = ffxApiGetResourceDX12(depth, FFX_API_RESOURCE_STATE_COMPUTE_READ);
            prepare.motionVectors = ffxApiGetResourceDX12(motion, FFX_API_RESOURCE_STATE_COMPUTE_READ);
            const float position[]{c.cameraPos.x, c.cameraPos.y, c.cameraPos.z};
            const float up[]{c.cameraUp.x, c.cameraUp.y, c.cameraUp.z};
            const float right[]{c.cameraRight.x, c.cameraRight.y, c.cameraRight.z};
            const float forward[]{c.cameraFwd.x, c.cameraFwd.y, c.cameraFwd.z};
            std::copy(std::begin(position), std::end(position), prepare.cameraPosition);
            std::copy(std::begin(up), std::end(up), prepare.cameraUp);
            std::copy(std::begin(right), std::end(right), prepare.cameraRight);
            std::copy(std::begin(forward), std::end(forward), prepare.cameraForward);
            const auto prepared = FX(ffxDispatch_(&ffxFg_, &prepare.header), "prepare");
            const std::array after{Transition(depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON),
                Transition(motion, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON)};
            list->ResourceBarrier(static_cast<UINT>(after.size()), after.data());
            if (FAILED(prepared)) {
                ++ffxPrepareFailures_;
                generate = false;
                (void)AmdConfigure(false, nullptr);
            } else {
                ++ffxPrepares_;
            }
        }
        inst.current.ms[kPrepare] = static_cast<float>(Ms(mark, Clock::now()));
        inst.current.generate = generate;
        if (generate != inst.lastGenerate) { ++inst.toggles; inst.lastGenerate = generate; }
        inst.beforeEnd = Clock::now();
        inst.current.ms[kBefore] = static_cast<float>(Ms(beforeStart, inst.beforeEnd));
        needsReset_ = !generate;
        ffxGenerating_ = generate;
        snapshot_.enabled = generate;
        snapshot_.uiTexture = false;
        return S_OK;
    }

    HRESULT XeFGPresenter::AmdAfterPresent(HRESULT result)
    {
        if (FAILED(result)) { return result; }
        if (!presentPending_) { return E_UNEXPECTED; }
        frameBegun_ = presentPending_ = false;
        snapshot_.framesPresented = ffxGenerating_ ? 2u : 1u;
        snapshot_.interpolationResult = 0;
        ++snapshot_.presents; snapshot_.totalOutputs += snapshot_.framesPresented;
        if (ffxGenerating_) { ++snapshot_.generatedPresents; }
        status_ = ffxGenerating_ ? "AMD FSR frame generation x2 active" : "AMD FSR frame generation passthrough";
        {
            // Close this frame's timing record: present = end of BeforePresent to here
            // (the proxy Present plus TRP's own work around it).
            const auto now = Clock::now();
            auto& f = inst.current;
            f.ms[kPresent] = inst.beforeEnd == Clock::time_point{} ? 0.0f : static_cast<float>(Ms(inst.beforeEnd, now));
            f.ms[kInterval] = frameIntervalMs_;
            f.fgCallbackMs = fgUsLast.load() / 1000.0f;
            inst.ring[inst.next] = f;
            inst.next = (inst.next + 1) % inst.ring.size();
            inst.filled = (std::min)(inst.filled + 1, static_cast<unsigned>(inst.ring.size()));
            for (unsigned s = 0; s < kStageCount; ++s) {
                inst.sum[s] += f.ms[s];
                inst.max[s] = (std::max)(inst.max[s], static_cast<double>(f.ms[s]));
            }
            ++inst.frames;
            const bool hitch = f.ms[kBefore] > kHitchMs || f.ms[kPresent] > kHitchMs || f.ms[kInterval] > kHitchIntervalMs;
            if (hitch && f.frameId > 0) {
                ++inst.hitches; ++inst.windowHitches;
                if (log_ && amdTuning.diagnostics && inst.dumps < kMaxHitchDumps && (inst.lastDump == Clock::time_point{} || Ms(inst.lastDump, now) > 1000.0)) {
                    ++inst.dumps; inst.lastDump = now;
                    std::string text = "[FSRFG] HITCH #" + std::to_string(inst.hitches) + " " + FrameText(f) + "; " + VideoMemoryText() +
                        "; fgcb calls=" + std::to_string(fgCalls.load()) + " maxUs=" + std::to_string(fgUsMax.load()) +
                        "; AMD messages=" + std::to_string(amdMessages.load());
                    log_(text.c_str());
                    // The frames leading into it, oldest first.
                    text = "[FSRFG] HITCH #" + std::to_string(inst.hitches) + " previous:";
                    const unsigned count = (std::min)(inst.filled, 12u);
                    for (unsigned i = count; i > 1; --i) {
                        const auto& p = inst.ring[(inst.next + inst.ring.size() - i) % inst.ring.size()];
                        text += " | " + FrameText(p);
                    }
                    log_(text.c_str());
                }
            }
            if (inst.frames >= 600) {
                if (log_ && amdTuning.diagnostics) {
                    std::string text = "[FSRFG] window frames=" + std::to_string(inst.frames);
                    char part[96];
                    for (unsigned s = 0; s < kStageCount; ++s) {
                        std::snprintf(part, sizeof(part), " %s avg=%.2f max=%.2f", kStageNames[s], inst.sum[s] / inst.frames, inst.max[s]);
                        text += part;
                    }
                    const auto calls = fgCalls.exchange(0), total = fgUsTotal.exchange(0), maxUs = fgUsMax.exchange(0);
                    std::snprintf(part, sizeof(part), " fgcb calls=%llu avg=%.2f max=%.2f fails=%llu", static_cast<unsigned long long>(calls),
                        calls ? total / 1000.0 / calls : 0.0, maxUs / 1000.0, static_cast<unsigned long long>(fgFailures.load()));
                    text += part;
                    text += " hitches=" + std::to_string(inst.windowHitches) + "/" + std::to_string(inst.hitches) +
                        " toggles=" + std::to_string(inst.toggles) + " resets=" + std::to_string(inst.resets) +
                        " amdMessages=" + std::to_string(amdMessages.load()) + "; " + VideoMemoryText();
                    log_(text.c_str());
                }
                for (auto& v : inst.sum) { v = 0; }
                for (auto& v : inst.max) { v = 0; }
                inst.frames = 0; inst.windowHitches = 0;
            }
        }
        if (log_ && (snapshot_.presents <= 3 || (amdTuning.diagnostics && snapshot_.presents % 600 == 0))) {
            const auto text = "[FSRFG] present frame=" + std::to_string(snapshot_.frameId) + " generating=" + std::to_string(ffxGenerating_) +
                " context=" + std::to_string(ffxFg_ != nullptr) + " prepares=" + std::to_string(ffxPrepares_) +
                " prepareFailures=" + std::to_string(ffxPrepareFailures_) + " frameIntervalMs=" + std::to_string(frameIntervalMs_);
            log_(text.c_str());
        }
        return S_OK;
    }

    HRESULT XeFGPresenter::AmdDestroy()
    {
        if (factoryCapture_) { factoryCapture_->ReleaseNative(); }
        if (log_ && (ffxSwap_ || ffxFg_)) {
            const auto text = "[FSRFG] destroy hitches=" + std::to_string(inst.hitches) + " toggles=" + std::to_string(inst.toggles) +
                " resets=" + std::to_string(inst.resets) + " prepares=" + std::to_string(ffxPrepares_) +
                " prepareFailures=" + std::to_string(ffxPrepareFailures_) + " amdMessages=" + std::to_string(amdMessages.load());
            log_(text.c_str());
        }
        HRESULT hr = S_OK;
        if (ffxSwap_) {
            // Let queued presents (and the generation they dispatch) finish first.
            ffxDispatchDescFrameGenerationSwapChainWaitForPresentsDX12 wait{};
            wait.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WAIT_FOR_PRESENTS_DX12;
            (void)FX(ffxDispatch_(&ffxSwap_, &wait.header), "wait for presents");
        }
        if (ffxFg_) {
            if (ffxConfigured_) { (void)AmdConfigure(false, nullptr); }
            if (FAILED(hr = FX(ffxDestroy_(&ffxFg_, nullptr), "destroy frame-generation context"))) { return hr; }
            ffxFg_ = nullptr;
        }
        if (ffxSwap_) {
            if (FAILED(hr = FX(ffxDestroy_(&ffxSwap_, nullptr), "destroy frame-generation swapchain"))) { return hr; }
            ffxSwap_ = nullptr;
        }
        if (ffxProxy_) { ffxProxy_->Release(); ffxProxy_ = nullptr; }
        for (auto& texture : ffxHudless_) { texture.Reset(); }
        ffxConfigured_ = ffxGenerating_ = ffxFgFailed_ = false;
        initialized_ = false; frameBegun_ = presentPending_ = false;
        snapshot_.prepared = snapshot_.enabled = false; needsReset_ = true;
        factoryCapture_.Reset();
        return S_OK;
    }
}
