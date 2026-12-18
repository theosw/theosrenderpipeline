#pragma once
#include "NeuralBackend.h"

#include <algorithm>
#include <string>
#include <string_view>

#include "NeuralRenderingPassSettings.h"
#include "NeuralRenderingReconstruction.h"
#include "NeuralCombatPolicy.h"
#include "NeuralObjectMask.h"
#include "SourceDLSSGGeneration.h"
#include "HDROutput.h"
#include "FrameGenerationProvider.h"
#include "XeFGOptions.h"
#include "PresentationVSync.h"
#include "DlssgPreset.h"
#include "SteadyPacing.h"
#include "NeuralRuntimeFiles.h"
#include "CommunityLensMode.h"

namespace TheosRenderPipeline::SourceDLSSG
{
	// Live runtime preferences. Presenter changes commit after Present. The NR
	// runtime file is chosen here; the Streamline directory remains startup-owned.
	struct Preferences
	{
		FrameGenerationProvider provider{FrameGenerationProvider::NVIDIA};
		VSyncMode vsync{VSyncMode::Auto};
		// NVIDIA driver flip metering (used by XeFG tensor model and ANR). Live; saved.
		bool flipMetering{ true };
		XeFGOptions xefg{};
		int reflexMode{ 1 };
		int outputFPSLimit{ 0 };
		FrameLimitMode frameLimit{ FrameLimitMode::Off };
		// NVIDIA's Frame Generation preset: B recomposes the UI (also XeFG's
		// UI layer), C uses DLSS-G 310.9.16+ Lite blending. Live; recreates DLSS-G.
		DlssgPreset preset{ DlssgPreset::B };
		// Give Intel XeFG the measured application frame time; on non-Intel GPUs
		// its software pacing uses this as a sanity check. Live toggle.
		bool xefgFrameTime{ true };
		// Optional private Universal backend; runtime selection needs a restart.
		bool xefgTensorCores{ false };
		// Experimental: run the XeFG presenter slot on AMD FSR frame generation
		// (FidelityFX SDK 2.4 frame-generation swapchain) instead of Intel XeFG. Restart.
		bool xefgUseAMD{ false };
		// AMD frame generation tuning (XeFGUseAMD only). Restart to apply.
		// Async: generation on AMD's async compute queue. Pacing: FfxApiSwapchainFramePacingTuning.
		// Defaults are the values measured best on RDNA4 under Proton.
		bool xefgAMDAsync{ true };
		bool xefgAMDHybridSpin{ true };
		bool xefgAMDWaitOnFence{ true };
		float xefgAMDSafetyMarginMs{ 0.5f };
		float xefgAMDVarianceFactor{ 0.1f };
		// Detailed [FSRFG] log: hitch dumps and a summary every 600 presents.
		bool xefgAMDDiagnostics{ false };
		// XeFG x3/x4 with VSync: space generated frames evenly in software when
		// NVIDIA flip metering is unavailable. Costs base FPS; recreates XeFG.
		bool xefgEvenPacing{ false };
		// Lab: AMD's own FSR watermark (MLSR-WATERMARK), to confirm which FSR runs. Restart.
		bool fsrWatermark{ false };
		// Lab: where Bottled Shaders' Camera FX lens overlay goes for frame generation. Live.
		CommunityLensMode communityLens{ CommunityLensMode::WithHUD };
		// Route world-attached floating icons (quest/status markers, BTPS, moreHUD 3D info,
		// Floating Damage) into HUD-less with per-icon motion vectors when UI recomposition is active.
		bool worldAttachedUI{ false };
		// Intel XeFG scene-change sensitivity, 0-1. Live.
		float xefgSceneChangeThreshold{ XeFGDefaultSceneChangeThreshold };
		GenerationRequest generation{};
		bool neuralEnabled{ false };
		// Automatic, or an NR runtime DLL relative to Data/SKSE/Plugins unless
		// absolute. Any file loads by its version; see NeuralRuntimeFiles.h.
		std::string neuralRuntime{ kAutomaticNeuralRuntime };
        NeuralRendering::Backend neuralBackend{};
        NeuralRendering::VulkanScheduling vulkanScheduling{};
		bool amdNRWaitForNetwork{ true }; // Regular is the Radeon default.
		bool amdNRShowTracking{ false }; // Lab pixel-coverage diagnostic; off by default.
		bool neuralBeforeUpscaling{ true };
		int neuralPasses{ 1 };
		NeuralRendering::CombatSettings neuralCombat{};
		NeuralRendering::Tuning neuralTuning{};
        NeuralRendering::ObjectMaskSettings neuralObjectMasks{};
		NeuralRendering::Reconstruction neuralReconstruction{};
		// Passes 2 to 5, used up to neuralPasses.
		NeuralRendering::ExtraPasses neuralExtraPasses{};
		HDROutput::Settings hdrOutput{};
		bool operator==(const Preferences&) const = default;
	};

