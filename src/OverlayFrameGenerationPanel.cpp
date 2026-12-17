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
            DrawSettingsHelp(TR("What the game asked for, and what the presenter requested for presentation."));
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
            : !sourceState.uiRecompositionRequested ? TR("Interpolated with the scene")
            : !frameGenerationRuntimeActive ? TR("Recompose requested")
            : sourceState.options.enableUserInterfaceRecomposition == sl::eTrue ? TR("Recomposed by DLSS-G")
                                                                                  : TR("Waiting for HUD-less and UI layers"));
        if (view.reflex2.enabled || settingsDraft.sourceDLSSG.reflex2.enabled)
        {
            DrawSettingsValue(TR("Frame Warp"), view.reflex2.activeLastFrame
                ? TheosRenderPipeline::Reflex2::BackendModeName(view.reflex2.activeBackend)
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
                view.anrFlipUnsafe ? TR("ANR driver metering state uncertain; restart required.")
                : unavailable ? TR("NVIDIA flip metering is unavailable on this GPU or driver; using software pacing.")
                : !view.anrFlipMetering ? TR("NVIDIA flip metering is turned off; using software pacing.")
                : view.anrFlipMetered ? TR("NVIDIA flip metering is active.")
                : (view.anrFlipConfigured && (view.anrFlipFeedback & 1u)) ? TR("Windowed mode without Independent Flip; using software pacing.")
                : TR("NVIDIA flip metering is waiting for VSync Off/Auto and generated frames."));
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
                    DrawSettingsHelp(view.xefgPacingStatus.c_str());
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
        if (showDeveloperControls && ImGui::CollapsingHeader(TRID("Frame Warp (Lab)").c_str()))
        {
            namespace R2 = TheosRenderPipeline::Reflex2;
            auto& r2 = settingsDraft.sourceDLSSG.reflex2;
            const auto& st = view.reflex2;
            const float labLabel = LabelWidth({TR("Warp strength"), TR("Native max angle"), TR("Test yaw / pitch"), TR("Mask / delay")});
            if (BeginSettingRows("fgReflex2Lab", labLabel))
            {
                SettingRow(TR("Warp strength"), nullptr, false, false, [&] {
                    const bool changed = ImGui::SliderFloat("##r2LabStr", &r2.strength, 0.0f, 2.0f, "%.2f");
                    DrawSettingsHelp(TR("Scales the late mouse reprojection angle. 1.00 matches 1:1 mouse movement."));
                    r2LiveChanged |= changed;
                    return changed;
                });
                SettingRow(TR("Native max angle"), nullptr, false, false, [&] {
                    const float half = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
                    ImGui::SetNextItemWidth(half);
                    bool changed = ImGui::SliderFloat("##r2LabNativeAng", &r2.maxWarpDegrees, 1.0f, 25.0f, TR("%.1f deg"));
                    DrawSettingsHelp(TR("Native (FG off) max warp angle per flip."));
                    ImGui::SameLine();
                    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
                    changed |= ImGui::SliderFloat("##r2LabFgAng", &r2.fgMaxWarpDegrees, 0.5f, 25.0f, TR("FG %.1f deg"));
                    DrawSettingsHelp(TR("Frame-generation max warp angle per flip."));
                    r2LiveChanged |= changed;
                    return changed;
                });
                SettingRow(TR("Mask / delay"), nullptr, false, false, [&] {
                    const float half = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
                    ImGui::SetNextItemWidth(half);
                    bool changed = ImGui::SliderInt("##r2LabMargin", &r2.maskMarginPx, 0, 8, TR("%d px margin"));
                    DrawSettingsHelp(TR("Expands the held 1st-person weapon and 3rd-person player mask in render pixels (default 3 px) to catch DLSS edges, hair, and weapon glows."));
                    ImGui::SameLine();
                    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
                    changed |= ImGui::SliderInt("##r2LabDelay", &r2.inputDelayMs, 0, 40, TR("%d ms delay"));
                    DrawSettingsHelp(TR("Samples a slightly older mouse report to shrink uncovered screen borders on lower base FPS or wide displays."));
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
            DrawSettingsHelp(TR("Reprojects real frames and a rolling unoccluded background cache to fill uncovered screen edges and disocclusion holes behind weapons or the 3rd-person player."));
            ImGui::BeginDisabled(!st.nvidiaRuntimeFound || r2.backend == R2::BackendMode::BuiltinShader);
            if (labFlags.Checkbox(TR("Smooth edges"), &r2.edgeBlend)) { r2LiveChanged = true; }
            DrawSettingsHelp(TR("NVIDIA Reflex 2 only. Blurs uncovered screen edges when neither real frame covers them."));
            if (labFlags.Checkbox(TR("MatrixBuffer"), &r2.useMatrixBuffer)) { r2LiveChanged = true; }
            DrawSettingsHelp(TR("NVIDIA Reflex 2 only. Uploads warp matrices through a GPU buffer."));
            if (labFlags.Checkbox(TR("Debug tint"), &reflex2DebugView_)) { r2LiveChanged = true; }
            DrawSettingsHelp(TR("NVIDIA Reflex 2 only. Green marks the mask, blue and cyan mark frame fills, orange marks unfilled edges and magenta marks the HUD."));
            ImGui::EndDisabled();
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
                DrawSettingsHelp(TR("Takes effect immediately. Save as default to keep this choice for the next launch."));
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
                        if (!view.pascalSwitchLocked.empty() && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
                            ImGui::SetTooltip("%s", TR(view.pascalSwitchLocked.c_str()));
                        else if (i == 1 && !view.pascalXeFGUnavailable.empty() && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
                            ImGui::SetTooltip("%s", TR(view.pascalXeFGUnavailable.c_str()));
                        else if (i == 0 && !nvidiaSelectable && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
                            ImGui::SetTooltip("%s", !view.pascalSwitchUnavailable.empty() ? TR(view.pascalSwitchUnavailable.c_str()) : !view.nvidiaFeatures ? TR("Requires NVIDIA RTX hardware.") : TR("NVIDIA's runtime reports frame generation unavailable on this system."));
                        else if (i == 2 && !view.anrAvailable && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
                            ImGui::SetTooltip("%s", TR("Requires an ANR runtime DLL (nvngx_dlssg.dll) in SKSE\\Plugins\\TheosRenderPipeline\\ANR\\."));
                    }
                    ImGui::EndCombo();
                }
                DrawSettingsHelp(view.pascalSwitchSupport ? TR("Tested on a GTX 1070 Ti. Requires HAGS and NVIDIA R580 driver 582.78 or newer. Latency is unmeasured. VSync Off may tear.") : TR("Frame generation provider. NVIDIA DLSS-G requires NVIDIA RTX hardware; XeFG uses "
                                    "XeLL latency reduction. On NVIDIA cards XeFG costs noticeably more GPU time "
                                    "than DLSS-G; it is meant for other GPUs."));
                ImGui::SameLine();
                ImGui::AlignTextToFramePadding();
                ImGui::TextColored(kOchre, "!");
                if (ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("%s", view.pascalSwitchSupport ?
                        TR("Apply switches provider after a completed world frame. Upscaling and NR keep their settings.") :
                        TR("Apply switches provider after a completed world frame, with a pause of "
                           "under a second. Upscaling and NR keep their settings."));
                }
                return changed;
            });

            // Multiplier: shared across all providers; unavailable counts are greyed with the reason.
            auto& requestedCount = request.generatedFrames;
            const unsigned listedMaximum = editIntel ? TheosRenderPipeline::XeFGMaxGeneratedFrames : 5u;
            std::string limitReason;
            if (editPascal) {
                limitReason = view.pascalMultiplierLimitReason.empty() ?
                    TRF("This GTX 10 DLSS-G configuration supports up to x{}.", usableMaximum + 1) :
                    TR(view.pascalMultiplierLimitReason.c_str());
            } else if (editIntel) {
                limitReason = !view.xefgUnlockAvailable ? std::string(TR("x3 to x6 need the Universal edition.")) :
                    usableMaximum <= 1 ? std::string(TR("x2 only: ")) + view.xefgUnlockStatus :
                    TRF("This XeFG presenter supports up to x{}.", usableMaximum + 1);
            } else {
                limitReason = TRF("This NVIDIA runtime supports up to x{}.", usableMaximum + 1);
            }
            const char* experimental = TR("Experimental: patches Intel's runtime in memory. The first Apply recreates the "
                                         "Intel presenter; later changes apply live.");
            const char* fixedHelp = editPascal ? TR("GTX 10 DLSS-G releases the generated frames in order, followed by the real frame.")
                : !editANR && !editIntel && !nvidiaReported ? TR("NVIDIA reports its supported multipliers once DLSS-G is running.")
                : editIntel ? TR("x2 is Intel's official mode; x3 to x6 are experimental.")
                : editANR ? TR("Applies after GPU retirement. Save as default keeps the multiplier.")
                : TR("Generated frames per rendered frame, plus one.");
            const auto option = [&](unsigned count) {
                if (editPascal && count > 3) return Segment{nullptr, false, TR("GTX 10 DLSS-G supports up to x4.")};
                const bool usable = count <= usableMaximum && count <= listedMaximum;
                return Segment{nullptr, usable, !usable ? limitReason.c_str() : editIntel && count > 1 ? experimental : fixedHelp};
            };
            SettingRow(TR("Multiplier"), nullptr, false, false, [&] {
                const bool dynamicDisabled = editPascal || editIntel || editANR || !supportsDynamic;
                const char* dynamicReason = editPascal ? TR("GTX 10 DLSS-G uses a fixed multiplier.")
                    : editIntel || editANR ? TR("NVIDIA only.")
                    : !nvidiaReported ? TR("Available once DLSS-G is running.")
                    : !supportsDynamic ? TR("Not supported by this NVIDIA runtime.")
                    : request.dynamic
                        ? (request.dynamicTargetFPS
                            ? TR("Click to edit the dynamic target FPS (0 = display refresh; explicit targets must exceed 60 FPS).")
                            : TR("Dynamic target: display refresh (0). Click to type a custom target FPS."))
                        : TR("NVIDIA chooses the multiplier to reach the target FPS (display refresh by default). Click again once selected to type a custom FPS.");

                auto* storage = ImGui::GetStateStorage();
                const ImGuiID editId = ImGui::GetID("##dynamicEdit");
                const ImGuiID draftId = ImGui::GetID("##dynamicDraft");
                const ImGuiID frameId = ImGui::GetID("##dynamicFrame");
                int& editing = *storage->GetIntRef(editId, 0);
                // Drop any abandoned edit when the row stopped drawing (tab change or menu closed).
                if (editing && storage->GetInt(frameId, -1) != ImGui::GetFrameCount() - 1) { editing = 0; }
                storage->SetInt(frameId, ImGui::GetFrameCount());

                const std::string dynamicLabel = request.dynamic && request.dynamicTargetFPS
                    ? TRF("Dynamic {}", request.dynamicTargetFPS)
                    : std::string(TR("Dynamic"));
                const bool wasDynamic = request.dynamic && !dynamicDisabled;
                int index = wasDynamic ? 5 : static_cast<int>(std::clamp(requestedCount, 1u, listedMaximum)) - 1;
                auto s2 = option(1), s3 = option(2), s4 = option(3), s5 = option(4), s6 = option(5);
                s2.label = "x2"; s3.label = "x3"; s4.label = "x4"; s5.label = "x5"; s6.label = "x6";
                Segment sDyn{dynamicLabel.c_str(), !dynamicDisabled, dynamicReason};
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
                if (layout.clicked == 5 && wasDynamic && !dynamicDisabled)
                {
                    editing = 1;
                    storage->SetInt(draftId, static_cast<int>(request.dynamicTargetFPS));
                }
                if (index != 5 || dynamicDisabled) { editing = 0; }
                if (editing)
                {
                    ImGui::SetCursorScreenPos(layout.lastMin);
                    ImGui::SetNextItemWidth(layout.lastMax.x - layout.lastMin.x);
                    if (editing == 1) { ImGui::SetKeyboardFocusHere(); editing = 2; }
                    int number = storage->GetInt(draftId, 0);
                    const ImVec4 selectedFill(0.23f, 0.18f, 0.08f, 1.0f);
                    ImGui::PushStyleColor(ImGuiCol_FrameBg, selectedFill);
                    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, selectedFill);
                    ImGui::PushStyleColor(ImGuiCol_FrameBgActive, selectedFill);
                    ImGui::PushStyleColor(ImGuiCol_Text, kAmber);
                    ImGui::InputInt("##dynamicTarget", &number, 0, 0, ImGuiInputTextFlags_AutoSelectAll | ImGuiInputTextFlags_CharsDecimal);
                    ImGui::PopStyleColor(4);
                    storage->SetInt(draftId, number);
                    DrawSettingsHelp(TR("Target FPS (0 = display refresh, or > 60). Press Enter or click away to set it."));
                    if (ImGui::IsItemDeactivated())
                    {
                        const auto value = static_cast<unsigned>(std::clamp(number, 0, 1000));
                        changed |= value != request.dynamicTargetFPS;
                        request.dynamicTargetFPS = value;
                        editing = 0;
                    }
                }
                return changed;
            });

            // HUD handling + world-attached floating icons on one row: XeFG uses A or B; Lite (C) is NVIDIA's.
            {
                const bool recomposeActive = editANR || editPascal || SD::UsesUIRecomposition(draft.preset);
                const char* worldIconsReason = view.communityShaders
                    ? TR("Not used with Community Shaders.")
                    : !recomposeActive
                    ? TR("Only used with HUD Recompose.")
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
                        int index = preset == SD::DlssgPreset::C ? 2 : preset == SD::DlssgPreset::B ? 1 : 0;
                        ImGui::SetNextItemWidth(hudWidth);
                        const bool hudChanged = Segmented("hud", index, {
                            {TR("Interpolate"), true, TR("Preset A: the HUD is interpolated with the scene.")},
                            {TR("Recompose"), true, TR("Preset B: the scene and HUD are generated separately for less HUD "
                                                   "ghosting in motion, at a small GPU and VRAM cost.")},
                            {TR("Lite"), !editIntel && !editANR, editIntel ? TR("NVIDIA only; on XeFG it runs as Interpolate.")
                                                           : TR("Preset C: NVIDIA's lighter Lite blending (DLSS-G 310.9.16 "
                                                                "or newer), without UI recomposition.")}});
                        if (hudChanged) { preset = index == 2 ? SD::DlssgPreset::C : index == 1 ? SD::DlssgPreset::B : SD::DlssgPreset::A; }
                        changed |= hudChanged;
                    }
                    ImGui::EndDisabled();
                    ImGui::SameLine();
                    ImGui::BeginDisabled(worldIconsReason != nullptr);
                    changed |= ImGui::Checkbox(iconsLabel, &draft.worldAttachedUI);
                    ImGui::EndDisabled();
                    DrawSettingsHelp(worldIconsReason ? worldIconsReason
                        : TR("Routes floating world-space icons (quest and status markers, BTPS, moreHUD 3D info, "
                             "Floating Damage) into the HUD-less scene with per-icon motion vectors so frame generation "
                             "moves them smoothly with the world while keeping static HUD crisp. Apply changes live; "
                             "Save as default keeps it."));
                    return changed;
                });
            }
            SettingRow(TR("Latency"), nullptr, false, editPascal || editIntel || editANR, [&] {
                if (editANR)
                {
                    int none = -1;
                    Segmented("anrPacing", none, {{TR("ANR async pacing"), false,
                        TR("ANR paces frames on its own presenting thread. Your Reflex choice is kept for NVIDIA.")}});
                    return false;
                }
                if (editPascal) { ImGui::TextDisabled("%s", TR("latency/Reflex unmeasured")); return false; }
                if (editIntel)
                {
                    int none = -1;
                    Segmented("xell", none, {{"XeLL (Intel)", false,  // not translated: product names
                        TR("XeFG uses XeLL latency reduction. Your Reflex choice is kept for NVIDIA.")}});
                    return false;
                }
                const sl::ReflexMode modes[]{sl::ReflexMode::eOff, sl::ReflexMode::eLowLatency, sl::ReflexMode::eLowLatencyWithBoost};
                int index = 0;
                for (int i = 0; i < 3; ++i) { if (draft.reflexMode == static_cast<int>(modes[i])) { index = i; } }
                const bool changed = Segmented("reflex", index, {
                    {TR("Off"), true, TR("NVIDIA Reflex off.")},
                    {TR("Low latency"), true, TR("NVIDIA Reflex low latency.")},
                    {TR("Boost"), true, TR("NVIDIA Reflex low latency with boost: keeps GPU clocks up for lower latency.")}});
                if (changed) { draft.reflexMode = static_cast<int>(modes[index]); }
                return changed;
            });
            SettingRow(TR("VSync"), nullptr, false, false, [&] {
                int index = std::clamp(static_cast<int>(draft.vsync), 0, 2);
                const bool changed = Segmented("vsync", index, {
                    {TR("Auto"), true, TR("Turns VSync off for available XeFG driver metering, and for NVIDIA frame generation when its runtime requires it. Otherwise follows the game.")},
                    {TR("Off"), true, TR("Requests immediate presentation.")},
                    {TR("On"), true, TR("Requests VSync. Prevents XeFG driver metering.")}});
                if (changed) { draft.vsync = static_cast<SD::VSyncMode>(index); }
                DrawSettingsHelp(TR("Apply changes the request live; Save as default keeps it. Other mods' frame "
                                    "limits still apply. DLSS-G manages its final output timing."));
                return changed;
            });
            SettingRow(TR("Frame limit"), nullptr, false, false, [&] {
                int mode = static_cast<int>(draft.frameLimit);
                const bool steadyAllowed = (!editIntel && !editANR) || view.steadyWithXeFG;
                ImGui::SetNextItemWidth(Px(200.0f));
                bool changed = Segmented("frameLimit", mode, {
                    {TRC("Off", "FrameLimit"), true, TR("No cap from TRP.")},
                    {TR("Fixed"), true, TR("Caps output at the FPS you set, including generated frames.")},
                    {TR("Steady"), steadyAllowed, steadyAllowed
                        ? TR("TRP measures recent frame times and caps rendered frames just below what the "
                             "slower frames manage, so frames arrive evenly. Average FPS drops a little; dips "
                             "and stutter go. Frame generation multiplies from there.")
                        : editANR ? TR("Off with ANR, which paces its own frames.")
                        : TR("Off with XeFG, which paces its own frames.")}});
                if (changed) {
                    draft.frameLimit = static_cast<SD::FrameLimitMode>(mode);
                    // Fixed needs a number to start from.
                    if (draft.frameLimit == SD::FrameLimitMode::Fixed && !draft.outputFPSLimit) { draft.outputFPSLimit = 120; }
                }
                DrawSettingsHelp(TR("Avoid stacking it with another limiter. Apply changes it live."));
                ImGui::SameLine();
                if (draft.frameLimit == SD::FrameLimitMode::Fixed) {
                    ImGui::SetNextItemWidth(Px(64.0f));
                    changed |= ImGui::InputInt("##limit", &draft.outputFPSLimit, 0, 0, ImGuiInputTextFlags_AutoSelectAll);
                    draft.outputFPSLimit = std::clamp(draft.outputFPSLimit, 1, 1000);
                    DrawSettingsHelp(TR("Output FPS, including generated frames."));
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
            ImGui::TextColored(kOchre, "%s", TR("Switching to NVIDIA needs a restart this session: NR started before "
                                         "NVIDIA's runtime. Save as default, then restart Skyrim."));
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
        DrawSettingsHeading(TR("Frame Warp (Experimental)"));
        {
            namespace R2 = TheosRenderPipeline::Reflex2;
            auto& r2 = draft.reflex2;
            const bool nvAvailable = view.nvidiaAdapter && view.reflex2.nvidiaRuntimeFound;
            const char* nvHelp = !view.nvidiaAdapter ? TR("NVIDIA Reflex 2 requires an NVIDIA GPU.")
                : !nvAvailable ? TR("NVIDIA Reflex 2 needs a compatible nvngx_latewarp.dll in SKSE\\Plugins\\TheosRenderPipeline\\Reflex2\\. TRP works without this file.")
                : TR("Use NVIDIA Reflex 2 with your installed nvngx_latewarp.dll. Works with frame generation on or off.");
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
                        } else { modeIdx = nvAvailable ? 1 : 2; }
                    }
                    const bool changed = Segmented("r2Mode", modeIdx, {
                        Segment{TR("Off"), true, TR("Disable Frame Warp. Your frame generation and latency settings stay unchanged.")},
                        Segment{TR("NVIDIA Reflex 2"), nvAvailable, nvHelp},
                        Segment{"TRP", true, TR("TRP uses the latest mouse input to adjust the view just before display. Works with frame generation on or off. No extra DLL required.")},
                    });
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
                    DrawSettingsHelp(TR("Maximum mouse latency taken back per frame in 1st person (default 20 ms). "
                                        "Lower values shrink uncovered screen edges during fast turns."));
                    ImGui::SameLine();
                    ImGui::SetNextItemWidth(avail - half - style.ItemSpacing.x);
                    changed |= ImGui::SliderFloat("##r2MaxAngle", &angle, withFg ? 0.5f : 1.0f, 25.0f, TR("Max %.1f deg"));
                    DrawSettingsHelp(withFg
                        ? TR("Caps the per-flip warp angle while frame generation is active (default 8.0 deg). Lower values trade flick responsiveness for tighter edges.")
                        : TR("Caps the per-flip warp angle when frame generation is off (default 12.0 deg) to limit edge disocclusion on fast flicks."));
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
                            ImGui::SetTooltip(withFg ? TR("Reset to defaults (20 ms, 8.0 deg).") : TR("Reset to defaults (20 ms, 12.0 deg)."));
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
                    DrawSettingsHelp(TR("Depth threshold (Skyrim units; default 85 ~ 1.2 m) keeping 1st-person arms, weapons, and wands unwarped. 0 turns it off."));
                    if (!atDefault && r2.enabled)
                    {
                        ImGui::SameLine();
                        if (UndoButton("##r2WeaponMaskDefault"))
                        {
                            r2.noWarpDistance = 85.0f;
                            changed = true;
                        }
                        if (ImGui::IsItemHovered())
                            ImGui::SetTooltip("%s", TR("Was 85 units. Click to reset."));
                    }
                    r2LiveChanged |= changed;
                    return changed;
                });
                SettingRow(TR("3rd person"), nullptr, false, !r2.enabled, [&] {
                    bool changed = ImGui::Checkbox("##r2ThirdPerson", &r2.allowThirdPerson);
                    DrawSettingsHelp(TR("Experimental: allow Frame Warp in 3rd-person camera (orbit parallax can shift around the character)."));
                    ImGui::SameLine();
                    const bool atDefault = r2.thirdPersonLeadMs == 10;
                    const bool showUndo = r2.enabled && r2.allowThirdPerson && !atDefault;
                    const float undoReserve = showUndo ? (ImGui::GetFrameHeight() + style.ItemSpacing.x) : 0.0f;
                    ImGui::BeginDisabled(!r2.allowThirdPerson);
                    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - undoReserve);
                    changed |= ImGui::SliderInt("##r2ThirdPersonLead", &r2.thirdPersonLeadMs, 0, 40,
                        r2.thirdPersonLeadMs == 0 ? TR("Lead: unlimited") : TR("Lead %d ms (experimental)"));
                    ImGui::EndDisabled();
                    DrawSettingsHelp(TR("Lead cap in 3rd person (default 10 ms) to balance responsiveness with orbit parallax around the player character."));
                    if (showUndo)
                    {
                        ImGui::SameLine();
                        if (UndoButton("##r2ThirdPersonLeadDefault"))
                        {
                            r2.thirdPersonLeadMs = 10;
                            changed = true;
                        }
                        if (ImGui::IsItemHovered())
                            ImGui::SetTooltip("%s", TR("Was 10 ms. Click to reset."));
                    }
                    r2LiveChanged |= changed;
                    return changed;
                });
                ImGui::EndTable();
            }

            if (r2.enabled && r2.backend == R2::BackendMode::NvidiaLatewarp && !nvAvailable)
            {
                ImGui::PushStyleColor(ImGuiCol_Text, kOchre);
                ImGui::TextWrapped("%s", TR("NVIDIA Reflex 2 is unavailable. Select TRP to use Frame Warp without the NVIDIA runtime."));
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
            const char* xefgOnly = TR("XeFG only. Choose Intel XeFG as the provider to use it.");
            SettingRow(TR("Scene change"), nullptr, false, !editIntel, [&] {
                auto& sceneChange = draft.xefgSceneChangeThreshold;
                const bool atDefault = sceneChange == TheosRenderPipeline::XeFGDefaultSceneChangeThreshold;
                const float undoReserve = (!atDefault && editIntel) ? (ImGui::GetFrameHeight() + style.ItemSpacing.x) : 0.0f;
                ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - undoReserve);
                bool changed = ImGui::SliderFloat("##sceneChange", &sceneChange, 0.0f, 1.0f, "%.2f");
                sceneChange = TheosRenderPipeline::SanitizeXeFGSceneChange(sceneChange);
                DrawSettingsHelp(!editIntel ? xefgOnly
                    : TR("How readily XeFG treats a sudden change, such as a camera cut or a fast turn, as a new "
                         "scene and shows the rendered frame instead of generating one. Higher avoids smeared "
                         "transitions but generates less in fast motion. Apply to compare live."));
                if (!atDefault && editIntel)
                {
                    ImGui::SameLine();
                    if (UndoButton("##sceneDefault"))
                    {
                        sceneChange = TheosRenderPipeline::XeFGDefaultSceneChangeThreshold;
                        changed = true;
                    }
                    if (ImGui::IsItemHovered())
                        ImGui::SetTooltip("%s", TR("Was 0.70 (Intel's default). Click to reset."));
                }
                return changed;
            });
            const auto multiplier = request.generatedFrames + 1;
            const char* evenReason = !editIntel ? xefgOnly
                : !view.xefgUnlockAvailable ? TR("Universal only.")
                : !draft.xefgTensorCores ? TR("Needs the Tensor model option.")
                : multiplier != 3 && multiplier != 4 ? TR("For x3 and x4.")
                : draft.vsync == SD::VSyncMode::Off ? TR("Needs VSync On or Auto. With VSync Off, XeFG already spaces frames evenly.")
                : nullptr;
            SettingRow(TR("XeFG options"), nullptr, false, !editIntel, [&] {
                bool changed = false;
                Flow opts;
                changed |= opts.Checkbox(TR("Frame time"), &draft.xefgFrameTime);
                DrawSettingsHelp(!editIntel ? xefgOnly
                    : TR("Gives Intel's frame pacing the measured frame time. On AMD and NVIDIA cards Intel uses "
                         "it to sanity-check pacing. Apply to compare live."));
                ImGui::BeginDisabled(!view.xefgUnlockAvailable);
                changed |= opts.Checkbox(TR("Tensor model"), &draft.xefgTensorCores);
                ImGui::EndDisabled();
                DrawSettingsHelp(!editIntel ? xefgOnly
                    : !view.xefgUnlockAvailable ? TR("Universal only.")
                    : NoTensorCores(view) ? TR("This GPU has no tensor cores, so the ported model runs as ordinary shaders: "
                                               "no tensor speed-up. Apply switches it, with a short pause while XeFG restarts.")
                    : TR("Experimental: uses the optional XeFG tensor helper on NVIDIA when its bundle is installed; otherwise "
                         "XeFG uses its normal path. Apply switches it, with a short pause while XeFG restarts."));
                ImGui::BeginDisabled(evenReason != nullptr);
                changed |= opts.Checkbox(TR("Even pacing"), &draft.xefgEvenPacing);
                ImGui::EndDisabled();
                const auto* inactive = draft.xefgEvenPacing && !evenReason ? view.xefgEvenPacingInactive : nullptr;
                DrawSettingsHelp(evenReason ? evenReason
                    : TR("Spaces x3/x4 generated frames evenly with VSync when NVIDIA flip metering is unavailable "
                         "(GTX 10, and windowed play on any card). Costs base frame rate: about 20-25% on a GTX 1070 Ti "
                         "at x3/x4 with NR. Apply restarts frame generation briefly."));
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
                DrawSettingsHelp(!meteringProvider ? TR("Used by XeFG (tensor model) and ANR; DLSS-G handles its own pacing.")
                    : vsyncOn ? TR("Unavailable while VSync is On.")
                    : TR("NVIDIA driver flip metering for XeFG (tensor model) and ANR. Apply changes live; "
                         "Save as default keeps it. Falls back to software pacing when unavailable."));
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
