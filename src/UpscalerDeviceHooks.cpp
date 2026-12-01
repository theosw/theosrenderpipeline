// Render hooks derived from PureDark's MIT-licensed Skyrim-Upscaler
// (https://github.com/PureDark/Skyrim-Upscaler).

#include <PCH.h>
#include "UpscalerDeviceHooks.h"
#include "UpscalerHooks.h"
#include "DLSSBackend.h"
#include "RenderPipeline.h"
#include "FrameGen/NvidiaHost.h"
#include "FrameGen/SourceFrameGeneration.h"
#include "FrameGen/SourceHostBoundary.h"
#include "OverlayUI.h"
#include "PerformanceTuning.h"
#include "CommunityShaderIntegration.h"
#include "HookDetour.h"
#include "HookInstallation.h"
#include "StartupHints.h"
#include "NvidiaAppProfile.h"
#include "ScreenshotDiagnostics.h"
#include "EngineScreenshot.h"

decltype(&D3D11CreateDeviceAndSwapChain) ptrD3D11CreateDeviceAndSwapChain;
decltype(&IDXGIFactory::CreateSwapChain) ptrFactoryCreateSwapChain;
decltype(&IDXGISwapChain::Present) ptrSteppedAsidePresent;

// TRP stepped aside (NVIDIA Smooth Motion): draw only the menu, then the game's own Present.
HRESULT WINAPI hk_SteppedAsidePresent(IDXGISwapChain* This, UINT SyncInterval, UINT Flags)
{
    OverlayUI::GetSingleton()->OnPresent();
    return (This->*ptrSteppedAsidePresent)(SyncInterval, Flags);
}

void BeforeGameSwapChainPresent(IDXGISwapChain* a_swapChain)
{
    // Alt-tab freeze diagnosis: a long gap between presents tells us whether
    // the game loop wedged (gap here) or only the display path stalled.
    static LARGE_INTEGER lastPresent{};
    static LARGE_INTEGER qpcFreq{};
    if (!qpcFreq.QuadPart)
    {
        ::QueryPerformanceFrequency(&qpcFreq);
    }
    LARGE_INTEGER now{};
    ::QueryPerformanceCounter(&now);
    if (lastPresent.QuadPart)
    {
        const double gap =
            static_cast<double>(now.QuadPart - lastPresent.QuadPart) / static_cast<double>(qpcFreq.QuadPart);
        if (gap > 1.0)
        {
            logger::info("[Present] gap of {:.2f}s between presents", gap);
        }
    }
    lastPresent = now;

    auto* nvidiaHost = NvidiaHost::GetSingleton();
    TheosRenderPipeline::ScreenshotDiagnostics::OnPresent(RenderPipeline::GetSingleton()->mContext,
        RenderPipeline::GetSingleton()->mScreenshotDiagnostics);
    // Before this frame is finished: a rising screenshot flag queues a capture of it.
    TheosRenderPipeline::EngineScreenshot::OnPresent();
    if (TheosRenderPipeline::CommunityShaders::Active()) {
        nvidiaHost->PrepareCommunityFrameForPresent();
        PerformanceTuning::GetSingleton()->EndD3D11Frame(RenderPipeline::GetSingleton()->mContext);
        return;
    }
    if (nvidiaHost->ProxyActive() && nvidiaHost->StartupConfigured())
    {
        nvidiaHost->PrepareSourceFrameForPresent(a_swapChain);
        OverlayUI::GetSingleton()->OnPresent();
        nvidiaHost->FinishNativeUIPassForPresent();
    }
    else
    {
        OverlayUI::GetSingleton()->OnPresent();
    }
    // End GPU work before the potentially blocking native Present. Leaving this
    // open until the next renderer begin includes presentation/idle time.
    PerformanceTuning::GetSingleton()->EndD3D11Frame(RenderPipeline::GetSingleton()->mContext);
}