    inline void ApplyNeuralHardwareDefaults(Preferences& value, bool amd, bool automaticBackend = true, bool automaticInput = true) {
        if (automaticBackend) value.neuralBackend = amd ? NeuralRendering::Backend::HIP : NeuralRendering::Backend::Native;
        if (automaticInput) value.neuralReconstruction.inputScale = amd ? 0.5f : 1.0f;
    }

	inline Preferences SanitizePreferences(Preferences value)
	{
		if (!ValidProvider(static_cast<int>(value.provider))) { value.provider = FrameGenerationProvider::NVIDIA; }
		value.vsync = SanitizeVSync(value.vsync);
		value.generation = SanitizeGenerationRequest(value.generation);
		// Single unified multiplier shared across NVIDIA DLSS-G, Intel XeFG, and ANR.
		value.xefg.generatedFrames = value.generation.generatedFrames;
		value.xefg = SanitizeXeFG(value.xefg);
		value.xefgSceneChangeThreshold = SanitizeXeFGSceneChange(value.xefgSceneChangeThreshold);
		value.communityLens = SanitizeCommunityLens(static_cast<long>(value.communityLens));
		// The multiplier is the only user choice: x3-x6 request the experimental unlock.
		value.xefg.experimentalMFG = value.xefg.generatedFrames > 1;
		if (value.reflexMode < 0 || value.reflexMode > 2) { value.reflexMode = 1; }
		value.outputFPSLimit = std::clamp(value.outputFPSLimit, 0, 1000);
		if (static_cast<int>(value.frameLimit) < 0 || static_cast<int>(value.frameLimit) > 2) { value.frameLimit = FrameLimitMode::Off; }
		if (value.frameLimit == FrameLimitMode::Fixed && !value.outputFPSLimit) { value.frameLimit = FrameLimitMode::Off; }
		if (!ValidPreset(static_cast<int>(value.preset))) { value.preset = DlssgPreset::B; }
		value.neuralTuning = NeuralRendering::SanitizeBuild14Tuning(value.neuralTuning);
        value.neuralObjectMasks = NeuralRendering::SanitizeObjectMask(value.neuralObjectMasks);
		if (value.neuralRuntime.empty()) { value.neuralRuntime = kAutomaticNeuralRuntime; }
		value.neuralPasses = std::clamp(value.neuralPasses, 1, NeuralRendering::kMaxNeuralPasses);
		value.neuralCombat = NeuralRendering::SanitizeCombatSettings(value.neuralCombat);
		value.neuralReconstruction = NeuralRendering::SanitizeReconstruction(value.neuralReconstruction);
		value.neuralExtraPasses = NeuralRendering::SanitizeExtraPasses(value.neuralExtraPasses);
		value.hdrOutput = HDROutput::Sanitize(value.hdrOutput);
		return value;
	}

