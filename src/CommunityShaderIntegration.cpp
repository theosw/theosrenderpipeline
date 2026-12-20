#include <PCH.h>
#include "CommunityShaderIntegration.h"
#include "CommunityShaderUIBoundary.h"
#include "HookDetour.h"
#include "FrameGen/NvidiaHost.h"
#include "FrameGen/CommunityShaderAdapter.h"
#include "FrameGen/D3D11EntryObservers.h"
#include "FrameGen/BottledLensPatch.h"
#include "RenderPipeline.h"
#include "OverlayUI.h"
#include "PerformanceTuning.h"
#include "HookInstallation.h"
#include "NeuralObjectHooks.h"
#include "D3D11ContextSlots.h"
#include "PluginPaths.h"
#include "SkyrimRuntime.h"
#include <Psapi.h>
#include <optional>

namespace TheosRenderPipeline::CommunityShaders
{
    namespace
    {
        bool active{}, installed{};
        std::uintptr_t engineTarget{};
        thread_local bool worldBoundary{};
        using PostProcessing = void (*)(RE::ImageSpaceManager*, std::uint32_t, RE::RENDER_TARGET, void*, bool);
        PostProcessing engineOriginal{}, producerOriginal{};
        using DrawInterface = void (*)(std::int64_t);
        DrawInterface interfaceOriginal{};
        using WorldCompletion = void (*)(std::uint64_t, std::uint32_t);
        WorldCompletion worldCompletionOriginal{};
        CommunityShaderUIBoundary uiBoundary;
        ID3D11DeviceContext* deviceContext{};
        ID3D11DeviceContext* producerContext{};
        std::atomic<std::uint64_t> observedDispatches{}, observedCopies{}, observedPresents{};
        ID3D11DeviceContext* ProducerContext(RE::BSGraphics::Renderer* renderer);
        void ReportDisplayWait();
        using Present = HRESULT (STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
        Present presentOriginal{};
        IDXGISwapChain* gameSwapChain{};
        std::uintptr_t Callsite()
        {
            const auto* profile = SkyrimRuntime::Find(REL::Module::get().version());
            if (!profile) { util::report_and_fail("No verified CS postprocessing profile for this Skyrim runtime."); }
            return REL::RelocationID(100430, 107148).address() + profile->hooks.csPostProcessing;
        }
        ID3D11Texture2D* World()
        {
            auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
            return renderer ? reinterpret_cast<ID3D11Texture2D*>(renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN].texture) : nullptr;
        }
        Microsoft::WRL::ComPtr<ID3D11Texture2D> Framebuffer()
        {
            auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
            // CommonLib exposes the standard COM interfaces through REX types.
            return renderer ? CommunityShaderFrame::Texture(reinterpret_cast<ID3D11RenderTargetView*>(
                renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kFRAMEBUFFER].RTV)) : nullptr;
        }
        void EnginePostProcessing(RE::ImageSpaceManager* manager, std::uint32_t effect, RE::RENDER_TARGET target, void* arg, bool flag)
        {
            auto* host = NvidiaHost::GetSingleton();
            if (host->SteppedAside()) {
                engineOriginal(manager, effect, target, arg, flag);
                return;
            }
            const bool capture = worldBoundary;
            // Do not mistake nested imagespace calls for another frame boundary.
            worldBoundary = false;
            auto& adapter = host->CommunityFrame();
            const bool ready = capture && adapter.AfterUpscaling();
            engineOriginal(manager, effect, target, arg, flag);
            if (ready) { adapter.CompleteWorld(Framebuffer().Get()); }
            worldBoundary = capture;
        }
        void ProducerPostProcessing(RE::ImageSpaceManager* manager, std::uint32_t effect, RE::RENDER_TARGET target, void* arg, bool flag)
        {
            auto* host = NvidiaHost::GetSingleton();
            if (host->SteppedAside()) {
                producerOriginal(manager, effect, target, arg, flag);
                return;
            }
            auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
            auto* state = reinterpret_cast<BSGraphics::State*>(RE::BSGraphics::State::GetSingleton());
            auto* pipeline = RenderPipeline::GetSingleton();
            CommunityShaderAdapter::Input input{};
            const auto sceneGeneration = pipeline->SceneGeneration();
            if (renderer && state && host->UpscalerReady()) {
                auto& data = state->GetRuntimeData();
                const auto width = data.dynamicResolutionWidthRatio * host->OutputWidth();
                const auto height = data.dynamicResolutionHeightRatio * host->OutputHeight();
                if (std::isfinite(width) && std::isfinite(height) && width >= 1 && height >= 1 &&
                    width <= host->OutputWidth() && height <= host->OutputHeight()) {
                    input.render = {static_cast<UINT>(std::lround(width)), static_cast<UINT>(std::lround(height))};
                }
                input.output = {host->OutputWidth(), host->OutputHeight()};
                input.context = pipeline->mContext; input.graphics = state; input.world = World();
                input.producerContext = ProducerContext(renderer);
                ReportDisplayWait();
                input.motion = reinterpret_cast<ID3D11Texture2D*>(renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMOTION_VECTOR].texture);
                input.depth = reinterpret_cast<ID3D11Texture2D*>(renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN].texture);
                input.frame = state->GetFrameCount(); input.jittered = GetGameTAA();
                input.jitterX = state->jitter[0] * input.render.width / 2.0f;
                input.jitterY = -state->jitter[1] * input.render.height / 2.0f;
                auto* ui = RE::UI::GetSingleton();
                input.worldEligible = ui && !ui->IsMenuOpen(RE::MainMenu::MENU_NAME) && !ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME);
                input.reset = host->CommunitySceneReset().Owes(sceneGeneration, input.worldEligible);
                pipeline->mGraphicsState = state;
                pipeline->mRenderedFrameCount = input.frame;
                pipeline->mRenderSizeX = input.render.width; pipeline->mRenderSizeY = input.render.height;
                PerformanceTuning::GetSingleton()->BeginD3D11Frame(pipeline->mDevice, pipeline->mContext, input.frame);
            }
            const bool previous = worldBoundary;
            worldBoundary = input.context && host->CommunityFrame().BeginWorld(input);
            // Only the frame CS admitted takes the reset; a rejected duplicate
            // callback must not move the tracker to a newer generation.
            if (worldBoundary) { host->CommunitySceneReset().Begin(sceneGeneration, input.worldEligible); }
            producerOriginal(manager, effect, target, arg, flag);
            worldBoundary = previous;
        }
        bool IsProducerContext(ID3D11DeviceContext* context)
        {
            return context == deviceContext || context == producerContext;
        }
        void ObserveDispatch(ID3D11DeviceContext* context, UINT x, UINT y, UINT z, CommunityShaderFrame::Dispatch original)
        {
            if (IsProducerContext(context)) {
                observedDispatches.fetch_add(1, std::memory_order_relaxed);
                if (!ReShadeIntegration::Get().Internal()) {
                    auto& frame = NvidiaHost::GetSingleton()->CommunityFrame();
                    if (worldBoundary) { frame.ObserveBottledMotion(context, x, y, z); }
                    frame.CaptureDisplayTransform(context, x, y, z, original);
                }
            }
        }
        void ObserveCopy(ID3D11DeviceContext* context, ID3D11Resource* destination, ID3D11Resource* source)
        {
            if (IsProducerContext(context)) {
                observedCopies.fetch_add(1, std::memory_order_relaxed);
                auto* host = NvidiaHost::GetSingleton();
                if (!ReShadeIntegration::Get().Internal() && D3D11FrameCopy::SameObject(destination, host->GameFacingTexture())) {
                    host->CommunityFrame().ConfirmPresentationCopy(source);
                }
            }
        }
        std::string Owner(std::uintptr_t address)
        {
            HMODULE owner{};
            std::array<wchar_t, MAX_PATH> path{};
            if (address && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(address), &owner)) { GetModuleFileNameW(owner, path.data(), static_cast<DWORD>(path.size())); }
            return path[0] ? PluginPaths::ToUtf8(std::filesystem::path(path.data()).filename()) : "unknown";
        }
        // Discover renderer/proxy entries at an engine boundary. Entries already
        // installed survive runtime table rewrites; there is no per-frame repair.
        void EnsureContextObservers()
        {
            if (!producerContext) { return; }
            const bool observed = D3D11EntryObservers::Ensure(producerContext, &ObserveDispatch, &ObserveCopy);
            // CS owns its upscaler, so the normal TRP Draw/DrawIndexed hooks
            // never run here. Replay only the player's Frame Warp geometry.
            if (NeuralObjects::WarpActive()) {
                const bool draws = D3D11EntryObservers::EnsureDraws(producerContext, &NeuralObjects::RecordWarpDraw);
                static std::optional<bool> lastDrawState;
                if (lastDrawState != draws) {
                    logger::info("[CS Adapter] Frame Warp draw observers={}", draws ? "installed" : "incomplete");
                    lastDrawState = draws;
                }
            }
            static bool reported{}, failed{};
            if (!reported || (!observed && !failed)) {
                const auto* table = *reinterpret_cast<std::uintptr_t**>(producerContext);
                logger::info("[CS Adapter] renderer context=0x{:X} device=0x{:X} host=0x{:X}; entry observers={} Dispatch={} CopyResource={}",
                    reinterpret_cast<std::uintptr_t>(producerContext), reinterpret_cast<std::uintptr_t>(deviceContext),
                    reinterpret_cast<std::uintptr_t>(RenderPipeline::GetSingleton()->mContext),
                    observed ? "installed" : "FAILED", Owner(table[D3D11ContextSlots::kDispatch]), Owner(table[D3D11ContextSlots::kCopyResource]));
                reported = true; failed = !observed;
            }
        }
        // The producer composes through the engine renderer's context.
        ID3D11DeviceContext* ProducerContext(RE::BSGraphics::Renderer* renderer)
        {
            producerContext = renderer ? reinterpret_cast<ID3D11DeviceContext*>(renderer->GetRuntimeData().context) : nullptr;
            EnsureContextObservers();
            return producerContext;
        }
        bool CompleteUI()
        {
            auto frame = Framebuffer();
            if (!frame) { return false; }
            NvidiaHost::GetSingleton()->CommunityFrame().InterfaceCompleted(frame.Get());
            OverlayUI::GetSingleton()->OnPresent(frame.Get());
            return true;
        }
        void RefreshScene() { NvidiaHost::GetSingleton()->CommunityFrame().SceneBeforeMenus(); }
        // From inside Bottled Shaders, as its Camera FX decides where to draw
        // the lens overlay. Its entry hook on the interface function runs inside
        // ours, so the interface call is open and no menu has been drawn.
        ID3D11RenderTargetView* LensTarget(ID3D11RenderTargetView* scene)
        {
            auto* host = NvidiaHost::GetSingleton();
            if (host->SteppedAside()) { return nullptr; }
            auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
            auto* framebuffer = renderer ? reinterpret_cast<ID3D11RenderTargetView*>(
                renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kFRAMEBUFFER].RTV) : nullptr;
            return host->CommunityFrame().LensTarget(scene, framebuffer, uiBoundary.BeforeMenus());
        }
        // The engine's last renderer call before it draws the menus. It is
        // inside the interface function, so every hook on that function's
        // entry has already run, whichever plugin installed it first: CS
        // draws its Camera FX there. Skyrim drew its screen blood on the
        // framebuffer before the interface function was called.
        void WorldCompleted(std::uint64_t state, std::uint32_t flags)
        {
            worldCompletionOriginal(state, flags);
            if (!NvidiaHost::GetSingleton()->SteppedAside()) {
                uiBoundary.WorldCompleted(RefreshScene);
            }
        }
        void Interface(std::int64_t arg)
        {
            if (NvidiaHost::GetSingleton()->SteppedAside()) {
                interfaceOriginal(arg);
                return;
            }
            // Chain all producer UI redirection and game drawing first. CS HDR
            // retains its UI target until its later display composite, which can
            // run before our Present hook is reached.
            // The engine tests this flag first and draws nothing while it is clear.
            auto* ui = RE::UI::GetSingleton();
            uiBoundary.DrawInterface(ui && !ui->IsShowingMenus(), [&] { interfaceOriginal(arg); }, RefreshScene, CompleteUI);
        }
        void ReportDisplayWait()
        {
            // Throttled per world frame: which boundary an HDR frame is still
            // waiting for, and whether our observers see the producer's calls.
            static std::uint64_t frames{};
            if (++frames % 600) { return; }
            const std::string_view status = NvidiaHost::GetSingleton()->CommunityFrame().Status();
            if (status.starts_with("Waiting for CS display")) {
                logger::info("[CS Adapter] {}; observed dispatches={} copies={} presents={} entry hooks={}/{}", status,
                    observedDispatches.load(std::memory_order_relaxed), observedCopies.load(std::memory_order_relaxed),
                    observedPresents.load(std::memory_order_relaxed), D3D11EntryObservers::DispatchEntries(), D3D11EntryObservers::CopyEntries());
            }
        }
        HRESULT STDMETHODCALLTYPE TopPresent(IDXGISwapChain* chain, UINT interval, UINT flags)
        {
            const bool ours = chain == gameSwapChain;
            const bool test = (flags & DXGI_PRESENT_TEST) != 0;
            if (ours && !test) {
                // These direct-output routes only run in the non-CS backend.
                // Clear stale activity even when CS skipped its world callback.
                PerformanceTuning::GetSingleton()->BeginRouteFrame();
                observedPresents.fetch_add(1, std::memory_order_relaxed);
            }
            if (ours) {
                // UI normally completed at the interface boundary. Late drawing is
                // a fallback only when the UI is the game-facing framebuffer itself.
                auto frame = Framebuffer();
                uiBoundary.BeforePresent(test, D3D11FrameCopy::SameObject(frame.Get(),
                    NvidiaHost::GetSingleton()->GameFacingTexture()), CompleteUI);
            }
            const auto result = presentOriginal(chain, interval, flags);
            if (ours) { uiBoundary.AfterPresent(test); }
            return result;
        }
    }

    bool Active() { return active; }
    void RememberEngineBoundary()
    {
        const auto site = Callsite();
        const auto target = HookSafety::DirectCallTarget(site);
        if (!target) { return; }
        HMODULE owner{};
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(target), &owner) && owner == GetModuleHandleW(nullptr)) { engineTarget = target; }
    }
    void SelectRenderer()
    {
        active = GetModuleHandleW(L"CommunityShaders.dll") != nullptr;
        logger::info("[Renderer] world/upscaling owner={}", active ? "Community Shaders" : "Theo's Render Pipeline");
    }
    // Optional: without it frame generation keeps the post-processing
    // snapshot, which lacks what is drawn on the scene afterwards.
    static void InstallWorldCompletion()
    {
        const auto* profile = SkyrimRuntime::Find(REL::Module::get().version());
        if (!profile) { return; } // Callsite() has already refused an unverified runtime.
        const auto base = REL::Module::get().base();
        const auto site = REL::RelocationID(79947, 82084).address() + profile->hooks.worldCompletion;
        MODULEINFO image{};
        const bool identified = K32GetModuleInformation(GetCurrentProcess(), GetModuleHandleW(nullptr), &image, sizeof(image)) != FALSE;
        if (identified && HookSafety::DirectCall(site, REL::RelocationID(75462, 77247).address(), base, image.SizeOfImage)) {
            worldCompletionOriginal = reinterpret_cast<WorldCompletion>(SKSE::GetTrampoline().write_call<5>(site, &WorldCompleted));
            uiBoundary.WorldHookInstalled();
            logger::info("[CS Adapter] world completion boundary installed at runtime RVA 0x{:X}; the HUD-less scene is taken again before the menus",
                site - base);
            return;
        }
        std::array<std::uint8_t, 5> bytes{};
        const bool readable = HookSafety::Read(site, bytes.data(), bytes.size());
        logger::warn("[CS Adapter] world completion call at runtime RVA 0x{:X} is not the verified engine call (bytes={:02X} {:02X} {:02X} {:02X} {:02X}, readable={}, "
            "target=0x{:X}, image identified={}); another plugin may have patched it. The HUD-less scene keeps the post-processing snapshot, "
            "without what is drawn on the scene afterwards",
            site - base, bytes[0], bytes[1], bytes[2], bytes[3], bytes[4], readable, HookSafety::DirectCallTarget(site), identified);
    }
    // Optional: Bottled Shaders' Camera FX then draws its lens overlay into a
    // layer, as it does for its own frame generation, and not on the scene.
    static void InstallLensTarget()
    {
        const auto state = BottledLens::Install(GetModuleHandleW(L"CommunityShaders.dll"), &LensTarget);
        if (state == BottledLens::State::Installed) {
            const auto build = BottledLens::InstalledBuild();
            logger::info("[CS Adapter] Camera FX lens target redirected in memory; CommunityShaders.dll on disk is unchanged. "
                "Build timestamp=0x{:08X} image=0x{:X}: {}", build.timestamp, build.imageSize,
                build.checked ? "Bottled Shaders V2 2.0.1, the build this was checked on" :
                "not a build this was checked on; the lens function and its single call match");
            if (!CommunityShaderLens::Precompile()) { logger::warn("[CS Adapter] lens composition shader did not compile; lens effects stay on the scene"); }
        } else {
            logger::info("[CS Adapter] Camera FX lens target left alone: {}. Lens effects stay on the scene", BottledLens::Describe(state));
        }
    }
    void InstallEngineHooks()
    {
        if (!active || installed) { return; }
        if (!engineTarget || !HookSafety::DirectCallTarget(Callsite())) {
            util::report_and_fail("Community Shaders postprocessing boundary is unavailable; no frame adapter hooks were installed.");
        }
        engineOriginal = reinterpret_cast<PostProcessing>(HookSafety::InstallEntryDetour(engineTarget,
            reinterpret_cast<std::uintptr_t>(&EnginePostProcessing)));
        if (!engineOriginal) { util::report_and_fail("Could not preserve the engine postprocessing function for Community Shaders."); }
        producerOriginal = reinterpret_cast<PostProcessing>(SKSE::GetTrampoline().write_call<5>(Callsite(), &ProducerPostProcessing));
        interfaceOriginal = reinterpret_cast<DrawInterface>(HookSafety::InstallEntryDetour(
            REL::RelocationID(79947, 82084).address(), reinterpret_cast<std::uintptr_t>(&Interface)));
        if (!interfaceOriginal) { util::report_and_fail("Could not preserve the Community Shaders interface draw chain."); }
        InstallWorldCompletion();
        InstallLensTarget();
        installed = true;
        logger::info("[CS Adapter] engine postprocessing chain installed; CS owns upscaling, jitter and render scale");
        logger::info("[CS Adapter] interface completion boundary installed; overlay and UI identity precede display composition");
    }
    void InstallDeviceHooks(ID3D11DeviceContext* context, IDXGISwapChain* chain)
    {
        InstallVTableHook(chain, 8, &TopPresent, presentOriginal);
        gameSwapChain = chain;
        deviceContext = context;
        if (!D3D11EntryObservers::Ensure(context, &ObserveDispatch, &ObserveCopy) || !presentOriginal) {
            util::report_and_fail("Could not preserve the CS display/Present chain.");
        }
    }
}