HRESULT WINAPI hk_IDXGIFactory_CreateSwapChain(IDXGIFactory* This, IUnknown* pDevice, DXGI_SWAP_CHAIN_DESC* pDesc,
                                               IDXGISwapChain** ppSwapChain)
{
    auto nvidiaHost = NvidiaHost::GetSingleton();

    // The vtable detour is class-wide: later swapchain creations from other
    // components must not re-enter proxy setup over live state.
    if (nvidiaHost->ProxyActive())
    {
        logger::info("[FrameGen] additional CreateSwapChain after proxy setup; passing through");
        return (This->*ptrFactoryCreateSwapChain)(pDevice, pDesc, ppSwapChain);
    }

    ID3D11Device* d3d11Device = nullptr;
    if (!pDesc || !ppSwapChain || !pDevice || FAILED(pDevice->QueryInterface(IID_PPV_ARGS(&d3d11Device))))
    {
        logger::warn("[FrameGen] factory CreateSwapChain without a D3D11 device; passing through");
        return (This->*ptrFactoryCreateSwapChain)(pDevice, pDesc, ppSwapChain);
    }

    // NVIDIA Smooth Motion is loaded with the game's device, before this first
    // swapchain request. TRP presenting under it gives a black picture and device
    // loss, so TRP declines here, before owning any presenter, size or Streamline
    // module, and the game keeps its own swapchain with Smooth Motion.
    if (!nvidiaHost->SteppedAside() && TheosRenderPipeline::NvidiaApp::SmoothMotionLoaded())
    {
        nvidiaHost->StepAside("off this session: NVIDIA Smooth Motion is on for Skyrim");
        logger::warn("[NvidiaHost] NVIDIA Smooth Motion (NvPresent64.dll) is loaded; Theo's Render Pipeline steps aside "
                     "this session and the game presents through its own swapchain");
    }
    if (nvidiaHost->SteppedAside())
    {
        d3d11Device->Release();
        return (This->*ptrFactoryCreateSwapChain)(pDevice, pDesc, ppSwapChain);
    }
    // The stable render-sized buffer is allocated inside CreateSwapChain, so
    // load its quality/sharpening contract before that one-way size decision.
    RenderPipeline::GetSingleton()->LoadINI();
    const auto result = nvidiaHost->CreateSwapChain(This, d3d11Device, pDesc, ppSwapChain);
    if (SUCCEEDED(result))
    {
        d3d11Device->Release();
        logger::info("[NvidiaHost] game-facing swapchain ownership acquired");
        return result;
    }

    // Streamline may already own a native swapchain on this HWND. Do not
    // construct a second owner after a partially successful startup.
    logger::critical("[SourceDLSSG] startup failed; refusing mixed-owner fallback: {}", nvidiaHost->Status());
    d3d11Device->Release();
    return result;
}