	template <class Ini> Preferences LoadPreferences(const Ini& ini)
	{
		constexpr auto section = "SourceDLSSG";
		Preferences value;
		value.provider = static_cast<FrameGenerationProvider>(ini.GetLongValue("FrameGeneration", "Provider", 0));
		const auto vsync = ini.GetLongValue("FrameGeneration", "VSync", 0);
		value.vsync = vsync >= 0 && vsync <= 2 ? static_cast<VSyncMode>(vsync) : VSyncMode::Auto;
		{
			const bool hasUnifiedFlip = ini.GetValue("FrameGeneration", "FlipMetering", nullptr) != nullptr;
			const bool hasLegacyANRFlip = ini.GetValue("ANR", "FlipMetering", nullptr) != nullptr;
			value.flipMetering = hasUnifiedFlip ? ini.GetBoolValue("FrameGeneration", "FlipMetering", true) : true;
			if ((!hasUnifiedFlip || value.flipMetering) && hasLegacyANRFlip) {
				value.flipMetering = ini.GetBoolValue("ANR", "FlipMetering", value.flipMetering);
			}
		}
		value.xefgFrameTime = ini.GetBoolValue("FrameGeneration", "XeFGFrameTime", true);
		value.xefgTensorCores = ini.GetBoolValue("FrameGeneration", "XeFGTensorCores", false);
		value.xefgUseAMD = ini.GetBoolValue("FrameGeneration", "XeFGUseAMD", false);
		value.xefgAMDAsync = ini.GetBoolValue("FrameGeneration", "XeFGAMDAsync", true);
		value.xefgAMDHybridSpin = ini.GetBoolValue("FrameGeneration", "XeFGAMDHybridSpin", true);
		value.xefgAMDWaitOnFence = ini.GetBoolValue("FrameGeneration", "XeFGAMDWaitOnFence", true);
		value.xefgAMDSafetyMarginMs = std::clamp(static_cast<float>(ini.GetDoubleValue("FrameGeneration", "XeFGAMDSafetyMarginMs", 0.5)), 0.0f, 5.0f);
		value.xefgAMDVarianceFactor = std::clamp(static_cast<float>(ini.GetDoubleValue("FrameGeneration", "XeFGAMDVarianceFactor", 0.1)), 0.0f, 1.0f);
		value.xefgAMDDiagnostics = ini.GetBoolValue("FrameGeneration", "XeFGAMDDiagnostics", false);
		value.xefgEvenPacing = ini.GetBoolValue("FrameGeneration", "XeFGEvenPacing", false);
		value.fsrWatermark = ini.GetBoolValue("Upscaling", "FSRWatermark", false);
		value.communityLens = SanitizeCommunityLens(ini.GetLongValue("CommunityShaders", "LensEffects",
			static_cast<long>(CommunityLensMode::WithHUD)));
		value.worldAttachedUI = ini.GetBoolValue("FrameGeneration", "WorldAttachedUI", false);
		value.xefgSceneChangeThreshold = static_cast<float>(ini.GetDoubleValue("FrameGeneration", "XeFGSceneChangeThreshold",
			XeFGDefaultSceneChangeThreshold));
		{
			const bool hasUnified = ini.GetValue("FrameGeneration", "Multiplier", nullptr) != nullptr;
			const bool hasLegacyXeFG = ini.GetValue("FrameGeneration", "XeFGMultiplier", nullptr) != nullptr;
			const bool hasLegacyNvidia = ini.GetValue(section, "GeneratedFrames", nullptr) != nullptr;
			const bool hasLegacyANR = ini.GetValue("ANR", "Multiplier", nullptr) != nullptr;
			long multiplier = hasUnified ? ini.GetLongValue("FrameGeneration", "Multiplier", 2) : 2;
			// Packaged defaults supply [FrameGeneration] Multiplier=2; if an existing User.ini
			// only has a legacy provider multiplier, migrate that value instead of resetting to x2.
			if (!hasUnified || (multiplier == 2 && (hasLegacyXeFG || hasLegacyNvidia || hasLegacyANR))) {
				if (value.provider == FrameGenerationProvider::XeFG && hasLegacyXeFG) {
					multiplier = ini.GetLongValue("FrameGeneration", "XeFGMultiplier", 2);
				} else if (value.provider == FrameGenerationProvider::ANR && hasLegacyANR) {
					multiplier = ini.GetLongValue("ANR", "Multiplier", 2);
				} else if (hasLegacyNvidia) {
					multiplier = ini.GetLongValue(section, "GeneratedFrames", 1) + 1;
				} else if (hasLegacyXeFG) {
					multiplier = ini.GetLongValue("FrameGeneration", "XeFGMultiplier", 2);
				} else if (hasLegacyANR) {
					multiplier = ini.GetLongValue("ANR", "Multiplier", 2);
				}
			}
			// Development INIs kept a multiplier behind a separate opt-in; off meant x2.
			if (value.provider == FrameGenerationProvider::XeFG && !ini.GetBoolValue("FrameGeneration", "XeFGExperimentalMFG", true)) {
				multiplier = 2;
			}
			value.generation.generatedFrames = static_cast<std::uint32_t>(
				std::clamp(multiplier, 2L, static_cast<long>(XeFGMaxGeneratedFrames + 1)) - 1);
			value.xefg.generatedFrames = value.generation.generatedFrames;
		}
		value.reflexMode = static_cast<int>(ini.GetLongValue(section, "ReflexMode", 1));
		// The original label said raster FPS, but the pinned runtime caps total
		// output. Preserve the old numeric value; never silently multiply it.
		{
			const bool hasUnifiedLimit = ini.GetValue("FrameGeneration", "OutputFPSLimit", nullptr) != nullptr;
			const bool hasLegacyLimit = ini.GetValue(section, "OutputFPSLimit", nullptr) != nullptr ||
				ini.GetValue(section, "RasterFPSLimit", nullptr) != nullptr;
			value.outputFPSLimit = hasUnifiedLimit ?
				static_cast<int>(ini.GetLongValue("FrameGeneration", "OutputFPSLimit", 0)) : 0;
			if ((!hasUnifiedLimit || value.outputFPSLimit == 0) && hasLegacyLimit) {
				value.outputFPSLimit = static_cast<int>(ini.GetLongValue(section, "OutputFPSLimit",
					ini.GetLongValue(section, "RasterFPSLimit", 0)));
			}
			const bool hasUnifiedMode = ini.GetValue("FrameGeneration", "FrameLimit", nullptr) != nullptr;
			const bool hasLegacyMode = ini.GetValue(section, "FrameLimit", nullptr) != nullptr;
			const long unifiedMode = hasUnifiedMode ? ini.GetLongValue("FrameGeneration", "FrameLimit", 0) : 0;
			if (hasUnifiedMode && !(unifiedMode == 0 && (hasLegacyMode || (!hasUnifiedLimit && value.outputFPSLimit > 0)))) {
				value.frameLimit = static_cast<FrameLimitMode>(unifiedMode);
			} else {
				// Without the key, a saved output cap means Fixed.
				value.frameLimit = static_cast<FrameLimitMode>(ini.GetLongValue(section, "FrameLimit",
					static_cast<long>(value.outputFPSLimit > 0 ? FrameLimitMode::Fixed : FrameLimitMode::Off)));
			}
		}
		value.generation.dynamic = ini.GetBoolValue(section, "DynamicMFG", false);
		value.generation.dynamicTargetFPS = static_cast<std::uint32_t>(ini.GetLongValue(section, "DynamicTargetFPS", 0));
		// Earlier INIs saved only UIRecomposition: on is Preset B, off is A.
		value.preset = static_cast<DlssgPreset>(ini.GetLongValue(section, "FrameGenerationPreset",
			ini.GetBoolValue(section, "UIRecomposition", true) ? 2 : 1));
		value.neuralEnabled = ini.GetBoolValue(section, "NeuralRenderingEnabled", false);
		value.neuralRuntime = NormalizeNeuralRuntimeSetting(
			ini.GetValue("Experimental", "NeuralRenderingRuntimePath", std::string(kAutomaticNeuralRuntime).c_str()),
			ini.GetBoolValue("Experimental", "NeuralRenderingRuntimeExplicit", false));
        value.neuralBackend = NeuralRendering::SanitizeBackend(ini.GetLongValue(section, "NeuralBackend", -1));
        value.vulkanScheduling = NeuralRendering::SanitizeVulkanScheduling(ini.GetLongValue(section, "VulkanScheduling", 0));
		value.amdNRWaitForNetwork = ini.GetBoolValue(section, "AMDNRWaitForNetwork", true);
		value.amdNRShowTracking = ini.GetBoolValue(section, "AMDNRShowTracking", false);
		value.neuralBeforeUpscaling = ini.GetBoolValue(section, "NRBeforeUpscaling", value.neuralBeforeUpscaling);
		value.neuralPasses = static_cast<int>(ini.GetLongValue(section, "NRPasses", 1));
		value.neuralCombat.inCombat = ini.GetBoolValue(section, "NROnePassInCombat", false);
		value.neuralCombat.weaponsDrawn = ini.GetBoolValue(section, "NROnePassWeaponsDrawn", false);
		value.neuralCombat.recoverySeconds = static_cast<float>(ini.GetDoubleValue(section, "NRPassRecoverySeconds", 5));
		auto& nr = value.neuralTuning;
		nr.style = std::clamp(static_cast<int>(ini.GetLongValue(section, "NRStyle", 0)), 0, 255);
		nr.intensity = static_cast<float>(ini.GetDoubleValue(section, "NRIntensity", 1));
		nr.localToneStrength = static_cast<float>(ini.GetDoubleValue(section, "NRLocalTone", 1));
		nr.localStructureStrength = static_cast<float>(ini.GetDoubleValue(section, "NRLocalStructure", 1));
		nr.skinStructureStrength = static_cast<float>(ini.GetDoubleValue(section, "NRSkinStructure", 1));
		nr.useAutoSkinMask = ini.GetBoolValue(section, "NRAutoSkinMask", false);
		nr.uiCorrection = ini.GetBoolValue(section, "NRUICorrection", false);
		value.neuralReconstruction = NeuralRendering::LoadReconstruction(ini, section);
		value.neuralExtraPasses = NeuralRendering::LoadExtraPasses(ini, section, value.neuralReconstruction, value.neuralTuning);
        value.neuralObjectMasks = NeuralRendering::LoadObjectMask(ini, section);
		value.hdrOutput = HDROutput::Load(ini);
		return SanitizePreferences(value);
	}

