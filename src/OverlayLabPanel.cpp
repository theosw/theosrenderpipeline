#include <PCH.h>
#include "Localization.h"
#include "OverlayUI.h"
#include "OverlayFrameView.h"
#include "OverlayUIStyle.h"
#include "DLSSBackend.h"
#include "RenderPipeline.h"
#include "FrameGen/NvidiaHost.h"
#include "FrameGen/SourceDLSSGBackend.h"
#include "FrameGen/FGInputDebugView.h"
#include "FrameGen/FGMotionRepair.h"
#include "FrameGen/BottledLensPatch.h"
#include "FrameGen/WorldAttachedUIPolicy.h"

using namespace TheosRenderPipeline::Overlay;

// Lab mode details that read or change renderer internals directly. They stay
// out of the shared menu code; the offline preview draws a note instead.

void OverlayUI::DrawLabImageDetails(const FrameView& view)
{
    auto* upscaler = RenderPipeline::GetSingleton();
    auto* backend = DLSSBackend::GetSingleton();
    const bool cs = view.communityShaders;
    ImGui::Separator();
    ImGui::Text(TR("Host Present calls: %.1f FPS | %s: %s"), presentedFps, view.outputLabel, view.outputText.c_str());
    ImGui::Text(TR("Active path: %s%s"), view.activeUpscaleStage, cs || upscaler->IsEnabled() ? "" : " (inactive)");
    ImGui::Text(TR("Render %d x %d -> Native %d x %d (%.1f%%)"), upscaler->mRenderSizeX, upscaler->mRenderSizeY,
                view.nativeWidth, view.nativeHeight,
                view.nativeWidth > 0
                    ? static_cast<float>(upscaler->mRenderSizeX) / static_cast<float>(view.nativeWidth) * 100.0f
                    : 100.0f);
    if (!cs)
    {
        ImGui::Text(TR("Jitter: (%.4f, %.4f) | phases: %d"), upscaler->mJitterOffsets[0], upscaler->mJitterOffsets[1],
                    upscaler->JitterPhaseCount());
        ImGui::Text(TR("Mip LOD bias: %.3f"), upscaler->mMipLodBias);
        ImGui::Text(TR("NGX evals ok/failed: %llu / %llu | last 0x%08X"),
                    static_cast<unsigned long long>(backend->EvalSuccessCount()),
                    static_cast<unsigned long long>(backend->EvalFailCount()), backend->LastEvalResult());
        ImGui::Text(TR("Feature: %s | formats in/out: %d / %d | Linear HDR input: %s"),
                    backend->HasFeature() ? TR("created") : TR("none"), backend->InputFormat(), backend->OutputFormat(),
                    backend->IsHDRInput() ? TR("yes") : TR("no"));
    }
    if (upscaler->mGraphicsState)
    {
        auto& runtimeData = upscaler->mGraphicsState->GetRuntimeData();
        ImGui::Text(TR("Engine resolution ratio at present: %.3f x %.3f"), runtimeData.dynamicResolutionWidthRatio,
                    runtimeData.dynamicResolutionHeightRatio);
    }

    if (!cs)
    {
        auto* performance = PerformanceTuning::GetSingleton();
        for (auto item : {PerformanceTuning::Optimization::kDirectRCASOutput,
                          PerformanceTuning::Optimization::kDirectDLSSOutput})
        {
            const auto& route = performance->GetRouteStatus(item);
            ImGui::SeparatorText(item == PerformanceTuning::Optimization::kDirectRCASOutput ? TR("RCAS output")
                                                                                            : TR("DLSS output"));
            ImGui::TextWrapped(TR("%s: %s"),
                               route.sessionRejected   ? TR("Fallback latched")
                               : route.activeLastFrame ? TR("Active")
                               : route.requested       ? TR("Armed")
                                                       : TR("Off"),
                               !route.activeLastFrame && route.reason == "active" ? TR("not used this frame")
                                                                                : TR(route.reason.c_str()));
            ImGui::TextWrapped(TR("Frames %llu | fallbacks %llu"), static_cast<unsigned long long>(route.activeFrames),
                               static_cast<unsigned long long>(route.fallbackCount));
        }
    }
    ImGui::Separator();
    ImGui::Checkbox(TR("Show AMD FSR watermark (Lab)"), &settingsDraft.sourceDLSSG.fsrWatermark);
    DrawSettingsHelp(view.fsrWatermarkActive
        ? TR("On for this session. AMD draws its own label, such as \"FSR4-i8 Upscale 4.1.2\", to confirm which FSR runs. Changes need Save as default and a restart.")
        : TR("AMD draws its own label, such as \"FSR4-i8 Upscale 4.1.2\", to confirm which FSR runs. Needs Save as default and a restart."));
}

