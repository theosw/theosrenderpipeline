#include "FrameGen/NeuralRuntimeKernels.h"
#include "FrameGen/SourceDLSSGBackend.h"
#include "Localization.h"
#include "PluginPaths.h"
#include "OverlayUI.h"
#include "UserSettings.h"
#include "OverlayFrameView.h"
#include "RendererSettingsController.h"
#include "OverlayUIStyle.h"
#include "OverlayRenderTarget.h"
#include "WeatherAppearanceRuntime.h"

#include <imgui_internal.h>
#include <SimpleIni.h>

#include <PCH.h>

#include "RenderPipeline.h"
#include "FrameGen/SourceFrameGeneration.h"
#include "PerformanceTuning.h"
#include "VideoMemoryTelemetry.h"
#include "FrameGen/NvidiaHost.h"

#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>

using namespace TheosRenderPipeline::Overlay;

namespace
{
	void AllowSkyrimTextInput(RE::ControlMap* a_controlMap, bool a_allow)
	{
		// Use the verified engine implementation: textEntryCount is at +0x120
		// on 1.5.97/1.6.640 and +0x128 on 1.6.1170/1.7.104.
		using Func = decltype(&AllowSkyrimTextInput);
		static REL::Relocation<Func> func{ RELOCATION_ID(67252, 68552) };
		func(a_controlMap, a_allow);
	}

}

void OverlayUI::Init(IDXGISwapChain* a_swapChain, ID3D11Device* a_device, ID3D11DeviceContext* a_context)
{
	if (initialized) {
		return;
	}

	swapChain = a_swapChain;
	device = a_device;
	context = a_context;

	DXGI_SWAP_CHAIN_DESC desc{};
	if (FAILED(swapChain->GetDesc(&desc)) || !desc.OutputWindow) {
		logger::error("[Overlay] could not get swapchain output window");
		return;
	}
	hwnd = desc.OutputWindow;

	IMGUI_CHECKVERSION();
	ImGui::CreateContext();
	ImGuiIO& io = ImGui::GetIO();
	io.IniFilename = nullptr;  // no imgui.ini clutter in the game directory
    io.ConfigWindowsResizeFromEdges = true;
    CSimpleIniA menuIni;
    menuIni.SetUnicode();
    if (TheosRenderPipeline::UserSettings::Load(menuIni) >= 0)
        layout = LoadLayout(menuIni);
    // The dictionary has to be active before the atlas is built; otherwise the
    // first frames draw the new labels without their glyphs. RenderPipeline::
    // LoadINI already read the key, so this only keeps both copies in step.
    languageDraft = menuIni.GetValue("Overlay", "Language", "auto");
    RenderPipeline::GetSingleton()->mLanguage = languageDraft;
    ActivateLanguageFromSettings(languageDraft);
	// The first frame refits this to the output; DX11 builds the atlas lazily.
	ApplyRendererStyle(1.0f);
	BuildRendererFont(1.0f);
	ImGui_ImplWin32_Init(hwnd);
	ImGui_ImplDX11_Init(device, context);
	VideoMemoryTelemetry::GetSingleton()->Init(device);

	// Both input routes queue hotkeys; only Present changes ImGui or game controls.
	if (const auto error = hotkeys.Install(hwnd,
	        static_cast<UINT>(RenderPipeline::GetSingleton()->mToggleOverlayHotkey), WindowMessage)) {
		util::report_and_fail(std::format("Theo's Render Pipeline: window hotkey observer failed (Win32 {}).", error));  // not translated: a fatal error, read in the log
	}
	logger::info("[Overlay Input] window-message observer installed (thread={})", GetWindowThreadProcessId(hwnd, nullptr));

	LARGE_INTEGER freq{};
	::QueryPerformanceFrequency(&freq);
	qpcToMs = 1000.0 / static_cast<double>(freq.QuadPart);

	initialized = true;
	logger::info("[Overlay] initialized (hwnd={}, toggle hotkey vk=0x{:02X})", reinterpret_cast<void*>(hwnd), RenderPipeline::GetSingleton()->mToggleOverlayHotkey);
}