	template <class Ini> void StorePreferences(Ini& ini, Preferences value)
	{
		value = SanitizePreferences(value);
		constexpr auto section = "SourceDLSSG";
		ini.SetLongValue("FrameGeneration", "Provider", static_cast<int>(value.provider));
		ini.SetLongValue("FrameGeneration", "Multiplier", static_cast<long>(value.generation.generatedFrames + 1));
		ini.SetLongValue("FrameGeneration", "VSync", static_cast<int>(value.vsync));
		ini.SetBoolValue("FrameGeneration", "FlipMetering", value.flipMetering);
		ini.SetLongValue("FrameGeneration", "FrameLimit", static_cast<long>(value.frameLimit));
		ini.SetLongValue("FrameGeneration", "OutputFPSLimit", value.outputFPSLimit);
		ini.SetBoolValue("FrameGeneration", "XeFGFrameTime", value.xefgFrameTime);
		ini.SetBoolValue("FrameGeneration", "XeFGTensorCores", value.xefgTensorCores);
		ini.SetBoolValue("FrameGeneration", "XeFGUseAMD", value.xefgUseAMD);
		ini.SetBoolValue("FrameGeneration", "XeFGAMDAsync", value.xefgAMDAsync);
		ini.SetBoolValue("FrameGeneration", "XeFGAMDHybridSpin", value.xefgAMDHybridSpin);
		ini.SetBoolValue("FrameGeneration", "XeFGAMDWaitOnFence", value.xefgAMDWaitOnFence);
		ini.SetDoubleValue("FrameGeneration", "XeFGAMDSafetyMarginMs", value.xefgAMDSafetyMarginMs);
		ini.SetDoubleValue("FrameGeneration", "XeFGAMDVarianceFactor", value.xefgAMDVarianceFactor);
		ini.SetBoolValue("FrameGeneration", "XeFGAMDDiagnostics", value.xefgAMDDiagnostics);
		ini.SetBoolValue("FrameGeneration", "XeFGEvenPacing", value.xefgEvenPacing);
		ini.SetBoolValue("Upscaling", "FSRWatermark", value.fsrWatermark);
		ini.SetLongValue("CommunityShaders", "LensEffects", static_cast<long>(value.communityLens));
		ini.SetBoolValue("FrameGeneration", "WorldAttachedUI", value.worldAttachedUI);
		ini.Delete("Upscaling", "FSRVersion");
		ini.SetDoubleValue("FrameGeneration", "XeFGSceneChangeThreshold", value.xefgSceneChangeThreshold);
		ini.Delete("FrameGeneration", "XeFGExperimentalMFG");
		ini.Delete("FrameGeneration", "XeFGMultiplier");
		ini.Delete("ANR", "Multiplier");
		ini.Delete("ANR", "FlipMetering");
		ini.SetLongValue(section, "ReflexMode", value.reflexMode);
		ini.Delete(section, "OutputFPSLimit");
		ini.Delete(section, "FrameLimit");
		ini.Delete(section, "RasterFPSLimit");
		ini.Delete(section, "GeneratedFrames");
		ini.SetBoolValue(section, "DynamicMFG", value.generation.dynamic);
		ini.SetLongValue(section, "DynamicTargetFPS", value.generation.dynamicTargetFPS);
		ini.SetLongValue(section, "FrameGenerationPreset", static_cast<long>(value.preset));
		// Kept so an older TRP reading this INI still gets the UI choice.
		ini.SetBoolValue(section, "UIRecomposition", UsesUIRecomposition(value.preset));
		ini.SetBoolValue(section, "NeuralRenderingEnabled", value.neuralEnabled);
		ini.SetValue("Experimental", "NeuralRenderingRuntimePath", value.neuralRuntime.c_str());
		// Keeps a chosen 310.8 from being read back as Automatic.
		ini.SetBoolValue("Experimental", "NeuralRenderingRuntimeExplicit", !IsAutomaticNeuralRuntime(value.neuralRuntime));
        ini.SetLongValue(section, "NeuralBackend", static_cast<long>(value.neuralBackend));
        ini.SetLongValue(section, "VulkanScheduling", static_cast<long>(value.vulkanScheduling));
		ini.SetBoolValue(section, "AMDNRWaitForNetwork", value.amdNRWaitForNetwork);
		ini.SetBoolValue(section, "AMDNRShowTracking", value.amdNRShowTracking);
		ini.SetBoolValue(section, "NRBeforeUpscaling", value.neuralBeforeUpscaling);
		ini.SetLongValue(section, "NRPasses", value.neuralPasses);
		ini.SetBoolValue(section, "NROnePassInCombat", value.neuralCombat.inCombat);
		ini.SetBoolValue(section, "NROnePassWeaponsDrawn", value.neuralCombat.weaponsDrawn);
		ini.SetDoubleValue(section, "NRPassRecoverySeconds", value.neuralCombat.recoverySeconds);
		const auto& nr = value.neuralTuning;
		ini.SetLongValue(section, "NRStyle", nr.style);
		ini.SetDoubleValue(section, "NRIntensity", nr.intensity);
		ini.SetDoubleValue(section, "NRLocalTone", nr.localToneStrength);
		ini.SetDoubleValue(section, "NRLocalStructure", nr.localStructureStrength);
		ini.SetDoubleValue(section, "NRSkinStructure", nr.skinStructureStrength);
		ini.SetBoolValue(section, "NRAutoSkinMask", nr.useAutoSkinMask);
		ini.SetBoolValue(section, "NRUICorrection", nr.uiCorrection);
		NeuralRendering::StoreReconstruction(ini, section, value.neuralReconstruction);
		NeuralRendering::StoreExtraPasses(ini, section, value.neuralExtraPasses);
        NeuralRendering::StoreObjectMask(ini, section, value.neuralObjectMasks);
		HDROutput::Store(ini, value.hdrOutput);
	}
}
