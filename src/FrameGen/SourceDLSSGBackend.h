#pragma once
#include "SteadyPacing.h"
#include "../VideoMemoryTelemetry.h"
#include "NeuralAdmission.h"
#include "NeuralRecovery.h"
#include "XeFGModelBeat.h"
#if defined(TRP_DLSSG_PASCAL)
#include "DlssgPascalPacing.h"
#endif
#include <chrono>
#include "SourceRetirementPolicy.h"
#include "PresentationVSync.h"

#include "SourceDLSSGInterop.h"
#include "SourceDLSSGDeviceLoss.h"
#include "D3D11FrameCopy.h"
#include "D3D11FrameEnd.h"
#include "SourceDLSSGSession.h"
#include "DlssgPreset.h"
#include "CommunityLensMode.h"
#include "SourceDLSSGNeuralState.h"
#include "RuntimeStateDiagnostics.h"
#if !defined(TRP_NO_NEURAL_RENDERING)
#include "SourceDLSSGNeuralRendering.h"
#include "SourceDLSSGNeuralAvailability.h"
#endif
#include "SourceDLSSGHDR.h"
#include "SourceDLSSGHDROutput.h"
#include "WorldUIComposePass.h"
#include "FinalFrameCapture.h"
#include "../EngineScreenshot.h"
#include "SourceDLSSGMFG.h"
#include "SourceDLSSGPresentationFeedback.h"
#include "SourceDLSSGRuntimeDiagnostics.h"
#include "FrameGenerationProvider.h"
#include "PresenterReplacement.h"
#include "XeFGPresenter.h"
#include "XeSSUpscaler.h"
#include "FSRUpscaler.h"
#include "SlowPresentGate.h"
#include "FocusResumeGuard.h"
#include "PipelineCache.h"
#include "XeFGSettleGate.h"
#include "AnrHost.h"
#include "Reflex2LatewarpPass.h"
#if defined(ARP_DEVELOPER_DIAGNOSTICS)
#include "FrameGen/SourceOutputCapture.h"
#endif
#include <dxgi1_5.h>
#include <vector>
#include <filesystem>
#include <array>
#include <string>
#include <mutex>
#include <atomic>
#include <chrono>

