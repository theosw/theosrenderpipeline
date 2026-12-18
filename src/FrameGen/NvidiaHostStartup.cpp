#include "DLSSBackend.h"
#include "RenderPipeline.h"
#include "GameSwapChain.h"
#include "NativeInput.h"
#include "NvidiaHost.h"
#include "CommunityShaderIntegration.h"
#include "SourceDLSSGBackend.h"
#include "SourceDLSSGCamera.h"
#include "SourceFrameGeneration.h"
#include "NeuralRenderingMode.h"
#include "PluginPaths.h"
#include "NeuralResearch.h"
#include "NeuralAdmission.h"
#include "NeuralRuntimeKernels.h"
#include "NRRenderSize.h"
#include "NeuralRuntimeCompatibility.h"
#include <PCH.h>

HRESULT NvidiaHost::CreateSwapChain(IDXGIFactory* a_factory, ID3D11Device* a_device, DXGI_SWAP_CHAIN_DESC* a_desc, IDXGISwapChain** a_swapChain)
{
    if (FAILED(FailureResult())) { return FailureResult(); }
    if (!a_factory || !a_device || !a_desc || !a_swapChain)
    {
        status_ = "NVIDIA DLSS-G swapchain inputs are incomplete";
        return E_INVALIDARG;
    }
    auto* upscalerSettings = RenderPipeline::GetSingleton();
    TheosRenderPipeline::Upscaler::Creation creation{upscalerSettings->mUpscaleType, upscalerSettings->mQualityLevel,
        upscalerSettings->mDLSSPreset, upscalerSettings->mSharpening, upscalerSettings->mAutoExposure};
    // The device's adapter is the GPU the game renders on, also with an integrated GPU present.
    DXGI_ADAPTER_DESC adapterDesc{};
    bool hasAdapterDesc = false;
    {
        Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice;
        Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
        hasAdapterDesc = SUCCEEDED(a_device->QueryInterface(IID_PPV_ARGS(&dxgiDevice))) &&
            SUCCEEDED(dxgiDevice->GetAdapter(&adapter)) &&
            SUCCEEDED(adapter->GetDesc(&adapterDesc));
    }
    if (!TheosRenderPipeline::CommunityShaders::Active()) {
        if (IsFSR(creation.mode)) {
            const auto selected = TheosRenderPipeline::Upscaler::ForFSRRuntime(creation,
                TheosRenderPipeline::FSRUpscaler::RuntimePresent());
            if (selected.mode != creation.mode) {
                logger::warn("[FSR] AMD/amd_fidelityfx_loader_dx12.dll or amd_fidelityfx_upscaler_dx12.dll missing; using XeSS for this session");
                upscalerSettings->mUpscaleType = selected.mode;
                creation = selected;
            }
        }
        if (hasAdapterDesc) {
            bool pascalResearch = false;
            bool nvidiaFeatures = adapterDesc.VendorId == 0x10DE;
#if !defined(TRP_NO_NEURAL_RENDERING)
            const auto hardware = TheosRenderPipeline::NeuralRendering::QueryNeuralHardware(adapterDesc.AdapterLuid,
                TheosRenderPipeline::NeuralRendering::RuntimeKernelsSupported());
            pascalResearch = hardware.Pascal();
            nvidiaFeatures = hardware.NvidiaFeatures();
#endif
            const auto selected = TheosRenderPipeline::Upscaler::ForAdapter(creation, nvidiaFeatures);
            if (pascalResearch) { logger::info("[NR Pascal] sm_61: vendor-neutral startup; DLSS/DLAA and NVIDIA frame generation require NVIDIA RTX hardware"); }
            if (selected.mode != TheosRenderPipeline::Upscaler::Sanitize(creation).mode) {
                logger::info("[SourceUpscaler] vendor=0x{:04X} cannot run UpscaleType={}; using XeSS quality={} this session",
                             adapterDesc.VendorId, creation.mode, selected.quality);
                upscalerSettings->mUpscaleType = selected.mode;
                upscalerSettings->mQualityLevel = selected.quality;
                creation = selected;
            }
        }
    }
    sourceUpscalerSettings_.Initialize(creation);
    logger::info("[SourceUpscaler] startup size authority=QualityLevel mode={} "
                 "quality={}",
                 upscalerSettings->mUpscaleType, upscalerSettings->mQualityLevel);

    splitSourceRuntimeFailureLogged_ = false;

    // Preserve the tested two-buffer native presentation contract. The outer
    // wrapper publishes one stable render-sized buffer independently of it.
    outputWindow_ = a_desc->OutputWindow;
    TheosRenderPipeline::ReShadeIntegration::Get().UseGameDevice(upscalerSettings->mReShadeGameDevice);
    TheosRenderPipeline::ReShadeIntegration::Get().Discover(outputWindow_);
    logger::info("[ReShade] {}", TheosRenderPipeline::ReShadeIntegration::Get().Status());
    const auto requestedBufferCount = a_desc->BufferCount;
    a_desc->BufferCount = 2;
    logger::info("[NvidiaHost] normalized swapchain buffer count requested={} proxy=2", requestedBufferCount);

    // Start generation disabled
    // before proxy creation so an undocumented backend default cannot affect the
    // first proxied Present while frame inputs are still unavailable.
    SetRuntimeEnabled(false);

    auto& settings = SourceFrameGeneration::GetSingleton()->settings;
    if (hasAdapterDesc) {
        logger::info("[NR backend] startup preference: vendor=0x{:04X} backendSource={} inputSource={}", adapterDesc.VendorId,
            settings.neuralBackendAutomatic ? (adapterDesc.VendorId == 0x1002 ? "AMD hardware default: HIP/ZLUDA" : "hardware default: native NVIDIA") : "explicit INI NeuralBackend",
            settings.neuralInputAutomatic ? "hardware default" : "explicit INI input scale");
        TheosRenderPipeline::SourceDLSSG::ApplyNeuralHardwareDefaults(settings.sourceDLSSG, adapterDesc.VendorId == 0x1002,
            settings.neuralBackendAutomatic, settings.neuralInputAutomatic);
        settings.neuralBackendAutomatic = settings.neuralInputAutomatic = false;
    }
    auto& backend = TheosRenderPipeline::SourceDLSSG::Backend::Get();
    backend.RequestConfiguredProvider(settings.sourceDLSSG.provider);
    backend.ConfigureReflex(static_cast<sl::ReflexMode>(settings.sourceDLSSG.reflexMode));
    backend.ConfigurePreset(settings.sourceDLSSG.preset);
    backend.ConfigureXeFGFrameTime(settings.sourceDLSSG.xefgFrameTime);
    backend.ConfigureVSync(settings.sourceDLSSG.vsync);
    backend.ConfigureXeFGFlipMetering(settings.sourceDLSSG.flipMetering);
    backend.ConfigureANRFlipMetering(settings.sourceDLSSG.flipMetering);
    backend.RequestANRMultiplier(settings.sourceDLSSG.generation.generatedFrames + 1);
    backend.ConfigureXeFGTensor(settings.sourceDLSSG.xefgTensorCores);
    TheosRenderPipeline::XeFGPresenter::RequestAMDBackend(settings.sourceDLSSG.xefgUseAMD);
    TheosRenderPipeline::XeFGPresenter::RequestAMDTuning({settings.sourceDLSSG.xefgAMDAsync, settings.sourceDLSSG.xefgAMDHybridSpin,
        settings.sourceDLSSG.xefgAMDWaitOnFence, settings.sourceDLSSG.xefgAMDSafetyMarginMs, settings.sourceDLSSG.xefgAMDVarianceFactor,
        settings.sourceDLSSG.xefgAMDDiagnostics});
    backend.ConfigureXeFGVSyncCadence(settings.sourceDLSSG.xefgEvenPacing);
    backend.ConfigureCommunityLens(settings.sourceDLSSG.communityLens);
    TheosRenderPipeline::WorldAttachedUI::Controller::Get().SetEnabled(settings.sourceDLSSG.worldAttachedUI);
    if (settings.sourceDLSSG.fsrWatermark) {
        // AMD reads this when its runtime initializes; set before the loader is opened.
        SetEnvironmentVariableW(L"MLSR-WATERMARK", L"1"); _putenv_s("MLSR-WATERMARK", "1");
    }
    backend.ConfigureXeFGSceneChangeThreshold(settings.sourceDLSSG.xefgSceneChangeThreshold);
    backend.ConfigureOutputFPSLimit(settings.sourceDLSSG.outputFPSLimit);
    backend.ConfigureFrameLimit(settings.sourceDLSSG.frameLimit);
    backend.ConfigureGeneration(settings.sourceDLSSG.generation);
    backend.ConfigureXeFG(settings.sourceDLSSG.xefg);
    backend.ConfigureMFGUnlock(settings.sourceDLSSGMFGUnlock);
    backend.ConfigureRTX30(settings.rtx30LegacyDLSSG, settings.emulateRTX30OnRTX40);
    backend.ConfigureHDROutput(settings.sourceDLSSG.hdrOutput);
    TheosRenderPipeline::SourceDLSSG::NeuralOptions options;
    options.runtimePath = TheosRenderPipeline::PluginPaths::FromUtf8(settings.neuralRenderingRuntimePath);
    options.automaticRuntime = TheosRenderPipeline::SourceDLSSG::IsAutomaticNeuralRuntime(settings.configuredRuntimePaths.neural);
    options.enabled = settings.sourceDLSSG.neuralEnabled &&
        (TheosRenderPipeline::NeuralRendering::TestBackend(settings.sourceDLSSG.neuralBackend) || !options.runtimePath.empty()) &&
        TheosRenderPipeline::SupportsNeuralRenderingMode(upscalerSettings->mUpscaleType, TheosRenderPipeline::CommunityShaders::Active());
    options.tuning = settings.sourceDLSSG.neuralTuning;
    options.objectMasks = settings.sourceDLSSG.neuralObjectMasks;
    options.reconstruction = settings.sourceDLSSG.neuralReconstruction;
    options.extraPasses = settings.sourceDLSSG.neuralExtraPasses;
    options.beforeUpscaling = settings.sourceDLSSG.neuralBeforeUpscaling;
        options.backend = settings.sourceDLSSG.neuralBackend;
        options.vulkanScheduling = settings.sourceDLSSG.vulkanScheduling;
    options.amdWaitForNetwork = settings.sourceDLSSG.amdNRWaitForNetwork;
    options.amdShowTracking = settings.sourceDLSSG.amdNRShowTracking;
    options.passes = settings.sourceDLSSG.neuralPasses;
    options.combat = settings.sourceDLSSG.neuralCombat;
    backend.ConfigureNeuralRendering(std::move(options), "startup configuration");

    const auto result = TheosRenderPipeline::SourceDLSSG::Backend::Get().CreateSwapChain(
        a_factory, a_device, *a_desc,
        TheosRenderPipeline::PluginPaths::FromUtf8(SourceFrameGeneration::GetSingleton()->settings.sourceDLSSGStreamlineDirectory),
        a_swapChain);
    if (FAILED(result) || !*a_swapChain)
    {
        status_ = TheosRenderPipeline::SourceDLSSG::Backend::Get().Status();
        return FAILED(result) ? result : E_FAIL;
    }
    innerSwapChain_ = *a_swapChain;
    nativeUIContexts_.ResetAfterRetirement();
    device_.Reset();
    context_.Reset();
    const auto deviceResult = innerSwapChain_->GetDevice(IID_PPV_ARGS(&device_));
    if (FAILED(deviceResult) || !device_)
    {
        status_ = std::format("NVIDIA DLSS-G inner D3D11 device query failed (0x{:08X})", static_cast<std::uint32_t>(deviceResult));
        return E_FAIL;
    }
    device_->GetImmediateContext(&context_);
    if (!CreateGameFacingResources(*a_swapChain))
    {
        status_ = "NVIDIA DLSS-G stable game-facing buffer creation failed";
        (*a_swapChain)->Release();
        *a_swapChain = nullptr;
        return E_FAIL;
    }

    // Transfer the backend-created swapchain into an outer wrapper before the
    // factory hook returns. D3D11CreateDeviceAndSwapChain can cache GetBuffer(0)
    // during its own call, so installing a hook after it returns is too late.
    nativeUIPass_.Frame().NewSession();
    auto* outer = new (std::nothrow) GameSwapChain(*a_swapChain, this);
    if (!outer)
    {
        status_ = "NVIDIA DLSS-G game-facing swapchain wrapper allocation failed";
        (*a_swapChain)->Release();
        *a_swapChain = nullptr;
        return E_OUTOFMEMORY;
    }
    (*a_swapChain)->Release();
    outerSwapChain_ = outer;
    *a_swapChain = outer;
    proxyActive_ = true;
    // Proxy construction can replace or reinitialize the live presentation
    // state. Do not trust the pre-proxy cache across that boundary. Re-issue the
    // disable against the completed proxy before its first game-facing Present.
    frameGenerationStateKnown_ = false;
    SetRuntimeEnabled(false);
    status_ = "NVIDIA DLSS-G proxy active; waiting for complete frame inputs";
    logger::info("[NvidiaHost] source swapchain active format={}", static_cast<std::uint32_t>(a_desc->BufferDesc.Format));
    logger::info("[NvidiaHost] outer stable-buffer swapchain returned during "
                 "factory creation");
    return S_OK;
}