HRESULT WINAPI hk_D3D11CreateDeviceAndSwapChain(IDXGIAdapter* pAdapter, D3D_DRIVER_TYPE DriverType, HMODULE Software,
                                                UINT Flags, const D3D_FEATURE_LEVEL* pFeatureLevels, UINT FeatureLevels,
                                                UINT SDKVersion, const DXGI_SWAP_CHAIN_DESC* pSwapChainDesc,
                                                IDXGISwapChain** ppSwapChain, ID3D11Device** ppDevice,
                                                D3D_FEATURE_LEVEL* pFeatureLevel,
                                                ID3D11DeviceContext** ppImmediateContext)
{
    static TheosRenderPipeline::HookSafety::DeviceAdmission gameDevice;
    if (!gameDevice.Begin()) {
        util::report_and_fail("Theo's Render Pipeline already owns a game-device creation request. A second or reentrant request cannot replace the active NVIDIA host. Restart Skyrim and check TheosRenderPipeline.log.");
    }
    logger::info("Calling original D3D11CreateDeviceAndSwapChain");
    if (!TheosRenderPipeline::NvidiaApp::SmoothMotionLoaded()) {
        TheosRenderPipeline::CommunityShaders::InstallEngineHooks();
    }

    // DLSS and native UI require the host's stable game-facing buffer, including
    // sessions that start with interpolation off. Install before device creation.
    if (!pSwapChainDesc || !ppSwapChain || !ppDevice || !ppImmediateContext)
    {
        util::report_and_fail("Theo's Render Pipeline requires a game device and swapchain creation request.");
    }
    if (!pSwapChainDesc->Windowed)
    {
        util::report_and_fail("Theo's Render Pipeline requires windowed or borderless mode. Disable exclusive fullscreen and restart Skyrim.");
    }
    auto frameGen = SourceFrameGeneration::GetSingleton();
    frameGen->refreshRate = SourceFrameGeneration::GetRefreshRate(pSwapChainDesc->OutputWindow);
    logger::info("[NvidiaHost] display refresh rate: {:.1f} Hz; host required with interpolation {}",
                 frameGen->refreshRate, frameGen->RuntimeInterpolationRequested() ? "on" : "off");
    if (!ptrFactoryCreateSwapChain)
    {
        Microsoft::WRL::ComPtr<IDXGIFactory> factory;
        if (pAdapter)
        {
            pAdapter->GetParent(IID_PPV_ARGS(&factory));
        }
        if (!factory)
        {
            CreateDXGIFactory1(IID_PPV_ARGS(&factory));
        }
        if (factory)
        {
            // Prefer an inline entry detour so IDXGIFactory's vtable slot stays
            // unchanged for earlier DXGI hooks (e.g. CS Video Fix / MinHook)
            // that resolve their trampoline via this->vtable[10] at call time.
            const bool inlineHook = TheosRenderPipeline::HookSafety::TryInstallVTableEntryDetour(
                factory.Get(), 10, &hk_IDXGIFactory_CreateSwapChain, ptrFactoryCreateSwapChain);
            if (!inlineHook)
            {
                TheosRenderPipeline::InstallVTableHook(factory.Get(), 10, &hk_IDXGIFactory_CreateSwapChain, ptrFactoryCreateSwapChain);
            }
            if (!ptrFactoryCreateSwapChain)
            {
                util::report_and_fail("Theo's Render Pipeline could not install its required NVIDIA swapchain hook.");
            }
            logger::info("[FrameGen] IDXGIFactory::CreateSwapChain detoured for proxying ({})",
                         inlineHook ? "inline entry detour" : "vtable slot");
        }
        else
        {
            util::report_and_fail("Theo's Render Pipeline could not obtain the DXGI factory required for NVIDIA presentation.");
        }
    }

    if (ppSwapChain)
    {
        *ppSwapChain = nullptr;
    }
    if (ppDevice)
    {
        *ppDevice = nullptr;
    }
    if (ppImmediateContext)
    {
        *ppImmediateContext = nullptr;
    }
    HRESULT hr = (*ptrD3D11CreateDeviceAndSwapChain)(pAdapter, DriverType, Software, Flags, pFeatureLevels,
                                                     FeatureLevels, SDKVersion, pSwapChainDesc, ppSwapChain, ppDevice,
                                                     pFeatureLevel, ppImmediateContext);

    auto* nvidiaHost = NvidiaHost::GetSingleton();
    hr = TheosRenderPipeline::CompleteDeviceCreation(
        hr, ppSwapChain, ppDevice, ppImmediateContext,
        [&]
        {
            // A deliberate step-aside owns nothing; the game's own swapchain is valid.
            return nvidiaHost->SteppedAside() ? S_OK : TheosRenderPipeline::CompleteRequiredHostStartup(*nvidiaHost);
        });
    if (FAILED(hr))
    {
        // The completion boundary has cleared failed outputs. Show the actual
        // startup error once, instead of leaving the game to fail without context.
        const auto status = nvidiaHost->Status();
        const auto facts = TheosRenderPipeline::StartupHints::CurrentFacts(status);
        const auto englishHint = TheosRenderPipeline::StartupHints::HintFor(status, facts);
        if (!englishHint.empty()) { logger::info("[Startup] {}", englishHint); }
        const auto hint = TheosRenderPipeline::StartupHints::DialogHintFor(status, facts);
        util::report_and_fail(std::format("Theo's Render Pipeline could not start rendering.\n\n{}\nHRESULT: 0x{:08X}\n\n{}{}"
                                          "See TheosRenderPipeline.log for details. Skyrim will close after this message.",
                                          status, (uint32_t)hr, hint, hint.empty() ? "" : "\n"));
    }

    auto device = *ppDevice;
    auto deviceContext = *ppImmediateContext;
    auto swapChain = *ppSwapChain;
    if (nvidiaHost->SteppedAside())
    {
        // Only the menu runs, drawn on the game's own back buffer, to say why TRP is off.
        RenderPipeline::GetSingleton()->SetupSwapChain(swapChain);
        RenderPipeline::GetSingleton()->PreInit();
        OverlayUI::GetSingleton()->Init(swapChain, device, deviceContext);
        if (!TheosRenderPipeline::HookSafety::TryInstallVTableEntryDetour(swapChain, 8, &hk_SteppedAsidePresent, ptrSteppedAsidePresent)) {
            TheosRenderPipeline::InstallVTableHook(swapChain, 8, &hk_SteppedAsidePresent, ptrSteppedAsidePresent);
        }
        if (!ptrSteppedAsidePresent) {
            logger::warn("[NvidiaHost] stepped aside: could not detour game swapchain Present; menu unavailable");
        }
        logger::info("[NvidiaHost] stepped aside: menu only, on the game's own swapchain");
        return hr;
    }
    // ENB may return a wrapper distinct from the host's inner immediate
    // context. These are the very interfaces whose vtables we hook below.
    nvidiaHost->RegisterSourceGameContext(deviceContext);
    RenderPipeline::GetSingleton()->SetupSwapChain(swapChain);
    RenderPipeline::GetSingleton()->PreInit();
    OverlayUI::GetSingleton()->Init(swapChain, device, deviceContext);
    logger::info("Detouring virtual function tables");
    // D3D11CreateDeviceAndSwapChain can return its own COM wrapper around our
    // stable outer swapchain, so pointer identity is not reliable here. The
    // active source proxy always reaches our outer Present and owns this work.
    logger::info("[NvidiaHost] outer game-facing swapchain owns the Present lifecycle");
    if (TheosRenderPipeline::CommunityShaders::Active()) {
        TheosRenderPipeline::CommunityShaders::InstallDeviceHooks(deviceContext, swapChain);
    } else {
        InstallUpscalerContextHooks(device, deviceContext);
    }

    return hr;
}

namespace TheosRenderPipeline
{
void InstallUpscalerDeviceHooks(std::uintptr_t moduleBase)
{
    // Continue through the previous import target so an earlier renderer's
    // device setup still runs before control returns to our completion boundary.
    InstallImportHook(moduleBase, "d3d11.dll", "D3D11CreateDeviceAndSwapChain",
        &hk_D3D11CreateDeviceAndSwapChain, ptrD3D11CreateDeviceAndSwapChain);
    if (!ptrD3D11CreateDeviceAndSwapChain)
    {
        util::report_and_fail("Theo's Render Pipeline could not hook D3D11 device creation for its required NVIDIA host.");
    }
}
} // namespace TheosRenderPipeline
