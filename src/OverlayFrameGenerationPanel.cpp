#include "OverlayUI.h"
#include "Localization.h"
#include "OverlayUIStyle.h"
#include "OverlayFrameView.h"
#include "OverlayNumericInput.h"
#include "OverlaySettingRows.h"
#include "FrameGen/DlssgPreset.h"
#include <PCH.h>

using namespace TheosRenderPipeline::Overlay;

namespace
{
// Tensor cores start with RTX 20 (compute capability 7.5); unknown until the GPU is queried.
bool NoTensorCores(const OverlayUI::FrameView& view)
{
    return view.neuralComputeCapability >= 0 && view.neuralComputeCapability < 75;
}
}

void OverlayUI::DrawBottledMotionControl(const FrameView& view, const char* source)
{
    auto& useBottled = settingsDraft.sourceDLSSG.bottledMotionVectors;
    ImGui::BeginDisabled(!view.communityShaders);
    if (ImGui::Checkbox(TR("Bottled motion vectors (Lab)"), &useBottled))
        ConfigureBottledMotionLive(useBottled);
    ImGui::EndDisabled();
    DrawSettingsHelp(view.communityShaders
        ? TR("Use Bottled's DLSS motion vectors for frame generation when available.")
        : TR("Requires Community Shaders."));
    if (view.communityShaders && useBottled)
    {
        ImGui::SameLine();
        ImGui::TextDisabled("%s", source);
    }
}