void OverlayUI::DrawLabXeFGControls()
{
    auto& sourceBackend = TheosRenderPipeline::SourceDLSSG::Backend::Get();
    // Session-only diagnostics: separate generated-frame artifacts from upscaler ones.
    bool onlyGenerated = sourceBackend.XeFGOnlyGenerated(), tagGenerated = sourceBackend.XeFGTagGenerated();
    bool changed = ImGui::Checkbox(TR("Show only generated frames (Lab)"), &onlyGenerated);
    DrawSettingsHelp(TR("Check generated frames for artifacts. Resets on restart."));
    changed |= ImGui::Checkbox(TR("Tag generated frames (Lab)"), &tagGenerated);
    if (changed)
        sourceBackend.ConfigureXeFGDebugView(onlyGenerated, tagGenerated);
    DrawSettingsHelp(TR("Marks generated frames with corner boxes. Resets on restart."));
    bool steady = sourceBackend.SteadyWithXeFG();
    if (ImGui::Checkbox(TR("Allow Steady with XeFG (Lab)"), &steady))
        sourceBackend.ConfigureSteadyWithXeFG(steady);
    DrawSettingsHelp(TR("Steady can cause stutter with XeFG. Resets on restart."));
    bool gpuInputWait = sourceBackend.XeFGGpuInputWait();
    if (ImGui::Checkbox(TR("Input reuse: GPU fence wait (Lab)"), &gpuInputWait))
        sourceBackend.ConfigureXeFGGpuInputWait(gpuInputWait);
    DrawSettingsHelp(TR("GPU waits can cause stutter under heavy NR load. Session only."));
}