bool NvidiaHost::CreateGameFacingResources(IDXGISwapChain* a_swapChain)
{
    EndNativeUIPass();
    gameTargets_.ResetGameFacingAfterRetirement();
    nativeUIPass_.ResetEvaluation();
    if (FAILED(ReleaseSourceUpscaler())) { return false; }
    sourceUpscalerInitializationPending_ = false;
    presentation_.ResetAfterRetirement();
    if (!a_swapChain || !device_ || !context_)
    {
        return false;
    }

    const auto cacheResult = presentation_.CacheAfterRetirement(a_swapChain);
    if (FAILED(cacheResult))
    {
        logger::error("[CoreHost] inner buffer cache failed result=0x{:08X}", static_cast<std::uint32_t>(cacheResult));
        return false;
    }

    D3D11_TEXTURE2D_DESC outputDesc{};
    presentation_.Buffers().front()->GetDesc(&outputDesc);
    outputWidth_ = outputDesc.Width;
    outputHeight_ = outputDesc.Height;
    TheosRenderPipeline::NativeInput::Publish(outputWidth_, outputHeight_);
    auto* settings = RenderPipeline::GetSingleton();
    int queriedRenderWidth = 0;
    int queriedRenderHeight = 0;
    const auto sizeQuery = [this](int width, int height, int quality, int* renderWidth, int* renderHeight) {
        if (TheosRenderPipeline::CommunityShaders::Active()) {
            *renderWidth = width; *renderHeight = height; return true;
        }
        if (IsFSR(sourceUpscalerSettings_.Startup().mode)) {
            TheosRenderPipeline::FrameExtent size{};
            if (FAILED(TheosRenderPipeline::FSRUpscaler::QuerySize(width, height, quality, size))) { return false; }
            *renderWidth = static_cast<int>(size.width); *renderHeight = static_cast<int>(size.height); return true;
        }
        if (sourceUpscalerSettings_.Startup().mode == XeSS) {
            auto& backend = TheosRenderPipeline::SourceDLSSG::Backend::Get();
            auto& sr = backend.XeSS();
            TheosRenderPipeline::FrameExtent size{};
            if (FAILED(sr.Open(backend.Device12(), TheosRenderPipeline::PluginPaths::IntelDirectory())) ||
                FAILED(sr.QuerySize(width, height, quality, size))) {
                logger::error("[XeSS] {}", sr.Status()); return false;
            }
            *renderWidth = static_cast<int>(size.width); *renderHeight = static_cast<int>(size.height); return true;
        }
        return TheosRenderPipeline::SourceDLSSG::QueryRenderSize(width, height, quality, renderWidth, renderHeight);
    };
    if (!sizeQuery(static_cast<int>(outputWidth_), static_cast<int>(outputHeight_), sourceUpscalerSettings_.Startup().AllocationQuality(),
                   &queriedRenderWidth, &queriedRenderHeight) ||
        queriedRenderWidth <= 0 || queriedRenderHeight <= 0 || queriedRenderWidth > static_cast<int>(outputWidth_) ||
        queriedRenderHeight > static_cast<int>(outputHeight_))
    {
        logger::error("[NvidiaHost] QueryRenderSize rejected output={}x{} "
                      "quality={} result={}x{}",
                      outputWidth_, outputHeight_, settings->mQualityLevel, queriedRenderWidth, queriedRenderHeight);
        presentation_.ResetAfterRetirement();
        return false;
    }
    renderWidth_ = static_cast<UINT>(queriedRenderWidth);
    renderHeight_ = static_cast<UINT>(queriedRenderHeight);
    nrFriendlyRenderSizeActive_ = false;
#if !defined(TRP_NO_NEURAL_RENDERING)
    auto& backend = TheosRenderPipeline::SourceDLSSG::Backend::Get();
    const auto nr = backend.NeuralConfiguration();
    const auto quality = sourceUpscalerSettings_.Startup().AllocationQuality();
    const auto sizePolicy = TheosRenderPipeline::NeuralRendering::StartupRenderSizePolicy(
        TheosRenderPipeline::NeuralRendering::PascalConfiguration().nrFriendlyRenderSize,
        backend.PascalResearchActive(), nr, quality);
    if (sizePolicy.Active() && !TheosRenderPipeline::CommunityShaders::Active()) {
        TheosRenderPipeline::UpscalerInputResolution range;
        HRESULT rangeResult = E_FAIL;
        if (IsFSR(sourceUpscalerSettings_.Startup().mode)) {
            rangeResult = TheosRenderPipeline::FSRUpscaler::QueryInputRange(outputWidth_, outputHeight_, quality, range);
        } else if (sourceUpscalerSettings_.Startup().mode == XeSS) {
            rangeResult = backend.XeSS().QueryInputRange(outputWidth_, outputHeight_, quality, range);
        } else {
            auto* dlss = DLSSBackend::GetSingleton();
            dlss->SetupDevice(device_.Get(), context_.Get());
            rangeResult = dlss->QueryInputRange(outputWidth_, outputHeight_, quality, range);
        }
        if (SUCCEEDED(rangeResult)) {
            const TheosRenderPipeline::FrameExtent nominal{renderWidth_, renderHeight_};
            const auto selection = TheosRenderPipeline::NeuralRendering::SelectNRFriendlyRenderSizeWithDecision(
                nominal, {outputWidth_, outputHeight_}, range, sizePolicy);
            const auto chosen = selection.extent;
            const auto from = TheosRenderPipeline::NeuralRendering::NRInternalSize(nominal);
            const auto to = TheosRenderPipeline::NeuralRendering::NRInternalSize(chosen);
            constexpr const char* names[]{"Performance", "Balanced", "Quality", "Ultra Performance", "Ultra Quality"};
            if (selection.decision == TheosRenderPipeline::NeuralRendering::RenderSizeDecision::KeptNotQualified) {
                logger::info("[NR render size] preset={} nominal={}x{} kept (move not quality-qualified) (NR {}x{}, T={})",
                    names[quality], nominal.width, nominal.height, from.width, from.height, from.tokens);
            } else if (chosen.width == nominal.width && chosen.height == nominal.height) {
                logger::info("[NR render size] preset={} nominal={}x{} kept (no NR saving) (NR {}x{}, T={})",
                    names[quality], nominal.width, nominal.height, from.width, from.height, from.tokens);
            } else {
                logger::info("[NR render size] preset={} nominal={}x{} (NR {}x{}, T={}) -> {}x{} (NR {}x{}, T={})",
                    names[quality], nominal.width, nominal.height, from.width, from.height, from.tokens,
                    chosen.width, chosen.height, to.width, to.height, to.tokens);
            }
            renderWidth_ = chosen.width; renderHeight_ = chosen.height;
            nrFriendlyRenderSizeActive_ = chosen.width != nominal.width || chosen.height != nominal.height;
        } else {
            logger::warn("[NR render size] SDK range unavailable (0x{:08X}); keeping nominal {}x{}",
                static_cast<unsigned>(rangeResult), renderWidth_, renderHeight_);
        }
    } else if (sizePolicy.enabled) {
        logger::info("[NR render size] inactive: {}; keeping nominal {}x{} (NR enabled={} beforeUpscaling={} PascalResearch={} quality={})",
            TheosRenderPipeline::CommunityShaders::Active() ? "Community Shaders owns render size" : sizePolicy.InactiveReason(),
            renderWidth_, renderHeight_, nr.enabled, nr.beforeUpscaling, backend.PascalResearchActive(), quality);
    }
#endif


    const auto gameFacingDesc = TheosRenderPipeline::GameFacingTargets::GameFacingDesc(outputDesc, renderWidth_, renderHeight_);
    const auto createResult = gameTargets_.CreateGameFacingAfterRetirement(device_.Get(), outputDesc, renderWidth_, renderHeight_);
    if (FAILED(createResult) || !gameTargets_.GameFacing())
    {
        logger::error("[NvidiaHost] stable game-facing texture creation failed "
                      "{}x{} format={} result=0x{:08X}",
                      gameFacingDesc.Width, gameFacingDesc.Height, static_cast<std::uint32_t>(gameFacingDesc.Format),
                      static_cast<std::uint32_t>(createResult));
        if (FAILED(ReleaseSourceUpscaler())) { return false; }
        presentation_.ResetAfterRetirement();
        return false;
    }

    if (TheosRenderPipeline::CommunityShaders::Active()) {
        evaluationFailureLogged_ = false;
        sourceUpscalerInitializationPending_ = true;
        logger::info("[CS Adapter] native game-facing buffer prepared {}x{}; CS owns its upscaling resources", outputWidth_, outputHeight_);
        return true;
    }
    const auto inputDesc = TheosRenderPipeline::GameFacingTargets::UpscaleInputDesc(outputDesc, renderWidth_, renderHeight_);
    const auto inputResult = gameTargets_.CreateUpscaleInputAfterRetirement(device_.Get(), outputDesc, renderWidth_, renderHeight_);
    if (FAILED(inputResult) || !gameTargets_.UpscaleInput())
    {
        logger::error("[NvidiaHost] source-upscale input creation failed {}x{} "
                      "format={} result=0x{:08X}",
                      inputDesc.Width, inputDesc.Height, static_cast<std::uint32_t>(inputDesc.Format), static_cast<std::uint32_t>(inputResult));
        gameTargets_.ResetGameFacingAfterRetirement();
        if (FAILED(ReleaseSourceUpscaler())) { return false; }
        presentation_.ResetAfterRetirement();
        return false;
    }

    evaluationFailureLogged_ = false;
    sourceUpscalerInitializationPending_ = true;
    logger::info("[NvidiaHost] outer resources prepared render={}x{} "
                 "output={}x{} format={} innerBuffers={}; source upscaler "
                 "deferred until D3D11 device creation returns",
                 gameFacingDesc.Width, gameFacingDesc.Height, outputWidth_, outputHeight_, static_cast<std::uint32_t>(gameFacingDesc.Format),
                 presentation_.Buffers().size());
    return true;
}