namespace TheosRenderPipeline::SourceDLSSG
{
	class SwapChain;
	// Process-resident Streamline owner. Rejects competing runtime owners
	// and never unloads plugin code while DXGI proxy objects could still call it.
	class Backend final
	{
	public:
		static Backend& Get();
        void RequestConfiguredProvider(FrameGenerationProvider provider) {
            if (!providerCapabilitiesKnown_) {
                requestedProvider_.store(provider);
                return;
            }
            RequestProvider(ConfiguredPresenter(provider, PascalSwitchSupport()));
        }
        void RequestProvider(FrameGenerationProvider provider) {
			if (ValidProvider(static_cast<int>(provider))) {
				requestedProvider_.store(nativePresenterFallback_ ? provider_ :
					NormalizeProviderRequest(provider, !providerCapabilitiesKnown_ || NvidiaFrameGenerationAvailable()));
			}
		}
		FrameGenerationProvider Provider() const { return provider_; }
		FrameGenerationProvider RequestedProvider() const { return requestedProvider_.load(); }
		bool UsesANR() const { return provider_ == FrameGenerationProvider::ANR; }
		UINT NativeBufferCount() const { return anr_.NativeBufferCount(); }
		void ConfigureANR(const ANR::HostConfig& config) { anr_.Configure(config, attempted_); }
		bool ANRRuntimeAvailable() const { return anr_.RuntimeAvailable(); }
		std::string ANRRuntimeSummary() const { return anr_.RuntimeSummary(); }
		bool ANRAsync() const { return anr_.Active(); }
		void RequestANR(bool enabled) { anr_.SetEnabled(enabled); }
		bool ANRRequested() const { return anr_.Enabled(); }
		unsigned RequestedANRMultiplier() const { return anr_.RequestedMultiplier(); }
		void RequestANRMultiplier(unsigned multiplier) { anr_.RequestMultiplier(multiplier); }
		void ConfigureANRFlipMetering(bool enabled) { anr_.SetFlipMetering(enabled); }
		bool ANRFlipMetering() const { return anr_.FlipMeteringEnabled(); }
		ANR::FlipMeteringSnapshot ANRFlipMeteringState() const { return anr_.FlipMeteringState(); }
		ANR::AsyncSnapshot ANRSnapshot() const { return anr_.Snapshot(); }
		std::uint64_t ANREpoch() const { return anr_.Epoch(); }
		ID3D12Resource* ANRAsyncTarget(const D3D12_RESOURCE_DESC& native) { return anr_.AcquireTarget(native); }
		HRESULT PresentANRAsync(UINT sync, UINT flags);
		HRESULT TestANRAsyncPresent() { return anr_.TestPresent(); }
		HRESULT SetANRColorSpace1(IDXGISwapChain3* fallbackChain, DXGI_COLOR_SPACE_TYPE colorSpace)
		{
			return anr_.SetColorSpace1(fallbackChain, colorSpace);
		}
		HRESULT GetANRFullscreenState(BOOL* fullscreen, IDXGIOutput** target)
		{
			return anr_.GetFullscreenState(fullscreen, target);
		}
		const XeFGSnapshot& XeFGState() const { return xefg_.Snapshot(); }
		const std::string& XeFGUnlockStatus() const { return xefg_.UnlockStatus(); }
		const std::string& XeFGTensorStatus() const { return xefg_.TensorStatus(); }
		// Live: a running XeFG presenter is recreated on the other Intel SDK copy.
		void ConfigureXeFGTensor(bool requested) { xefgTensorRequested_.store(requested); }
		bool XeFGTensorRequested() const { return xefgTensorRequested_.load(); }
		// Whether the running presenter uses the tensor model's SDK copy.
		bool XeFGTensorInUse() const { return xefg_.TensorInUse(); }
		const std::string& XeFGPacingStatus() const { return xefg_.PacingStatus(); }
		void ConfigureXeFGFlipMetering(bool enabled) { xefgFlipMetering_.store(enabled, std::memory_order_relaxed); }
		bool XeFGFlipMetering() const { return xefgFlipMetering_.load(std::memory_order_relaxed); }
		void ConfigureVSync(VSyncMode mode) { vsyncMode_.store(SanitizeVSync(mode)); }
		VSyncMode VSyncConfigurationMode() const { return vsyncMode_.load(); }
		VSyncConfiguration PresentationConfiguration() const;
		struct VSyncObservation { bool observed{}; VSyncSubmission submission{}; HRESULT result{S_FALSE}; FrameGenerationProvider provider{}; };
		void ObserveVSync(VSyncSubmission submission, HRESULT result);
		VSyncObservation VSyncState() const { std::scoped_lock lock(vsyncMutex_); return vsyncState_; }
		// From slGetFeatureRequirements(DLSS-G); false when the runtime does not say.
		bool DLSSGVSyncOffRequired() const { return dlssgVSyncOffRequired_.load(std::memory_order_relaxed); }
		void ConfigureXeFG(XeFGOptions options)
		{
			options = SanitizeXeFG(options);
			xefgOptions_.store(options.generatedFrames | (options.experimentalMFG ? 0x100u : 0u));
		}
		XeFGOptions XeFGConfiguration() const
		{
			const auto value = xefgOptions_.load();
			return {(value & 0x100u) != 0, value & 0xffu};
		}
		// The line under the Frame generation provider; a guide refusal replaces it.
		const std::string& ProviderStatus() const { return guideRefusal_.empty() ? providerStatus_ : guideRefusal_; }
		bool GenerationActive() const
		{
			if (NativePascalPresenter()) { return nativePascalGenerated_; }
			if (UsesANR()) { return Ready() && anr_.Generating(); }
			return Ready() && !startupTransport_ && !nativePresenterFallback_ && !presenterReplacement_.Pending() &&
				(provider_ == FrameGenerationProvider::XeFG ? xefg_.Snapshot().enabled : session_.Snapshot().GenerationActive());
		}
		unsigned EffectiveMultiplier() const
		{
			if (NativePascalPresenter()) { return nativePascalGenerated_ ? nativePascalCount_ + 1 : 1; }
			if (UsesANR()) { return anr_.EffectiveMultiplier(); }
			return startupTransport_ || nativePresenterFallback_ ? 1 : provider_ == FrameGenerationProvider::XeFG ?
				xefg_.Snapshot().generatedFrames + 1 : session_.Snapshot().options.numFramesToGenerate + 1;
		}
		std::uint32_t FrameIndex() const { return startupTransport_ ? transportFrame_ : NativePascalPresenter() ? nativePascalFrame_ : nativePresenterFallback_ || UsesANR() || presenterReplacement_.Pending() ? replacementFrame_ : provider_ == FrameGenerationProvider::XeFG ? xefg_.Snapshot().frameId : nvidiaNeedsPresent_ ? xefg_.Snapshot().frameId + 1 : session_.Snapshot().frameIndex; }
		bool ApplyProviderSwitch(SwapChain& wrapper);
		bool PresenterRecoveryPending() const { return presenterReplacement_.Pending(); }
		// A live switch to NVIDIA would be refused: NR or Frame Warp initialized NGX before
		// Streamline in this session. Saving NVIDIA and restarting resolves it.
		bool NvidiaSwitchBlocked() const;
		bool NvidiaServicesReady() const { return Ready() && nvidiaInitialized_ && !startupTransport_; }
		bool StartupTransport() const { return startupTransport_; }
		// CPU time of one host Present split into its phases: input/output
		// recording, the presenter's own Present, and retirement/replacement.
		void ObservePresentTiming(double prepareMs, double presentMs, double finishMs, double hostStartUs, double innerStartUs);
		// After AfterPresent: a switch will replace the presenter at this boundary.
		bool ProviderSwitchPending() const { return providerSwitchPending_; }
		void ConfigureMFGUnlock(bool requested) { if (!attempted_) { mfgUnlock_.Configure(requested); } }
		void ConfigureRTX30(bool legacyRuntime, bool emulateOnRTX40)
		{
			if (attempted_) { return; }
			rtx30LegacyDLSSG_ = legacyRuntime;
			mfgUnlock_.ConfigureEmulation(emulateOnRTX40);
		}
		const MFGSnapshot& MFGState() const { return mfgUnlock_.Snapshot(); }
		HRESULT CreateSwapChain(IDXGIFactory* a_factory, ID3D11Device* a_device,
			const DXGI_SWAP_CHAIN_DESC& a_desc, const std::filesystem::path& a_directory,
			IDXGISwapChain** a_result);
		// a_fgMotion is a same-format substitute for frame generation only,
		// supplied by CS after its world-only NR stage.
		bool Prepare(const sl::Constants& a_constants, ID3D11Texture2D* a_motion,
			ID3D11Texture2D* a_depth, ID3D11Texture2D* a_ui, ID3D11Texture2D* a_hudless,
			FrameExtent a_renderExtent, UINT a_displayWidth, UINT a_displayHeight, bool a_neuralEligible = true,
			ID3D11Texture2D* a_fgMotion = nullptr);
		void SetFrameWorldUI(ID3D11Texture2D* a_worldUI) { worldUISource_ = a_worldUI; }
		void SetFrameWorldUIMotion(std::vector<WorldAttachedUI::MotionEntry> a_entries) { worldUIMotion_ = std::move(a_entries); }
		void ConfigureNeuralRendering(NeuralOptions a_options, const char* origin = "Apply");
		void RequestNeuralRetry(); // Apply only; consumed at the next render boundary.
		// Freeze NR settings before DLSS, optionally replace its D3D11 input, and
		// return a shared history reset. A null camera skips the early NR stage.
		bool EvaluateNeuralBeforeUpscaling(const NeuralOptions& options, const sl::Constants* camera,
			bool eligible, ID3D11Texture2D* color, ID3D11Texture2D* motion, ID3D11Texture2D* depth,
			FrameExtent renderExtent, bool& reset);
		bool EvaluateNeuralWorld(const NeuralOptions& options, const sl::Constants* camera,
			bool eligible, ID3D11Texture2D* color, ID3D11Texture2D* motion, ID3D11Texture2D* depth,
			FrameExtent guideExtent, FrameExtent colorExtent, bool& reset);
		NeuralOptions NeuralConfiguration() const;
		// Session-only NR comparison, applied live from the menu.
		void ConfigureNeuralCompare(NeuralRendering::CompareSettings a_compare);
		NeuralRendering::CompareSettings NeuralCompare() const;
		int NeuralComputeCapability() const;
        // pollAssets: menu use; never hashes on this thread and may report assets pending.
        NeuralRendering::NeuralCapability CheckNeuralAdmission(const NeuralOptions& options, unsigned width, unsigned height, bool log = false,
            bool pollAssets = false);
		NeuralSnapshot NeuralState() const;
		bool ConfigureReflex(sl::ReflexMode a_mode)
		{
			if (!ValidReflexMode(a_mode)) { return false; }
			reflexMode_.store(a_mode, std::memory_order_relaxed);
			return true;
		}
		sl::ReflexMode ReflexConfiguration() const { return reflexMode_.load(std::memory_order_relaxed); }
		// A<->B and B<->C change UI recomposition, which Streamline recreates for;
		// A<->C changes only Lite blending, so DLSS-G is released for one Present.
		void ConfigurePreset(DlssgPreset a_preset);
		DlssgPreset PresetConfiguration() const { return preset_.load(std::memory_order_relaxed); }
		bool UIRecompositionConfiguration() const { return UsesUIRecomposition(PresetConfiguration()); }
		void ConfigureXeFGFrameTime(bool a_enabled) { xefgFrameTime_.store(a_enabled, std::memory_order_relaxed); }
		bool XeFGFrameTimeConfiguration() const { return xefgFrameTime_.load(std::memory_order_relaxed); }
		void ConfigureXeFGSceneChangeThreshold(float a_threshold)
		{
			xefgSceneChange_.store(SanitizeXeFGSceneChange(a_threshold), std::memory_order_relaxed);
		}
		float XeFGSceneChangeThresholdConfiguration() const { return xefgSceneChange_.load(std::memory_order_relaxed); }
		// Lab diagnostics, not saved: present only generated frames (Intel and NVIDIA), or tag them (Intel).
		void ConfigureXeFGDebugView(bool a_onlyGenerated, bool a_tagGenerated)
		{
			xefgOnlyGenerated_.store(a_onlyGenerated, std::memory_order_relaxed);
			xefgTagGenerated_.store(a_tagGenerated, std::memory_order_relaxed);
		}
		bool XeFGOnlyGenerated() const { return xefgOnlyGenerated_.load(std::memory_order_relaxed); }
		// Lab A/B, not saved: after Present, queue a D3D11 GPU wait for Intel's
		// input copies instead of draining every host lane on the CPU.
		void ConfigureXeFGGpuInputWait(bool a_enabled) { xefgGpuInputWait_.store(a_enabled, std::memory_order_relaxed); }
		bool XeFGGpuInputWait() const { return xefgGpuInputWait_.load(std::memory_order_relaxed); }
		void ConfigureXeFGModelBeat(bool enabled) { xefgModelBeatRequested_.store(enabled, std::memory_order_relaxed); }
		bool XeFGModelBeatRequested() const { return xefgModelBeatRequested_.load(std::memory_order_relaxed); }
		const char* XeFGModelBeatUnavailable() const;
        void ConfigureXeFGVSyncCadence(bool enabled) { xefgVSyncCadence_.store(enabled, std::memory_order_relaxed); }
        // Community Shaders route: where Bottled's Camera FX lens overlay is drawn.
        void ConfigureCommunityLens(CommunityLensMode mode) { communityLens_.store(mode, std::memory_order_relaxed); }
        CommunityLensMode CommunityLens() const { return communityLens_.load(std::memory_order_relaxed); }
        bool XeFGVSyncCadence() const { return xefgVSyncCadence_.load(std::memory_order_relaxed); }
        const char* XeFGVSyncCadenceUnavailable() const;
		// Lab A/B, not saved: override ANR post-Present input reuse (Auto / GPU fence wait / CPU drain).
		void ConfigureAnrInputReuseOverride(ANR::InputReuseOverride a_mode)
		{
			anrInputReuseOverride_.store(static_cast<int>(a_mode), std::memory_order_relaxed);
		}
		ANR::InputReuseOverride AnrInputReuseOverride() const
		{
			return static_cast<ANR::InputReuseOverride>(anrInputReuseOverride_.load(std::memory_order_relaxed));
		}
		// Lab A/B, not saved: NVIDIA's next frame waits for frame generation's
		// inputs only where TRP first writes a shared texture, not at its start.
		void ConfigureNvidiaOverlapNextFrame(bool a_enabled) { nvidiaOverlapNextFrame_.store(a_enabled, std::memory_order_relaxed); }
		bool NvidiaOverlapNextFrame() const { return nvidiaOverlapNextFrame_.load(std::memory_order_relaxed); }
		bool XeFGTagGenerated() const { return xefgTagGenerated_.load(std::memory_order_relaxed); }
		bool ConfigureOutputFPSLimit(int a_fps)
		{
			if (a_fps < 0 || a_fps > 1000) { return false; }
			outputFPSLimit_.store(a_fps, std::memory_order_relaxed);
			return true;
		}
		void ConfigureFrameLimit(FrameLimitMode a_mode) { frameLimit_.store(static_cast<int>(a_mode), std::memory_order_relaxed); }
		// Steady's current rendered-frame cap, 0 while measuring or off.
		float SteadyRenderedFPS() const { return steadyRenderedFPS_.load(std::memory_order_relaxed); }
		// Lab, not saved: lets Steady run with XeFG (EffectiveFrameLimit).
		void ConfigureSteadyWithXeFG(bool a_enabled) { steadyWithXeFG_.store(a_enabled, std::memory_order_relaxed); }
		bool SteadyWithXeFG() const { return steadyWithXeFG_.load(std::memory_order_relaxed); }
		// DLSS-G warned about VRAM, or usage reached the OS budget, in the last 10 s.
		bool VideoMemoryFullRecently() const;
		// Applied at the next present boundary (UpdateHDRRequest); calibration applies live.
		void ConfigureHDROutput(const HDROutput::Settings& a_settings)
		{
			std::scoped_lock lock(hdrMutex_); hdrSettings_ = HDROutput::Sanitize(a_settings);
		}
		HDROutput::Settings HDROutputConfiguration() const { std::scoped_lock lock(hdrMutex_); return hdrSettings_; }
		HDROutputState HDRState() const { std::scoped_lock lock(hdrMutex_); return hdrState_; }
		void ConfigureReflex2(const Reflex2::Settings& a_settings);
		Reflex2::Settings Reflex2Configuration() const;
		Reflex2::Telemetry Reflex2State();
		void ResetReflex2Calibration();
		void RefreshReflex2Probe();
		// Native swapchain format for a game-facing format. Renderer-owned HDR
		// keeps 8-bit producers unchanged and presents RGB10A2 underneath.
		DXGI_FORMAT NativeFormat(DXGI_FORMAT a_gameFormat) const
		{
			return hdrNative_ && HDROutputEligibleFormat(a_gameFormat) ? HDROutputPass::kOutputFormat : PresentationFormat(a_gameFormat);
		}
		bool HDRNative() const { return hdrNative_; }
		void ApplyNativeColorSpace();
		// Render thread, between frames. Applies a changed HDR output setting and
		// returns true when the native swapchain must first be reallocated as
		// RGB10A2 (SwapChain::StartHDROutput). Turning HDR off keeps that format.
		bool UpdateHDRRequest(DXGI_FORMAT a_gameFormat);
		void SetHDRNative(bool a_native) { hdrNative_ = a_native; }
		void FinishHDRStart(HRESULT a_reallocated, bool a_generation);
		bool Enabled() const { return enabled_; }
		void SetEnabled(bool a_enabled) { enabled_ = a_enabled; }
		void SetTransitionBlocked(bool a_blocked, bool a_neuralBlocked);
		bool TransitionBlocked() const { return transitionBlocked_.load(std::memory_order_acquire); }
		bool ConfigureGeneration(GenerationRequest a_request)
		{
			if (!ValidGenerationRequest(a_request)) { return false; }
			std::scoped_lock lock(generationMutex_); generationRequest_ = a_request;
			return true;
		}
		GenerationRequest GenerationConfiguration() const
		{
			std::scoped_lock lock(generationMutex_); return generationRequest_;
		}
		bool Ready() const { return ready_ && SUCCEEDED(fault_); }
		bool Quiesce(RetirementPurpose purpose = RetirementPurpose::Resize);
		const SessionSnapshot& Snapshot() const { return session_.Snapshot(); }
		PresentationFeedbackSnapshot PresentationFeedback() const;
		RuntimeDiagnosticsSnapshot RuntimeDiagnosticState() const { return runtimeDiagnostics_.Snapshot(); }
		bool FrameGenerationOverrideReported() const { return runtimeDiagnostics_.FrameGenerationOverrideObserved(); }
		bool FrameGenerationUnsupportedReported() const { return runtimeDiagnostics_.FrameGenerationUnsupportedObserved(); }
		const std::string& Status() const { return status_; }
		ID3D11Device* Device11() const { return device11_.Get(); }
		ID3D12CommandQueue* Queue() const { return queue_.Get(); }
		Interop& Transport() { return interop_; }
		XeSSUpscaler& XeSS() { return xess_; }
		FSRUpscaler& FSR() { return fsr_; }
		const FSRUpscaler& FSR() const { return fsr_; }
		// Session pipeline library for XeSS initialization, opened on first use.
		ID3D12PipelineLibrary* XeSSPipelines() { return IntelPipelines(xessPipelines_, "xess", xess_.Module()); }
		const XeSSUpscaler& XeSS() const { return xess_; }
		ID3D12Device* Device12() const { return device12_.Get(); }
		bool NvidiaAdapter() const { return adapterVendor_ == 0x10DE; }
		// The rendering adapter as Windows names it and its user-mode driver version; empty and zero before startup.
		const std::string& AdapterName() const { return adapterName_; }
		LARGE_INTEGER AdapterDriver() const { return adapterDriver_; }
		bool NvidiaFeaturesAvailable() const {
#if !defined(TRP_NO_NEURAL_RENDERING)
            return neuralCapability_.NvidiaFeatures();
#else
            return NvidiaAdapter() && !pascalResearch_;
#endif
        }
		bool NvidiaFrameGenerationAvailable() const { return (PascalSwitchSupport() && !pascalAdmissionReason_) || (NvidiaFeaturesAvailable() && !FrameGenerationUnsupportedReported()); }
        bool PascalSwitchSupport() const {
#if defined(TRP_DLSSG_PASCAL)
            return pascalSwitchSupport_;
#else
            return false;
#endif
        }
        const char* PascalSwitchLocked() const;
        const char* PascalXeFGUnavailable() const;
        const char* PascalSwitchUnavailable() const;
#if defined(TRP_DLSSG_PASCAL)
        bool StartPascalPresenter();
        void CancelPascalOutputs();
#endif
        void ObserveFocusPresent(HRESULT result);
        unsigned PascalMaximumGeneratedFrames(const char*& reason) const;
        bool NativePascalPresenter() const {
#if defined(TRP_DLSSG_PASCAL)
            return nativePascalPresenter_;
#else
            return false;
#endif
        }
        void PaceNativePascalOutput();
		bool PascalResearchActive() const { return pascalResearch_; }
		bool AmdAdapter() const { return adapterVendor_ == 0x1002; }
		HRESULT BeforePresent(ID3D12Resource* a_source, ID3D12Resource* a_destination, DXGI_COLOR_SPACE_TYPE a_colorSpace);
		HRESULT AfterPresent(HRESULT a_result);
#if defined(ARP_DEVELOPER_DIAGNOSTICS)
		HRESULT RequestOutputCapture(std::uint64_t id) { return outputCapture_.Request(id); }
		HRESULT PollOutputCapture(TheosRenderPipeline::SourceOutputCapture::Result& result) { return outputCapture_.Poll(result); }
#endif
		bool ResumeAfterResize();
		bool ResumeAfterUpscalerReplacement();
	private:
		friend class SwapChain; // Transport failures use the same first-error latch.
		Backend() = default;
		// a_context names the provider whose startup check failed, for the status and the menu.
		bool EnterStartupTransport(const char* a_context = nullptr);
		bool startupTransport_{}, presenterAttempted_{};
		std::uint32_t transportFrame_{};
		std::string startupFailure_;
        bool pascalResearch_{};
        // Research owner stays resident; the active transport follows the ordinary provider request.
        bool pascalSwitchSupport_{};
        const char* pascalAdmissionReason_{};
        std::atomic_bool pascalSDRColorSpace_{true};
        std::string pascalXeFGRefusal_;
        std::atomic_bool nativePascalPresenter_{}; // Menu events read it while the render thread switches provider.
        bool nativePascalPrepared_{}, nativePascalGenerated_{}, nativePascalLayers_{};
        unsigned nativePascalCount_{1};
        std::uint64_t nativePascalEpoch_{};
        std::uint32_t nativePascalFrame_{};
        std::chrono::steady_clock::time_point nativePascalRelease_{};
#if defined(TRP_DLSSG_PASCAL)
        DlssgPascal::PacedPresent nativePascalPresent_;
        Interop nativePascalOutputInterop_;
        Microsoft::WRL::ComPtr<ID3D12CommandQueue> nativePascalPresentQueue_;
        Microsoft::WRL::ComPtr<ID3D12Fence> nativePascalCopyFence_, nativePascalPresentFence_;
        std::uint64_t nativePascalCopySerial_{}, nativePascalPresentSerial_{}, nativePascalLastPresent_{};
#endif
		bool Load(const std::filesystem::path& a_directory);
		bool InitializeNvidia(const std::filesystem::path& directory);
		bool UpgradeNvidiaFactory();
		void ReadDLSSGRequirements();
		bool PreflightProviderSwitch();
		HRESULT CreatePresenter(FrameGenerationProvider provider, IDXGISwapChain** result);
		bool Check(sl::Result a_result, const char* a_operation);
		// a_source tags the log line; Intel SDK failures use XeFG or XeSS.
		bool Check(HRESULT a_result, const char* a_operation, const char* a_source = "SourceDLSSG");
		bool CheckSession(bool a_result);
		bool CheckXeFG(HRESULT result);
		// An optional guide's allocation failure returns false without a fault.
		bool EnsureGuide(ID3D11Texture2D* a_source, SharedTexture& a_pair,
			DXGI_FORMAT a_format = DXGI_FORMAT_UNKNOWN, FrameExtent a_extent = {}, bool a_optional = false);
		bool CopyDepth(ID3D11Texture2D* a_depth);
		// Copies one colour guide into its shared texture and logs what a refusal was given.
		bool CopyGuide(ID3D11Texture2D* a_source, const SharedTexture& a_destination, FrameExtent a_extent, const char* a_operation);
		// Applies RouteGuideCopy to one guide copy's result: true when copied. A
		// refusal sets guideRefusal_ and leaves the backend ready; a fault latches.
		bool GuideCopied(HRESULT a_result, const char* a_operation, bool a_untouched, ID3D11Texture2D* a_source,
			ID3D11Texture2D* a_destination, FrameExtent a_extent, const char* a_step);
		bool GuidesRefused() const { return !guideRefusal_.empty(); }
		void ReleaseGuides();
		bool RecreateNeuralIfNeeded(const NeuralOptions& options, FrameExtent guideExtent = {});
		bool FailNeuralRecording(std::string failure = {});
		void ApplyNeuralRetry(const NeuralOptions& options, FrameExtent sceneExtent = {});
		const char* NeuralUnavailableReason(const NeuralOptions& options, FrameExtent sceneExtent = {});
		std::string VendorNeuralRefusal(const NeuralOptions& options, bool requestVulkanProbe) const;
		void RecordPresentationFeedback(std::uint32_t a_presentCount,
			std::int64_t a_observedQpc, std::int64_t a_syncQpc);
		void ResetPresentationFeedback();
		void RecordScreenshot(ID3D12GraphicsCommandList* a_list, ID3D12Resource* a_output, DXGI_COLOR_SPACE_TYPE a_colorSpace) noexcept;
		void FinishScreenshot() noexcept;
		void LogPresentGapFences(double a_gapMs, bool a_focused) const;
		static void StreamlineLogCallback(sl::LogType a_type, const char* a_message);
		void PollDisplayHDR(bool a_force);
		// PQ is signalled: RGB10A2 native buffers, HDR output on and Windows HDR on.
		bool HDRSignalled() const { return hdrNative_ && hdrRequested_ && hdrDisplay_; }
		const char* HDRDisplayReason(bool a_known) const;
		void RefreshSDRWhite();
		bool EnsureHDRTargets(UINT a_width, UINT a_height);
		HRESULT RecordOutput(ID3D12GraphicsCommandList* a_list, ID3D12Resource* a_source, ID3D12Resource* a_destination,
			bool a_prepared, DXGI_COLOR_SPACE_TYPE& a_colorSpace);
		HMODULE interposer_{};
		std::array<HMODULE, 6> runtimeModules_{}; // Retained with this process-resident owner.
		PFun_slInit* init_{};
		PFun_slSetFeatureLoaded* loadFeature_{};
		PFun_slSetD3DDevice* setDevice_{};
		PFun_slIsFeatureSupported* supported_{};
		PFun_slGetFeatureFunction* featureFunction_{};
		PFun_slUpgradeInterface* upgrade_{};
		PFun_slGetFeatureRequirements* requirements_{}; // Optional: diagnostics and VSync policy only.
		SessionAPI api_{};
		Session session_;
		XeFGPresenter xefg_;
		std::atomic<bool> xefgTensorRequested_{};
		std::atomic<std::uint32_t> xefgOptions_{1};
		XeSSUpscaler xess_;
		FSRUpscaler fsr_;
		UINT adapterVendor_{};
		bool nvidiaInitialized_{}, nvidiaSessionStarted_{};
		FrameGenerationProvider provider_{FrameGenerationProvider::NVIDIA};
		std::atomic<FrameGenerationProvider> requestedProvider_{FrameGenerationProvider::NVIDIA};
		std::atomic<VSyncMode> vsyncMode_{VSyncMode::Auto};
		mutable std::mutex vsyncMutex_;
		VSyncObservation vsyncState_;
		Microsoft::WRL::ComPtr<IDXGIFactory> nativeFactory_, streamlineFactory_;
		DXGI_SWAP_CHAIN_DESC presenterDesc_{};
		std::string providerStatus_{"NVIDIA presenter"};
		// Why frame generation and NR are off after a refused guide copy; empty
		// otherwise. Cleared when the guide textures are released.
		std::string guideRefusal_;
		bool providerSwitchPending_{}, cameraAvailable_{}, recreateXeFG_{}, nvidiaNeedsPresent_{};
		bool providerCapabilitiesKnown_{}, nativePresenterFallback_{}, fallbackPrepared_{};
		PresenterReplacement presenterReplacement_;
		FrameGenerationProvider replacementProvider_{FrameGenerationProvider::XeFG};
		ANR::Host anr_;
		std::uint32_t replacementFrame_{};
		HRESULT ReleasePresenter(SwapChain& wrapper);
		void CountRealPresentForTransition();
		sl::Result reportedStateQueryResult_{ sl::Result::eOk };
		sl::Result reportedOptionsResult_{ sl::Result::eOk };
		std::atomic<bool> dlssgVSyncOffRequired_{};
		int reportedVSyncHint_{-1};
		MFGUnlock mfgUnlock_;
		bool rtx30LegacyDLSSG_{};
		std::atomic<sl::ReflexMode> reflexMode_{ sl::ReflexMode::eLowLatency };
		std::atomic<DlssgPreset> preset_{ DlssgPreset::B };
		std::atomic<bool> releaseForPreset_{};
		std::atomic<bool> xefgVSyncCadence_{};
        std::atomic<CommunityLensMode> communityLens_{ CommunityLensMode::WithHUD };
        std::atomic<bool> xefgFrameTime_{ true }, xefgOnlyGenerated_{}, xefgTagGenerated_{}, xefgGpuInputWait_{}, xefgFlipMetering_{true};
		std::atomic<float> xefgSceneChange_{ XeFGDefaultSceneChangeThreshold };
		std::atomic<int> anrInputReuseOverride_{ static_cast<int>(ANR::InputReuseOverride::Auto) };
		std::atomic<bool> nvidiaOverlapNextFrame_{};
		bool nvidiaOverlapLogged_{}; // Present thread.
		std::uint64_t frameGenerationTimingKey_{ ~0ull }; // Present thread; the configuration being timed.
		// Present thread: VRAM before the last frame-generation change, sampled again when due.
		std::string vramChange_;
		std::uint64_t vramBeforeBytes_{}, vramEstimatesBefore_{};
		std::chrono::steady_clock::time_point vramSampleDue_{};
		std::atomic<std::chrono::steady_clock::rep> videoMemoryFullAt_{};
		const VideoMemoryTelemetry::Snapshot& SampleVideoMemory();
		void MarkVideoMemoryFull();
		// Per-window CPU samples for the input-reuse A/B; logged and cleared every 600 presents.
		std::vector<float> xefgReuseMs_, xefgSleepMs_;
		std::atomic<bool> xefgModelBeatRequested_{};
		XeFGModelBeat xefgModelBeat_;
		NRModelActivity xefgFrameModel_{};
		std::uint32_t xefgFrameId_{};
		bool xefgBeatPaced_{}, xefgFrameAlternate_{};
		double xefgBeatHoldMs_{}, xefgFrameReuseMs_{};
		std::chrono::steady_clock::time_point xefgSubmitTime_{};
		double xefgPreviousHostUs_{}, xefgPreviousInnerUs_{};
		std::uint64_t xefgTraceFrames_{};
		bool xefgTraceRequested_{};
		bool xefgReuseWindowGpu_{};
		SlowPresentGate slowPresent_;
		ID3D12PipelineLibrary* IntelPipelines(PipelineCache& cache, const char* name, HMODULE runtime);
		// Each Intel SDK copy keeps its own pipeline cache.
		PipelineCache xefgPipelines_, xefgTensorPipelines_, xessPipelines_;
		PipelineCache& XeFGPipelineCache() { return xefg_.TensorWanted() ? xefgTensorPipelines_ : xefgPipelines_; }
		XeFGSettleGate xefgSettle_;
		FocusResumeGuard focusResumeGuard_;
		std::chrono::steady_clock::time_point lastHostFrame_{};
		UINT adapterDevice_{};
		LARGE_INTEGER adapterDriver_{};
		std::string adapterName_;
		std::uint64_t presenterPresents_{}; // Since the current presenter was created.
		bool presenterReplaced_{}; // ApplyProviderSwitch replaced it during this Present.
		std::atomic<int> outputFPSLimit_{ 0 };
		std::atomic<int> frameLimit_{ 0 };
		std::atomic<float> steadyRenderedFPS_{ 0 };
		std::atomic<bool> steadyWithXeFG_{};
		// Render thread only. The output cap Present hands the limiters this frame.
		SteadyPacing steadyPacing_;
		std::chrono::steady_clock::time_point steadyLast_{};
		unsigned steadyOutputs_{}; // Outputs per rendered frame when Steady last measured.
		std::uint32_t frameOutputIntervalUs_{}; // 0 = no cap
		// The output interval the limiter applies this frame, in microseconds.
		std::uint32_t UpdateFrameLimit();
		mutable std::mutex presentationFeedbackMutex_;
		PresentationFeedbackTracker presentationFeedback_;
		std::uint64_t presentationQueryFailures_{};
		std::int64_t presentationQpcFrequency_{};
		std::uint64_t neuralTimestampFrequency_{};
		bool timerReported_{}; // Stage timer availability was logged.
		RuntimeDiagnostics runtimeDiagnostics_;
		mutable std::mutex generationMutex_;
		GenerationRequest generationRequest_;
		Interop interop_;
		D3D11FrameEnd frameEnd_; // NVIDIA only; stays empty on other GPUs.
		DeviceLossDiagnostics deviceLoss_;
#if defined(ARP_DEVELOPER_DIAGNOSTICS)
		TheosRenderPipeline::SourceOutputCapture outputCapture_;
#endif
		Microsoft::WRL::ComPtr<ID3D11Device> device11_;
		Microsoft::WRL::ComPtr<ID3D11DeviceContext> context11_;
		Microsoft::WRL::ComPtr<ID3D12Device> device12_;
		Microsoft::WRL::ComPtr<ID3D12Device> upgradedDevice12_;
		Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue_;
		Microsoft::WRL::ComPtr<IDXGISwapChain> retainedNative_;
		// Same-provider XeFG rebuilds keep the actual HWND owner, independent of
		// the retired Intel proxy. Also supplies a native fallback on SDK refusal.
		Microsoft::WRL::ComPtr<IDXGISwapChain> replacementNative_;
		SharedTexture motion_, depth_, ui_, hudless_, earlyNeuralColor_, objectMask_, warpObjectMask_, worldUI_;
        bool objectMaskCurrent_{};
        bool warpObjectMaskRefused_{};
        bool objectMaskRefused_{}; // Its shared texture could not be created; normal NR for the session.
        bool CopyObjectMask(FrameExtent extent);
#if !defined(TRP_NO_NEURAL_RENDERING)
		std::unique_ptr<NeuralPass> neuralPass_;
		NeuralRuntimeAvailability neuralAvailability_; // Protected by neuralMutex_.
		const char* neuralReportedUnavailable_{};
		// Runtimes refused for this GPU this session, and the GPU's CUDA compute capability (-1 = not queried).
		// Each refused runtime with the note shown while it stays selected.
		std::vector<std::pair<std::filesystem::path, std::string>> neuralRefusedRuntimes_; // Protected by neuralMutex_.
		int neuralComputeCapability_{ -1 };
        NeuralRendering::NeuralCapability neuralCapability_{};
        NeuralRendering::NeuralAdmissionCache neuralAdmissionCache_;
        std::string neuralAdmissionReason_;
		std::filesystem::path neuralLoggedRuntime_; // Last runtime Automatic or a fallback chose.
		// Requires neuralMutex_. Picks Automatic's runtime for this GPU once the
		// device exists, and replaces a refused runtime with Automatic's choice.
		// Returns the refusal note while it applies, or nullptr.
		const std::string* SelectNeuralRuntime(NeuralOptions& options);
        void LogNeuralDecision(const char* origin); // caller holds neuralMutex_
		// Requires neuralMutex_. Refuses a runtime for the session and switches.
		void RefuseNeuralRuntime(const std::filesystem::path& runtime, const std::string& reason, std::string_view advice);
		// After a failed NR Record: true when NGX refused to create the feature,
		// so nothing was recorded and NR moves to the next runtime instead of failing.
#endif
		std::unique_ptr<HDRPass> hdrPass_;
		std::unique_ptr<WorldUIComposePass> worldUIComposePass_;
		struct Reflex2MatrixUpdate
		{
			bool active{};
			std::size_t slot{};
			Reflex2::Settings settings{};
			DirectX::XMFLOAT4X4 renderedWorldToView{};
			DirectX::XMFLOAT4X4 renderedViewToClip{};
		};
		void RecordReflex2Warp(ID3D12GraphicsCommandList* list, ID3D12Resource* destination, ID3D12Resource* composed,
			bool prepared, bool generationAllowed, bool transitionBlocked, bool windowFocused,
			bool rendererHDR, bool hdrLayersComposed, Reflex2MatrixUpdate& outMatrixUpdate,
			int& outPostFgSnapshotSlot);
		void RefreshReflex2MatrixBeforeSubmit(const Reflex2MatrixUpdate& update);
		// Borrowed from the presenter until ReleasePresenter. Keep the actual
		// presenting queue for live enablement without owning the swapchain.
		IDXGISwapChain* reflex2Chain_{};
		Microsoft::WRL::ComPtr<ID3D12CommandQueue> reflex2Queue_;
		mutable std::mutex reflex2Mutex_;
		Reflex2::Settings reflex2Settings_{};
		Reflex2::StreamlineDiscovery reflex2Discovery_{};
		Reflex2::RuntimeProbeResult reflex2Probe_{};
		bool reflex2ProbeDone_{};
		Reflex2::Telemetry reflex2Telemetry_{};
		std::unique_ptr<Reflex2::LatewarpPass> reflex2Pass_;
		Reflex2::SensitivityCalibrator reflex2Calibrator_{};
		sl::Constants reflex2PrevCamera_{};
		bool reflex2PrevCameraValid_{};
		sl::Constants reflex2FramePrevCamera_{};
		bool reflex2FramePrevCameraValid_{};
		Reflex2::OrbitArm reflex2PrevOrbitArm_{};
		Reflex2::OrbitArm reflex2FramePrevOrbitArm_{};
		Reflex2::OrbitArm reflex2FrameCurOrbitArm_{};
		struct Reflex2PollEntry
		{
			std::int64_t x{};
			std::int64_t y{};
			std::int64_t qpc{};
			bool valid{};
		};
		std::array<Reflex2PollEntry, 4> reflex2PollHist_{};
		bool reflex2PrevFirstPerson_{ true };
		bool reflex2PrevFirstPersonValid_{ false };
		std::int64_t reflex2PrevPolledX_{}, reflex2PrevPolledY_{};
		std::int64_t reflex2PrevPolledQpc_{};
		std::int64_t reflex2FramePrevPolledX_{}, reflex2FramePrevPolledY_{};
		std::int64_t reflex2FramePrevPolledQpcX_{}, reflex2FramePrevPolledQpcY_{};
		bool reflex2FramePrevPolledValidX_{}, reflex2FramePrevPolledValidY_{};
		std::int64_t reflex2FramePolledX_{}, reflex2FramePolledY_{};
		std::int64_t reflex2FramePolledQpcX_{}, reflex2FramePolledQpcY_{};
		std::int64_t reflex2FrameCaptureQpc_{};
		std::uint64_t reflex2PrevGamePolls_{};
		bool reflex2FramePrepared_{};
		bool reflex2HudlessCurrent_{};
		bool reflex2ObjectsCurrent_{};
		bool reflex2LoggedActive_{};
		std::string reflex2LastLoggedStatus_;
		std::uint64_t reflex2LogCounter_{};
		// Renderer-owned HDR output (render thread except the guarded settings/state).
		mutable std::mutex hdrMutex_;
		HDROutput::Settings hdrSettings_;
		HDROutputState hdrState_;
		std::unique_ptr<HDROutputPass> hdrOutputPass_;
		Microsoft::WRL::ComPtr<IDXGIFactory1> hdrFactory_;
		HWND window_{};
		HMONITOR hdrMonitor_{};
		std::uint32_t hdrPollCountdown_{};
		std::uint64_t hdrTimestampFrequency_{};
		std::array<wchar_t, 32> hdrDeviceName_{}, hdrSDRDevice_{};
		float hdrSDRWhiteNits_{};
		std::uint32_t hdrSDRPolls_{};
		bool hdrNative_{}, hdrRequested_{}, hdrDisplay_{}, hdrFrameTagged_{}, hdrColorSpaceApplied_{};
		// Replaces a ReShade screenshot of the UI-only source runtime with the
		// final real frame. Failures keep ReShade's file and never fault rendering.
		FinalFrameCapture screenshotCapture_;
		ScreenshotWorker screenshotWriter_;
		std::string screenshotPath_;
		EngineScreenshot::Request screenshotPhoto_;  // a flag-only request: the writer finds the photo
		int screenshotQuality_{};
		bool screenshotRecorded_{}, screenshotFaultLogged_{};
		NeuralHistory neuralHistory_;
		mutable std::mutex neuralMutex_;
		NeuralOptions neuralOptions_;
		NeuralRendering::CompareSettings neuralCompare_; // Protected by neuralMutex_.
		NeuralOptions frameNeuralOptions_;
		NeuralSnapshot neuralSnapshot_;
		NeuralRendering::Recovery neuralRecovery_;
		std::atomic<bool> neuralRetryRequested_{};
        StateLogLimiter<NRDiagnosticState> nrDiagnosticLog_;
		sl::Constants frameConstants_{};
		bool neuralEligible_{};
		bool frameNeuralReset_{};
		bool neuralRecoveryReset_{};
		bool frameNeuralModelChanged_{};
		bool neuralFrameBegun_{}, neuralEvaluatedEarly_{};
		Microsoft::WRL::ComPtr<ID3D11Texture2D> uiSource_;
		Microsoft::WRL::ComPtr<ID3D11Texture2D> worldUISource_;
		std::vector<WorldAttachedUI::MotionEntry> worldUIMotion_;
		D3D11FrameCopy::Depth depthCopy_;
		std::filesystem::path directory_;
		static constexpr std::uint32_t TransitionWarmupPresents = 3;
		std::atomic_bool transitionBlocked_{ true };
		std::atomic_bool neuralTransitionBlocked_{ true };
		std::atomic<std::uint32_t> transitionWarmupPresents_{};
		bool attempted_{ false }, ready_{ false }, enabled_{ false };
		HRESULT fault_{ S_OK };
		std::string status_{ "not requested" };
	};
}