void OverlayUI::DrawLabGenerationControls(const FrameView& view)
{
    auto& sourceBackend = TheosRenderPipeline::SourceDLSSG::Backend::Get();
    const auto* beatReason = sourceBackend.XeFGModelBeatUnavailable();
    bool beat = sourceBackend.XeFGModelBeatRequested();
    ImGui::BeginDisabled(beatReason != nullptr);
    if (ImGui::Checkbox(TR("Even NR pacing (plain XeFG x2, Lab)"), &beat))
        sourceBackend.ConfigureXeFGModelBeat(beat);
    ImGui::EndDisabled();
    DrawSettingsHelp(beatReason ? TR(beatReason)
        : TR("Delays faster NR frames for steadier pacing. Session only."));
    if (view.provider != TheosRenderPipeline::FrameGenerationProvider::XeFG)
    {
        // Session-only diagnostic: an artifact only in generated frames comes from generation.
        bool onlyGenerated = sourceBackend.XeFGOnlyGenerated();
        if (ImGui::Checkbox(TR("Show only generated frames (Lab)"), &onlyGenerated))
            sourceBackend.ConfigureXeFGDebugView(onlyGenerated, sourceBackend.XeFGTagGenerated());
        DrawSettingsHelp(TR("Check generated frames for artifacts. Resets on restart."));
        bool overlap = sourceBackend.NvidiaOverlapNextFrame();
        if (ImGui::Checkbox(TR("Overlap the next frame with generation (Lab)"), &overlap))
            sourceBackend.ConfigureNvidiaOverlapNextFrame(overlap);
        DrawSettingsHelp(TR("Skyrim can start the next frame sooner. Session only."));
        if (view.provider == TheosRenderPipeline::FrameGenerationProvider::ANR)
        {
            const char* reuseModes[] = { TR("Auto"), TR("GPU fence wait"), TR("CPU drain") };
            int reuseMode = static_cast<int>(sourceBackend.AnrInputReuseOverride());
            if (ImGui::Combo(TR("ANR input reuse (Lab)"), &reuseMode, reuseModes, static_cast<int>(std::size(reuseModes))))
                sourceBackend.ConfigureAnrInputReuseOverride(static_cast<TheosRenderPipeline::ANR::InputReuseOverride>(reuseMode));
            DrawSettingsHelp(TR("Auto uses GPU waits at x2, x3 or with NR. Session only."));
        }
    }
    if (view.communityShaders)
    {
        auto& frame = NvidiaHost::GetSingleton()->CommunityFrame();
        bool useBottled = frame.BottledMotionRequested();
        if (ImGui::Checkbox(TR("Bottled motion vectors (Lab)"), &useBottled))
            frame.RequestBottledMotion(useBottled);
        DrawSettingsHelp(TR("Use Bottled's DLSS motion vectors for frame generation. Resets on restart."));
        if (useBottled)
        {
            using Source = TheosRenderPipeline::CommunityShaderAdapter::MotionSource;
            const auto source = frame.LastMotionSource();
            ImGui::SameLine();
            ImGui::TextDisabled("%s", source == Source::Bottled ? TR("Using Bottled") :
                source == Source::Game ? TR("Using game vectors") : TR("Waiting for frame generation"));
        }
    }
    {
        // Bottled Shaders' Camera FX lens overlay under TRP's frame generation.
        using TheosRenderPipeline::CommunityLensMode;
        namespace Lens = TheosRenderPipeline::BottledLens;
        const char* lensReason = !view.communityShaders ? TR("Requires Community Shaders.")
            : Lens::Installed() != Lens::State::Installed ? TR("TRP couldn't find Camera FX in this build of Community Shaders.")
            : nullptr;
        const char* lensModes[] = {TR("On the scene"), TR("With the HUD")};
        int lensMode = static_cast<int>(settingsDraft.sourceDLSSG.communityLens);
        ImGui::BeginDisabled(lensReason != nullptr);
        if (ImGui::Combo(TR("Bottled lens effects (Lab)"), &lensMode, lensModes, static_cast<int>(std::size(lensModes))))
            settingsDraft.sourceDLSSG.communityLens = static_cast<CommunityLensMode>(lensMode);
        ImGui::EndDisabled();
        DrawSettingsHelp(lensReason ? lensReason
            : TR("Draw rain, frost and blood with the scene or on a separate layer under the HUD."));
        if (!lensReason)
            ImGui::TextWrapped(TR("Last lens draw: %s"), TR(NvidiaHost::GetSingleton()->CommunityFrame().LensRoute()));
    }
    {
        auto& worldUI = TheosRenderPipeline::WorldAttachedUI::Controller::Get();
        const auto snapshot = worldUI.GetSnapshot();
        auto* host = NvidiaHost::GetSingleton();
        const char* worldUIReason = view.communityShaders
            ? TR("Community Shaders owns the UI pass here; World icons applies to TRP's native UI route (ENB / non-CS).")
            : !view.dedicatedUITexture || !host->WorldUIAvailable()
            ? TR("Dedicated native UI composition (HUD Recompose) is required.")
            : nullptr;
        const bool open = ImGui::TreeNode(TR("World icons diagnostics (Lab)"));
        DrawSettingsHelp(TR("Test individual icon types until you restart Skyrim."));
        if (open)
        {
            if (worldUIReason)
            {
                ImGui::TextDisabled("%s", worldUIReason);
            }
            else if (!snapshot.settings.enabled)
            {
                ImGui::TextDisabled("%s", TR("World icons is turned off in Frame generation settings."));
            }
            else
            {
                bool hudMarkers = snapshot.settings.hudMarkers;
                if (ImGui::Checkbox(TR("HUD Menu floating markers (SIF / EZLI / Corpses / Quest)"), &hudMarkers))
                    worldUI.SetHudMarkers(hudMarkers);
                if (hudMarkers)
                {
                    ImGui::Indent(16.0f);
                    bool syncEveryFrame = snapshot.settings.syncHudMarkersEveryFrame;
                    if (ImGui::Checkbox(TR("Sync HUD markers every frame (reproject to current camera)"), &syncEveryFrame))
                        worldUI.SetSyncHudMarkersEveryFrame(syncEveryFrame);
                    ImGui::Unindent(16.0f);
                }
                bool btps = snapshot.settings.btps;
                if (ImGui::Checkbox(TR("BTPS selection widgets (+ moreHUD 3D info)"), &btps))
                    worldUI.SetBtps(btps);
                bool floatingDamage = snapshot.settings.floatingDamage;
                if (ImGui::Checkbox(TR("Floating Damage"), &floatingDamage))
                    worldUI.SetFloatingDamage(floatingDamage);
                bool stampGuides = snapshot.settings.stampMotionAndDepth;
                if (ImGui::Checkbox(TR("Stamp icon motion vectors + foreground depth (post-NR)"), &stampGuides))
                    worldUI.SetStampMotionAndDepth(stampGuides);
                bool hideWorld = snapshot.settings.debugHideWorldLayer;
                if (ImGui::Checkbox(TR("Hide world-attached layer (debug isolation check)"), &hideWorld))
                    worldUI.SetDebugHideWorldLayer(hideWorld);
                if (!snapshot.openGameplayMenus.empty() && ImGui::TreeNode(TR("Other open Scaleform menus")))
                {
                    for (const auto& name : snapshot.openGameplayMenus)
                    {
                        if (TheosRenderPipeline::WorldAttachedUI::IsBtpsMenu(name) ||
                            TheosRenderPipeline::WorldAttachedUI::IsFloatingDamageMenu(name))
                        {
                            continue;
                        }
                        bool extra = worldUI.IsExtraMenuEnabled(name);
                        if (ImGui::Checkbox(name.c_str(), &extra))
                            worldUI.SetExtraMenuEnabled(name, extra);
                    }
                    ImGui::TreePop();
                }
                std::string routed;
                for (std::size_t i = 0; i < snapshot.lastRoutedMenus.size(); ++i)
                {
                    if (i) routed += ", ";
                    routed += snapshot.lastRoutedMenus[i];
                }
                ImGui::TextWrapped(TR("World UI: %llu frame(s) captured (HUD split %llu, synced %llu, MV stamped %llu [%u tracked], menus %llu) | last: %s"),
                    static_cast<unsigned long long>(snapshot.capturedFrames),
                    static_cast<unsigned long long>(snapshot.hudSplitFrames),
                    static_cast<unsigned long long>(snapshot.hudSyncedFrames),
                    static_cast<unsigned long long>(snapshot.motionStampedFrames),
                    snapshot.lastMotionEntries,
                    static_cast<unsigned long long>(snapshot.menuRedirectFrames),
                    routed.empty() ? TR("none") : routed.c_str());
            }
            ImGui::TreePop();
        }
    }
    auto& repair = TheosRenderPipeline::FGMotionRepair::Get();
    bool repairMotion = repair.Enabled();
    if (ImGui::Checkbox(TR("Repair missing motion (Lab)"), &repairMotion))
        repair.Enable(repairMotion);
    DrawSettingsHelp(TR("Uses camera motion to reduce ghosting when Skyrim omits motion data underwater."));
    auto& inputs = TheosRenderPipeline::FGInputDebugView::Get();
    bool showInputs = inputs.Enabled();
    if (ImGui::Checkbox(TR("Show frame generation inputs (Lab)"), &showInputs))
        inputs.Enable(showInputs);
    DrawSettingsHelp(TR("Left shows motion, middle shows depth. Red on the right means motion differs from the camera by 8 pixels or more."));
    if (showInputs)
    {
        if (auto* strip = inputs.Strip())
        {
            const float width = ImGui::GetContentRegionAvail().x;
            const float height = width * float(inputs.PanelHeight()) / float(inputs.PanelWidth() * 3);
            ImGui::Image(reinterpret_cast<ImTextureID>(strip), ImVec2(width, height));
        }
        else
            ImGui::TextWrapped(TR("Inputs: %s"), inputs.Status());
    }
}

