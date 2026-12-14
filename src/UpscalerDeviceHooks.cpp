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
#include "DxgiEntryHook.h"
#include "HookInstallation.h"
#include "StartupHints.h"
#include "NvidiaAppProfile.h"
#include "ScreenshotDiagnostics.h"
#include "EngineScreenshot.h"
#include <atomic>

decltype(&D3D11CreateDeviceAndSwapChain) ptrD3D11CreateDeviceAndSwapChain;
namespace
{
    std::atomic<TheosRenderPipeline::DxgiEntryHook::CreateSwapChainFn> ptrFactoryCreateSwapChainInline{};
    decltype(&IDXGIFactory::CreateSwapChain) ptrFactoryCreateSwapChainVTable{};
    std::atomic<TheosRenderPipeline::DxgiEntryHook::PresentFn> ptrSteppedAsidePresentInline{};
    decltype(&IDXGISwapChain::Present) ptrSteppedAsidePresentVTable{};

    // Scope host acquisition to the admitted game D3D11CreateDeviceAndSwapChain
    // call so unrelated overlays creating D3D11 swapchains on other threads or
    // HWNDs pass through without claiming TRP's one-shot host.
    std::atomic<DWORD> activeGameCreationThread{0};
    std::atomic<HWND> expectedGameWindow{nullptr};
    std::atomic<bool> gameSwapChainClaimed{false};
    std::atomic<IDXGISwapChain*> steppedAsideSwapChain{nullptr};
    thread_local bool inSteppedAsidePresent{false};

    struct GameCreationScope
    {
        explicit GameCreationScope(HWND window)
        {
            expectedGameWindow.store(window, std::memory_order_release);
            activeGameCreationThread.store(GetCurrentThreadId(), std::memory_order_release);
        }
        ~GameCreationScope()
        {
            activeGameCreationThread.store(0, std::memory_order_release);
            expectedGameWindow.store(nullptr, std::memory_order_release);
        }
    };

    HRESULT CallOriginalCreateSwapChain(IDXGIFactory* This, IUnknown* pDevice, DXGI_SWAP_CHAIN_DESC* pDesc,
                                        IDXGISwapChain** ppSwapChain)
    {
        if (const auto fn = ptrFactoryCreateSwapChainInline.load(std::memory_order_acquire))
        {
            return fn(This, pDevice, pDesc, ppSwapChain);
        }
        return (This->*ptrFactoryCreateSwapChainVTable)(pDevice, pDesc, ppSwapChain);
    }

    HRESULT CallOriginalSteppedAsidePresent(IDXGISwapChain* This, UINT SyncInterval, UINT Flags)
    {
        if (const auto fn = ptrSteppedAsidePresentInline.load(std::memory_order_acquire))
        {
            return fn(This, SyncInterval, Flags);
        }
        return (This->*ptrSteppedAsidePresentVTable)(SyncInterval, Flags);
    }
}