void OverlayUI::DrawFrameGenerationPanel(float tabCardHeight, const FrameView& view)
{
    const auto& sourceDLSSGActive = view.sourceDLSSGActive;
    const auto& frameGenerationRuntimeActive = view.frameGenerationRuntimeActive;
    const auto& activeDisplayMultiplier = view.activeDisplayMultiplier;

    if (ImGui::BeginTabItem(TRID("Frame generation").c_str(), nullptr,
                            requestedPage == SettingsPage::FrameGeneration ? ImGuiTabItemFlags_SetSelected
                                                                           : ImGuiTabItemFlags_None))
    {
        const auto& sourceState = view.session;
        const bool intel = view.provider == TheosRenderPipeline::FrameGenerationProvider::XeFG;
        const bool anr = view.provider == TheosRenderPipeline::FrameGenerationProvider::ANR;
        const bool editIntel = settingsDraft.sourceDLSSG.provider == TheosRenderPipeline::FrameGenerationProvider::XeFG;
        const bool editANR = settingsDraft.sourceDLSSG.provider == TheosRenderPipeline::FrameGenerationProvider::ANR;
        const bool editPascal = !editANR && !editIntel && view.pascalSwitchSupport;
        const bool isPascal = view.nativePascalPresenter;
        const bool nvidiaSelectable = view.nvidiaFrameGeneration && view.pascalSwitchUnavailable.empty();
        const auto& unlock = view.mfg;
        // NVIDIA's limits are known only once DLSS-G has run and answered a state
        // query; before that, leave the list open and let the runtime limit it.
        const bool nvidiaReported = !isPascal && !intel && !anr && sourceState.stateQueries > 0;
        // A running XeFG presenter that already tried x3-x6 (experimental MFG or the
        // tensor model) knows its limit. Before that try, x3+ is what requests it,
        // and a pending tensor switch makes a new presenter, so the list stays open.
        const bool intelLimitKnown = editIntel && intel && view.xefg.experimentalMFG &&
            settingsDraft.sourceDLSSG.xefgTensorCores == view.xefgTensorRequested;
        // Standard offers Intel's official x2 only; the x3-x6 unlock is in Universal.
        const auto usableMaximum = editPascal ? view.pascalMaximumGeneratedFrames : editANR ? 5u : editIntel ? (!view.xefgUnlockAvailable ? 1u : intelLimitKnown ?
            (std::max)(1u, view.xefg.maxGeneratedFrames) : TheosRenderPipeline::XeFGMaxGeneratedFrames) :
            !nvidiaReported ? 5u :
            TheosRenderPipeline::SourceDLSSG::MFGContract::Maximum(
            unlock.UsesCompatibilityUnlock(), unlock.Ready(), sourceState.state.numFramesToGenerateMax);
        const bool supportsDynamic = !editPascal && !editIntel && !editANR && nvidiaReported && TheosRenderPipeline::SourceDLSSG::MFGContract::Dynamic(
                                         unlock.UsesCompatibilityUnlock(), unlock.Ready(),
                                         sourceState.state.bIsDynamicMFGSupported == sl::eTrue) &&
                                     sourceState.state.numFramesToGenerateMax > 1;
        if (!BeginSettingsColumns("generation", tabCardHeight, view))
        {
            ImGui::EndTabItem();
            return;
        }
        // ---- Status: what is running now.
        const char* intelPath = view.xefg.unlockReady && view.xefg.generatedFrames > 1
            ? TR("Experimental XeFG MFG") : "Intel XeFG x2";  // not translated: product names
        const char* path = isPascal ? TR("DLSS-G (GTX 10, experimental)") : anr                         ? TR("ANR native async")
                           : intel                     ? intelPath
                           : unlock.UsesTuringUnlock() ? TR("Turing MFG (experimental)")
                           : unlock.UsesAmpereUnlock() ? TR("Ampere MFG (experimental)")
                           : unlock.UsesAdaUnlock()    ? "Ada MFG"  // not translated: product names
                                                       : TR("Native NVIDIA");
        DrawStatusLabel(frameGenerationRuntimeActive ? (anr ? TR("ANR active") : intel ? TR("XeFG active") : TR("DLSS-G active"))
                                                     : TR("Frame generation inactive"),
                        frameGenerationRuntimeActive ? UIHealth::kHealthy : UIHealth::kIdle);
        ImGui::SameLine();
        ImGui::TextDisabled("| %s", path);
        DrawOverrideNotice(view.generationAlertText.c_str());
        const auto availableMaximum = isPascal ? view.pascalMaximumGeneratedFrames : anr ? 5u : intel ? view.xefg.maxGeneratedFrames : nvidiaReported ? usableMaximum : 0u;
        DrawSettingsValue(TR("Multiplier"), (availableMaximum > 1 ? TRF("x{} of x2 to x{}", activeDisplayMultiplier, availableMaximum + 1)
                                         : availableMaximum == 1 ? TRF("x{} (x2 only)", activeDisplayMultiplier)
                                                                 : TRF("x{} | availability waiting", activeDisplayMultiplier)).c_str());
        DrawSettingsValue(TR("Display"), TRF("{:.0f} Hz", view.refreshRate).c_str());
        if (view.vsyncObserved) {
            DrawSettingsValue(TR("VSync"), TRF("game {} -> presenter {}", view.vsyncIncoming ? TR("On") : TR("Off"),
                                                   view.vsyncRequested ? TR("On") : TR("Off")).c_str());
            DrawSettingsHelp(TR("Skyrim's VSync setting and the one TRP requested."));
            if (view.vsyncRequiredOff) ImGui::TextDisabled("%s", TR("Auto: NVIDIA frame generation requires VSync off on this system."));
            if (view.vsyncFailed) ImGui::TextColored(kOchre, "%s", TR("Last presentation request failed."));
        }
        DrawSettingsValue(TR("Latency"),
            isPascal ? TR("latency/Reflex unmeasured") : anr ? TR("ANR async pacing")
            : intel ? "XeLL (Intel)"  // not translated: product names
            : std::format("Reflex | {}", TheosRenderPipeline::SourceDLSSG::ReflexModeName(sourceState.reflexSubmitted)).c_str());  // not translated: product names
        DrawSettingsValue(TR("Output cap"), anr || isPascal ? (sourceState.frameLimitRequestedUs
            ? TRF("{:.1f} FPS", 1000000.0 / sourceState.frameLimitRequestedUs).c_str() : TR("Off"))
            : intel ? (view.xefg.frameLimitUs ?
            TRF("{:.1f} FPS", 1000000.0 / view.xefg.frameLimitUs).c_str() : TR("Off")) :
                          sourceState.frameLimitSubmittedUs
                              ? TRF("{:.1f} FPS", 1000000.0 / sourceState.frameLimitSubmittedUs).c_str()
                              : TR("Off"));
        DrawSettingsValue(TR("UI composition"),
            isPascal ? TR("Current UI on real and generated frames") : anr ? TR("UI layer + HUD-less")
            : intel ? (!view.uiRecomposition ? TR("Interpolated with the scene") : view.xefg.uiTexture ? TR("UI layer + HUD-less") : TR("Extracted from frame"))
            : (view.communityShaders || !sourceState.uiRecompositionRequested) ? TR("Interpolated with the scene")
            : !frameGenerationRuntimeActive ? TR("Recompose requested")
            : sourceState.options.enableUserInterfaceRecomposition == sl::eTrue ? TR("Recomposed by DLSS-G")
                                                                                  : TR("Waiting for HUD-less and UI layers"));
        if (view.reflex2.enabled || settingsDraft.sourceDLSSG.reflex2.enabled)
        {
            DrawSettingsValue(TR("Reflex 2"), view.reflex2.activeLastFrame
                ? (view.reflex2.activeBackend == TheosRenderPipeline::Reflex2::BackendMode::NvidiaLatewarp ? "NVIDIA" : "TRP")
                : TR(view.reflex2.status.c_str()));
        }
        if (anr)
        {
            if (!view.anrRuntimeSummary.empty())
                DrawSettingsValue(TR("Runtime"), view.anrRuntimeSummary.c_str());
            const bool unavailable = view.anrFlipUnsafe || view.anrFlipRefused || !view.anrFlipAdmitted;
            DrawSettingsValue(TR("Driver metering"), TRF("{} | {} accepted batches",
                unavailable ? TR("unavailable") :
                view.anrFlipMetered ? TR("active") : TR("idle"), view.anrFlipMeteredCalls).c_str());
            DrawSettingsHelp(
                view.anrFlipUnsafe ? TR("Restart Skyrim to reset driver pacing.")
                : unavailable ? TR("Driver pacing is unavailable. ANR uses software pacing.")
                : !view.anrFlipMetering ? TR("Driver pacing is off. ANR uses software pacing.")
                : view.anrFlipMetered ? TR("The NVIDIA driver controls when frames appear.")
                : (view.anrFlipConfigured && (view.anrFlipFeedback & 1u)) ? TR("This window mode uses software pacing.")
                : TR("Waiting for generated frames with VSync Off or Auto."));
        }
        if (intel)
        {
            const auto& state = view.xefg;
            DrawSettingsValue(TR("Outputs"), TRF("{} | {} generated presents", state.framesPresented, state.generatedPresents).c_str());
            if (state.frameTimeMs > 0)
                DrawSettingsValue(TR("Frame time sent"), TRF("{:.2f} ms", state.frameTimeMs).c_str());
            if (view.xefgTensorRequested)
            {
                const auto& pacing = state.pacing;
                // GTX 10 and older: the ported model runs as ordinary shaders, as the status
                // line's "tensor fallback" said less plainly.
                DrawSettingsValue(TR("Tensor model"), NoTensorCores(view)
                    ? TR("This GPU has no tensor cores; using the shader version") : view.xefgTensorStatus.c_str());
                if (pacing.flags & TheosRenderPipeline::XeFGPacing::Installed)
                {
                    DrawSettingsValue(TR("Driver metering"), TRF("{} | {} accepted batches",
                        pacing.flags & TheosRenderPipeline::XeFGPacing::Unavailable ? TR("unavailable") :
                        pacing.flags & TheosRenderPipeline::XeFGPacing::Metered ? TR("active") : "idle", pacing.meteredCalls).c_str());
                    namespace Pacing = TheosRenderPipeline::XeFGPacing;
                    DrawSettingsHelp(showDeveloperControls && !view.xefgPacingStatus.empty() ? view.xefgPacingStatus.c_str()
                        : pacing.flags & Pacing::Unsafe ? TR("Restart Skyrim to reset driver pacing.")
                        : pacing.flags & Pacing::Unavailable ? TR("Driver pacing is unavailable. XeFG uses software pacing.")
                        : pacing.flags & Pacing::Metered ? TR("The NVIDIA driver controls when frames appear.")
                        : pacing.flags & Pacing::Requested ? TR("XeFG is waiting for the driver to pace frames.")
                        : TR("Driver pacing is off. XeFG uses software pacing."));
                }
            }
            if (showDeveloperControls)
                DrawLabXeFGControls();
            ImGui::TextDisabled("%s", view.xefgUnlockStatus.c_str());
        }
        if (isPascal) ImGui::TextDisabled("%s", TR("latency/Reflex unmeasured"));
        else if (!view.providerStatus.empty()) { ImGui::TextDisabled("%s", view.providerStatus.c_str()); }
        if (!view.pascalSwitchUnavailable.empty()) ImGui::TextWrapped("%s", TR(view.pascalSwitchUnavailable.c_str()));
        if (showDeveloperControls)
            DrawLabGenerationControls(view);
        if (!intel && !anr && unlock.UsesCompatibilityUnlock() && !unlock.Ready())
            ImGui::TextWrapped("%s", unlock.status.c_str());
        if (view.videoMemoryFull)
        {
            // Frame generation needs video memory of its own; Skyrim cannot shrink its textures to make room.
            ImGui::PushStyleColor(ImGuiCol_Text, kOchre);
            ImGui::TextWrapped("%s", TR("Video memory is full. Windows is moving textures out of it, which causes stutter. "
                                        "Use smaller textures or a lower resolution, or turn frame generation off."));
            ImGui::PopStyleColor();
        }
        if (view.warmupPresentsRemaining > 0)
            ImGui::Text(TR("Warmup: %d frames"), view.warmupPresentsRemaining);
        bool r2LiveChanged = false;
        if (showDeveloperControls && ImGui::CollapsingHeader(TRID("Runtime details").c_str()))
            DrawLabGenerationDetails(view);
        if (showDeveloperControls && ImGui::CollapsingHeader(TRID("Reflex 2 (Lab)").c_str()))
        {
            namespace R2 = TheosRenderPipeline::Reflex2;
            auto& r2 = settingsDraft.sourceDLSSG.reflex2;
            const auto& st = view.reflex2;
            const float labLabel = LabelWidth({TR("Warp strength"), TR("Native max angle"), TR("Test yaw / pitch"), TR("Mask / delay")});
            if (BeginSettingRows("fgReflex2Lab", labLabel))
            {
                SettingRow(TR("Warp strength"), nullptr, false, false, [&] {
                    const bool changed = ImGui::SliderFloat("##r2LabStr", &r2.strength, 0.0f, 2.0f, "%.2f");
                    DrawSettingsHelp(TR("At 1.00, the view follows your mouse movement exactly."));
                    r2LiveChanged |= changed;
                    return changed;
                });
                SettingRow(TR("Native max angle"), nullptr, false, false, [&] {
                    const float half = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
                    ImGui::SetNextItemWidth(half);
                    bool changed = ImGui::SliderFloat("##r2LabNativeAng", &r2.maxWarpDegrees, 1.0f, 25.0f, TR("%.1f deg"));
                    DrawSettingsHelp(TR("Maximum turn per frame without frame generation."));
                    ImGui::SameLine();
                    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
                    changed |= ImGui::SliderFloat("##r2LabFgAng", &r2.fgMaxWarpDegrees, 0.5f, 25.0f, TR("FG %.1f deg"));
                    DrawSettingsHelp(TR("Maximum turn per frame with frame generation."));
                    r2LiveChanged |= changed;
                    return changed;
                });
                SettingRow(TR("Mask / delay"), nullptr, false, false, [&] {
                    const float half = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
                    ImGui::SetNextItemWidth(half);
                    bool changed = ImGui::SliderInt("##r2LabMargin", &r2.maskMarginPx, 0, 8, TR("%d px margin"));
                    DrawSettingsHelp(TR("Increase if hair or weapon edges stretch when you turn."));
                    ImGui::SameLine();
                    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
                    changed |= ImGui::SliderInt("##r2LabDelay", &r2.inputDelayMs, 0, 40, TR("%d ms delay"));
                    DrawSettingsHelp(TR("Adds mouse delay to hide gaps at the screen edges."));
                    r2LiveChanged |= changed;
                    return changed;
                });
                SettingRow(TR("Test yaw / pitch"), nullptr, false, false, [&] {
                    const float half = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
                    ImGui::SetNextItemWidth(half);
                    bool changed = ImGui::SliderFloat("##r2LabYaw", &reflex2TestYaw_, -10.0f, 10.0f, TR("Y %+.2f deg"));
                    ImGui::SameLine();
                    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
                    changed |= ImGui::SliderFloat("##r2LabPitch", &reflex2TestPitch_, -10.0f, 10.0f, TR("P %+.2f deg"));
                    r2LiveChanged |= changed;
                    return changed;
                });
                ImGui::EndTable();
            }
            Flow labFlags;
            if (labFlags.Checkbox(TR("Edge & hole fill"), &r2.fillEdgesAndHoles)) { r2LiveChanged = true; }
            DrawSettingsHelp(TR("Fills gaps at screen edges and behind weapons or your character."));
            ImGui::BeginDisabled(!st.nvidiaRuntimeFound || r2.backend == R2::BackendMode::BuiltinShader);
            if (labFlags.Checkbox(TR("Smooth edges"), &r2.edgeBlend)) { r2LiveChanged = true; }
            DrawSettingsHelp(TR("NVIDIA only. Blurs any gaps left at the screen edges."));
            if (labFlags.Checkbox(TR("MatrixBuffer"), &r2.useMatrixBuffer)) { r2LiveChanged = true; }
            DrawSettingsHelp(TR("NVIDIA only. Sends warp matrices through a GPU buffer."));
            ImGui::EndDisabled();
            if (labFlags.Checkbox(TR("Debug tint"), &reflex2DebugView_)) { r2LiveChanged = true; }
            DrawSettingsHelp(TR("Green marks the mask, blue and cyan show fills, orange shows gaps, and magenta marks the HUD."));
            if (ImGui::SmallButton(TR("Reset test")))
            {
                reflex2TestYaw_ = 0.0f;
                reflex2TestPitch_ = 0.0f;
                reflex2DebugView_ = false;
                r2LiveChanged = true;
            }
            ImGui::SameLine();
            if (ImGui::SmallButton(TR("Recalibrate mouse"))) { ResetReflex2Calibration(); }
            ImGui::SameLine();
            if (ImGui::SmallButton(TR("Rescan DLL"))) { RefreshReflex2Probe(); }

            ImGui::TextWrapped(TR("NVIDIA runtime: %s"),
                st.runtimeSummary.empty()
                    ? TR("No runtime detected")
                    : TR(st.runtimeSummary.c_str()));
            ImGui::TextWrapped(TR("Backend: %s | raw input: %s (%llu pkts, %llu polls)"),
                st.activeLastFrame ? R2::BackendModeName(st.activeBackend) : TR("idle"),
                st.rawInputActive ? TR("active") : TR("stopped"),
                static_cast<unsigned long long>(st.rawPackets),
                static_cast<unsigned long long>(st.gamePolls));
            ImGui::TextWrapped(TR("Warped: %llu native | %llu FG (%llu FG skip) | %llu skipped | last %+.2f, %+.2f deg | raw (%+lld, %+lld)"),
                static_cast<unsigned long long>(st.warpedFrames),
                static_cast<unsigned long long>(st.fgWarpedFrames),
                static_cast<unsigned long long>(st.fgSkippedFrames),
                static_cast<unsigned long long>(st.skippedFrames),
                st.lastYawDegrees, st.lastPitchDegrees,
                static_cast<long long>(st.lastLateRawX),
                static_cast<long long>(st.lastLateRawY));
            ImGui::TextWrapped(TR("Calibration: X=%s (%.4f deg/cnt, R2=%.2f, lag=%u, n=%u) | Y=%s (%.4f deg/cnt, R2=%.2f, lag=%u, n=%u)"),
                st.calibratedX ? TR("locked") : TR("learning"),
                st.degPerCountX, st.r2X, st.lagX, st.samplesX,
                st.calibratedY ? TR("locked") : TR("learning"),
                st.degPerCountY, st.r2Y, st.lagY, st.samplesY);
        }
        ImGui::Separator();
        DrawStageMeasurements(view, SettingsPage::FrameGeneration);
        NextSettingsColumn(tabCardHeight);

        // ---- Settings: one list for both providers. Rows that only one provider
        // uses stay visible and greyed, with the reason, for the other.
        namespace SD = TheosRenderPipeline::SourceDLSSG;
        auto& draft = settingsDraft.sourceDLSSG;
        auto& request = draft.generation;
        const auto& style = ImGui::GetStyle();
        const float label = LabelWidth({TR("Frame generation"), TR("Frame limit"), TR("Weapon mask"), TR("Scene change"), TR("Flip metering")});
        const float gridOrigin = ImGui::GetCursorScreenPos().x;
        const float gridAvail = ImGui::GetContentRegionAvail().x;
        const float gridControlX = Rows::ColumnStart(gridOrigin, label);
        const Rows::Grid fgGrid{
            gridControlX,
            (std::max)(Px(Rows::MinControl), gridOrigin + gridAvail - gridControlX - style.CellPadding.x)
        };
        const GridScope fgGridScope(fgGrid);
        // Stepped aside for Smooth Motion: the red notice above already says why and how to undo it.
        if (!sourceDLSSGActive && !view.steppedAside)
        {
            ImGui::TextColored(kOchre, "%s", TR("NVIDIA host is unavailable. Check runtime status and restart Skyrim."));
        }
        ImGui::BeginDisabled(!sourceDLSSGActive);
        if (BeginSettingRows("fgShared", label))
        {
            SettingRow(TR("Frame generation"), nullptr, false, false, [&] {
                bool requested = view.frameGenerationRequested;
                if (ImGui::Checkbox("##on", &requested)) { RequestFrameGeneration(requested); }
                DrawSettingsHelp(TR("Takes effect immediately. Use Save as default to keep it."));
                ImGui::SameLine();
                const float mark = ImGui::CalcTextSize("!").x + style.ItemSpacing.x;
                ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - mark);
                constexpr int providerCount = 3;
                const char* providers[]{(view.pascalSwitchSupport || !view.pascalSwitchUnavailable.empty()) ? TR("DLSS-G (GTX 10, experimental)") : "NVIDIA DLSS-G", TR("Intel XeFG (experimental)"), TR("ANR (experimental)")};  // not translated: product names
                int provider = draft.provider == TheosRenderPipeline::FrameGenerationProvider::Pascal ? 0 : std::clamp(static_cast<int>(draft.provider), 0, providerCount - 1);
                bool changed = false;
                if (ImGui::BeginCombo("##provider", providers[provider]))
                {
                    for (int i = 0; i < providerCount; ++i)
                    {
                        const bool disabled = !view.pascalSwitchLocked.empty() || (i == 0 && !nvidiaSelectable) ||
                            (i == 1 && !view.pascalXeFGUnavailable.empty()) || (i == 2 && !view.anrAvailable);
                        ImGui::BeginDisabled(disabled);
                        if (ImGui::Selectable(providers[i], provider == i) && provider != i)
                        {
                            draft.provider = i == 0 && view.pascalSwitchSupport ?
                                TheosRenderPipeline::FrameGenerationProvider::Pascal :
                                static_cast<TheosRenderPipeline::FrameGenerationProvider>(i);
                            changed = true;
                        }
                        ImGui::EndDisabled();
                        if (!view.pascalSwitchLocked.empty())
                            DrawSettingsHelp(TR("Restart Skyrim to switch providers."));
                        else if (i == 1 && !view.pascalXeFGUnavailable.empty())
                            DrawSettingsHelp(TR(view.pascalXeFGUnavailable.c_str()));
                        else if (i == 0 && !nvidiaSelectable)
                            DrawSettingsHelp(!view.pascalSwitchUnavailable.empty() ? TR(view.pascalSwitchUnavailable.c_str())
                                : !view.nvidiaFeatures ? TR("Requires NVIDIA RTX hardware.") : TR("DLSS-G is unavailable on this system."));
                        else if (i == 2 && !view.anrAvailable)
                            DrawSettingsHelp(TR("ANR needs its own copy of nvngx_dlssg.dll."));
                    }
                    ImGui::EndCombo();
                }
                DrawSettingsHelp(view.pascalSwitchSupport ? TR("GTX 10 DLSS-G needs HAGS and driver 582.78 or newer.")
                    : view.nvidiaFeatures ? TR("On RTX cards, DLSS-G usually uses less GPU time than XeFG.")
                    : TR("Choose a frame generation provider, then click Apply."));
                ImGui::SameLine();
                ImGui::AlignTextToFramePadding();
                ImGui::TextColored(kOchre, "!");
                DrawSettingsHelp(TR("Switching providers can briefly pause the game."));
                return changed;
            });

            // Multiplier: shared across all providers; unavailable counts are greyed with the reason.
            auto& requestedCount = request.generatedFrames;
            const unsigned listedMaximum = editIntel ? TheosRenderPipeline::XeFGMaxGeneratedFrames : 5u;
            std::string limitReason;
            if (editPascal) {
                limitReason = view.pascalMultiplierLimitReason.empty() ?
                    TRF("This GTX 10 setup supports up to x{}.", usableMaximum + 1) :
                    TR(view.pascalMultiplierLimitReason.c_str());
            } else if (editIntel) {
                limitReason = !view.xefgUnlockAvailable ? std::string(TR("Install Universal for x3 to x6.")) :
                    usableMaximum <= 1 ? std::string(TR("XeFG only supports x2 with these settings.")) :
                    TRF("XeFG supports up to x{} here.", usableMaximum + 1);
            } else {
                limitReason = TRF("DLSS-G supports up to x{} here.", usableMaximum + 1);
            }
            // Keep each translated count alive until Segmented has drawn all five options.
            std::string multiplierHelp[5];
            const auto option = [&](unsigned count) {
                if (editPascal && count > 3) return Segment{nullptr, false, TR("GTX 10 DLSS-G supports up to x4.")};
                if (count > usableMaximum || count > listedMaximum) return Segment{nullptr, false, limitReason.c_str()};
                if (editIntel && count > 1)
                    return Segment{nullptr, true, TR("Experimental. XeFG briefly restarts the first time you apply this.")};
                if (!editPascal && !editIntel && !editANR && !nvidiaReported)
                    return Segment{nullptr, true, TR("Start DLSS-G to check which multipliers work.")};
                if (count == 1) return Segment{nullptr, true, TR("Adds one frame for each frame Skyrim renders.")};
                auto& help = multiplierHelp[count - 1];
                help = TRF("Adds {} frames for each frame Skyrim renders.", count);
                return Segment{nullptr, true, help.c_str()};
            };
            SettingRow(TR("Multiplier"), nullptr, false, false, [&] {
                const bool dynamicDisabled = editPascal || editIntel || editANR || !supportsDynamic;
                const char* dynamicReason = editPascal ? TR("GTX 10 cards use fixed multipliers.")
                    : editIntel || editANR ? TR("Requires DLSS-G.")
                    : !nvidiaReported ? TR("Start DLSS-G to check for Dynamic support.")
                    : !supportsDynamic ? TR("This version of DLSS-G only supports fixed multipliers.")
                    : request.dynamic
                        ? (request.dynamicTargetFPS
                            ? TR("Click to change the target FPS.")
                            : TR("Targets your refresh rate. Click to set a custom FPS."))
                        : TR("Adjusts the multiplier to reach your target FPS.");

                const int frame = ImGui::GetFrameCount();
                const bool editing = dynamicTargetEdit_.Active(frame);
                const std::string dynamicLabel = request.dynamic && request.dynamicTargetFPS
                    ? TRF("Dynamic {}", request.dynamicTargetFPS)
                    : std::string(TR("Dynamic"));
                const bool wasDynamic = request.dynamic && !dynamicDisabled;
                int index = wasDynamic ? 5 : static_cast<int>(std::clamp(requestedCount, 1u, listedMaximum)) - 1;
                auto s2 = option(1), s3 = option(2), s4 = option(3), s5 = option(4), s6 = option(5);
                s2.label = "x2"; s3.label = "x3"; s4.label = "x4"; s5.label = "x5"; s6.label = "x6";
                Segment sDyn{dynamicLabel.c_str(), !dynamicDisabled, editing && wasDynamic ? nullptr : dynamicReason};
                SegmentedLayout layout;
                bool changed = Segmented("multiplier", index, {s2, s3, s4, s5, s6, sDyn}, &layout);
                if (changed)
                {
                    if (index == 5)
                    {
                        request.dynamic = true;
                    }
                    else
                    {
                        request.dynamic = false;
                        requestedCount = static_cast<unsigned>(index + 1);
                        draft.xefg.generatedFrames = requestedCount;
                        draft.xefg.experimentalMFG = requestedCount > 1;
                    }
                }
                // First click selects Dynamic at display refresh (or saved target); clicking Dynamic
                // again while already selected opens the inline target FPS input (like NR's Custom style).
                const bool open = !editing && layout.clicked == 5 && wasDynamic;
                if (dynamicTargetEdit_.Draw(frame, index == 5 && !dynamicDisabled, open, request.dynamicTargetFPS))
                {
                    ImGui::SetCursorScreenPos(layout.lastMin);
                    ImGui::SetNextItemWidth(layout.lastMax.x - layout.lastMin.x);
                    if (open) { ImGui::SetKeyboardFocusHere(); }
                    int& number = dynamicTargetEdit_.number;
                    const ImVec4 selectedFill(0.23f, 0.18f, 0.08f, 1.0f);
                    ImGui::PushStyleColor(ImGuiCol_FrameBg, selectedFill);
                    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, selectedFill);
                    ImGui::PushStyleColor(ImGuiCol_FrameBgActive, selectedFill);
                    ImGui::PushStyleColor(ImGuiCol_Text, kAmber);
                    ImGui::InputInt("##dynamicTarget", &number, 0, 0, ImGuiInputTextFlags_AutoSelectAll | ImGuiInputTextFlags_CharsDecimal);
                    ImGui::PopStyleColor(4);
                    DrawSettingsHelp(TR("Enter 61 to 1000 FPS, or 0 to match your refresh rate."));
                    if (ImGui::IsItemDeactivated())
                    {
                        const auto value = static_cast<unsigned>(std::clamp(number, 0, 1000));
                        changed |= value != request.dynamicTargetFPS;
                        request.dynamicTargetFPS = value;
                        dynamicTargetEdit_.Cancel();
                    }
                }
                return changed;
            });

            // HUD handling + world-attached floating icons on one row: XeFG uses A or B; Lite (C) is NVIDIA's.
            {
                const bool recomposeActive = editANR || editPascal || SD::UsesUIRecomposition(draft.preset);
                const char* worldIconsReason = view.communityShaders
                    ? TR("Community Shaders handles world icons.")
                    : !recomposeActive
                    ? TR("Select Recompose to use world icons.")
                    : nullptr;
                SettingRow(TR("HUD"), nullptr, false, false, [&] {
                    bool changed = false;
                    const char* iconsLabel = TR("World icons");
                    const float iconsWidth = ImGui::GetFrameHeight() + style.ItemInnerSpacing.x + ImGui::CalcTextSize(iconsLabel).x;
                    const float hudWidth = ImGui::GetContentRegionAvail().x - iconsWidth - style.ItemSpacing.x;
                    ImGui::BeginDisabled(editPascal || editANR);
                    if (editPascal)
                    {
                        ImGui::SetNextItemWidth(hudWidth);
                        ImGui::AlignTextToFramePadding();
                        ImGui::TextDisabled("%s", TR("Current UI on real & generated"));
                    }
                    else
                    {
                        auto& preset = draft.preset;
                        // CS supplies no separate HUD layer to DLSS-G. Keep the saved preset for XeFG.
                        const bool csDLSSG = view.communityShaders &&
                            draft.provider == TheosRenderPipeline::FrameGenerationProvider::NVIDIA;
                        const bool showRecompose = !csDLSSG && SD::UsesUIRecomposition(preset);
                        int index = preset == SD::DlssgPreset::C ? 2 : showRecompose ? 1 : 0;
                        ImGui::SetNextItemWidth(hudWidth);
                        const char* anrHelp = editANR ? TR("ANR handles the HUD automatically.") : nullptr;
                        const bool hudChanged = Segmented("hud", index, {
                            {TR("Interpolate"), true, anrHelp ? anrHelp : TR("Blends the HUD with the scene. Moving text can blur.")},
                            {TR("Recompose"), !csDLSSG, csDLSSG ? TR("Unavailable with DLSS-G and Community Shaders.")
                                : anrHelp ? anrHelp : TR("Keeps the HUD sharp in motion. Uses more VRAM.")},
                            {TR("Lite"), !editIntel && !editANR, anrHelp ? anrHelp : editIntel ? TR("XeFG uses Interpolate for this setting.")
                                : TR("Uses less GPU time and blends the HUD with the scene.")}});
                        if (hudChanged) { preset = index == 2 ? SD::DlssgPreset::C : index == 1 ? SD::DlssgPreset::B : SD::DlssgPreset::A; }
                        changed |= hudChanged;
                    }
                    ImGui::EndDisabled();
                    ImGui::SameLine();
                    ImGui::BeginDisabled(worldIconsReason != nullptr);
                    changed |= ImGui::Checkbox(iconsLabel, &draft.worldAttachedUI);
                    ImGui::EndDisabled();
                    DrawSettingsHelp(worldIconsReason ? worldIconsReason
                        : TR("Keeps quest markers over their targets as you turn."));
                    return changed;
                });
            }
            SettingRow(TR("Latency"), nullptr, false, editPascal || editIntel || editANR, [&] {
                if (editANR)
                {
                    int none = -1;
                    Segmented("anrPacing", none, {{TR("ANR async pacing"), false,
                        TR("ANR handles frame pacing. Your Reflex setting stays saved.")}});
                    return false;
                }
                if (editPascal) { ImGui::TextDisabled("%s", TR("latency/Reflex unmeasured")); return false; }
                if (editIntel)
                {
                    int none = -1;
                    Segmented("xell", none, {{"XeLL (Intel)", false,  // not translated: product names
                        TR("XeFG uses XeLL. Your Reflex setting stays saved.")}});
                    return false;
                }
                const sl::ReflexMode modes[]{sl::ReflexMode::eOff, sl::ReflexMode::eLowLatency, sl::ReflexMode::eLowLatencyWithBoost};
                int index = 0;
                for (int i = 0; i < 3; ++i) { if (draft.reflexMode == static_cast<int>(modes[i])) { index = i; } }
                const bool changed = Segmented("reflex", index, {
                    {TR("Off"), true, TR("Turns off NVIDIA Reflex.")},
                    {TR("Low latency"), true, TR("Uses NVIDIA Reflex to reduce input lag.")},
                    {TR("Boost"), true, TR("Keeps GPU clocks high to reduce lag. Uses more power.")}});
                if (changed) { draft.reflexMode = static_cast<int>(modes[index]); }
                return changed;
            });
            SettingRow(TR("VSync"), nullptr, false, false, [&] {
                int index = std::clamp(static_cast<int>(draft.vsync), 0, 2);
                const bool changed = Segmented("vsync", index, {
                    {TR("Auto"), true, TR("Follows Skyrim unless frame generation needs VSync off.")},
                    {TR("Off"), true, TR("Shows frames as soon as possible. You may see tearing.")},
                    {TR("On"), true, TR("Reduces tearing. Disables driver pacing.")}});
                if (changed) { draft.vsync = static_cast<SD::VSyncMode>(index); }
                return changed;
            });
            SettingRow(TR("Frame limit"), nullptr, false, false, [&] {
                int mode = static_cast<int>(draft.frameLimit);
                const bool steadyAllowed = (!editIntel && !editANR) || view.steadyWithXeFG;
                ImGui::SetNextItemWidth(Px(200.0f));
                bool changed = Segmented("frameLimit", mode, {
                    {TRC("Off", "FrameLimit"), true, TR("No cap from TRP.")},
                    {TR("Fixed"), true, TR("Caps total FPS, including generated frames.")},
                    {TR("Steady"), steadyAllowed, steadyAllowed
                        ? TR("Lowers the base FPS cap to smooth out uneven frame times.")
                        : editANR ? TR("ANR already controls frame pacing.")
                        : TR("XeFG already controls frame pacing.")}});
                if (changed) {
                    draft.frameLimit = static_cast<SD::FrameLimitMode>(mode);
                    // Fixed needs a number to start from.
                    if (draft.frameLimit == SD::FrameLimitMode::Fixed && !draft.outputFPSLimit) { draft.outputFPSLimit = 120; }
                }
                ImGui::SameLine();
                if (draft.frameLimit == SD::FrameLimitMode::Fixed) {
                    ImGui::SetNextItemWidth(Px(64.0f));
                    changed |= ImGui::InputInt("##limit", &draft.outputFPSLimit, 0, 0, ImGuiInputTextFlags_AutoSelectAll);
                    draft.outputFPSLimit = std::clamp(draft.outputFPSLimit, 1, 1000);
                    DrawSettingsHelp(TR("Use only one FPS limiter at a time."));
                    ImGui::SameLine();
                    ImGui::AlignTextToFramePadding();
                    ImGui::TextDisabled("%s", TR("output FPS"));
                } else {
                    ImGui::AlignTextToFramePadding();
                    const bool steadyApplied = draft.frameLimit == SD::FrameLimitMode::Steady && view.steadyRenderedFPS > 0;
                    ImGui::TextDisabled("%s", draft.frameLimit == SD::FrameLimitMode::Off ? TR("no cap") :
                        !steadyAllowed ? (editANR ? TR("off with ANR") : TR("off with XeFG")) :
                        steadyApplied ? TRF("now {:.0f} FPS rendered", view.steadyRenderedFPS).c_str() : TR("measuring"));
                }
                return changed;
            });
            ImGui::EndTable();
        }

        // Notes about the shared rows: pending switches and runtime limits.
        if (!editIntel && !editANR && (intel || anr) && view.nvidiaSwitchBlocked)
            ImGui::TextColored(kOchre, "%s", TR("Save as default and restart Skyrim to switch to NVIDIA."));
        else if (view.requestedProvider != view.provider)
            ImGui::TextDisabled("%s", TR("Provider change pending; waiting for world inputs..."));
        if (view.frameGenerationRequested != view.hostFrameGenerationEnabled)
            ImGui::TextDisabled("%s", TR("Waiting for the current GPU frame to retire..."));
        if (!editIntel && !editANR && request.dynamic && nvidiaReported && !supportsDynamic)
        {
            ImGui::TextColored(kOchre, "%s", TR("A saved dynamic request is unsupported by this NVIDIA runtime."));
            ImGui::SameLine();
            if (ImGui::SmallButton(TR("Use fixed multiplier"))) { request.dynamic = false; }
        }
        if (!editIntel && !editANR && nvidiaReported && sourceState.generationLimited)
            ImGui::TextColored(kOchre, "%s", TR("The runtime uses its supported count; your requested multiplier is kept."));
        if (!editIntel && !editANR && !editPascal)
        {
            const auto& lite = view.liteBlending;
            if (SD::UsesLiteBlending(draft.preset) &&
                (lite.hook != SD::LiteBlending::HookState::Installed || !lite.runtimeSupports))
                ImGui::TextColored(kOchre, lite.hook == SD::LiteBlending::HookState::NotInstalled
                                               ? TR("Lite is checked when DLSS-G loads")
                                               : TR("This DLSS-G build has no Lite blending; it runs as Interpolate"));
            if (lite.driverPreset)
                ImGui::TextColored(kOchre, TR("NVIDIA driver profile sets Preset %s; DLSS-G uses it instead"),
                                   SD::DriverPresetName(lite.driverPreset).c_str());
        }
        else if (editIntel && draft.preset == SD::DlssgPreset::C)
        {
            ImGui::TextDisabled("%s", TR("Lite is NVIDIA only; XeFG runs it as Interpolate."));
        }

        // Keep the original Reflex2 settings keys for existing profiles.
        DrawSettingsHeading(TR("Reflex 2 (Experimental)"));
        {
            namespace R2 = TheosRenderPipeline::Reflex2;
            auto& r2 = draft.reflex2;
            const bool nvAvailable = view.nvidiaAdapter && view.reflex2.nvidiaRuntimeFound;
            const bool nvRestart = nvAvailable && view.reflex2.nvidiaRestartRequired;
            const char* nvHelp = !view.nvidiaAdapter ? TR("Requires an NVIDIA GPU.")
                : !nvAvailable ? TR("NVIDIA Reflex 2 needs a compatible nvngx_latewarp.dll.")
                : nvRestart ? TR("Save as default and restart Skyrim to switch to NVIDIA.")
                : TR("Uses NVIDIA Reflex 2 to reduce mouse lag.");
            if (BeginSettingRows("fgReflex2", label))
            {
                SettingRow(TR("Mode"), nullptr, false, false, [&] {
                    int modeIdx = 0;
                    if (r2.enabled)
                    {
                        if (r2.backend == R2::BackendMode::BuiltinShader) { modeIdx = 2; }
                        else if (r2.backend == R2::BackendMode::NvidiaLatewarp) { modeIdx = 1; }
                        else if (view.reflex2.activeLastFrame) {
                            modeIdx = view.reflex2.activeBackend == R2::BackendMode::NvidiaLatewarp ? 1 : 2;
                        } else { modeIdx = nvAvailable && !nvRestart ? 1 : 2; }
                    }
                    SegmentedLayout modeLayout;
                    const bool selected = Segmented("r2Mode", modeIdx, {
                        Segment{TR("Off"), true, TR("Turns off Reflex 2 only.")},
                        Segment{"NVIDIA", nvAvailable, nvHelp},
                        Segment{"TRP", true, TR("Uses the built-in shader to reduce mouse lag.")},
                    }, &modeLayout);
                    // An explicit click also pins the highlighted mode on legacy Auto profiles.
                    const bool changed = selected || (modeLayout.clicked > 0 &&
                        (r2.backend == R2::BackendMode::Auto || !r2.allowWithFrameGen));
                    if (changed)
                    {
                        if (modeIdx == 0)
                        {
                            r2.enabled = false;
                        }
                        else
                        {
                            r2.enabled = true;
                            r2.allowWithFrameGen = true;
                            r2.backend = (modeIdx == 1) ? R2::BackendMode::NvidiaLatewarp : R2::BackendMode::BuiltinShader;
                        }
                    }
                    r2LiveChanged |= changed;
                    return changed;
                });
                const char* warpOff = r2.enabled ? nullptr : TR("Turn on Reflex 2 to adjust this setting.");
                SettingRow(TR("Limits"), nullptr, false, !r2.enabled, [&] {
                    const bool withFg = view.frameGenerationRequested;
                    float& angle = withFg ? r2.fgMaxWarpDegrees : r2.maxWarpDegrees;
                    const float defaultAngle = withFg ? 8.0f : 12.0f;
                    const bool atDefault = (r2.maxLeadMs == 20) && (std::abs(angle - defaultAngle) < 0.01f);
                    const float undoReserve = (!atDefault && r2.enabled) ? (ImGui::GetFrameHeight() + style.ItemSpacing.x) : 0.0f;
                    const float avail = ImGui::GetContentRegionAvail().x - undoReserve;
                    const float half = (avail - style.ItemSpacing.x) * 0.5f;
                    ImGui::SetNextItemWidth(half);
                    bool changed = ImGui::SliderInt("##r2MaxLead", &r2.maxLeadMs, 0, 60,
                        r2.maxLeadMs == 0 ? TR("Lead: unlimited") : TR("Lead %d ms"));
                    DrawSettingsHelp(warpOff ? warpOff : TR("Lower this if first-person turns overshoot. Zero removes the limit."));
                    ImGui::SameLine();
                    ImGui::SetNextItemWidth(avail - half - style.ItemSpacing.x);
                    changed |= ImGui::SliderFloat("##r2MaxAngle", &angle, withFg ? 0.5f : 1.0f, 25.0f, TR("Max %.1f deg"));
                    DrawSettingsHelp(warpOff ? warpOff : TR("Limits rotation per frame. Lower it if you see gaps at the edges."));
                    if (!atDefault && r2.enabled)
                    {
                        ImGui::SameLine();
                        if (UndoButton("##r2LimitsDefault"))
                        {
                            r2.maxLeadMs = 20;
                            angle = defaultAngle;
                            changed = true;
                        }
                        if (ImGui::IsItemHovered())
                            ImGui::SetTooltip("%s", withFg ? TR("Reset to 20 ms and 8 degrees.") : TR("Reset to 20 ms and 12 degrees."));
                    }
                    r2LiveChanged |= changed;
                    return changed;
                });
                SettingRow(TR("Weapon mask"), nullptr, false, !r2.enabled, [&] {
                    const bool atDefault = std::abs(r2.noWarpDistance - 85.0f) < 0.5f;
                    const float undoReserve = (!atDefault && r2.enabled) ? (ImGui::GetFrameHeight() + style.ItemSpacing.x) : 0.0f;
                    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - undoReserve);
                    bool changed = ImGui::SliderFloat("##r2WeaponMask", &r2.noWarpDistance, 0.0f, 200.0f,
                        r2.noWarpDistance < 0.5f ? TR("Off") : TR("%.0f units"));
                    DrawSettingsHelp(warpOff ? warpOff : TR("Raise this if your hands or weapon distort in first person."));
                    if (!atDefault && r2.enabled)
                    {
                        ImGui::SameLine();
                        if (UndoButton("##r2WeaponMaskDefault"))
                        {
                            r2.noWarpDistance = 85.0f;
                            changed = true;
                        }
                        if (ImGui::IsItemHovered())
                            ImGui::SetTooltip("%s", TR("Reset to 85 units."));
                    }
                    r2LiveChanged |= changed;
                    return changed;
                });
                SettingRow(TR("3rd person"), nullptr, false, !r2.enabled, [&] {
                    bool changed = ImGui::Checkbox("##r2ThirdPerson", &r2.allowThirdPerson);
                    DrawSettingsHelp(warpOff ? warpOff : TR("Your character may shift as you turn."));
                    ImGui::SameLine();
                    const bool atDefault = r2.thirdPersonLeadMs == 10;
                    const bool showUndo = r2.enabled && r2.allowThirdPerson && !atDefault;
                    const float undoReserve = showUndo ? (ImGui::GetFrameHeight() + style.ItemSpacing.x) : 0.0f;
                    ImGui::BeginDisabled(!r2.allowThirdPerson);
                    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - undoReserve);
                    changed |= ImGui::SliderInt("##r2ThirdPersonLead", &r2.thirdPersonLeadMs, 0, 40,
                        r2.thirdPersonLeadMs == 0 ? TR("Lead: unlimited") : TR("Lead %d ms (experimental)"));
                    ImGui::EndDisabled();
                    DrawSettingsHelp(warpOff ? warpOff : !r2.allowThirdPerson ? TR("Enable third person to adjust its lead.")
                        : TR("Lower this if your character shifts as you turn. Zero removes the limit."));
                    if (showUndo)
                    {
                        ImGui::SameLine();
                        if (UndoButton("##r2ThirdPersonLeadDefault"))
                        {
                            r2.thirdPersonLeadMs = 10;
                            changed = true;
                        }
                        if (ImGui::IsItemHovered())
                            ImGui::SetTooltip("%s", TR("Reset to 10 ms."));
                    }
                    r2LiveChanged |= changed;
                    return changed;
                });
                ImGui::EndTable();
            }

            if (r2.enabled && r2.backend == R2::BackendMode::NvidiaLatewarp && (!nvAvailable || nvRestart))
            {
                ImGui::PushStyleColor(ImGuiCol_Text, kOchre);
                ImGui::TextWrapped("%s", nvRestart ? nvHelp : TR("NVIDIA Reflex 2 is unavailable. Select TRP instead."));
                ImGui::PopStyleColor();
            }

            if (r2LiveChanged)
            {
                auto live = r2;
                live.testYawDegrees = reflex2TestYaw_;
                live.testPitchDegrees = reflex2TestPitch_;
                live.debugView = reflex2DebugView_;
                ConfigureReflex2Live(live);
                r2.testYawDegrees = 0.0f;
                r2.testPitchDegrees = 0.0f;
                r2.debugView = false;
            }
        }

        // XeFG & driver pacing settings, compact at the bottom (visible and greyed when inactive).
        DrawSettingsHeading(TR("XeFG & pacing"));
        if (BeginSettingRows("fgXeFG", label))
        {
            const char* xefgOnly = TR("Select Intel XeFG to use this option.");
            SettingRow(TR("Scene change"), nullptr, false, !editIntel, [&] {
                auto& sceneChange = draft.xefgSceneChangeThreshold;
                const bool atDefault = sceneChange == TheosRenderPipeline::XeFGDefaultSceneChangeThreshold;
                const float undoReserve = (!atDefault && editIntel) ? (ImGui::GetFrameHeight() + style.ItemSpacing.x) : 0.0f;
                ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - undoReserve);
                bool changed = ImGui::SliderFloat("##sceneChange", &sceneChange, 0.0f, 1.0f, "%.2f");
                sceneChange = TheosRenderPipeline::SanitizeXeFGSceneChange(sceneChange);
                DrawSettingsHelp(!editIntel ? xefgOnly
                    : TR("Raise this to reduce smearing on cuts. XeFG may generate fewer frames during turns."));
                if (!atDefault && editIntel)
                {
                    ImGui::SameLine();
                    if (UndoButton("##sceneDefault"))
                    {
                        sceneChange = TheosRenderPipeline::XeFGDefaultSceneChangeThreshold;
                        changed = true;
                    }
                    if (ImGui::IsItemHovered())
                        ImGui::SetTooltip("%s", TR("Reset to 0.70."));
                }
                return changed;
            });
            const auto multiplier = request.generatedFrames + 1;
            const char* evenReason = !editIntel ? xefgOnly
                : !view.xefgUnlockAvailable ? TR("Universal only.")
                : !draft.xefgTensorCores ? TR("Enable Tensor model first.")
                : multiplier != 3 && multiplier != 4 ? TR("Choose x3 or x4.")
                : draft.vsync == SD::VSyncMode::Off ? TR("Set VSync to On or Auto.")
                : nullptr;
            SettingRow(TR("XeFG options"), nullptr, false, !editIntel, [&] {
                bool changed = false;
                Flow opts;
                changed |= opts.Checkbox(TR("Frame time"), &draft.xefgFrameTime);
                DrawSettingsHelp(!editIntel ? xefgOnly
                    : TR("Lets XeFG use measured frame times to pace frames."));
                ImGui::BeginDisabled(!view.xefgUnlockAvailable);
                changed |= opts.Checkbox(TR("Tensor model"), &draft.xefgTensorCores);
                ImGui::EndDisabled();
                DrawSettingsHelp(!editIntel ? xefgOnly
                    : !view.xefgUnlockAvailable ? TR("Universal only.")
                    : NoTensorCores(view) ? TR("This GPU runs the model with shaders. Switching briefly pauses XeFG.")
                    : TR("Uses NVIDIA Tensor Cores when available. Switching briefly pauses XeFG."));
                ImGui::BeginDisabled(evenReason != nullptr);
                changed |= opts.Checkbox(TR("Even pacing"), &draft.xefgEvenPacing);
                ImGui::EndDisabled();
                const auto* inactive = draft.xefgEvenPacing && !evenReason ? view.xefgEvenPacingInactive : nullptr;
                DrawSettingsHelp(evenReason ? evenReason
                    : TR("Spaces generated frames evenly with VSync. Can lower base FPS."));
                if (inactive)
                {
                    opts.Text(TRF("inactive | {}", TR(inactive)).c_str());
                }
                return changed;
            });
            const auto& pacing = view.xefg.pacing;
            const bool xefgMeteringReady = view.xefgTensorRequested && (pacing.flags & TheosRenderPipeline::XeFGPacing::Installed);
            const bool meteringProvider = editIntel || editANR;
            const bool vsyncOn = draft.vsync == SD::VSyncMode::On;
            SettingRow(TR("Flip metering"), nullptr, false, !meteringProvider || vsyncOn, [&] {
                const bool changed = ImGui::Checkbox("##metering", &draft.flipMetering);
                DrawSettingsHelp(!meteringProvider ? TR("DLSS-G handles its own frame pacing.")
                    : vsyncOn ? TR("Set VSync to Off or Auto.")
                    : editIntel && !draft.xefgTensorCores ? TR("Enable Tensor model first.")
                    : TR("Lets the NVIDIA driver pace frames when available."));
                ImGui::SameLine();
                ImGui::AlignTextToFramePadding();
                const char* statusText = TR("NVIDIA driver pacing");
                if (editANR && anr) {
                    statusText = (view.anrFlipUnsafe || view.anrFlipRefused || !view.anrFlipAdmitted) ? TR("driver unavailable")
                        : view.anrFlipMetered ? TR("driver active") : TR("driver idle");
                } else if (editIntel && xefgMeteringReady) {
                    statusText = (pacing.flags & TheosRenderPipeline::XeFGPacing::Unavailable) ? TR("driver unavailable")
                        : (pacing.flags & TheosRenderPipeline::XeFGPacing::Metered) ? TR("driver active") : TR("driver idle");
                } else if (editANR && !anr) {
                    statusText = TR("needs ANR running");
                } else if (editIntel && !draft.xefgTensorCores) {
                    statusText = TR("needs Tensor model");
                }
                ImGui::TextDisabled("%s", statusText);
                return changed;
            });
            ImGui::EndTable();
        }
        ImGui::EndDisabled();

        EndSettingsColumns();
        ImGui::EndTabItem();
    }
}