void OverlayUI::DrawLabGenerationDetails(const FrameView& view)
{
    auto* nvidiaHost = NvidiaHost::GetSingleton();
    const auto& sourceState = view.session;
    const auto& unlock = view.mfg;
    const bool intel = view.provider == TheosRenderPipeline::FrameGenerationProvider::XeFG;
    const bool editIntel = settingsDraft.sourceDLSSG.provider == TheosRenderPipeline::FrameGenerationProvider::XeFG;
    const bool nvidiaReported = !intel && sourceState.stateQueries > 0;
    const bool supportsDynamic = !editIntel && nvidiaReported && TheosRenderPipeline::SourceDLSSG::MFGContract::Dynamic(
                                     unlock.UsesCompatibilityUnlock(), unlock.Ready(),
                                     sourceState.state.bIsDynamicMFGSupported == sl::eTrue) &&
                                 sourceState.state.numFramesToGenerateMax > 1;
    ImGui::Text(TR("Evaluations: %llu"), static_cast<unsigned long long>(nvidiaHost->EvaluationCount()));
    ImGui::Text(TR("Host Presents: %llu | failures %llu | last 0x%08X"),
                static_cast<unsigned long long>(nvidiaHost->PresentCount()),
                static_cast<unsigned long long>(nvidiaHost->FailedPresentCount()),
                static_cast<unsigned int>(nvidiaHost->LastPresentResult()));
    if (!intel && nvidiaHost->RuntimeStateObservationCount() > 0)
    {
        ImGui::Text(TR("Last query: %u outputs | max generated %u | min dimension %u"),
                    nvidiaHost->RuntimeFramesActuallyPresented(), nvidiaHost->RuntimeMaxGeneratedFrames(),
                    nvidiaHost->RuntimeMinWidthOrHeight());
        ImGui::Text(TR("DLSS-G status: %u | observations: %llu"), nvidiaHost->RuntimeDLSSGStatus(),
                    static_cast<unsigned long long>(nvidiaHost->RuntimeStateObservationCount()));
    }
    else if (!intel)
    {
        ImGui::TextDisabled("%s", TR("DLSS-G state: waiting"));
    }
    if (intel)
    {
        const auto& state = view.xefg;
        ImGui::Text(TR("XeFG frame: %u | result: %d | warnings: %llu"), state.frameId, state.interpolationResult,
                    static_cast<unsigned long long>(state.warnings));
        ImGui::Text(TR("XeLL output interval: %u us"), state.frameLimitUs);
    }
    ImGui::TextWrapped("%s", nvidiaHost->Status().c_str());
    if (view.sourceDLSSGActive && !intel)
    {
        ImGui::Text(TR("Configured multiplier: x%u"), sourceState.options.numFramesToGenerate + 1);
        ImGui::Text(TR("Output limit submitted interval: %u us"), sourceState.frameLimitSubmittedUs);
        ImGui::TextWrapped(TR("MFG: %s"), unlock.status.c_str());
    }

    ImGui::Text(TR("Dynamic multiplier: %s"), supportsDynamic ? TR("supported") : TR("unavailable"));
}