bool NvidiaHost::CompleteStartupAfterDeviceCreation()
{
    if (FAILED(FailureResult())) { return false; }
    if (!proxyActive_)
    {
        return false;
    }
    if (upscalerReady_)
    {
        return true;
    }
    if (!sourceUpscalerInitializationPending_ || presentation_.Buffers().empty())
    {
        return false;
    }

    // Preserve the tested startup boundary: publish the stable render-sized
    // buffer during factory creation, then initialize DLSS only after the
    // original D3D11 creation call and its internal Present have returned.
    sourceUpscalerInitializationPending_ = false;
    D3D11_TEXTURE2D_DESC outputDesc{};
    presentation_.Buffers().front()->GetDesc(&outputDesc);
    const auto expectedRenderWidth = renderWidth_;
    const auto expectedRenderHeight = renderHeight_;
    if (!InitializeSourceUpscaler(outputDesc))
    {
        status_ = std::format("Source DLSS startup failed: {}", status_);
        logger::error("[NvidiaHost] {}", status_);
        return false;
    }
    if (renderWidth_ != expectedRenderWidth || renderHeight_ != expectedRenderHeight)
    {
        logger::error("[NvidiaHost] deferred source upscaler extent mismatch "
                      "actual={}x{} prepared={}x{}",
                      renderWidth_, renderHeight_, expectedRenderWidth, expectedRenderHeight);
        // Retain the initialized feature until teardown proves retirement.
        renderWidth_ = expectedRenderWidth;
        renderHeight_ = expectedRenderHeight;
        status_ = "NVIDIA source upscaler disagreed with the prepared render-size "
                  "contract";
        return false;
    }
    ArmFrameGenerationWarmup();
    TheosRenderPipeline::ReShadeIntegration::Get().Configure(device_.Get(), context_.Get(), {outputWidth_, outputHeight_});
    logger::info("[NvidiaHost] source upscaler initialized after D3D11 startup Present");
    return true;
}