// TRP stepped aside (NVIDIA Smooth Motion): draw only the menu on the admitted
// game swapchain, forwarding foreign chains, DXGI_PRESENT_TEST probes, and
// nested presents untouched.
HRESULT WINAPI hk_SteppedAsidePresent(IDXGISwapChain* This, UINT SyncInterval, UINT Flags)
{
    if ((Flags & DXGI_PRESENT_TEST) != 0 ||
        This != steppedAsideSwapChain.load(std::memory_order_acquire) ||
        inSteppedAsidePresent)
    {
        return CallOriginalSteppedAsidePresent(This, SyncInterval, Flags);
    }
    struct Guard
    {
        Guard() { inSteppedAsidePresent = true; }
        ~Guard() { inSteppedAsidePresent = false; }
    } guard;
    OverlayUI::GetSingleton()->OnPresent();
    return CallOriginalSteppedAsidePresent(This, SyncInterval, Flags);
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
    // Check atomic admission state before touching NvidiaHost so foreign factory
    // calls on other threads never race with host startup or teardown.
    if (gameSwapChainClaimed.load(std::memory_order_acquire) ||
        activeGameCreationThread.load(std::memory_order_acquire) != GetCurrentThreadId() ||
        !pDesc || !ppSwapChain || !pDevice ||
        pDesc->OutputWindow != expectedGameWindow.load(std::memory_order_acquire))
    {
        return CallOriginalCreateSwapChain(This, pDevice, pDesc, ppSwapChain);
    }

    auto nvidiaHost = NvidiaHost::GetSingleton();
    if (nvidiaHost->ProxyActive())
    {
        logger::info("[FrameGen] additional CreateSwapChain after proxy setup; passing through");
        return CallOriginalCreateSwapChain(This, pDevice, pDesc, ppSwapChain);
    }

    // Reserve admission before calling into third-party COM QueryInterface wrappers
    // so a synchronous nested CreateSwapChain cannot double-claim host setup.
    bool expectedClaimed = false;
    if (!gameSwapChainClaimed.compare_exchange_strong(expectedClaimed, true, std::memory_order_acq_rel))
    {
        return CallOriginalCreateSwapChain(This, pDevice, pDesc, ppSwapChain);
    }

    ID3D11Device* d3d11Device = nullptr;
    if (FAILED(pDevice->QueryInterface(IID_PPV_ARGS(&d3d11Device))))
    {
        gameSwapChainClaimed.store(false, std::memory_order_release);
        logger::warn("[FrameGen] factory CreateSwapChain without a D3D11 device; passing through");
        return CallOriginalCreateSwapChain(This, pDevice, pDesc, ppSwapChain);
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
        return CallOriginalCreateSwapChain(This, pDevice, pDesc, ppSwapChain);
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
    if (!ptrFactoryCreateSwapChainInline.load(std::memory_order_acquire) && !ptrFactoryCreateSwapChainVTable)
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
            // Prefer a MinHook inline entry detour so IDXGIFactory's vtable slot
            // stays unchanged for DXGI hooks (e.g. CS Video Fix / MinHook) that
            // resolve their trampoline via this->vtable[10] at call time. If a
            // prior inline jump cannot be chained, fail rather than overwriting
            // vtable[10] and breaking that predecessor.
            const bool priorJump = TheosRenderPipeline::DxgiEntryHook::CreateSwapChainHasPriorJump(factory.Get());
            const bool inlineHook = TheosRenderPipeline::DxgiEntryHook::InstallCreateSwapChain(
                factory.Get(), &hk_IDXGIFactory_CreateSwapChain, ptrFactoryCreateSwapChainInline);
            if (!inlineHook && !priorJump)
            {
                TheosRenderPipeline::InstallVTableHook(
                    factory.Get(), 10, &hk_IDXGIFactory_CreateSwapChain, ptrFactoryCreateSwapChainVTable);
            }
            if (!ptrFactoryCreateSwapChainInline.load(std::memory_order_acquire) && !ptrFactoryCreateSwapChainVTable)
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
    HRESULT hr = E_FAIL;
    {
        GameCreationScope creationScope(pSwapChainDesc->OutputWindow);
        hr = (*ptrD3D11CreateDeviceAndSwapChain)(pAdapter, DriverType, Software, Flags, pFeatureLevels,
                                                 FeatureLevels, SDKVersion, pSwapChainDesc, ppSwapChain, ppDevice,
                                                 pFeatureLevel, ppImmediateContext);
    }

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
        steppedAsideSwapChain.store(swapChain, std::memory_order_release);
        // Only inline-detour Present when a prior inline jump (e.g. CS Video Fix)
        // is already at the entry. If that predecessor cannot be chained inline,
        // skip the menu hook instead of replacing vtable[8] and breaking it.
        const bool priorPresentJump = TheosRenderPipeline::DxgiEntryHook::PresentHasPriorJump(swapChain);
        const bool inlinePresent = priorPresentJump && TheosRenderPipeline::DxgiEntryHook::InstallPresent(
            swapChain, &hk_SteppedAsidePresent, ptrSteppedAsidePresentInline, true);
        const bool vtablePresent = !priorPresentJump &&
            TheosRenderPipeline::TryInstallVTableHook(swapChain, 8, &hk_SteppedAsidePresent, ptrSteppedAsidePresentVTable);
        if (!inlinePresent && !vtablePresent) {
            logger::warn("[NvidiaHost] stepped aside: could not detour game swapchain Present; menu unavailable");
        } else {
            logger::info("[NvidiaHost] stepped aside: menu only, on the game's own swapchain ({})",
                         inlinePresent ? "inline entry detour" : "vtable slot");
        }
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
        // Registered after SetupSwapChain so TRP's own DLSS/timing device keeps
        // the inner D3D11 interface, while later swapChain->GetDevice() callers
        // reach the wrapped game device whose immediate context is hooked above.
        nvidiaHost->RegisterSourceGameDevice(device);
        if (nvidiaHost->ProxyActive() && nvidiaHost->SourceGameDevice() && swapChain)
        {
            Microsoft::WRL::ComPtr<ID3D11Device> probedDevice;
            const HRESULT probeHr = swapChain->GetDevice(IID_PPV_ARGS(&probedDevice));
            Microsoft::WRL::ComPtr<ID3D11DeviceContext> probedContext;
            if (probedDevice)
            {
                probedDevice->GetImmediateContext(&probedContext);
            }
            logger::info("[NativeUIContext] swapchain outer={} game={} wrapped={} probeHr=0x{:08X} probeDevice={} matchesGame={} probeContext={} matchesContext={}",
                static_cast<void*>(nvidiaHost->OuterSwapChain()), static_cast<void*>(swapChain),
                swapChain != nvidiaHost->OuterSwapChain(), static_cast<std::uint32_t>(probeHr),
                static_cast<void*>(probedDevice.Get()), probedDevice.Get() == device,
                static_cast<void*>(probedContext.Get()), probedContext.Get() == deviceContext);
        }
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