void OverlayUI::PollInput()
{
	// Mouse buttons and numeric editing retain their existing polling.
	ImGuiIO& io = ImGui::GetIO();
	static bool lastLeft = false;
	static bool lastRight = false;
	const auto foreground = ::GetForegroundWindow();
	const bool focused = visible && foreground && (foreground == hwnd || ::IsChild(hwnd, foreground));
	const bool left = focused && (::GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
	const bool right = focused && (::GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0;
	if (left != lastLeft) {
		io.AddMouseButtonEvent(0, left);
		lastLeft = left;
	}
	if (right != lastRight) {
		io.AddMouseButtonEvent(1, right);
		lastRight = right;
	}
	// Window messages carry the wheel while the menu's cursor is free; Skyrim's own
	// input events while DirectInput holds the mouse. Prefer the first so one notch
	// is never counted twice. Both are taken even when unfocused, so scrolling in
	// the game never reaches a later menu.
	const int windowWheel = hotkeys.TakeWheel(), gameWheel = pendingWheel.exchange(0);
	static bool loggedWindow = false, loggedGame = false;
	if (windowWheel && !loggedWindow) { loggedWindow = true; logger::info("[Overlay] mouse wheel arrives through window messages"); }
	if (gameWheel && !loggedGame) { loggedGame = true; logger::info("[Overlay] mouse wheel arrives through Skyrim input events"); }
	if (const int wheel = windowWheel ? windowWheel : gameWheel; focused && wheel) {
		io.AddMouseWheelEvent(0.0f, static_cast<float>(wheel));
	}
	TheosRenderPipeline::Overlay::NumericInput::Keys keys{};
	if (focused) {
		for (unsigned vk = VK_BACK; vk < keys.size(); ++vk) {
			keys[vk] = (::GetAsyncKeyState(static_cast<int>(vk)) & 0x8000) != 0;
		}
	}
	const bool capturingHotkey = hotkeys.IsCapturing();
	if (capturingHotkey) {
		// The key being picked must not type or edit.
		numericInput.Suspend(io, focused);
	} else {
		const auto keyboardLayout = ::GetKeyboardLayout(::GetWindowThreadProcessId(hwnd, nullptr));
		numericInput.Update(io, keys, focused, [&](unsigned vk, const auto& down, auto&& emit) {
			BYTE state[256]{};
			for (unsigned i = 0; i < 256; ++i) { state[i] = down[i] ? 0x80 : 0; }
			if (::GetKeyState(VK_CAPITAL) & 1) { state[VK_CAPITAL] |= 1; }
			wchar_t text[8]{};
			// Flag 4 leaves the thread's dead-key state untouched; dead keys type nothing.
			const int count = ::ToUnicodeEx(vk, ::MapVirtualKeyExW(vk, MAPVK_VK_TO_VSC, keyboardLayout), state, text, 8, 4, keyboardLayout);
			for (int i = 0; i < count; ++i) { emit(text[i]); }
		});
	}
	// Skyrim must not act on the key being picked, such as Tab or Escape.
	SetTextInputCapture(focused && (io.WantTextInput || capturingHotkey));
}

void OverlayUI::SetTextInputCapture(bool a_capture)
{
	if (textInputCaptured == a_capture) { return; }
	if (auto* controlMap = RE::ControlMap::GetSingleton()) {
		// Pair only the ownership acquired by this overlay. Other menus may own
		// independent claims on Skyrim's text-input counter.
		AllowSkyrimTextInput(controlMap, a_capture);
		logger::info("[Overlay Input] Skyrim native text capture {}",
			a_capture ? "acquired" : "released");
		textInputCaptured = a_capture;
	}
}

void OverlayUI::SetVisible(bool a_visible)
{
	visible = a_visible;
    if (visible && settingsDraft.valid) {
        RefreshNeuralRuntimeAvailability();
    }
	if (initialized) {
		auto& io = ImGui::GetIO();
		io.MouseDrawCursor = visible;
		if (!visible) {
			hotkeys.CancelCapture();
			menuKeyError.clear();
			dynamicTargetEdit_.Cancel();
			numericInput.Update(io, {}, false);
			// Hidden overlays do not run another ImGui frame, so a queued focus-loss
			// event would never clear the active InputInt. Reset it synchronously or
			// the next open can reacquire Skyrim text input before anything is focused.
			ImGui::ClearActiveID();
			ImGui::GetCurrentContext()->WantTextInputNextFrame = 0;
			io.ClearInputKeys();
			io.ClearEventsQueue();
			io.WantTextInput = false;
			SetTextInputCapture(false);
		}
	}

    UpdateControlCapture();
}

void OverlayUI::UpdateControlCapture()
{
    const bool wantsControls = visible || TheosRenderPipeline::ReShadeIntegration::Get().OverlayOpen();
	// Suppress game controls with paired ToggleControls calls and restore the
	// remembered state on close (pattern proven by the SKSE_Template_Forms
	// overlay; a bare ignoreKeyboardMouse write left input permanently dead).
	auto controlMap = RE::ControlMap::GetSingleton();
	if (!controlMap) {
		return;
	}

	if (wantsControls) {
		if (!controlsSuppressed) {
			fightingWasEnabled = controlMap->IsFightingControlsEnabled();
			lookingWasEnabled = controlMap->IsLookingControlsEnabled();
			// Updating stored controls preserves the previous CommonLib wrapper's
			// behavior. The engine owns the version-specific member offsets.
			controlMap->ToggleControls(RE::ControlMap::UEFlag::kFighting, false, true);
			controlMap->ToggleControls(RE::ControlMap::UEFlag::kLooking, false, true);
			controlsSuppressed = true;
		}
	} else if (controlsSuppressed) {
		controlMap->ToggleControls(RE::ControlMap::UEFlag::kFighting, fightingWasEnabled, true);
		controlMap->ToggleControls(RE::ControlMap::UEFlag::kLooking, lookingWasEnabled, true);
		controlsSuppressed = false;
	}
}

void OverlayUI::ApplyNeuralRenderingStateForSession(int state)
{
    auto result = TheosRenderPipeline::RendererSettingsController::Current().SetNeuralRenderingEnabled(state != 0);
    logger::info("[Overlay] NR shortcut requested={} applied={} error={} detail={}",
        state != 0, result.applied, result.error, result.message);
    actionMessage = std::move(result.message);
    actionMessageIsError = result.error;
    if (result.applied)
    {
        settingsDraft.sourceDLSSG.neuralEnabled = state != 0;
    }
}

LRESULT CALLBACK OverlayUI::WindowMessage(int code, WPARAM wParam, LPARAM lParam)
{
	return GetSingleton()->hotkeys.ForwardMessage(code, wParam, lParam);
}

void OverlayUI::HandleHotkey()
{
	const auto capture = hotkeys.TakeCapture();
	if (capture.status != CaptureStatus::Idle && capture.status != CaptureStatus::Waiting) {
		// Capture can finish between two Presents; keep the selected key from
		// typing into a field if it is still held when editing resumes.
		numericInput.Release(ImGui::GetIO());
		if (capture.status == CaptureStatus::Accepted &&
			ReservedForNRHotkeys(capture.key, RenderPipeline::GetSingleton()->mEnableNRHotkeys)) {
			menuKeyError = TR("[ and ] are NR shortcuts while EnableNRHotkeys is on. Choose another key.");
		} else if (capture.status == CaptureStatus::Accepted) {
			settingsDraft.menuHotkey = static_cast<int>(capture.key);
			menuKeyError.clear();
		} else if (capture.status == CaptureStatus::Rejected) {
			menuKeyError = TR("That key cannot open the menu. Choose another key.");
		} else {
			menuKeyError.clear();
		}
	}
	const auto toggleKey = static_cast<UINT>(RenderPipeline::GetSingleton()->mToggleOverlayHotkey);
	for (const auto key : hotkeys.TakePending()) {
		const auto actions = ActionsForHotkey(key, toggleKey, visible && ImGui::GetIO().WantTextInput,
            RenderPipeline::GetSingleton()->mEnableNRHotkeys);
		if (actions.neuralState >= 0) { ApplyNeuralRenderingStateForSession(actions.neuralState); }
		if (actions.toggle) {
			SetVisible(!visible);
			logger::info("[Overlay] hotkey vk=0x{:02X} {}", key, visible ? "opened" : "closed");
		}
	}
}

void OverlayUI::UpdateFrameStats()
{
	// Present stops while the game is loading, paused behind another window, or
	// held for a screenshot. Those wall-clock gaps are not rendered frame time
	// and must not contaminate the rolling graph or one-second FPS windows.
	static constexpr double kFrameTimelineDiscontinuityMs = 250.0;

	LARGE_INTEGER now{};
	::QueryPerformanceCounter(&now);
	++presentedFrameCount;
	const auto upscaler = RenderPipeline::GetSingleton();
	bool timelineDiscontinuity = false;

	if (lastFrameQpc != 0) {
		const auto dtMs = static_cast<float>((now.QuadPart - lastFrameQpc) * qpcToMs);
		if (dtMs > 0.0f && dtMs <= kFrameTimelineDiscontinuityMs) {
			frameTimesMs[frameTimeIndex] = dtMs;
			frameTimeIndex = (frameTimeIndex + 1) % kFrameHistory;
			frameTimeCount = frameTimeCount < kFrameHistory ? frameTimeCount + 1 : kFrameHistory;
			PerformanceTuning::GetSingleton()->RecordGameFrameCadenceMs(dtMs);
		} else {
			timelineDiscontinuity = true;
		}
	}
	lastFrameQpc = now.QuadPart;

	// Refresh the rendered/presented FPS split once per second.
	if (fpsWindowStartQpc == 0 || timelineDiscontinuity) {
		presentedFps = renderedFps = 0.0f;
		fpsWindowStartQpc = now.QuadPart;
		fpsWindowPresentedStart = presentedFrameCount;
		fpsWindowRenderedStart = upscaler->mRenderedFrameCount;
	} else {
		const auto windowMs = (now.QuadPart - fpsWindowStartQpc) * qpcToMs;
		if (windowMs >= 1000.0) {
			presentedFps = static_cast<float>((presentedFrameCount - fpsWindowPresentedStart) * 1000.0 / windowMs);
			renderedFps = static_cast<float>((upscaler->mRenderedFrameCount - fpsWindowRenderedStart) * 1000.0 / windowMs);
			fpsWindowStartQpc = now.QuadPart;
			fpsWindowPresentedStart = presentedFrameCount;
			fpsWindowRenderedStart = upscaler->mRenderedFrameCount;
		}
	}

	// DLSS-G output is downstream of the game-facing Present. Read the source
	// session's accumulated runtime deltas. Do not call slDLSSGGetState
	// again from the menu because it consumes the delta.
	TheosRenderPipeline::Telemetry::OutputCounter output{};

		if (NvidiaHost::GetSingleton()->StartupConfigured()) {
			const auto& source = TheosRenderPipeline::SourceDLSSG::Backend::Get();
			const auto& session = source.Snapshot();
			if (source.UsesANR()) {
				const auto anr = source.ANRSnapshot();
				output = { TheosRenderPipeline::Telemetry::OutputSource::ANR, source.ANREpoch(),
					anr.presentedBatches, anr.presentedOutputs,
					source.Ready() && SUCCEEDED(anr.fault) && anr.presentedBatches > 0 };
			} else if (source.Provider() == TheosRenderPipeline::FrameGenerationProvider::XeFG) {
				const auto& intel = source.XeFGState();
				output = {TheosRenderPipeline::Telemetry::OutputSource::XeFG, intel.epoch, intel.presents,
					intel.totalOutputs, source.Ready() && intel.presents > 0};
			} else {
			output = { TheosRenderPipeline::Telemetry::OutputSource::Streamline,
				session.presentationEpoch, session.stateQueries, session.runtimePresentedFrames,
				source.Ready() && session.stateQueries > 0 &&
					session.stage != TheosRenderPipeline::SourceDLSSG::SessionStage::Stopped &&
					session.stage != TheosRenderPipeline::SourceDLSSG::SessionStage::Faulted &&
					session.state.status == sl::DLSSGStatus::eOk };
			}
		}

	outputRate.Update(now.QuadPart * qpcToMs, output, timelineDiscontinuity);
}

void OverlayUI::RefreshNeuralRuntimeAvailability()
{
#if !defined(TRP_NO_NEURAL_RENDERING)
    // Refresh on menu open/settings actions, not on every rendered frame.
    const auto& settings = SourceFrameGeneration::GetSingleton()->settings;
    nrRuntimePresent = TheosRenderPipeline::SourceDLSSG::NeuralRuntimePresent(
        TheosRenderPipeline::SourceDLSSG::ResolveNeuralRuntimeSetting(settings.configuredRuntimePaths.neural,
            TheosRenderPipeline::PluginPaths::Directory(),
            TheosRenderPipeline::SourceDLSSG::Backend::Get().NeuralComputeCapability(),
            TheosRenderPipeline::NeuralRendering::RuntimeKernelsSupported()));
#endif
}

void OverlayUI::CaptureSettingsDraft()
{
    dynamicTargetEdit_.Cancel();
    hotkeys.CancelCapture();
    menuKeyError.clear();
    RefreshNeuralRuntimeAvailability();
    settingsDraft = TheosRenderPipeline::RendererSettingsController::Current().Capture(nrRuntimePresent);
    // The language applies the moment it is picked; the draft only mirrors it so
    // a reload shows the active value.
    languageDraft = RenderPipeline::GetSingleton()->mLanguage;
}

int OverlayUI::CountStagedChanges() const
{
    return TheosRenderPipeline::RendererSettingsController::Current().CountChanges(settingsDraft, nrRuntimePresent);
}

void OverlayUI::ApplySettingsDraft(bool save)
{
    if (!settingsDraft.valid || hotkeys.IsCapturing())
    {
        return;
    }
    auto result = TheosRenderPipeline::RendererSettingsController::Current().Apply(
        settingsDraft, save, save ? &layout : nullptr);
    actionMessage = std::move(result.message);
    actionMessageIsError = result.error;
    if (result.applied)
    {
        hotkeys.SetToggleKey(static_cast<UINT>(RenderPipeline::GetSingleton()->mToggleOverlayHotkey));
        CaptureSettingsDraft();
    }
}

void OverlayUI::RequestFrameGeneration(bool enabled)
{
    SourceFrameGeneration::GetSingleton()->RequestRuntimeInterpolation(enabled);
}

void OverlayUI::ConfigureBottledMotionLive(bool enabled)
{
    NvidiaHost::GetSingleton()->CommunityFrame().RequestBottledMotion(enabled);
}

void OverlayUI::ConfigureReflex2Live(const TheosRenderPipeline::Reflex2::Settings& settings)
{
    TheosRenderPipeline::SourceDLSSG::Backend::Get().ConfigureReflex2(settings);
}

void OverlayUI::ResetReflex2Calibration()
{
    TheosRenderPipeline::SourceDLSSG::Backend::Get().ResetReflex2Calibration();
}

void OverlayUI::RefreshReflex2Probe()
{
    TheosRenderPipeline::SourceDLSSG::Backend::Get().RefreshReflex2Probe();
}

void OverlayUI::SetNeuralCompare(TheosRenderPipeline::NeuralRendering::CompareSettings compare)
{
    TheosRenderPipeline::SourceDLSSG::Backend::Get().ConfigureNeuralCompare(compare);
}

void OverlayUI::PausePresets(bool paused)
{
    TheosRenderPipeline::Appearance::Runtime::Get().Pause(paused);
}

void OverlayUI::RefreshWeatherList()
{
    SKSE::GetTaskInterface()->AddTask([] { TheosRenderPipeline::Appearance::Runtime::Get().CaptureCatalogue(); });
}

void OverlayUI::ResetSessionFallbacks()
{
    PerformanceTuning::GetSingleton()->ResetSessionFallbacks();
}

void OverlayUI::ClearTimingWindow()
{
    PerformanceTuning::GetSingleton()->ResetTimingWindow();
}

void OverlayUI::SetLanguage(std::string_view a_language)
{
    RenderPipeline::GetSingleton()->mLanguage = a_language;
}

void OverlayUI::UpdateUIScale()
{
    const auto displaySize = ImGui::GetIO().DisplaySize;
    const float scale = ResolveUIScale(layout.uiScale, displaySize.x, displaySize.y);
    if (std::abs(scale - UIScale()) < 0.001f)
        return;
    ApplyRendererStyle(scale);
    const bool embedded = BuildRendererFont(scale);
    // Recreate the font texture before NewFrame; draw data never spans the rebuild.
    ImGui_ImplDX11_InvalidateDeviceObjects();
    const bool created = ImGui_ImplDX11_CreateDeviceObjects();
    layoutPending = true;
    logger::info("[Overlay] UI scale {:.2f} ({}) for {}x{} font={} texture={}", scale,
        layout.uiScale > 0 ? "manual" : "automatic", displaySize.x, displaySize.y,
        embedded ? "embedded" : "fallback", created ? "ready" : "failed");
}

void OverlayUI::RebuildFonts()
{
    const float scale = UIScale() > 0.0f ? UIScale() : 1.0f;
    ApplyRendererStyle(scale);
    const bool embedded = BuildRendererFont(scale);
    // Same sequence as a zoom change, minus the layout refit.
    ImGui_ImplDX11_InvalidateDeviceObjects();
    const bool created = ImGui_ImplDX11_CreateDeviceObjects();
    logger::info("[Overlay] fonts rebuilt for '{}' font={} texture={}", TheosRenderPipeline::Localization::ActiveName(),
        embedded ? "embedded" : "fallback", created ? "ready" : "failed");
}

void OverlayUI::OnPresent(ID3D11Texture2D* producerUI)
{
    auto* gameUI = RE::UI::GetSingleton();
    if (!gameUI || gameUI->IsMenuOpen(RE::MainMenu::MENU_NAME) || gameUI->IsMenuOpen(RE::LoadingMenu::MENU_NAME)) {
        TheosRenderPipeline::Appearance::Runtime::Get().Invalidate();
    }
	if (!initialized) {
		return;
	}

	UpdateFrameStats();
    auto* host = NvidiaHost::GetSingleton();
    if (host->ProxyActive() && host->UpscalerReady()) {
        ID3D11Texture2D* target = producerUI;
        if (!target && host->NativePresentReady()) {
            target = host->NativeUIDrawnThisFrame() ? host->NativeUIRenderTexture() : host->NativePresentationTexture();
        }
        if (target) {
            auto& effects = TheosRenderPipeline::ReShadeIntegration::Get();
            auto* scene = host->NativePresentationTexture();
            if (!scene) { scene = target; }
            const auto result = effects.FinishUI(target, scene, scene != target);
            if (FAILED(result) && (effects.Snapshot().failures <= 3 || host->PresentCount() % 600 == 0)) {
                logger::warn("[ReShade] {} (0x{:08X})", effects.Status(), static_cast<unsigned>(result));
            }
        }
    }
	HandleHotkey();
    UpdateControlCapture();

	if (!visible) {
		return;
	}

	ImGui_ImplDX11_NewFrame();
	ImGui_ImplWin32_NewFrame();
	PollInput();
	auto* nvidiaHost = NvidiaHost::GetSingleton();
	if (nvidiaHost->ProxyActive()) {
		// Source Present preparation also provides a native target on frames
		// without a world/Mist UI handoff. Legacy fallback keeps its old extent.
		const bool nativeUI = producerUI || ((nvidiaHost->NativePresentReady() || nvidiaHost->NativeUIPassActive()) && nvidiaHost->NativePresentationTexture());
		ImGui::GetIO().DisplaySize = ImVec2(
			static_cast<float>(nativeUI ? nvidiaHost->OutputWidth() : nvidiaHost->RenderWidth()),
			static_cast<float>(nativeUI ? nvidiaHost->OutputHeight() : nvidiaHost->RenderHeight()));
	}
	UpdateUIScale();
	// A language switch cannot rebuild the atlas inside a frame, so the rebuild
	// waits here, before the frame that would draw the new labels.
	if (fontRebuildPending) {
		fontRebuildPending = false;
		RebuildFonts();
	}
	ImGui::NewFrame();

	menuKeyControlDrawn = false;
	BuildUI();
	if (!menuKeyControlDrawn) { hotkeys.CancelCapture(); }

	ImGui::Render();
	ID3D11RenderTargetView* overlayTarget = nullptr;
	ID3D11Texture2D* finalFrame = nullptr;
	Microsoft::WRL::ComPtr<ID3D11Texture2D> fallbackBuffer;
	if (producerUI) {
		finalFrame = producerUI;
	} else if (nvidiaHost->ProxyActive()) {
		finalFrame = nvidiaHost->NativeUIPassActive() ?
			nvidiaHost->NativeUIRenderTexture() : nvidiaHost->GameFacingTexture();
		if (nvidiaHost->NativePresentReady()) {
			finalFrame = nvidiaHost->NativeUIDrawnThisFrame() ? nvidiaHost->NativeUIRenderTexture() : nvidiaHost->NativePresentationTexture();
		}
		if (!finalFrame) {
			static std::atomic_bool loggedUnavailable{ false };
			if (!loggedUnavailable.exchange(true)) {
				logger::error("[Overlay] NVIDIA host render target is unavailable");
			}
			return;
		}
		if (nvidiaHost->NativePresentReady()) {
			// Borrow the host's view. Retaining an inner swapchain buffer here
			// would prevent resize when this overlay is subsequently hidden.
			overlayTarget = nvidiaHost->NativeUIDrawnThisFrame() ? nvidiaHost->NativeUIRenderRTV() : nvidiaHost->NativePresentationRTV();
		}
	} else {
		const auto result = swapChain->GetBuffer(0, IID_PPV_ARGS(&fallbackBuffer));
		if (FAILED(result)) {
			logger::error("[Overlay] backbuffer unavailable hr=0x{:08X}", static_cast<std::uint32_t>(result));
			return;
		}
		finalFrame = fallbackBuffer.Get();
	}
	const auto result = DrawWithRenderTarget(device, finalFrame, overlayTarget, [&](ID3D11RenderTargetView* target) {
		context->OMSetRenderTargets(1, &target, nullptr);
		ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
	});
	if (FAILED(result)) {
		logger::error("[Overlay] render target view creation failed hr=0x{:08X}", static_cast<std::uint32_t>(result));
	}
}