void OverlayUI::DrawLabMenuDiagnostics()
{
    auto* upscaler = RenderPipeline::GetSingleton();
    ImGui::Spacing();
    ImGui::TextColored(kRust, "%s", TR("These controls deliberately break or instrument the normal render path."));
    if (ImGui::Checkbox(TR("Log menu/Console metrics (debug)"), &upscaler->mLogMenuMetrics))
    {
        upscaler->mConsoleDiagnosticsActive.store(upscaler->mLogMenuMetrics &&
                                                      upscaler->mConsoleOpen.load(std::memory_order_relaxed),
                                                  std::memory_order_relaxed);
    }
    ImGui::Spacing();
    ImGui::SeparatorText(TR("MAGIC PREVIEW DRAW ISOLATION"));
    const char* drawIsolationModes[] = {TR("Normal"),  TR("Only draw 1"), TR("Only draw 2"),
                                        TR("Only draw 3"), TR("Only draw 4"), TR("Hide draw 1"),
                                        TR("Hide draw 2"), TR("Hide draw 3"), TR("Hide draw 4")};
    if (ImGui::Combo(TR("Inventory3D draw view"), &upscaler->mInventory3DDrawIsolationMode, drawIsolationModes,
                     static_cast<int>(std::size(drawIsolationModes))))
    {
        upscaler->mInventory3DLastObservedDraws.store(0, std::memory_order_relaxed);
        upscaler->mInventory3DLastSkippedDraws.store(0, std::memory_order_relaxed);
        logger::info("[Inventory3DDrawIsolation] mode {} ({})", upscaler->mInventory3DDrawIsolationMode,
                     drawIsolationModes[upscaler->mInventory3DDrawIsolationMode]);
    }
    ImGui::TextDisabled(TR("Runtime only. Last preview frame: %u draws observed, %u skipped."),
                        upscaler->mInventory3DLastObservedDraws.load(std::memory_order_relaxed),
                        upscaler->mInventory3DLastSkippedDraws.load(std::memory_order_relaxed));
}