bool NvidiaHost::InitializeSourceUpscaler(const D3D11_TEXTURE2D_DESC& a_outputDesc)
{
    if (TheosRenderPipeline::CommunityShaders::Active()) {
        upscalerReady_ = true;
        splitSourceDLSSActive_ = false;
        status_ = "CS owns upscaling; NVIDIA frame adapter initialized";
        return true;
    }
    if (!device_ || !context_ || renderWidth_ == 0 || renderHeight_ == 0)
    {
        status_ = "TheosRenderPipeline DLSS split source prerequisites are incomplete";
        return false;
    }

    // Allocate the native handoff target before creating the DLSS feature.
    // The source backend imports the completed D3D11 output for presentation.
    const auto outputResult = gameTargets_.CreateUpscaleOutputAfterRetirement(device_.Get(), a_outputDesc);
    const auto& allocation = gameTargets_.LastOutputAllocation();
    logger::info("[NvidiaHost] handoff allocation format={} supportHr=0x{:08X} support=0x{:X} uavAttempted={} uavHr=0x{:08X} plainAttempted={} plainHr=0x{:08X} deviceStatusChecked={} deviceRemovedReason=0x{:08X} result=0x{:08X}",
                 static_cast<std::uint32_t>(a_outputDesc.Format), static_cast<std::uint32_t>(allocation.formatSupportResult),
                 allocation.formatSupport, allocation.unorderedAccessAttempted, static_cast<std::uint32_t>(allocation.unorderedAccessResult),
                 allocation.plainAttempted, static_cast<std::uint32_t>(allocation.plainResult), allocation.deviceStatusChecked,
                 static_cast<std::uint32_t>(allocation.deviceRemovedReason), static_cast<std::uint32_t>(outputResult));
    if (FAILED(outputResult) || !gameTargets_.UpscaleOutput())
    {
        status_ = std::format("TheosRenderPipeline DLSS native handoff texture creation failed (0x{:08X})", static_cast<std::uint32_t>(outputResult));
        return false;
    }
    {
        // Whether the direct-output routes can be eligible at all is decided
        // here, once, and is otherwise only observable as a per-session
        // rejection after the user enables them.
        D3D11_TEXTURE2D_DESC handoff{};
        gameTargets_.UpscaleOutput()->GetDesc(&handoff);
        logger::info("[NvidiaHost] native handoff target {}x{} format={} bind=0x{:X}; direct-output routes {}",
                     handoff.Width, handoff.Height, static_cast<std::uint32_t>(handoff.Format), handoff.BindFlags,
                     (handoff.BindFlags & D3D11_BIND_UNORDERED_ACCESS) ? "can be requested" : "unavailable on allocated target; using copy route");
    }

    if (IsFSR(sourceUpscalerSettings_.Startup().mode)) {
        auto& backend = TheosRenderPipeline::SourceDLSSG::Backend::Get();
        const auto creation = sourceUpscalerSettings_.BeginSubmission();
        const bool fsr4 = creation.mode == FSR4;
        // Off Radeon, FSR 4 needs the Universal force, installed before AMD's first query.
        const bool force = fsr4 && TheosRenderPipeline::FSRUpscaler::FSR4NeedsForce(backend.Device12()) &&
            !TheosRenderPipeline::FSRUpscaler::FSR4Unavailable(backend.Device12());
        backend.FSR().SetVersion(fsr4 ? TheosRenderPipeline::FSRVersion::FSR4 : TheosRenderPipeline::FSRVersion::FSR31);
        auto hr = backend.FSR().Open(backend.Device12(), TheosRenderPipeline::PluginPaths::AMDDirectory(), force);
        if (force) {
            logger::info("[FSR] FSR 4 force {}: {}", backend.FSR().Forced() ? "installed" : "refused",
                backend.FSR().Forced() ? "exact AMD runtime verified and patched in memory" : backend.FSR().ForceReason());
            if (!backend.FSR().ForceAudit().empty()) { logger::info("[FSR] force audit:\n{}", backend.FSR().ForceAudit()); }
        } else if (fsr4 && TheosRenderPipeline::FSRUpscaler::FSR4Unavailable(backend.Device12())) {
            logger::warn("[FSR] FSR 4 unavailable: {}; running FSR 3.1", TheosRenderPipeline::FSRUpscaler::FSR4Unavailable(backend.Device12()));
        }
        if (SUCCEEDED(hr)) { hr = backend.FSR().Initialize(backend.Transport(), device_.Get(),
            {outputWidth_, outputHeight_}, creation.AllocationQuality(), a_outputDesc.Format, false,
            {renderWidth_, renderHeight_}); }
        sourceUpscalerSettings_.Completed(SUCCEEDED(hr));
        if (FAILED(hr)) { status_ = std::format("FSR initialization failed: {} (0x{:08X})", backend.FSR().Status(), static_cast<unsigned>(hr)); return false; }
        fsrActive_ = upscalerReady_ = true;
        // The NR size policy may have adjusted the nominal FSR quality extent.
        // Retain ownership on mismatch so teardown still retires this context.
        const auto actual = backend.FSR().InputSize();
        if (actual.width != renderWidth_ || actual.height != renderHeight_) {
            sourceUpscalerSettings_.Completed(false);
            status_ = "FSR disagreed with the prepared render extent";
            return false;
        }
        AdoptEffectiveSourceUpscalerSettings();
        if (!CreateNativeUIExtractionResources(a_outputDesc)) { logger::warn("[FSR] native UI extraction unavailable; retaining HUD-less fallback"); }
        status_ = "FSR upscaling ready; native UI and shared frame-generation bridge retained";
        std::string offered;
        for (const auto& name : backend.FSR().AvailableVersions()) { offered += (offered.empty() ? "" : ", ") + name; }
        logger::info("[FSR] initialized running=\"{}\" provider={} requested={} offered=[{}] render={}x{} output={}x{} quality={}{}{}",
            backend.FSR().RunningLabel(), backend.FSR().Version(), fsr4 ? "FSR 4" : "FSR 3.1", offered, renderWidth_, renderHeight_,
            outputWidth_, outputHeight_, creation.quality, backend.FSR().FallbackReason().empty() ? "" : "; ", backend.FSR().FallbackReason());
        return true;
    }

    if (sourceUpscalerSettings_.Startup().mode == XeSS) {
        auto& backend = TheosRenderPipeline::SourceDLSSG::Backend::Get();
        const auto creation = sourceUpscalerSettings_.BeginSubmission();
        const auto hr = backend.XeSS().Initialize(backend.Transport(), device_.Get(),
            {outputWidth_, outputHeight_}, creation.AllocationQuality(), a_outputDesc.Format, true, backend.XeSSPipelines(),
            nrFriendlyRenderSizeActive_ ? TheosRenderPipeline::FrameExtent{renderWidth_, renderHeight_} : TheosRenderPipeline::FrameExtent{});
        sourceUpscalerSettings_.Completed(SUCCEEDED(hr));
        if (FAILED(hr)) { status_ = std::format("XeSS initialization failed: {} (0x{:08X})", backend.XeSS().Status(), static_cast<unsigned>(hr)); return false; }
        // Keep ownership flags even if a successfully created SDK owner violates
        // the prepared extent: teardown must still retire/release that owner.
        xeSSActive_ = upscalerReady_ = true;
        const auto actual = backend.XeSS().InputSize();
        if (actual.width != renderWidth_ || actual.height != renderHeight_) {
            sourceUpscalerSettings_.Completed(false);
            status_ = "XeSS disagreed with the prepared render extent";
            return false;
        }
        AdoptEffectiveSourceUpscalerSettings();
        if (!CreateNativeUIExtractionResources(a_outputDesc)) { logger::warn("[XeSS] native UI extraction unavailable; retaining HUD-less fallback"); }
        status_ = "XeSS upscaling ready; native UI and shared frame-generation bridge retained";
        logger::info("[XeSS] initialized render={}x{} output={}x{} quality={} NVIDIAAdapter={}", renderWidth_, renderHeight_, outputWidth_, outputHeight_, creation.quality, backend.NvidiaAdapter());
        return true;
    }
    auto* dlss = DLSSBackend::GetSingleton();
    dlss->SetupDevice(device_.Get(), context_.Get());
    const auto creation = sourceUpscalerSettings_.BeginSubmission();
    if (!dlss->InitUpscale(static_cast<int>(renderWidth_), static_cast<int>(renderHeight_), static_cast<int>(a_outputDesc.Width),
                           static_cast<int>(a_outputDesc.Height), a_outputDesc.Format, creation.sharpening, creation.autoExposure, creation.preset,
                           creation.AllocationQuality()))
    {
        sourceUpscalerSettings_.Completed(false);
        status_ = "TheosRenderPipeline direct DLSS feature initialization failed";
        gameTargets_.ResetUpscaleOutputAfterRetirement();
        return false;
    }
    // These flags also track feature ownership for teardown. A subsequent
    // contract failure must retain the initialized feature until retirement.
    splitSourceDLSSActive_ = true;
    upscalerReady_ = true;
    if (dlss->RenderWidth() != static_cast<int>(renderWidth_) || dlss->RenderHeight() != static_cast<int>(renderHeight_))
    {
        sourceUpscalerSettings_.Completed(false);
        status_ = "TheosRenderPipeline direct DLSS disagreed with the prepared render extent";
        return false;
    }

    sourceUpscalerSettings_.Completed(true);
    AdoptEffectiveSourceUpscalerSettings();
    if (!CreateNativeUIExtractionResources(a_outputDesc))
    {
        logger::warn("[NvidiaHost] explicit native UI extraction unavailable on "
                     "split source; retaining HUD-less-only fallback");
    }
    status_ = "Source DLSS and NVIDIA frame-generation path ready";
    logger::info("[NvidiaHost] split source initialized owner=TheosRenderPipeline-DLSS render={}x{} "
                 "output={}x{} format={} quality={} evaluator=SourceNvidiaFrameEvaluator",
                 renderWidth_, renderHeight_, a_outputDesc.Width, a_outputDesc.Height, static_cast<std::uint32_t>(a_outputDesc.Format),
                 creation.AllocationQuality());
    return true;
}
