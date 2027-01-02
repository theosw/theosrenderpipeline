#if defined(TRP_DLSSG_PASCAL)
#include "DlssgPascal.h"
#include "DlssgPascalSwitch.h"
#endif
#include "ReShadeIntegration.h"
#include "../EngineScreenshot.h"
#include "../DxgiEntryHook.h"
#include "SourceDLSSGBackend.h"
#include "Reflex2PresentHook.h"
#include "AdapterInventory.h"
#include "XeFGLayerSelection.h"
#include "../../third_party/amd-nr/trp_diagnostics.h"
#include <PCH.h>
#include "NeuralFrameEligibility.h"
#include "CommunityShaderIntegration.h"
#include "SourceDLSSGSwapChain.h"
#include "PresenterReleaseProbe.h"
#include "SourceRuntimeModuleDiagnostic.h"
#include "DlssgOverride.h"
#include "DlssgLiteBlending.h"
#include "StreamlineRuntimeFolder.h"
#include "../PluginPaths.h"
#include "../NeuralObjectHooks.h"
#include "../ScreenshotFile.h"
#include "../RenderPipeline.h"
#include "../PerformanceTuning.h"
#include "../OverlayUI.h"
#include "../VideoMemoryTelemetry.h"
#include "SourceFrameGeneration.h"
#include "StartupFallback.h"
#include "../SessionDegradationLog.h"
#include "../StartupHints.h"
#include <d3dcompiler.h>
#include <chrono>
#include <limits>
#include <thread>
#if !defined(TRP_NO_NEURAL_RENDERING)
#include "NeuralRenderingFeatureSession.h"
#include "NeuralResearch.h"
#include "NeuralAdmission.h"
#include "NeuralRuntimeKernels.h"
#include "NeuralRuntimeCompatibility.h"
#endif

namespace TheosRenderPipeline::SourceDLSSG
{
	namespace
	{
		constexpr std::array<const wchar_t*, 6> kStreamlineModules{
			L"nvngx_dlssg.dll", L"sl.common.dll", L"sl.dlss_g.dll",
			L"sl.interposer.dll", L"sl.pcl.dll", L"sl.reflex.dll"
		};
#if defined(TRP_DLSSG_PASCAL)
        const char* PascalLayersUnavailable()
        {
            return DlssgPascal::LayersUnavailable(CommunityShaders::Active(), RenderPipeline::GetSingleton()->mNativeUI,
                SourceFrameGeneration::GetSingleton()->settings.nativeUICompositionMode);
        }
#endif

		void LogStreamlineCapture(const DxgiEntryHook::NativeSwapChainCaptureScope& capture, const char* phase)
		{
			logger::info("[Reflex2] Streamline {} native swapchain and present queue captured={} observing CreateSwapChain={} CreateSwapChainForHwnd={}",
				phase, capture.chain && capture.queue, capture.observingCreate, capture.observingCreateForHwnd);
		}

		bool IsWindowFocused(HWND a_window)
		{
			if (!a_window || !::IsWindow(a_window)) { return true; }
			if (::IsIconic(a_window)) { return false; }
			const HWND foreground = ::GetForegroundWindow();
			if (!foreground) { return false; }
			return foreground == a_window || ::IsChild(a_window, foreground) ||
				::GetWindow(foreground, GW_OWNER) == a_window;
		}

		// Dialogue can leave both the simulation and the look controls active.
		// Only query Skyrim's UI on the game side, never from a native Present.
		bool DialogueOpen()
		{
			auto* ui = RE::UI::GetSingleton();
			return ui && ui->IsMenuOpen(RE::DialogueMenu::MENU_NAME);
		}
	}
	using Microsoft::WRL::ComPtr;
	void Backend::ConfigurePreset(DlssgPreset a_preset)
	{
		const auto old = preset_.exchange(a_preset, std::memory_order_relaxed);
		LiteBlending::Configure(UsesLiteBlending(a_preset));
		if (old != a_preset && UsesUIRecomposition(old) == UsesUIRecomposition(a_preset)) {
			releaseForPreset_.store(true, std::memory_order_relaxed);
		}
	}
	Backend& Backend::Get()
	{
		// Streamline owns background work and DXGI proxies. Keep its module and
		// devices alive until process exit; no uncertain DLL-unload ordering.
		static auto* backend = new Backend;
		return *backend;
	}
	bool Backend::Check(HRESULT a_result, const char* a_operation, const char* a_source)
	{
		// Interop Begin/Drain results are checked immediately, so a pending
		// extended wait belongs to this operation. A crawling fence is a slow
		// GPU; a frozen one that times out suggests a stalled dependency.
		const auto& failure = interop_.LastFailure();
		RetirementWaitDiagnostics wait;
		const bool extendedWait = interop_.TakeExtendedWait(wait);
		const auto routing = RouteCheck(a_result, fault_, failure, extendedWait ? &wait : nullptr);
		if (routing.logExtendedWait) {
			logger::warn("[{}] {} waited {} ms ({} slices) for {} retirement target={} completed={}->{} result=0x{:08X}",
				a_source, a_operation, wait.elapsedMs, wait.slices, WorkName(wait.work),
				wait.target, wait.completedAtStart, wait.completedAtEnd, static_cast<std::uint32_t>(wait.result));
		}
		if (SUCCEEDED(a_result)) { return true; }
		if (routing.latch) {
			fault_ = a_result;
			status_ = std::format("{} failed HRESULT=0x{:08X}", a_operation, static_cast<std::uint32_t>(a_result));
			logger::error("[{}] {}", a_source, status_);
			deviceLoss_.Report(a_result, a_operation, FrameIndex(),
				device11_.Get(), device12_.Get(), failure);
		}
		return false;
	}
	bool Backend::Check(sl::Result a_result, const char* a_operation)
	{
		if (a_result == sl::Result::eOk) { return true; }
		const auto detail = std::format("{} Streamline result={}", a_operation, static_cast<std::uint32_t>(a_result));
		return Check(E_FAIL, detail.c_str());
	}
	bool Backend::CheckXeFG(HRESULT result)
	{
		// Read the diagnostic only after the SDK operation has finished. Taking
		// c_str() in another argument can precede a mutation of that string.
		return Check(result, xefg_.Status().c_str(), "XeFG");
	}
	bool Backend::CheckSession(bool a_result)
	{
		const auto& s = session_.Snapshot();
		if (a_result) {
			if (s.stateQueryResult == sl::Result::eWarnOutOfVRAM || s.optionsResult == sl::Result::eWarnOutOfVRAM) {
				MarkVideoMemoryFull();
			}
			if (s.stateQueryResult != reportedStateQueryResult_) {
				if (s.stateQueryResult == sl::Result::eWarnOutOfVRAM) {
					logger::warn("[SourceDLSSG] DLSS-G state eWarnOutOfVRAM frame={} warnings={}; VRAM budget warning; frame generation settings unchanged",
						s.frameIndex, s.stateWarnings);
				}
				reportedStateQueryResult_ = s.stateQueryResult;
			}
			if (s.optionsResult != reportedOptionsResult_) {
				if (s.optionsResult == sl::Result::eWarnOutOfVRAM) {
					logger::warn("[SourceDLSSG] DLSS-G options eWarnOutOfVRAM frame={} warnings={}; options applied; continuing presentation",
						s.frameIndex, s.optionsWarnings);
				} else if (reportedOptionsResult_ == sl::Result::eWarnOutOfVRAM && s.optionsResult == sl::Result::eOk) {
					logger::info("[SourceDLSSG] DLSS-G options budget warning cleared frame={} warnings={}", s.frameIndex, s.optionsWarnings);
				}
				reportedOptionsResult_ = s.optionsResult;
			}
			// NVIDIA's hint for whether to offer VSync with DLSS-G; logged for diagnosis only.
			if (s.stateQueries && int(s.state.bIsVsyncSupportAvailable) != reportedVSyncHint_) {
				reportedVSyncHint_ = int(s.state.bIsVsyncSupportAvailable);
				logger::info("[SourceDLSSG] DLSS-G reports VSync support available={} frame={}", reportedVSyncHint_ != 0, s.frameIndex);
			}
			return true;
		}
		const auto detail = std::format("session {} failure={} result={} frame={}",
			s.operation, static_cast<int>(s.failure), static_cast<int>(s.result), s.frameIndex);
		return Check(E_FAIL, detail.c_str());
	}
	bool Backend::Load(const std::filesystem::path& a_directory)
	{
		using namespace TheosRenderPipeline::PluginPaths;
		if (!a_directory.is_absolute()) {
			return Check(E_INVALIDARG, "Streamline directory must be absolute");
		}
		if (::GetModuleHandleW(L"PDPerfPlugin.dll") || ::GetModuleHandleW(L"SkyrimUpscaler.dll")) {
			return Check(E_UNEXPECTED, "another frame-generation mod is already loaded; disable the competing mod");
		}
		directory_ = Normalize(a_directory);
		// An RTX 20/30 refusal decided before anything is loaded or patched (driver too old,
		// compatibility switched off, adapter not identified) costs frame generation only:
		// Streamline is never loaded and CreateSwapChain continues on the startup transport.
		if (!mfgUnlock_.SelectAdapter(device12_.Get(), adapterDriver_)) { return Check(DXGI_ERROR_UNSUPPORTED, mfgUnlock_.Snapshot().status.c_str()); }
		// RTX 20 needs the 310.9.1 set; RTX 30 also runs the newer DLSS-G unless kept on it.
		if (UsesBackportStreamline(mfgUnlock_.Snapshot().UsesTuringUnlock(), mfgUnlock_.Snapshot().UsesAmpereUnlock(), rtx30LegacyDLSSG_)) {
			const auto backport = BackportStreamlineDirectory(directory_);
			std::error_code error;
			if (std::filesystem::is_regular_file(backport / L"nvngx_dlssg.dll", error) &&
				std::filesystem::is_regular_file(backport / L"sl.interposer.dll", error)) {
				logger::info("[SourceDLSSG] {} uses the DLSS-G 310.9.1 set: {}",
					mfgUnlock_.Snapshot().UsesTuringUnlock() ? "Turing RTX" : "RTX 30 (RTX30LegacyDLSSG)", backport.string());
				directory_ = backport;
			} else {
				logger::warn("[SourceDLSSG] DLSS-G 310.9.1 folder {} is missing; using {}", backport.string(), directory_.string());
			}
		}
		logger::info("[SourceDLSSG] startup stage=module-ownership directory={} communityShaders={}", directory_.string(), CommunityShaders::Active());
		// Keep one owner for the configured modules. Versions do not gate loading.
		for (const auto* name : kStreamlineModules) {
			bool allowSeparate = CommunityShaders::Active();
			// ANR's runtime shares its file name with NVIDIA's DLSS-G module, loaded
			// from ANR's own folder; allow Streamline to load NVIDIA's copy alongside it.
			if (std::wstring_view(name) == L"nvngx_dlssg.dll" && anr_.RuntimeLoaded()) { allowSeparate = true; }
			if (HasConflictingLoadedModule(directory_ / name, allowSeparate)) {
				return Check(E_UNEXPECTED, std::format("{} already loaded by another owner", std::filesystem::path(name).string()).c_str());
			}
		}
		if (!mfgUnlock_.BeforeStreamline(device12_.Get(), directory_)) { return Check(DXGI_ERROR_UNSUPPORTED, mfgUnlock_.Snapshot().status.c_str()); }
		logger::info("[SourceDLSSG] startup stage=load-interposer");
		interposer_ = ::LoadLibraryExW((directory_ / L"sl.interposer.dll").c_str(), nullptr,
			LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
		if (!interposer_) { return Check(HRESULT_FROM_WIN32(::GetLastError()), "load interposer"); }
		auto load = [&](auto& function, const char* name) {
			function = reinterpret_cast<std::remove_reference_t<decltype(function)>>(::GetProcAddress(interposer_, name));
			return function != nullptr || Check(E_NOINTERFACE, name);
		};
		if (!load(init_, "slInit") || !load(loadFeature_, "slSetFeatureLoaded") ||
			!load(setDevice_, "slSetD3DDevice") || !load(supported_, "slIsFeatureSupported") ||
			!load(featureFunction_, "slGetFeatureFunction") || !load(upgrade_, "slUpgradeInterface") ||
			!load(api_.newFrameToken, "slGetNewFrameToken") || !load(api_.setConstants, "slSetConstants") ||
			!load(api_.setTag, "slSetTag")) { return false; }
		requirements_ = reinterpret_cast<PFun_slGetFeatureRequirements*>(::GetProcAddress(interposer_, "slGetFeatureRequirements"));
		const auto discovery = Reflex2::StreamlineDiscovery::Prepare(
			Reflex2Configuration(), PluginPaths::Directory(), directory_);
		const wchar_t* paths[]{ directory_.c_str(), discovery.extraDirectory.c_str() };
		const sl::Feature features[]{ sl::kFeatureReflex, sl::kFeatureDLSS_G };
		sl::Preferences preferences{};
		preferences.pathsToPlugins = paths;
		preferences.numPathsToPlugins = discovery.extraDirectory.empty() ? 1 : 2;
		preferences.featuresToLoad = features;
		preferences.numFeaturesToLoad = 2;
		preferences.renderAPI = sl::RenderAPI::eD3D12;
		preferences.engine = sl::EngineType::eCustom;
		preferences.engineVersion = "TheosRenderPipeline 0.1";
		// Share the project identity with the D3D11 DLSS backend.
		preferences.projectId = "f1b2e5d8-9c4a-4e7b-8a36-5d2e90c47a11";
		preferences.flags = sl::PreferenceFlags::eDisableCLStateTracking |
			sl::PreferenceFlags::eUseManualHooking | sl::PreferenceFlags::eUseDXGIFactoryProxy;
		preferences.logLevel = sl::LogLevel::eDefault;
		preferences.logMessageCallback = StreamlineLogCallback;
		logger::info("[SourceDLSSG] startup stage=slInit");
		if (!Check(init_(preferences, sl::kSDKVersion), "slInit")) { return false; }
		{
			std::scoped_lock lock(reflex2Mutex_);
			reflex2Discovery_ = discovery;
			reflex2ProbeDone_ = false; // A provider switch may follow a menu probe.
		}
		if (!discovery.extraDirectory.empty()) {
			logger::info("[Reflex2] included isolated latewarp directory at Streamline startup");
		}
		for (const auto feature : features) {
			const auto operation = std::format("slSetFeatureLoaded feature={}", feature);
			logger::info("[SourceDLSSG] startup stage={}", operation);
			if (!Check(loadFeature_(feature, true), operation.c_str())) { return false; }
		}
		logger::info("[SourceDLSSG] Streamline initialized from {} SDK=2.11.1 manual factory proxy; OTA disabled", directory_.string());
		return true;
	}
	void Backend::StreamlineLogCallback(sl::LogType a_type, const char* a_message)
	{
		const std::string_view message = a_message ? a_message : "";
		Backend::Get().runtimeDiagnostics_.Record(message);
		logger::info("[SourceDLSSG/SL {}] {}", static_cast<int>(a_type), message);
	}
	bool Backend::InitializeNvidia(const std::filesystem::path& directory)
	{
		if (nvidiaInitialized_) { return true; }
		if (!NvidiaFeaturesAvailable()) { return Check(DXGI_ERROR_UNSUPPORTED, "NVIDIA provider requires RTX hardware"); }
		MFGUnlock::StartupScope startupScope(mfgUnlock_);
		if (!Load(directory)) { return false; }
		void* upgraded = device12_.Get();
		mfgUnlock_.Prepare(device12_.Get(), directory_);
		device12_->AddRef();
		const auto upgradedResult = upgrade_(&upgraded);
		upgradedDevice12_.Attach(static_cast<ID3D12Device*>(upgraded));
		if (!Check(upgradedResult, "upgrade D3D12 device") || !upgradedDevice12_ ||
			!Check(setDevice_(device12_.Get()), "slSetD3DDevice")) { return false; }
		auto luid = device12_->GetAdapterLuid();
		sl::AdapterInfo info{};
		info.deviceLUID = reinterpret_cast<std::uint8_t*>(&luid);
		info.deviceLUIDSizeInBytes = sizeof(luid);
		for (const auto feature : { sl::kFeatureReflex, sl::kFeaturePCL, sl::kFeatureDLSS_G }) {
			const auto operation = std::format("slIsFeatureSupported feature={}", feature);
			logger::info("[SourceDLSSG] startup stage={}", operation);
			if (!Check(supported_(feature, info), operation.c_str())) { return false; }
		}
		ReadDLSSGRequirements();
		for (std::size_t index = 0; index < kStreamlineModules.size(); ++index) {
			const auto* name = kStreamlineModules[index];
			runtimeModules_[index] = TheosRenderPipeline::PluginPaths::RetainLoadedModule(directory_ / name);
			if (!runtimeModules_[index] && std::wstring_view(name) == L"nvngx_dlssg.dll" &&
				(runtimeModules_[index] = RetainNvidiaOverrideDlssg())) {
				// NVIDIA app's Frame Generation override supplied its own DLSS-G build.
				logger::warn("[SourceDLSSG] NVIDIA app frame generation override: DLSS-G loaded from {} instead of {}",
					PluginPaths::ModulePath(runtimeModules_[index]).string(), (directory_ / name).string());
				continue;
			}
			if (!runtimeModules_[index]) {
				const auto configured = directory_ / name;
				const auto attributes = GetFileAttributesW(configured.c_str());
				const bool exists = attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY);
				const auto otherPath = PluginPaths::ModulePath(GetModuleHandleW(name));
				const bool overrideObserved = runtimeDiagnostics_.FrameGenerationOverrideObserved();
				logger::error("[SourceDLSSG] module retention failed configured={} filePresent={} sameNameLoadedPath={} fgOverrideObserved={}",
					configured.string(), exists, otherPath.empty() ? "none" : otherPath.string(), overrideObserved);
				Check(E_FAIL, RuntimeModuleFailureMessage(std::filesystem::path(name).string(), overrideObserved).c_str());
				return false;
			}
			logger::info("[SourceDLSSG] loaded {}", (directory_ / name).string());
		}
		// Before slDLSSGSetOptions creates the feature; harmless on builds without Lite blending.
		LiteBlending::Install(runtimeModules_[0]);
		auto resolve = [&](sl::Feature feature, const char* name, auto& function) {
			void* address = nullptr;
			if (!Check(featureFunction_(feature, name, address), name) || !address) { return Check(E_NOINTERFACE, name); }
			function = reinterpret_cast<std::remove_reference_t<decltype(function)>>(address);
			return true;
		};
		if (!resolve(sl::kFeatureReflex, "slReflexSetOptions", api_.setReflexOptions) ||
			!resolve(sl::kFeatureReflex, "slReflexSleep", api_.reflexSleep) ||
			!resolve(sl::kFeatureReflex, "slReflexGetState", api_.getReflexState) ||
			!resolve(sl::kFeaturePCL, "slPCLSetMarker", api_.marker) ||
			!resolve(sl::kFeatureDLSS_G, "slDLSSGGetState", api_.getState) ||
			!resolve(sl::kFeatureDLSS_G, "slDLSSGSetOptions", api_.setOptions)) { return false; }
		mfgUnlock_.BindWrapper(reinterpret_cast<const void*>(api_.setOptions));
		nvidiaInitialized_ = true; return true;
	}
	void Backend::ReadDLSSGRequirements()
	{
		sl::FeatureRequirements requirements{};
		const auto result = requirements_ ? requirements_(sl::kFeatureDLSS_G, requirements) : sl::Result::eErrorMissingOrInvalidAPI;
		if (result != sl::Result::eOk) {
			logger::info("[SourceDLSSG] DLSS-G requirements unavailable result={}; VSync Auto follows the game", static_cast<int>(result));
			return;
		}
		using Flags = sl::FeatureRequirementFlags;
		const auto has = [&](Flags flag) { return requirements.flags & flag; };
		dlssgVSyncOffRequired_.store(has(Flags::eVSyncOffRequired), std::memory_order_relaxed);
		logger::info("[SourceDLSSG] DLSS-G requirements flags=0x{:X} vsyncOffRequired={} hardwareSchedulingRequired={} "
			"driver={} (requires {}) OS={} (requires {}); VSync Auto {}",
			static_cast<std::uint32_t>(requirements.flags), has(Flags::eVSyncOffRequired), has(Flags::eHardwareSchedulingRequired),
			requirements.driverVersionDetected.toStr(), requirements.driverVersionRequired.toStr(),
			requirements.osVersionDetected.toStr(), requirements.osVersionRequired.toStr(),
			has(Flags::eVSyncOffRequired) ? "turns VSync off while DLSS-G generates" : "follows the game");
	}
	bool Backend::UpgradeNvidiaFactory()
	{
		if (streamlineFactory_) { return true; }
		void* factory = nativeFactory_.Get();
		nativeFactory_.Get()->AddRef();
		const auto factoryResult = upgrade_(&factory);
		ComPtr<IDXGIFactory> upgradedFactory;
		upgradedFactory.Attach(static_cast<IDXGIFactory*>(factory));
		if (!Check(factoryResult, "upgrade factory") || !upgradedFactory) { return false; }
		streamlineFactory_ = upgradedFactory;
		return true;
	}
	bool Backend::EnterStartupTransport(const char* a_context)
	{
		if (!device12_ || !CanUseStartupTransport(fault_, device12_->GetDeviceRemovedReason(), presenterAttempted_)) { return false; }
		startupFailure_ = a_context ? std::format("{}: {}", a_context, status_) : status_;
		startupTransport_ = true;
		// This is a new, explicit transport state, not a repaired Streamline
		// session. Retain all partial SDK state; never call slInit again here.
		fault_ = S_OK;
		providerStatus_ = std::format("Normal presentation; frame generation, Reflex and NR unavailable: {}. Restart to retry.", startupFailure_);
		logger::warn("[FrameGeneration] {}", providerStatus_);
		// The menu explains this session with the same advice the startup dialog gives.
		Degradation::Note(Degradation::Reason::FrameGenerationStartup, startupFailure_);
		const auto hint = StartupHints::HintFor(startupFailure_, StartupHints::CurrentFacts(startupFailure_));
		if (!hint.empty()) { logger::info("[FrameGeneration] {}", hint); }
		return true;
	}
	HRESULT Backend::CreateSwapChain(IDXGIFactory* a_factory, ID3D11Device* a_device,
		const DXGI_SWAP_CHAIN_DESC& a_desc, const std::filesystem::path& a_directory, IDXGISwapChain** a_result)
	{
		if (!a_result) { return E_POINTER; }
		*a_result = nullptr;
		if (attempted_ || !a_factory || !a_device || !a_desc.OutputWindow ||
			a_desc.SampleDesc.Count != 1 || a_desc.SampleDesc.Quality != 0) { return E_INVALIDARG; }
		attempted_ = true;
		// No fake HDR reinterpretation. The native transport supports equal-format
		// copies; unsupported swapchain formats fail before Streamline is loaded.
		if (a_desc.BufferDesc.Format != DXGI_FORMAT_R8G8B8A8_UNORM &&
			a_desc.BufferDesc.Format != DXGI_FORMAT_B8G8R8A8_UNORM &&
			a_desc.BufferDesc.Format != DXGI_FORMAT_R10G10B10A2_UNORM &&
			a_desc.BufferDesc.Format != DXGI_FORMAT_R16G16B16A16_FLOAT) { return DXGI_ERROR_UNSUPPORTED; }
		ComPtr<IDXGIFactory5> capabilities;
		BOOL tearing = FALSE;
		if (FAILED(a_factory->QueryInterface(IID_PPV_ARGS(&capabilities))) ||
			FAILED(capabilities->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof(tearing))) || !tearing) {
			Check(DXGI_ERROR_UNSUPPORTED, "Streamline immediate presentation requires tearing support");
			return fault_;
		}
		device11_ = a_device;
		xefg_.SetLogger([](const char* text) { logger::info("[XeFG SDK] {}", text); });
		device11_->GetImmediateContext(&context11_);
		const auto diagnosticsPath = PluginPaths::Directory() / L"TheosRenderPipeline.Diagnostics.ini";
		deviceLoss_.Configure(DeviceLossDiagnostics::ReadDREDSetting(diagnosticsPath.c_str()));
		ComPtr<IDXGIDevice> dxgiDevice;
		ComPtr<IDXGIAdapter> adapter;
		if (!Check(device11_.As(&dxgiDevice), "D3D11 DXGI device") ||
			!Check(dxgiDevice->GetAdapter(&adapter), "D3D11 adapter") ||
			!Check(ReShadeIntegration::Get().CreateSourceDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, &device12_), "D3D12 device")) { return fault_; }
		DXGI_ADAPTER_DESC adapterDesc{};
		if (SUCCEEDED(adapter->GetDesc(&adapterDesc))) {
			adapterName_ = PluginPaths::ToUtf8(adapterDesc.Description);
			logger::info("[SourceDLSSG] rendering adapter={} vendor=0x{:04X} device=0x{:04X} LUID={:08X}:{:08X}",
				adapterName_, adapterDesc.VendorId, adapterDesc.DeviceId,
				static_cast<std::uint32_t>(adapterDesc.AdapterLuid.HighPart), adapterDesc.AdapterLuid.LowPart);
			const auto adapters = AdapterInventory::List(adapterDesc.AdapterLuid);
			logger::info("[SourceDLSSG] {} adapter(s) reported by Windows; {} other hardware GPU(s) besides the rendering one",
				adapters.size(), AdapterInventory::OtherHardware(adapters));
			for (std::size_t i = 0; i < adapters.size(); ++i) { logger::info("[SourceDLSSG] {}", AdapterInventory::Format(i, adapters[i])); }
		}
		if (ReShadeIntegration::Get().Blocked()) { logger::warn("[ReShade] {}", ReShadeIntegration::Get().Status()); }
		else { logger::info("[ReShade] {}", ReShadeIntegration::Get().Status()); }
		adapterVendor_ = adapterDesc.VendorId;
#if !defined(TRP_NO_NEURAL_RENDERING)
        neuralCapability_ = NeuralRendering::QueryNeuralHardware(adapterDesc.AdapterLuid, NeuralRendering::RuntimeKernelsSupported());
        neuralComputeCapability_ = neuralCapability_.architecture;
        pascalResearch_ = neuralCapability_.Pascal();
        logger::info("[SourceDLSSG] NVIDIA capability: vendor={} SM={} source={} device=0x{:04X} CUDA ready={} matched={} RTX features={}",
            neuralCapability_.nvidia, neuralCapability_.architecture,
            neuralCapability_.architecture ? "CUDA" : "device ID (CUDA did not report the architecture)",
            neuralCapability_.deviceId, neuralCapability_.cudaReady, neuralCapability_.adapterMatched, neuralCapability_.NvidiaFeatures());
#endif
#if defined(TRP_DLSSG_PASCAL)
        pascalSwitchSupport_ = PascalDisplayAdapter(neuralCapability_.nvidia,
            neuralCapability_.architecture, adapterDesc.DeviceId);
        if (pascalSwitchSupport_) {
            pascalAdmissionReason_ = DlssgPascal::AdmissionReason(adapterDesc.AdapterLuid);
            if (pascalAdmissionReason_ && RequestedProvider() == FrameGenerationProvider::Pascal) {
                logger::warn("[DLSSG Pascal] using XeFG: {}", pascalAdmissionReason_);
            }
        }
#endif
		adapterDevice_ = adapterDesc.DeviceId;
		providerCapabilitiesKnown_ = true;
		if (FAILED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &adapterDriver_))) { adapterDriver_ = {}; }
		nativeFactory_ = a_factory;
		// With Community Shaders, CS upscales; UpscaleType only selects TRP's own upscaler.
		const bool communityShaders = CommunityShaders::Active();
		// The host has already replaced DLSS/DLAA with XeSS on other GPUs.
		const bool xeSSStartup = !communityShaders && RenderPipeline::GetSingleton()->mUpscaleType == ::XeSS;
		const bool fsrStartup = !communityShaders && IsFSR(RenderPipeline::GetSingleton()->mUpscaleType);
		const auto configured = ConfiguredPresenter(RequestedProvider(), PascalSwitchSupport());
        const auto startup = SelectProviderStartup(xeSSStartup || fsrStartup || PascalSwitchSupport(),
            NvidiaFrameGenerationAvailable(), configured);
		RequestProvider(startup.requested);
		provider_ = startup.presenter;
		D3D12_COMMAND_QUEUE_DESC queueDesc{};
		queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
		if (anr_.TryOpenForStartup(device12_.Get(), provider_ == FrameGenerationProvider::ANR, providerStatus_)) {
			provider_ = FrameGenerationProvider::ANR;
			RequestProvider(FrameGenerationProvider::ANR);
		} else if (provider_ == FrameGenerationProvider::ANR) {
			const auto fb = SelectProviderStartup(xeSSStartup || fsrStartup, NvidiaFeaturesAvailable() && NvidiaFrameGenerationAvailable(), FrameGenerationProvider::NVIDIA);
			RequestProvider(fb.requested);
			provider_ = fb.presenter;
		}
		const bool anrStartup = UsesANR();
		nativePascalPresenter_ = PascalSwitchSupport() && provider_ == FrameGenerationProvider::NVIDIA;
		bool intelStartup = provider_ == FrameGenerationProvider::XeFG;
		// Keep the compatibility startup scope through swapchain creation and
		// the initial NVIDIA session, as on the accepted NVIDIA path.
		std::unique_ptr<MFGUnlock::StartupScope> nvidiaStartup;
		if (!intelStartup && !anrStartup && !NativePascalPresenter()) { nvidiaStartup = std::make_unique<MFGUnlock::StartupScope>(mfgUnlock_); }
		if (anrStartup) {
			logger::info("[ANR] startup selected a native DXGI presenter");
		} else if (NativePascalPresenter()) {
			LARGE_INTEGER frequency{}; QueryPerformanceFrequency(&frequency);
			logger::info("[DLSSG Pascal] experimental GTX 10 presenter; qpcFrequency={} latency/Reflex=unmeasured", frequency.QuadPart);
		} else if (intelStartup) {
			logger::info("[FrameGeneration] Intel startup uses XeFG/XeLL; NVIDIA runtimes are not initialized");
		} else if (!InitializeNvidia(a_directory) && !EnterStartupTransport()) { return fault_; }
		logger::info("[FrameGeneration] startup upscaler={} requested={} presenter={}",
			communityShaders ? "Community Shaders" : fsrStartup ? "FSR" : xeSSStartup ? "XeSS" : "DLSS/DLAA",
			ProviderName(RequestedProvider()), ProviderName(provider_));
		if ((!queue_ && !Check(device12_->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue_)), "presenting queue")) ||
			!Check(interop_.Initialize(device11_.Get(), device12_.Get(), queue_.Get()), "shared interop")) { return fault_; }
		if (NvidiaAdapter()) {
			if (const auto created = frameEnd_.Create(device11_.Get(), adapter.Get()); SUCCEEDED(created)) {
				logger::info("[SourceDLSSG] hidden D3D11 frame end created");
			} else {
				logger::warn("[SourceDLSSG] no hidden D3D11 frame end, fps may stay low after loading a save: 0x{:08X}",
					static_cast<std::uint32_t>(created));
			}
		}
#if defined(TRP_DLSSG_PASCAL)
        if (NativePascalPresenter()) {
            const auto* layers = PascalLayersUnavailable();
            const auto* reason = layers ? layers : DlssgPascal::NativeUnavailable(a_desc.BufferDesc.Width, a_desc.BufferDesc.Height,
                HDROutputConfiguration().enabled ? 0u : unsigned(a_desc.BufferDesc.Format));
            if (reason || !StartPascalPresenter()) {
                logger::warn("[DLSSG Pascal] using XeFG: {}", reason ? reason : pascalAdmissionReason_);
                nativePascalPresenter_ = false;
                intelStartup = true;
                provider_ = FrameGenerationProvider::XeFG;
                RequestProvider(provider_);
            }
        }
#endif
		interop_.Timer().SetSink([](void*, const D3D12StageSample& sample) {
			PerformanceTuning::GetSingleton()->RecordD3D12Stage(sample.stage, sample.ms, sample.frame, sample.bounded);
		}, nullptr);
#if !defined(TRP_NO_NEURAL_RENDERING)
		{
			// Automatic chose 310.8 before the GPU was known. No NR feature exists yet.
			std::scoped_lock lock(neuralMutex_);
			const auto before = neuralOptions_.runtimePath;
			if (const auto* note = SelectNeuralRuntime(neuralOptions_)) { neuralSnapshot_.fallback = *note; }
			if (neuralOptions_.runtimePath != before) { neuralAvailability_.Reset(); }
            LogNeuralDecision("startup device ready");
		}
#endif
		if (FAILED(queue_->GetTimestampFrequency(&hdrTimestampFrequency_))) { hdrTimestampFrequency_ = 0; }
#if !defined(TRP_NO_NEURAL_RENDERING)
		if (FAILED(queue_->GetTimestampFrequency(&neuralTimestampFrequency_)) || !neuralTimestampFrequency_) {
			neuralTimestampFrequency_ = 0;
			logger::warn("[DLSSNR Source] presenting queue does not expose GPU timestamp frequency; CPU boundary timing remains available");
		}
#endif
		if (!NativePascalPresenter() && !intelStartup && !anrStartup && !startupTransport_ && !UpgradeNvidiaFactory() && !EnterStartupTransport()) { return fault_; }
		auto desc = a_desc;
		window_ = a_desc.OutputWindow;
		{
			const auto hdr = HDROutputConfiguration();
			const char* reason = "not requested";
			if (hdr.enabled) {
				if (CommunityShaders::Active()) { reason = "Community Shaders owns HDR on this route"; }
				else if (!HDROutputEligibleFormat(a_desc.BufferDesc.Format)) { reason = "producer does not finish in 8-bit SDR"; }
				else if (anrStartup && !anr_.SupportsHDR10()) { reason = "ANR B19 supports SDR only (upgrade to B20 or newer for HDR10)"; }
				else { hdrNative_ = true; reason = "waiting for display state"; }
			}
			hdrRequested_ = hdr.enabled;
			std::scoped_lock lock(hdrMutex_);
			hdrState_.requested = hdr.enabled; hdrState_.native = hdrNative_; hdrState_.reason = reason;
			logger::info("[HDROutput] requested={} native={} gameFormat={} {}", hdr.enabled, hdrNative_,
				static_cast<int>(a_desc.BufferDesc.Format), reason);
		}
		desc.BufferDesc.Format = NativeFormat(a_desc.BufferDesc.Format);
		desc.BufferCount = NativeBufferCount();
		desc.Flags &= ~(0x2000u | 0x4000u);
		// The pinned DLSS-G runtime submits immediate Presents with ALLOW_TEARING,
		// including generation-off startup. DXGI requires this creation flag.
		desc.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
		desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
		presenterDesc_ = desc;
		ComPtr<IDXGISwapChain> native;

		// Upscaling and presentation are independent. XeSS also needs its SR
		// context when the saved presenter is NVIDIA.
		if (xeSSStartup &&
			!Check(xess_.Open(device12_.Get(), PluginPaths::IntelDirectory()), "XeSS context", "XeSS")) { return fault_; }
		// XeFG's startup check makes no presenter factory call: it loads Intel's SDK and
		// creates and destroys a probe context. A refusal (libxess_fg.dll missing, no
		// SM6.4, x2 unavailable) leaves the window without an owner, so the session
		// continues on the startup transport. An Unsafe result (E_UNEXPECTED) or a probe
		// context that could not be destroyed stays fatal.
#if defined(TRP_DLSSG_PASCAL)
        if (NativePascalPresenter()) {
            // Use the same disposable capability probe as live Apply. No HWND
            // or presentation queue changes owner during this check.
            const auto probe = xefg_.Probe(device12_.Get(), PluginPaths::IntelDirectory(), XeFGTensorRequested());
            if (FAILED(probe)) {
                if (!CanDegradeXeFGProbe(probe, device12_->GetDeviceRemovedReason(), xefg_.HasContext(), presenterAttempted_)) {
                    CheckXeFG(probe);
                    return fault_;
                }
                pascalXeFGRefusal_ = xefg_.Status();
            }
        }
#endif
		if (intelStartup && !CheckXeFG(xefg_.Probe(device12_.Get(), PluginPaths::IntelDirectory(), xefgTensorRequested_))) {
			if (!CanDegradeXeFGProbe(fault_, device12_->GetDeviceRemovedReason(), xefg_.HasContext(), presenterAttempted_) ||
				!EnterStartupTransport("Intel XeFG startup")) { return fault_; }
			// The transport is the presenter-less state the NVIDIA path already uses, and
			// no XeFG or XeLL call may follow. The saved provider request is unchanged.
			provider_ = FrameGenerationProvider::NVIDIA;
		}
		presenterAttempted_ = true; // Never fall back after any presenter factory call, even if it returns failure.
		IDXGISwapChain* capturedRealChain = nullptr;
		ComPtr<ID3D12CommandQueue> capturedRealQueue;
		{
			// Only Streamline hides the native queue. Capture it during creation
			// to allow enabling warp later, without installing a Present hook.
			const bool streamline = !anrStartup && !startupTransport_ && !NativePascalPresenter() && !intelStartup;
			DxgiEntryHook::NativeSwapChainCaptureScope capture(streamline ? nativeFactory_.Get() : nullptr, window_);
			if (anrStartup) {
				if (!Check(nativeFactory_->CreateSwapChain(anr_.Queue(), &desc, &native), "ANR native swapchain")) { return fault_; }
			} else if (NativePascalPresenter()) {
#if defined(TRP_DLSSG_PASCAL)
				// XeFG creates its physical HWND chain with a waitable latency
				// object. DXGI cannot add that flag when rebinding its queues.
				desc.Flags |= DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
				if (!Check(nativeFactory_->CreateSwapChain(nativePascalPresentQueue_.Get(), &desc, &native), "Pascal true native swapchain")) return fault_;
#endif
				providerStatus_ = "Experimental GTX 10 DLSS-G; latency/Reflex unmeasured";
			} else if (startupTransport_) {
				if (!Check(nativeFactory_->CreateSwapChain(queue_.Get(), &desc, &native), "normal startup transport")) { return fault_; }
			} else if (intelStartup) {
				if (!CheckXeFG(xefg_.Create(device12_.Get(), queue_.Get(), nativeFactory_.Get(), desc, XeFGStartupInvertedDepth(communityShaders), &native, 0,
						XeFGConfiguration(), IntelPipelines(XeFGPipelineCache(), xefg_.PipelineCacheName(), xefg_.RuntimeModule()), nullptr, XeFGVSyncCadence()))) { return fault_; }
				providerStatus_ = "Intel XeFG presenter; latency owner=XeLL";
			} else if (!Check(streamlineFactory_->CreateSwapChain(queue_.Get(), &desc, &native), "Streamline swapchain")) { return fault_; }
			capturedRealChain = capture.chain;
			capturedRealQueue = capture.queue;
			if (streamline) { LogStreamlineCapture(capture, "startup"); }
		}
		retainedNative_ = native;
		if (intelStartup) {
			reflex2Chain_ = xefg_.NativeSwapChain();
			reflex2Queue_ = xefg_.NativeQueue();
		} else if (anrStartup || startupTransport_ || NativePascalPresenter()) {
			reflex2Chain_ = native.Get();
			reflex2Queue_ = anrStartup ? anr_.Queue() : queue_.Get();
#if defined(TRP_DLSSG_PASCAL)
			if (NativePascalPresenter()) { reflex2Queue_ = nativePascalPresentQueue_; }
#endif
		} else {
			reflex2Chain_ = capturedRealChain;
			reflex2Queue_ = capturedRealQueue;
		}
		PollDisplayHDR(true);
		api_.context = this;
		api_.waitForInputReaders = [](void* context, void* fence, std::uint64_t value) {
			auto& owner = *static_cast<Backend*>(context);
			// Called after Present: the snapshot still holds that frame's mode.
			const bool overlap = owner.NvidiaOverlapNextFrame();
			if (overlap != owner.nvidiaOverlapLogged_) {
				owner.nvidiaOverlapLogged_ = overlap;
				logger::info("[SourceDLSSG] next-frame D3D11 wait for frame-generation inputs now {}",
					overlap ? "deferred to the first shared write (Lab)" : "at the start of the frame");
			}
			const auto result = owner.interop_.WaitForInputReaders(static_cast<ID3D12Fence*>(fence), value,
				owner.session_.Snapshot().GenerationActive(), overlap);
			if (FAILED(result)) {
				const auto& detail = owner.interop_.LastInputWait();
				logger::error("[SourceDLSSG] input reuse fence stage={} fence={} value={} hostIdentity={} referenceFenceOwner={} inputFenceOwner={}",
					detail.stage, fence, value, detail.hostIdentity, detail.referenceFenceOwner, detail.inputFenceOwner);
			}
			return owner.Check(result, "input reuse fence");
		};
		session_.RequestReflexMode(ReflexConfiguration());
		session_.RequestUIRecomposition(UIRecompositionConfiguration());
		session_.RequestOnlyGenerated(XeFGOnlyGenerated());
		// Steady measures first; only a Fixed cap applies from the first frame.
		session_.RequestOutputFrameLimitUs(static_cast<FrameLimitMode>(frameLimit_.load(std::memory_order_relaxed)) == FrameLimitMode::Fixed ?
			OutputFrameLimitUs(outputFPSLimit_.load(std::memory_order_relaxed)) : 0);
		if (!NativePascalPresenter() && !intelStartup && !anrStartup && !startupTransport_) {
			if (!CheckSession(session_.Start(api_, 1))) { return fault_; }
			nvidiaSessionStarted_ = true;
			mfgUnlock_.Tick();
			session_.SetMFGUnlockState(mfgUnlock_.Snapshot().UsesCompatibilityUnlock(), mfgUnlock_.Snapshot().Ready());
		}
		session_.RequestGeneration(GenerationConfiguration());
		auto* wrapper = new (std::nothrow) SwapChain(native.Get(), *this, a_desc.BufferDesc.Format);
		if (!wrapper) { return E_OUTOFMEMORY; }
		const auto rebuild = wrapper->RebuildBuffers();
		if (FAILED(rebuild)) { wrapper->Release(); return rebuild; }
		if (anr_.Active()) {
			if (FAILED(anr_.Attach(native.Get()))) {
				wrapper->Release();
				return Check(E_NOINTERFACE, "ANR async presenter swapchain"), fault_;
			}
		}
		ready_ = true;
		status_ = startupTransport_ || anrStartup || NativePascalPresenter() ? providerStatus_ : "source Streamline swapchain ready; generation off until valid inputs";
		logger::info("[SourceDLSSG] {} {}x{} format={} buffers={}", status_, desc.BufferDesc.Width, desc.BufferDesc.Height,
			static_cast<int>(desc.BufferDesc.Format), desc.BufferCount);
		*a_result = wrapper;
		return S_OK;
	}
	void Backend::ReleaseGuides()
	{
		motion_ = {}; depth_ = {}; ui_ = {}; hudless_ = {}; earlyNeuralColor_ = {}; objectMask_ = {}; warpObjectMask_ = {}; objectMaskCurrent_ = false; reflex2ObjectsCurrent_ = false; worldUI_ = {};
		uiSource_.Reset(); worldUISource_.Reset(); worldUIMotion_.clear(); depthCopy_.ResetViews();
		// New guide textures follow (a resize, a new presenter): try the copies once more.
		if (GuidesRefused()) {
			logger::info("[SourceDLSSG] guide textures released; frame generation and NR may resume with the new ones");
			guideRefusal_.clear();
			Degradation::Restored(Degradation::Reason::GuideRefused);
		}
	}
    bool Backend::CopyObjectMask(FrameExtent extent)
    {
        objectMaskCurrent_ = false;
        reflex2ObjectsCurrent_ = false;
#if !defined(TRP_NO_NEURAL_RENDERING)
        const bool wantNr = frameNeuralOptions_.enabled &&
            NeuralRendering::ObjectsInUse(frameNeuralOptions_.objectMasks, frameNeuralOptions_.EffectivePasses());
        const auto r2Cfg = Reflex2Configuration();
        const bool wantWarp = r2Cfg.enabled &&
            (NeuralObjects::CurrentFirstPerson() || (r2Cfg.allowThirdPerson && NeuralObjects::CurrentPlayer()));
        auto copy = [&](ID3D11Texture2D* source, SharedTexture& guide, bool& refused, bool& current, const char* name) {
            if (!source || refused) { return true; }
            if (!EnsureGuide(source, guide, DXGI_FORMAT_R32_FLOAT, extent, true)) {
                if (FAILED(fault_)) { return false; }
                refused = true;
                logger::warn("[{}] object mask unavailable for this session", name);
                return true;
            }
            if (!Check(interop_.CopyInputRegion(source, guide, extent), name)) { return false; }
            current = true;
            return true;
        };
        if (wantNr && !copy(NeuralObjects::Current(), objectMask_, objectMaskRefused_, objectMaskCurrent_,
                "NR object-classification copy")) { return false; }
        if (wantWarp && !copy(NeuralObjects::CurrentWarp(), warpObjectMask_, warpObjectMaskRefused_, reflex2ObjectsCurrent_,
                "Frame Warp object-classification copy")) { return false; }
#endif
        return true;
    }
	bool Backend::EnsureGuide(ID3D11Texture2D* a_source, SharedTexture& a_pair, DXGI_FORMAT a_format, FrameExtent a_extent, bool a_optional)
	{
		if (!a_source) { return false; }
		D3D11_TEXTURE2D_DESC desc{};
		a_source->GetDesc(&desc);
		if (!a_extent.width && !a_extent.height) { a_extent = {desc.Width, desc.Height}; }
		if (!a_extent.Fits(desc)) { return false; }
		desc.Width = a_extent.width; desc.Height = a_extent.height;
		if (a_format != DXGI_FORMAT_UNKNOWN) { desc.Format = a_format; }
		if (a_pair.texture11 && (a_pair.desc.Width != desc.Width || a_pair.desc.Height != desc.Height || a_pair.desc.Format != desc.Format)) {
			if (!Check(interop_.SignalD3D11(Work::FrameGeneration), "retire changed guide") ||
				!Check(interop_.Drain(), "drain changed guide")) { return false; }
			a_pair = {};
			if (&a_pair == &depth_) { depthCopy_.ResetViews(); }
		}
		if (a_pair.texture11) { return true; }
		desc.Usage = D3D11_USAGE_DEFAULT; desc.CPUAccessFlags = 0; desc.MiscFlags = 0;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
		if (&a_pair == &depth_) { desc.BindFlags |= D3D11_BIND_UNORDERED_ACCESS; }
		const auto allocation = interop_.CreateSharedTexture(desc, a_pair, a_optional);
		if (FAILED(allocation)) {
			logger::error("[SourceDLSSG] shared guide format={} size={}x{} bind=0x{:X} mip={} array={} result=0x{:08X}",
				static_cast<int>(desc.Format), desc.Width, desc.Height, desc.BindFlags, desc.MipLevels, desc.ArraySize,
				static_cast<std::uint32_t>(allocation));
			if (a_optional) { a_pair = {}; return false; }
		}
		return Check(allocation, "shared guide allocation");
	}
	bool Backend::CopyDepth(ID3D11Texture2D* a_depth)
	{
		if (!Check(interop_.BeforeSharedWrites(), "deferred input wait before depth copy")) { return false; }
		const FrameExtent extent{depth_.desc.Width, depth_.desc.Height};
		auto result = depthCopy_.Copy(context11_.Get(), a_depth, depth_.texture11.Get(), extent);
		const char* step = FAILED(result) ? D3D11FrameCopy::Depth::Name(depthCopy_.Refused()) : nullptr;
#if defined(TRP_GUIDE_REFUSAL_TEST)
		// Private test builds only: refuse the 600th depth copy, so a game run
		// shows frame generation working and then the refusal path. A shipped
		// plugin has no switch for this.
		static unsigned copies{};
		if (SUCCEEDED(result) && ++copies == 600) { result = E_INVALIDARG; step = "the test build's injected refusal"; }
#endif
		return GuideCopied(result, "depth copy", true, a_depth, depth_.texture11.Get(), extent, step);
	}
	bool Backend::CopyGuide(ID3D11Texture2D* a_source, const SharedTexture& a_destination, FrameExtent a_extent, const char* a_operation)
	{
		return GuideCopied(interop_.CopyInputRegion(a_source, a_destination, a_extent), a_operation, false,
			a_source, a_destination.texture11.Get(), a_extent, nullptr);
	}
	bool Backend::GuideCopied(HRESULT a_result, const char* a_operation, bool a_untouched, ID3D11Texture2D* a_source,
		ID3D11Texture2D* a_destination, FrameExtent a_extent, const char* a_step)
	{
		if (SUCCEEDED(a_result)) { return true; } // Ask the device only about a failure.
		if (RouteGuideCopy(a_result, device11_->GetDeviceRemovedReason(), a_untouched) == GuideCopyRouting::Fault) {
			Check(a_result, a_operation);
		} else {
			// Nothing was written and the frame is whole: keep presenting it, without
			// the features that need this guide. See RouteGuideCopy.
			guideRefusal_ = std::format("Frame generation and NR are off: the {} was refused (0x{:08X}). Restart to retry.",
				a_operation, static_cast<std::uint32_t>(a_result));
			status_ = guideRefusal_;
			Degradation::Note(Degradation::Reason::GuideRefused, guideRefusal_);
			neuralHistory_.Invalidate();
			neuralEligible_ = false;
			logger::error("[SourceDLSSG] {} refused HRESULT=0x{:08X} before anything was written; presenting without frame generation and NR until restart",
				a_operation, static_cast<std::uint32_t>(a_result));
		}
		// The HRESULT alone does not say which check refused (a player's log, 0.6.4).
		if (a_untouched || a_result == E_INVALIDARG) {
			logger::error("[SourceDLSSG] {} refused{}{}: {}", a_operation, a_step ? " at " : "", a_step ? a_step : "",
				D3D11FrameCopy::Describe(context11_.Get(), a_source, a_destination, a_extent));
		}
		return false;
	}
	bool Backend::Prepare(const sl::Constants& a_constants, ID3D11Texture2D* a_motion, ID3D11Texture2D* a_depth,
		ID3D11Texture2D* a_ui, ID3D11Texture2D* a_hudless, FrameExtent a_renderExtent,
		UINT a_width, UINT a_height, bool a_neuralEligible, ID3D11Texture2D* a_fgMotion)
	{
		if (startupTransport_) { return Ready(); } // Plain output only; no vendor frame inputs are consumed.
		// A refused guide copy leaves frames unprepared: they present as menus
		// and warm-up frames do, without frame generation or late NR.
		if (GuidesRefused()) { return false; }
		if (!Ready() || presenterReplacement_.Pending() || !Session::ValidConstants(a_constants) || !a_motion || !a_depth ||
			!a_renderExtent.width || !a_renderExtent.height) { return false; }
		if (neuralEvaluatedEarly_) {
			// Early NR froze these before the producer could overwrite its depth.
			// Never reuse them for a differently sized completed frame.
			if (motion_.desc.Width != a_renderExtent.width || motion_.desc.Height != a_renderExtent.height ||
				depth_.desc.Width != a_renderExtent.width || depth_.desc.Height != a_renderExtent.height) { return false; }
		} else if (!EnsureGuide(a_motion, motion_, DXGI_FORMAT_UNKNOWN, a_renderExtent) ||
			!EnsureGuide(a_depth, depth_, DXGI_FORMAT_R32_FLOAT, a_renderExtent) ||
			!CopyDepth(a_depth)) { return false; }
		// CS world NR already read the raw vectors. Its D3D11 queue wait
		// precedes this write. Keep the frozen depth and replace only motion.
		if (a_fgMotion || !neuralEvaluatedEarly_) {
			if (!CopyGuide(a_fgMotion ? a_fgMotion : a_motion, motion_, a_renderExtent, "motion copy")) { return false; }
		}
		if (a_hudless && (!EnsureGuide(a_hudless, hudless_) || !GuideCopied(interop_.CopyInput(a_hudless, hudless_), "HUD-less copy", false,
			a_hudless, hudless_.texture11.Get(), {hudless_.desc.Width, hudless_.desc.Height}, nullptr))) { return false; }
		if (a_ui && !EnsureGuide(a_ui, ui_)) { return false; }
		uiSource_ = a_ui;
		worldUISource_.Reset();
		// Do not clear worldUIMotion_ here: on ENB UI-handoff frames PrepareFrame()
		// runs at Present after ScopedInterfaceDraw already recorded this frame's
		// icon motion entries. Present() and Reset() own clearing it after use.
		frameConstants_ = a_constants;
		cameraAvailable_ = true;
		{
			const auto r2Settings = Reflex2Configuration();
			reflex2HudlessCurrent_ = (a_hudless != nullptr);
			const bool dialogue = r2Settings.enabled && DialogueOpen();
			if (r2Settings.enabled && !dialogue) {
#if !defined(TRP_NO_NEURAL_RENDERING)
				NeuralObjects::ConfigureWarp(r2Settings.noWarpDistance > 0.0f, r2Settings.allowThirdPerson);
#endif
				auto& rawInput = Reflex2::RawMouseInput::Get();
				Reflex2::EnsureRawInputObserverInstalled();
				rawInput.Start(window_);
				const auto counts = rawInput.Snapshot();
				LARGE_INTEGER captureQpc{};
				::QueryPerformanceCounter(&captureQpc);
				const bool hasFreshPoll = counts.gamePolls > reflex2PrevGamePolls_;
				const std::int64_t baselineX = (counts.gamePolls > 0) ? counts.polledX : counts.totalX;
				const std::int64_t baselineY = (counts.gamePolls > 0) ? counts.polledY : counts.totalY;
				const std::int64_t baselineQpc = (counts.gamePolls > 0 && counts.polledQpc > 0)
					? counts.polledQpc : captureQpc.QuadPart;
				reflex2PrevGamePolls_ = counts.gamePolls;
				auto* playerCam = RE::PlayerCamera::GetSingleton();
				auto* uiMgr = RE::UI::GetSingleton();
				auto* controlMap = RE::ControlMap::GetSingleton();
				const bool paused = uiMgr && (uiMgr->GameIsPaused() ||
					uiMgr->IsMenuOpen(RE::MainMenu::MENU_NAME) || uiMgr->IsMenuOpen(RE::LoadingMenu::MENU_NAME));
				const bool lookingEnabled = !controlMap || controlMap->IsLookingControlsEnabled();
				const bool inFirstPerson = playerCam && playerCam->IsInFirstPerson();
				const bool cameraOk = playerCam && !counts.awaitingPoll && !paused && lookingEnabled &&
					(r2Settings.allowThirdPerson || inFirstPerson);
				if (cameraOk && reflex2PrevFirstPersonValid_ && reflex2PrevFirstPerson_ != inFirstPerson) {
					std::scoped_lock lock(reflex2Mutex_);
					reflex2Calibrator_.ClearLock();
				}
				if (cameraOk) {
					reflex2PrevFirstPerson_ = inFirstPerson;
					reflex2PrevFirstPersonValid_ = true;
				}

				// Compute 3rd-person boom arm (player shoulder/chest pivot -> camera eye)
				// so 3rd-person warps orbit around the character instead of pivoting in place.
				Reflex2::OrbitArm curArm{};
				if (cameraOk && !inFirstPerson) {
					if (auto* player = RE::PlayerCharacter::GetSingleton()) {
						sl::float3 pivot{};
						bool havePivot = false;
						if (auto* root = player->Get3D(false)) {
							if (auto* spine = root->GetObjectByName("NPC Spine2 [Spn2]")) {
								const auto& wt = spine->world.translate;
								pivot = { wt.x, wt.y, wt.z };
								havePivot = true;
							}
						}
						if (!havePivot) {
							const auto pos = player->GetPosition();
							pivot = { pos.x, pos.y, pos.z + 100.0f };
						}
						curArm = Reflex2::ComputeOrbitArmLocal(a_constants, pivot);
					}
				}

				const bool continuous = hasFreshPoll && cameraOk && reflex2PrevCameraValid_ && a_constants.reset != sl::eTrue;
				if (continuous) {
					float dYaw{}, dPitch{};
					if (Reflex2::MeasureCameraRotation(reflex2PrevCamera_, a_constants, dYaw, dPitch)) {
						std::scoped_lock lock(reflex2Mutex_);
						reflex2Calibrator_.Observe(
							baselineX - reflex2PrevPolledX_,
							baselineY - reflex2PrevPolledY_,
							dYaw, dPitch);
					} else {
						std::scoped_lock lock(reflex2Mutex_);
						reflex2Calibrator_.BreakContinuity();
					}
				} else {
					std::scoped_lock lock(reflex2Mutex_);
					reflex2Calibrator_.BreakContinuity();
				}
				if (!continuous) {
					reflex2PollHist_.fill({});
				} else {
					reflex2PollHist_[3] = reflex2PollHist_[2];
					reflex2PollHist_[2] = reflex2PollHist_[1];
					reflex2PollHist_[1] = reflex2PollHist_[0];
				}
				reflex2PollHist_[0] = { baselineX, baselineY, baselineQpc, true };

				// Use the current frame's direct poll baseline (lag 0) rather than shifting
				// backwards by `cal.lagX`: in Skyrim with SmoothCam / 3P camera smoothing,
				// lag > 0 comes from exponential camera smoothing (not a pure dead delay),
				// so shifting back to pollHistory[2] double-counts already-applied rotation
				// and causes overshoot-then-pullback.
				const auto& curEntryX = reflex2PollHist_[0];
				const auto& prevEntryX = reflex2PollHist_[1];
				const auto& curEntryY = reflex2PollHist_[0];
				const auto& prevEntryY = reflex2PollHist_[1];

				reflex2FramePrevCamera_ = reflex2PrevCamera_;
				reflex2FramePrevCameraValid_ = reflex2PrevCameraValid_ && a_constants.reset != sl::eTrue;
				reflex2FramePrevOrbitArm_ = reflex2PrevOrbitArm_;
				reflex2FrameCurOrbitArm_ = curArm;
				reflex2FramePrevPolledX_ = prevEntryX.valid ? prevEntryX.x : curEntryX.x;
				reflex2FramePrevPolledQpcX_ = prevEntryX.valid ? prevEntryX.qpc : curEntryX.qpc;
				reflex2FramePrevPolledValidX_ = continuous && prevEntryX.valid;
				reflex2FramePolledX_ = curEntryX.x;
				reflex2FramePolledQpcX_ = curEntryX.qpc;
				reflex2FramePrevPolledY_ = prevEntryY.valid ? prevEntryY.y : curEntryY.y;
				reflex2FramePrevPolledQpcY_ = prevEntryY.valid ? prevEntryY.qpc : curEntryY.qpc;
				reflex2FramePrevPolledValidY_ = continuous && prevEntryY.valid;
				reflex2FramePolledY_ = curEntryY.y;
				reflex2FramePolledQpcY_ = curEntryY.qpc;
				reflex2FrameCaptureQpc_ = captureQpc.QuadPart;
				reflex2FramePrepared_ = !counts.awaitingPoll;
				reflex2PrevCamera_ = a_constants;
				reflex2PrevCameraValid_ = cameraOk;
				reflex2PrevOrbitArm_ = curArm;
				reflex2PrevPolledX_ = baselineX;
				reflex2PrevPolledY_ = baselineY;
				reflex2PrevPolledQpc_ = baselineQpc;
			} else {
				if (dialogue) {
					Reflex2::PostFgPresentHook::Get().PauseForDialogue();
					std::scoped_lock lock(reflex2Mutex_);
					reflex2Calibrator_.BreakContinuity();
				}
				reflex2FramePrepared_ = false;
				reflex2PrevCameraValid_ = false;
				reflex2FramePrevCameraValid_ = false;
				reflex2FramePrevPolledValidX_ = false;
				reflex2FramePrevPolledValidY_ = false;
				reflex2PollHist_.fill({});
				reflex2PrevOrbitArm_ = {};
				reflex2FramePrevOrbitArm_ = {};
				reflex2FrameCurOrbitArm_ = {};
			}
		}
		// NR before upscaling consumes only the world frame. Its early evaluation
		// may run where the interface is hidden (tm/console) or where this frame
		// falls back to Present, so neither DLSS-G guide is required for it.
		const bool worldOnly = frameNeuralOptions_.WorldOnly();
		const bool eligible = a_neuralEligible && !neuralTransitionBlocked_.load(std::memory_order_acquire) &&
			NeuralPreparedEligible(worldOnly, neuralEvaluatedEarly_, a_hudless != nullptr, a_ui != nullptr);
		// The game host freezes settings before DLSS. Standalone callers that
		// only Prepare retain the late-stage contract and never run early NR here.
		if (!neuralFrameBegun_) {
			frameNeuralOptions_ = NeuralConfiguration();
#if !defined(TRP_NO_NEURAL_RENDERING)
			frameNeuralModelChanged_ = neuralPass_ && neuralPass_->ModelChangePending(frameNeuralOptions_);
#endif
			neuralEligible_ = eligible && !frameNeuralOptions_.WorldOnly();
			frameNeuralReset_ = neuralHistory_.ResetFor(frameNeuralOptions_, neuralEligible_, a_constants.reset == sl::eTrue);
		} else {
			neuralEligible_ = neuralEligible_ && eligible;
			frameNeuralReset_ |= a_constants.reset == sl::eTrue;
			if (!neuralEligible_) { neuralHistory_.Invalidate(); }
		}
		frameNeuralReset_ |= std::exchange(neuralRecoveryReset_, false);
#if !defined(TRP_NO_NEURAL_RENDERING)
		if (frameNeuralOptions_.enabled && neuralEligible_ && neuralPass_ &&
			neuralPass_->NeedsResourceRecreation(frameNeuralOptions_, motion_.desc.Width, motion_.desc.Height)) { frameNeuralReset_ = true; }
#endif
		if (frameNeuralReset_ || frameNeuralModelChanged_) { frameConstants_.reset = sl::eTrue; }
        if (!neuralEvaluatedEarly_ && !CopyObjectMask(a_renderExtent)) { return false; }
		auto tag = [](const SharedTexture& pair) {
			TaggedTexture t;
			t.resource = sl::Resource(sl::ResourceType::eTex2d, pair.texture12.Get(), D3D12_RESOURCE_STATE_COMMON);
			t.resource.width = pair.desc.Width; t.resource.height = pair.desc.Height;
			t.extent = { 0, 0, pair.desc.Width, pair.desc.Height };
			t.format = pair.desc.Format;
			return t;
		};
		FrameGuides guides;
		guides.motion = tag(motion_); guides.depth = tag(depth_);
		if (a_ui) { guides.ui = tag(ui_); }
		if (a_hudless) { guides.hudless = tag(hudless_); }
		hdrFrameTagged_ = false;
		if (hdrNative_) {
			// FG needs layers in the backbuffer format even when this retained
			// RGB10A2 swapchain carries SDR (Windows HDR off or disabled live).
			// BeforePresent writes these targets; without both layers, tag neither.
			const bool layers = a_ui && a_hudless && HDROutputEligibleFormat(hudless_.desc.Format) &&
				hudless_.desc.Width == a_width && hudless_.desc.Height == a_height &&
				ui_.desc.Width == a_width && ui_.desc.Height == a_height;
			guides.ui = {}; guides.hudless = {};
			if (layers) {
				if (!EnsureHDRTargets(a_width, a_height)) { return false; }
				auto tag12 = [](ID3D12Resource* resource) {
					const auto d = resource->GetDesc();
					TaggedTexture t;
					t.resource = sl::Resource(sl::ResourceType::eTex2d, resource, D3D12_RESOURCE_STATE_COMMON);
					t.resource.width = static_cast<UINT>(d.Width); t.resource.height = d.Height;
					t.extent = { 0, 0, static_cast<UINT>(d.Width), d.Height };
					t.format = d.Format;
					return t;
				};
				guides.ui = tag12(hdrOutputPass_->UITarget());
				guides.hudless = tag12(hdrOutputPass_->HudlessTarget());
				hdrFrameTagged_ = true;
			}
		}
		guides.displayWidth = a_width; guides.displayHeight = a_height;
        if (NativePascalPresenter()) {
            nativePascalPrepared_ = true;
            nativePascalLayers_ = a_hudless && a_ui && a_neuralEligible;
            return true;
        }
		if (nativePresenterFallback_ || UsesANR()) { fallbackPrepared_ = true; return true; }
		if (nvidiaNeedsPresent_) { return true; } // Establish the new native presenter before Reflex markers.
		if (provider_ == FrameGenerationProvider::XeFG) {
			if (!CheckXeFG(xefg_.Prepare(frameConstants_, XeFGFrameTimeConfiguration()))) { return false; }
			recreateXeFG_ = xefg_.Snapshot().invertedDepth != (frameConstants_.depthInverted == sl::eTrue) ||
				XeFGNeedsRecreation(xefg_.Snapshot().experimentalMFG, XeFGConfiguration(),
                    xefg_.Snapshot().vsyncCadence, XeFGVSyncCadence()) ||
				xefg_.ProbedTensorRequest() != xefgTensorRequested_.load();
			return true; // Intel copies the final HUD-less image after late NR, at Present.
		}
		if (!Check(interop_.SignalD3D11(Work::FrameGeneration), "D3D11 guides ready")) { return false; }
		ID3D12GraphicsCommandList* list = nullptr;
		if (!Check(interop_.Begin(Work::FrameGeneration, &list), "begin guide tags") ||
			!CheckSession(session_.Prepare(frameConstants_, guides, list)) ||
			!Check(interop_.Submit(Work::FrameGeneration), "submit guide tags")) { return false; }
		return true;
	}
	void Backend::RecordScreenshot(ID3D12GraphicsCommandList* a_list, ID3D12Resource* a_output, DXGI_COLOR_SPACE_TYPE a_colorSpace) noexcept
	{
		// Protect configuration/path allocations as well as GPU HRESULTs.
		ScreenshotBoundary([&] {
			if (screenshotCapture_.Busy() || screenshotWriter_.Busy()) { return S_OK; }
			ReShadeIntegration::ScreenshotRequest request;
			const char* owner = "ReShade's";
			if (!ReShadeIntegration::Get().TakeScreenshotRequest(request)) {
				// Skyrim's own screenshot (PrintScreen, Photo Mode), saved at the render
				// size during this frame: replace it with this Present's finished frame.
				EngineScreenshot::Request engine;
				if (!EngineScreenshot::Take(engine)) { return S_OK; }
				// No path: Skyrim did not save it (Photo Mode); the writer finds the photo.
				owner = engine.path.empty() ? "the photo's" : "Skyrim's";
				request.path = engine.path;
				request.jpegQuality = engine.jpegQuality;
				request.replaceAllowed = true;
				screenshotPhoto_ = std::move(engine);
			}
			if (!request.replaceAllowed) {
				logger::warn("[Screenshot] ReShade overlay open or UI frame unavailable; keeping ReShade's file {}. Close the ReShade overlay before taking a corrected screenshot.", request.path);
				return S_OK;
			}
			if (!FinalFrameCapture::Supports(a_output->GetDesc().Format, a_colorSpace)) {
				logger::warn("[Screenshot] Output format={} colour space={} is not converted; keeping {} file {}",
					static_cast<unsigned>(a_output->GetDesc().Format), static_cast<unsigned>(a_colorSpace), owner, request.path);
				return S_OK;
			}
			const auto result = screenshotCapture_.Record(device12_.Get(), a_list, a_output, a_colorSpace);
			if (FAILED(result)) {
				logger::warn("[Screenshot] final frame capture unavailable (0x{:08X}); keeping {} file {}",
					static_cast<std::uint32_t>(result), owner, request.path);
				return S_OK;
			}
			screenshotPath_ = std::move(request.path);
			screenshotQuality_ = request.jpegQuality;
			screenshotRecorded_ = true;
			return S_OK;
		});
	}
	void Backend::FinishScreenshot() noexcept
	{
		ScreenshotBoundary([&] {
			const auto written = screenshotWriter_.TakeResult();
			if (FAILED(written)) {
				logger::warn("[Screenshot] writer failed (0x{:08X}); rendering continues", static_cast<std::uint32_t>(written));
			} else if (written == S_OK) {
				logger::info("[Screenshot] final frame saved");
			}
			if (!screenshotCapture_.Busy()) { return S_OK; }
			FinalFrameCapture::Readback readback;
			const auto result = screenshotCapture_.Poll(readback);
			if (result == S_FALSE) { return S_OK; }
			if (FAILED(result)) {
				if (!screenshotFaultLogged_) {
					screenshotFaultLogged_ = true;
					logger::warn("[Screenshot] final frame readback failed (0x{:08X}); keeping the original file {}",
						static_cast<std::uint32_t>(result), screenshotPath_);
				}
				return S_OK; // Retain the readback after a device fault.
			}
			screenshotWriter_.Start([readback = std::move(readback), path = std::move(screenshotPath_), quality = screenshotQuality_,
				photo = std::move(screenshotPhoto_)] {
				FinalFrameCapture::Image image;
				auto hr = FinalFrameCapture::Read(readback, image);
				if (FAILED(hr)) { return hr; }
				auto file = std::filesystem::u8path(path);
				PhotoFiles::File matched;
				if (path.empty()) {
					// Photo Mode writes its photo itself, about when the flag clears.
					matched = EngineScreenshot::FindPhoto(photo, std::chrono::seconds(5));
					if (!matched) {
						logger::info("[Screenshot] no unique completed {}x{} photo matched this request; original files retained",
							photo.width, photo.height);
						return S_FALSE;
					}
					file = matched.Path();
					logger::info("[Screenshot] replacing {} with the finished frame", file.filename().string());
				}
				if (!path.empty()) {
					// Exact-path Skyrim/ReShade screenshots retain the ordinary writer.
					return ScreenshotFile::Replace(file, image.width, image.height, image.bgr, quality);
				}
				return ScreenshotFile::Replace(file, image.width, image.height, image.bgr, quality,
					[&] { return matched.StillMatches(); });
			});
			screenshotPath_.clear();
			return S_OK;
		});
	}
	VSyncConfiguration Backend::PresentationConfiguration() const
	{
		bool meter = false;
		if (!NativePascalPresenter() && provider_ == FrameGenerationProvider::XeFG && XeFGFlipMetering()) {
			const auto flags = xefg_.PacingStats().flags;
			meter = XeFGPacing::CanMeter(flags);
		}
		else if (UsesANR() && anr_.CanAutoMeter()) {
			meter = true;
		}
		const bool required = provider_ == FrameGenerationProvider::NVIDIA && DLSSGVSyncOffRequired() &&
			!startupTransport_ && !NativePascalPresenter() && !nativePresenterFallback_ && session_.Snapshot().GenerationActive();
		return {VSyncConfigurationMode(), meter, (presenterDesc_.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0, required};
	}
	void Backend::ObserveVSync(VSyncSubmission submission, HRESULT result)
	{
		VSyncObservation previous;
		{
			std::scoped_lock lock(vsyncMutex_);
			previous = vsyncState_;
			vsyncState_ = {true, submission, result, provider_};
		}
		if (!previous.observed || previous.submission != submission || previous.provider != provider_ || previous.result != result) {
			logger::info("[Presentation] VSync policy={} provider={} incomingSync={} incomingFlags=0x{:X} submittedSync={} submittedFlags=0x{:X} autoMetering={} dlssgRequiresOff={} result=0x{:08X}",
				VSyncName(submission.mode),
				UsesANR() ? "ANR" : provider_ == FrameGenerationProvider::XeFG ? "XeFG" : "NVIDIA",
				submission.incomingSync, submission.incomingFlags, submission.sync, submission.flags,
				submission.autoMetering, submission.autoRequiredOff, static_cast<unsigned>(result));
		}
	}
	void Backend::LogPresentGapFences(double a_gapMs, bool a_focused) const
	{
		auto formatCompleted = [](bool available, std::uint64_t completed) -> std::string {
			if (!available) { return "unavailable"; }
			if (completed == (std::numeric_limits<std::uint64_t>::max)()) { return "removed"; }
			return std::to_string(completed);
		};
		auto formatLane = [&](Work work) {
			const auto s = interop_.SnapshotLane(work);
			return std::format("val={} completed={} slot={} sub=[{},{},{}] rec={}",
				s.value, formatCompleted(s.available, s.completed), s.slot,
				s.submitted[0], s.submitted[1], s.submitted[2], s.recording);
		};
		bool inputFenceAvailable = false;
		std::uint64_t inputFenceTarget = 0;
		std::uint64_t inputFenceCompleted = 0;
		if (!startupTransport_ && !nativePresenterFallback_ && provider_ == FrameGenerationProvider::NVIDIA &&
			nvidiaSessionStarted_ && !nvidiaNeedsPresent_) {
			const auto& snap = session_.Snapshot();
			if (snap.stage != SessionStage::Stopped && snap.stage != SessionStage::Faulted &&
				snap.state.inputsProcessingCompletionFence) {
				inputFenceAvailable = true;
				inputFenceTarget = snap.state.lastPresentInputsProcessingCompletionFenceValue;
				inputFenceCompleted = static_cast<ID3D12Fence*>(snap.state.inputsProcessingCompletionFence)->GetCompletedValue();
			}
		}
		logger::info("[PresentGap] gapMs={:.1f} focused={} provider={} generationActive={} multiplier={} upscaling={{{}}} frameGen={{{}}} swapchain={{{}}} inputFence={{available={} target={} completed={}}}",
			a_gapMs, a_focused, ProviderName(provider_), GenerationActive(), EffectiveMultiplier(),
			formatLane(Work::Upscaling), formatLane(Work::FrameGeneration), formatLane(Work::SwapChain),
			inputFenceAvailable, inputFenceTarget, formatCompleted(inputFenceAvailable, inputFenceCompleted));
	}
	HRESULT Backend::BeforePresent(ID3D12Resource* a_source, ID3D12Resource* a_destination, DXGI_COLOR_SPACE_TYPE a_colorSpace)
	{
		if (!Ready()) { return FAILED(fault_) ? fault_ : E_UNEXPECTED; }
		auto& warp = Reflex2::PostFgPresentHook::Get();
		if (warp.Attached()) {
			const auto settings = Reflex2Configuration();
			if ((!settings.enabled || !settings.allowWithFrameGen) &&
				!warp.SetEnabled(false, nullptr, nullptr, nullptr)) {
				Check(E_FAIL, "retire Frame Warp on disable");
				return fault_;
			}
		}
		FinishScreenshot();
		const auto frameStart = std::chrono::steady_clock::now();
		const double frameInterval = lastHostFrame_ == std::chrono::steady_clock::time_point{} ? 0.0 :
			std::chrono::duration<double, std::milli>(frameStart - lastHostFrame_).count();
		lastHostFrame_ = frameStart;
		const bool windowFocused = IsWindowFocused(window_);
		const auto focusDecision = focusResumeGuard_.Observe(windowFocused, frameInterval);
		if (focusDecision.logGapDiagnostics) {
			LogPresentGapFences(frameInterval, windowFocused);
		}
		if (focusDecision.drainRequested || (focusDecision.stateChanged && focusDecision.suspendedForFocus)) {
#if defined(TRP_DLSSG_PASCAL)
            if (NativePascalPresenter()) {
                CancelPascalOutputs();
                if (focusDecision.drainRequested &&
                    (!Check(nativePascalPresent_.Collect(true), "Pascal focus retirement") ||
                     (nativePascalLastPresent_ && !Check(queue_->Wait(nativePascalPresentFence_.Get(), nativePascalLastPresent_),
                         "Pascal focus presentation fence")) || !DlssgPascal::RetireNative())) return E_FAIL;
            }
#endif
			anr_.AdvanceTransitionEpoch();
		}
		if (focusDecision.drainRequested) {
			if (!Check(interop_.SignalD3D11(Work::SwapChain), "D3D11 flush before focus/gap resume") ||
				!Check(interop_.Drain(), "drain host queues on focus/gap resume")) { return fault_; }
		}
		if (focusDecision.stateChanged) {
			if (focusDecision.suspendedForFocus) {
				logger::info("[SourceDLSSG] window unfocused; generated presentation suspended");
			} else if (focusDecision.resumedFromFocus) {
				logger::info("[SourceDLSSG] window focus regained; host queues drained and waiting for {} real presents before generation resumes",
					FocusResumeGuard::kWarmupPresents);
			} else if (focusDecision.resumedFromOcclusion) {
				logger::info("[SourceDLSSG] swapchain occlusion ended; host queues drained and waiting for {} real presents before generation resumes",
					FocusResumeGuard::kWarmupPresents);
			} else if (focusDecision.suspendedForGap) {
				logger::info("[SourceDLSSG] Present gap of {:.2f}s; host queues drained and waiting for {} real presents before generation resumes",
					frameInterval / 1000.0, FocusResumeGuard::kWarmupPresents);
			}
		}
		auto& timer = interop_.Timer();
		timer.SetEnabled(PerformanceTuning::GetSingleton()->TimingEnabled());
		if (!timerReported_ && timer.Availability() != S_FALSE) {
			timerReported_ = true;
			if (SUCCEEDED(timer.Availability())) { logger::info("[Performance D3D12] presenting-queue stage timing ready"); }
			else {
				logger::warn("[Performance D3D12] presenting-queue stage timing unavailable (0x{:08X}); rendering continues",
					static_cast<std::uint32_t>(timer.Availability()));
			}
		}
		const auto oldReflexRequest = session_.Snapshot().reflexRequested;
		const auto oldReflexSubmitted = session_.Snapshot().reflexSubmitted;
		const auto oldFrameLimit = session_.Snapshot().frameLimitSubmittedUs;
		const auto oldGeneration = session_.Snapshot().generationRequested;
		const auto oldLimited = session_.Snapshot().generationLimited;
		const auto oldRecomposition = session_.Snapshot().options.enableUserInterfaceRecomposition;
		if (!startupTransport_ && !NativePascalPresenter() && !nativePresenterFallback_ && provider_ == FrameGenerationProvider::NVIDIA) { mfgUnlock_.Tick(); }
		session_.SetMFGUnlockState(mfgUnlock_.Snapshot().UsesCompatibilityUnlock(), mfgUnlock_.Snapshot().Ready());
		session_.RequestGeneration(GenerationConfiguration());
		session_.RequestReflexMode(ReflexConfiguration());
		session_.RequestUIRecomposition(UIRecompositionConfiguration());
		if (releaseForPreset_.exchange(false, std::memory_order_relaxed) && !startupTransport_ && !NativePascalPresenter() && !nativePresenterFallback_ && provider_ == FrameGenerationProvider::NVIDIA) {
			session_.RequestFeatureRelease();
			logger::info("[SourceDLSSG] frame generation preset {}: releasing DLSS-G for one Present to recreate it",
				PresetLabel(PresetConfiguration()));
		}
		session_.RequestOnlyGenerated(XeFGOnlyGenerated());
		const auto frameLimitUs = UpdateFrameLimit();
		session_.RequestOutputFrameLimitUs(frameLimitUs);
		anr_.SetOutputFrameLimitUs(frameLimitUs);
		const bool prepared = NativePascalPresenter() ? nativePascalPrepared_ : nativePresenterFallback_ || UsesANR() ? fallbackPrepared_ : provider_ == FrameGenerationProvider::XeFG ? xefg_.Snapshot().prepared :
			session_.Snapshot().stage == SessionStage::Rendering;
		bool worldUIReady = false;
		bool worldUIStampReady = false;
		std::vector<WorldAttachedUI::MotionEntry> frameWorldUIMotion;
		if (prepared) {
			if (uiSource_ && !Check(interop_.CopyInput(uiSource_.Get(), ui_), "late UI copy")) { return fault_; }
			if (worldUISource_ && hudless_.texture12) {
				if (EnsureGuide(worldUISource_.Get(), worldUI_, DXGI_FORMAT_UNKNOWN, {}, true) &&
					SUCCEEDED(interop_.CopyInput(worldUISource_.Get(), worldUI_))) {
					if (!worldUIComposePass_) { worldUIComposePass_ = std::make_unique<WorldUIComposePass>(); }
					const auto hdesc = hudless_.texture12->GetDesc();
					const auto w = static_cast<UINT>(hdesc.Width);
					if (!worldUIComposePass_->TargetsMatch(w, hdesc.Height, hdesc.Format)) {
						if (worldUIComposePass_->HasTargets()) {
							if (Check(interop_.SignalD3D11(Work::FrameGeneration), "retire world UI compose targets") &&
								Check(interop_.Drain(), "drain world UI compose targets")) {
								worldUIComposePass_->ResetAfterRetirement();
							}
						}
						if (SUCCEEDED(worldUIComposePass_->EnsureTargets(device12_.Get(), w, hdesc.Height, hdesc.Format))) {
							worldUIReady = true;
						}
					} else {
						worldUIReady = true;
					}
					if (worldUIReady && !worldUIMotion_.empty() && motion_.texture12 && depth_.texture12) {
						const auto mdesc = motion_.texture12->GetDesc();
						const auto ddesc = depth_.texture12->GetDesc();
						const auto mw = static_cast<UINT>(mdesc.Width);
						if (!worldUIComposePass_->GuideTargetsMatch(mw, mdesc.Height, mdesc.Format, ddesc.Format)) {
							if (worldUIComposePass_->HasGuideTargets()) {
								if (Check(interop_.SignalD3D11(Work::FrameGeneration), "retire world UI guide targets") &&
									Check(interop_.Drain(), "drain world UI guide targets")) {
									worldUIComposePass_->ResetAfterRetirement();
									worldUIReady = SUCCEEDED(worldUIComposePass_->EnsureTargets(device12_.Get(), w, hdesc.Height, hdesc.Format));
								}
							}
							if (worldUIReady &&
								SUCCEEDED(worldUIComposePass_->EnsureGuideTargets(device12_.Get(), mw, mdesc.Height, mdesc.Format, ddesc.Format))) {
								worldUIStampReady = true;
							}
						} else {
							worldUIStampReady = true;
						}
						if (worldUIStampReady) { frameWorldUIMotion = std::move(worldUIMotion_); }
					}
				}
			}
		}
		worldUISource_.Reset();
		worldUIMotion_.clear();
#if !defined(TRP_NO_NEURAL_RENDERING)
		if (!neuralFrameBegun_) { ApplyNeuralRetry(NeuralConfiguration()); }
		const auto options = prepared ? frameNeuralOptions_ : NeuralConfiguration();
		auto unavailable = NeuralUnavailableReason(options);
		const bool eligible = prepared && neuralEligible_ && !unavailable;
		bool active = options.enabled && eligible && (!options.WorldOnly() || neuralEvaluatedEarly_);
		bool lateActive = active && !options.WorldOnly();
		const bool reset = prepared ? frameNeuralReset_ : neuralHistory_.ResetFor(options, false, false);
		if (lateActive && !RecreateNeuralIfNeeded(options)) { return fault_; }
		if (neuralRecovery_.Disabled()) { lateActive = active = false; }
#endif
		ID3D12GraphicsCommandList* list = nullptr;
		if (!Check(interop_.SignalD3D11(Work::SwapChain), "native D3D11 output ready") ||
			!Check(interop_.Begin(Work::SwapChain, &list), "begin native output copy")) { return fault_; }
		auto* realSource = a_source;
		bool lateNRComposed = false;
#if !defined(TRP_NO_NEURAL_RENDERING)
		if (lateActive) {
            bool recorded{};
            std::string failure;
            try {
			if (!neuralPass_) { neuralPass_ = std::make_unique<NeuralPass>(); }
			recorded = neuralPass_->Record(device12_.Get(), list, interop_.CurrentSlot(Work::SwapChain), options,
				reset, frameConstants_.depthInverted == sl::eTrue,
				frameConstants_.mvecScale.x * motion_.desc.Width, frameConstants_.mvecScale.y * motion_.desc.Height,
				motion_.texture12.Get(), depth_.texture12.Get(), ui_.texture12.Get(), hudless_.texture12.Get(), a_source,
				neuralTimestampFrequency_, interop_.Marks(Work::SwapChain), objectMaskCurrent_ ? objectMask_.texture12.Get() : nullptr,
                {frameConstants_.jitterOffset.x,frameConstants_.jitterOffset.y}, {}, FrameIndex());
            } catch (const std::bad_alloc&) {
                failure = "NR CPU allocation failed";
            }
            if (!recorded) {
                if (!FailNeuralRecording(std::move(failure))) { return fault_; }
                // Discarded commands never changed source/UI/shared guides.
                // Reopen an entirely fresh list before ordinary copy/HDR/FG.
                if (!Check(interop_.Begin(Work::SwapChain, &list), "begin NR-off output after refusal")) { return fault_; }
                active = false;
                unavailable = "NR disabled for this session";
			} else {
				realSource = neuralPass_->Composed();
				lateNRComposed = true;
			}
		}
#endif
		if (worldUIReady) {
			ID3D12Resource* recomposed = nullptr;
			const HRESULT worldUIHr = worldUIComposePass_->Record(
				device12_.Get(), list, interop_.CurrentSlot(Work::SwapChain),
				hudless_.texture12.Get(), worldUI_.texture12.Get(),
				lateNRComposed ? ui_.texture12.Get() : nullptr,
				lateNRComposed ? &recomposed : nullptr);
			if (SUCCEEDED(worldUIHr)) {
				if (lateNRComposed && recomposed) { realSource = recomposed; }
				static bool loggedWorldUIActive = false;
				if (!loggedWorldUIActive) {
					loggedWorldUIActive = true;
					const auto hdesc = hudless_.texture12->GetDesc();
					logger::info("[WorldUI] D3D12 HUD-less composition active: {}x{} format={} lateNR={}",
						static_cast<UINT>(hdesc.Width), hdesc.Height, static_cast<unsigned>(hdesc.Format), lateNRComposed);
				}
				if (worldUIStampReady && !frameWorldUIMotion.empty()) {
					const HRESULT stampHr = worldUIComposePass_->RecordStampGuides(
						device12_.Get(), list, interop_.CurrentSlot(Work::SwapChain),
						worldUI_.texture12.Get(), motion_.texture12.Get(), depth_.texture12.Get(),
						frameConstants_.depthInverted == sl::eTrue, frameWorldUIMotion);
					if (SUCCEEDED(stampHr)) {
						WorldAttachedUI::Controller::Get().RecordMotionStamped();
						static bool loggedStampActive = false;
						if (!loggedStampActive) {
							loggedStampActive = true;
							const auto mdesc = motion_.texture12->GetDesc();
							logger::info("[WorldUI] D3D12 motion/depth stamping active: {}x{} entries={} depthInverted={}",
								static_cast<UINT>(mdesc.Width), mdesc.Height, frameWorldUIMotion.size(),
								frameConstants_.depthInverted == sl::eTrue);
						}
					} else {
						static bool loggedStampFail = false;
						if (!loggedStampFail) {
							loggedStampFail = true;
							logger::warn("[WorldUI] D3D12 motion/depth stamp skipped (0x{:08X})", static_cast<std::uint32_t>(stampHr));
						}
					}
				}
			} else {
				static bool loggedWorldUIFail = false;
				if (!loggedWorldUIFail) {
					loggedWorldUIFail = true;
					logger::warn("[WorldUI] D3D12 world-UI composition skipped (0x{:08X}); HUD-less kept unchanged",
						static_cast<std::uint32_t>(worldUIHr));
				}
			}
		}
		const auto marks = interop_.Marks(Work::SwapChain);
		HRESULT outputResult;
		DXGI_COLOR_SPACE_TYPE outputColorSpace = a_colorSpace;
		marks.Begin(D3D12Stage::kOutput);
		const bool rendererHDR = hdrNative_ && a_destination->GetDesc().Format == HDROutputPass::kOutputFormat &&
			HDROutputEligibleFormat(realSource->GetDesc().Format);
		const bool hdrEncoded = !rendererHDR && realSource->GetDesc().Format == DXGI_FORMAT_R16G16B16A16_FLOAT &&
			a_destination->GetDesc().Format == DXGI_FORMAT_R10G10B10A2_UNORM;
		if (rendererHDR) {
			outputResult = RecordOutput(list, realSource, a_destination, prepared, outputColorSpace);
		} else if (hdrEncoded) {
			if (!hdrPass_) { hdrPass_ = std::make_unique<HDRPass>(); }
			outputResult = hdrPass_->Record(device12_.Get(), list, interop_.CurrentSlot(Work::SwapChain), realSource, a_destination);
			outputColorSpace = DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
		} else {
			outputResult = Interop::RecordCopy(list, realSource, a_destination);
		}
		marks.End(D3D12Stage::kOutput);
		const bool hdrLayersComposed = hdrFrameTagged_;
		hdrFrameTagged_ = false;
		if (SUCCEEDED(outputResult)) {
			// CS can deliver already-encoded PQ through an equal-format copy.
			// A conversion performed here is not the only source of HDR output.
			// Renderer-owned HDR keeps the finished SDR frame; save that instead of PQ.
			if (rendererHDR) { RecordScreenshot(list, realSource, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709); }
			else { RecordScreenshot(list, a_destination, outputColorSpace); }
		}
		const bool transitionBlocked = TransitionBlocked();
		const auto transitionWarmup = transitionWarmupPresents_.load(std::memory_order_acquire);
		const bool focusResumeAllowed = focusDecision.allowGeneration;
		// XeFG starts generating only once frames have settled after a new
		// presenter, menu transition, or focus/gap resume; see XeFGSettleGate.
		if (transitionBlocked || transitionWarmup != 0 || !focusResumeAllowed) { xefgSettle_.Reset(); }
		bool xefgSettled = true;
		if (provider_ == FrameGenerationProvider::XeFG && !transitionBlocked && transitionWarmup == 0 && focusResumeAllowed && !xefgSettle_.Settled()) {
			xefgSettled = xefgSettle_.Observe(frameInterval);
			if (xefgSettled) { logger::info("[XeFG] frames settled after {} warm-up frames; generation may start", xefgSettle_.Held()); }
		}
		const bool generationAllowed = !nativePresenterFallback_ && enabled_ && !transitionBlocked &&
			transitionWarmup == 0 && focusResumeAllowed && xefgSettled;
		if (!NativePascalPresenter() && !nativePresenterFallback_ && provider_ == FrameGenerationProvider::XeFG) {
			// The same premultiplied UI layer DLSS-G recomposes. The HDR targets are
			// current only when HDR output composed this prepared frame; otherwise
			// XeFG holds generation rather than interpolate an older world image.
			const auto destination = a_destination->GetDesc();
			const auto layers = SelectXeFGLayers(destination.Format, hudless_.desc.Format,
				hdrOutputPass_ != nullptr, prepared && hdrLayersComposed, uiSource_ != nullptr);
			auto pick = [&](XeFGLayer layer, ID3D12Resource* hdr, ID3D12Resource* standard) {
				return layer == XeFGLayer::Converted ? hdr : layer == XeFGLayer::Standard ? standard : nullptr;
			};
			auto* intelHudless = pick(layers.hudless, hdrOutputPass_ ? hdrOutputPass_->HudlessTarget() : nullptr, hudless_.texture12.Get());
			auto* intelUI = pick(layers.ui, hdrOutputPass_ ? hdrOutputPass_->UITarget() : nullptr, ui_.texture12.Get());
			// No FP16/scRGB reinterpretation. XeFG copies matching native-format layers.
			const bool compatible = intelHudless && intelHudless->GetDesc().Format == destination.Format;
			if (intelUI) {
				const auto ui = intelUI->GetDesc();
				if (ui.Format != destination.Format || ui.Width != destination.Width || ui.Height != destination.Height) { intelUI = nullptr; }
			}
			if (!CheckXeFG(xefg_.SetDebugView(XeFGOnlyGenerated(), XeFGTagGenerated()))) { return fault_; }
            const bool meter = XeFGFlipMetering() && VSyncConfigurationMode() != VSyncMode::On;
			if (xefg_.FlipMeteringRequested() != meter) xefg_.SetFlipMetering(meter);
			xefg_.SetSceneChangeThreshold(XeFGSceneChangeThresholdConfiguration());
			if (enabled_ && (!generationAllowed || !prepared || !compatible) && xefg_.Snapshot().presents % 600 == 0) {
				logger::info("[XeFG] generation held gate={} prepared={} compatible={} sourceFormat={} outputFormat={} convertedThisFrame={}",
					generationAllowed, prepared, compatible, static_cast<unsigned>(hudless_.desc.Format),
					static_cast<unsigned>(destination.Format), hdrLayersComposed);
			}
			marks.Begin(D3D12Stage::kXeFGInputs);
			if (!CheckXeFG(xefg_.BeforePresent(list, motion_.texture12.Get(), depth_.texture12.Get(), intelHudless, intelUI,
				generationAllowed && prepared && compatible, UIRecompositionConfiguration(),
				frameOutputIntervalUs_, XeFGConfiguration().generatedFrames))) { return fault_; }
			marks.End(D3D12Stage::kXeFGInputs);
		}
		xefgFrameId_ = xefg_.Snapshot().frameId;
		xefgFrameModel_ = NRModelActivity::Unknown;
		xefgFrameAlternate_ = false;
#if !defined(TRP_NO_NEURAL_RENDERING)
		if (active && neuralPass_) {
			xefgFrameModel_ = neuralPass_->ModelActivity();
			xefgFrameAlternate_ = NeuralRendering::EffectiveModelRate(options.reconstruction.modelRate) == NeuralRendering::ModelRate::EveryOtherFrame;
		}
#endif
		if (!Check(outputResult, "record native output copy/conversion")) { return fault_; }
		Reflex2MatrixUpdate reflex2MatrixUpdate{};
		int reflex2PostFgSnapshotSlot = -1;
		RecordReflex2Warp(list, a_destination, rendererHDR || hdrEncoded ? nullptr : realSource,
			prepared, generationAllowed, transitionBlocked,
			windowFocused, rendererHDR, hdrLayersComposed, reflex2MatrixUpdate, reflex2PostFgSnapshotSlot);
		if (UsesANR() && anr_.Active()) {
			const bool hdr10Layers = hdrOutputPass_ != nullptr && hdrLayersComposed;
			anr_.RecordBeforePresent(list, a_destination,
				hdr10Layers ? hdrOutputPass_->HudlessTarget() : hudless_.texture12.Get(),
				hdr10Layers ? hdrOutputPass_->UITarget() : ui_.texture12.Get(),
				depth_.texture12.Get(), motion_.texture12.Get(),
				frameConstants_, FrameIndex() + 1, generationAllowed, prepared, uiSource_ != nullptr,
				rendererHDR, hdrLayersComposed, outputColorSpace, providerStatus_);
		}
		if (reflex2MatrixUpdate.active) {
			RefreshReflex2MatrixBeforeSubmit(reflex2MatrixUpdate);
		}
		if (!Check(interop_.Submit(Work::SwapChain), "submit native output copy")) { return fault_; }
		if (reflex2PostFgSnapshotSlot >= 0) {
			Reflex2::PostFgPresentHook::Get().PublishFrameSnapshot(
				reflex2PostFgSnapshotSlot, interop_.Fence(Work::SwapChain), interop_.LastValue(Work::SwapChain));
		}
		if (UsesANR() && anr_.Active()) {
			anr_.StageAfterSubmit(interop_.Fence(Work::SwapChain), interop_.LastValue(Work::SwapChain));
		}
		xefgSubmitTime_ = std::chrono::steady_clock::now();
		xefgBeatPaced_ = false; xefgBeatHoldMs_ = 0;
		if (!NativePascalPresenter() && provider_ == FrameGenerationProvider::XeFG && XeFGModelBeatRequested() &&
			!XeFGModelBeatUnavailable() && xefgFrameAlternate_ && xefg_.Snapshot().enabled &&
			xefgFrameModel_ != NRModelActivity::Unknown && !frameNeuralReset_ && !frameNeuralModelChanged_) {
			const auto decision = xefgModelBeat_.Plan(
				std::chrono::duration<double, std::micro>(xefgSubmitTime_.time_since_epoch()).count(), xefgFrameModel_);
			xefgBeatPaced_ = decision.paced;
			if (decision.deadlineUs > 0) {
				std::this_thread::sleep_until(std::chrono::steady_clock::time_point(
					std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double, std::micro>(decision.deadlineUs))));
			}
			const auto released = std::chrono::steady_clock::now();
			xefgBeatHoldMs_ = std::chrono::duration<double, std::milli>(released - xefgSubmitTime_).count();
			xefgModelBeat_.Released(std::chrono::duration<double, std::micro>(released.time_since_epoch()).count());
		} else xefgModelBeat_.Reset();
		if (screenshotRecorded_) {
			screenshotRecorded_ = false;
			ScreenshotBoundary([&] {
				if (const auto result = screenshotCapture_.Submitted(queue_.Get()); FAILED(result)) {
					logger::warn("[Screenshot] final frame fence signal failed (0x{:08X}); keeping ReShade's file {}",
						static_cast<std::uint32_t>(result), screenshotPath_);
				}
				return S_OK;
			});
		}
		if (!startupTransport_ && !NativePascalPresenter() && !nativePresenterFallback_ && provider_ == FrameGenerationProvider::NVIDIA && !nvidiaNeedsPresent_ && ((prepared && !CheckSession(session_.CompleteInputWrites())) ||
			!CheckSession(session_.BeforePresent(generationAllowed)))) { return fault_; }
		if (!NativePascalPresenter() && !nativePresenterFallback_ && provider_ == FrameGenerationProvider::XeFG && !CheckXeFG(xefg_.FinalizePresent())) { return fault_; }
		if (oldReflexRequest != session_.Snapshot().reflexRequested ||
			oldReflexSubmitted != session_.Snapshot().reflexSubmitted || oldFrameLimit != session_.Snapshot().frameLimitSubmittedUs) {
			logger::info("[SourceDLSSG] Reflex frame={} requested={} submitted={} generation={} outputLimitUs={}",
				FrameIndex(), ReflexModeName(session_.Snapshot().reflexRequested),
				ReflexModeName(session_.Snapshot().reflexSubmitted),
				GenerationEnabled(session_.Snapshot().options.mode), session_.Snapshot().frameLimitSubmittedUs);
		}
		if (oldGeneration != session_.Snapshot().generationRequested || oldLimited != session_.Snapshot().generationLimited) {
			const auto& s = session_.Snapshot();
			logger::info("[SourceDLSSG] MFG requestedGenerated={} requestedDynamic={} targetFPS={} submittedGenerated={} submittedMode={} maxGenerated={} limited={}",
				s.generationRequested.generatedFrames, s.generationRequested.dynamic, s.generationRequested.dynamicTargetFPS,
				s.options.numFramesToGenerate, static_cast<int>(s.options.mode), s.state.numFramesToGenerateMax, s.generationLimited);
		}
		if (oldRecomposition != session_.Snapshot().options.enableUserInterfaceRecomposition) {
			const auto& s = session_.Snapshot();
			logger::info("[SourceDLSSG] UI recomposition frame={} requested={} submitted={} mode={}",
				s.frameIndex, s.uiRecompositionRequested, s.options.enableUserInterfaceRecomposition == sl::eTrue,
				static_cast<int>(s.options.mode));
		}
#if !defined(TRP_NO_NEURAL_RENDERING)
		{
			std::scoped_lock lock(neuralMutex_);
			const bool actuallyActive = active && neuralPass_ && (!neuralPass_->AMD() || neuralPass_->AMDRunning());
			const bool changed = neuralSnapshot_.active != actuallyActive;
			neuralSnapshot_.active = actuallyActive;
			// A new pass runs from the frame after its feature's creation.
			neuralSnapshot_.effectivePasses = active && neuralPass_ ?
				(std::max)(1, (std::min)(options.EffectivePasses(), neuralPass_->ReadyPasses())) : options.EffectivePasses();
			neuralSnapshot_.passOverride = active ? options.passOverride : NeuralRendering::PassOverride::None;
			neuralSnapshot_.passNote = active && neuralPass_ ? neuralPass_->PassNote() : std::string{};
			if (active) { ++neuralSnapshot_.evaluations; }
			if (reset) { ++neuralSnapshot_.resets; }
			if (active) { neuralSnapshot_.telemetry = neuralPass_->Telemetry(); }
			if (active) { neuralRecovery_.Enabled(); }
			neuralSnapshot_.status = neuralPass_ && neuralPass_->Preparing() ? NeuralRendering::kPreparingVulkan : neuralSnapshot_.sessionDisabled ? neuralSnapshot_.reason : unavailable ? unavailable : active ? neuralPass_->Status() : options.enabled ?
				"NR waiting for world inputs and dedicated native UI; standard DLSS active" : "standard DLSS; source NR is off";
            const bool amd = neuralPass_ && neuralPass_->AMD();
            if (!amd && (changed || (active && (reset || neuralSnapshot_.evaluations % 600 == 0)))) {
                logger::info("[SourceDLSSG NR] frame={} active={} evaluations={} reset={} style={} fgRequested={} {}",
                    FrameIndex(), active, neuralSnapshot_.evaluations, reset,
                    options.tuning.style, enabled_, neuralSnapshot_.status);
            }
            if (amd && options.enabled && !neuralSnapshot_.sessionDisabled) { neuralSnapshot_.status = neuralPass_->Status(); }
            const NRDiagnosticState state{options.enabled, eligible, active, actuallyActive,
                neuralSnapshot_.failed, options.amdWaitForNetwork, amd ? neuralPass_->AMDModelState() : -1,
                NRReason(options.enabled, unavailable != nullptr, prepared, neuralEligible_, active,
                    neuralSnapshot_.failed, actuallyActive)};
            if (amd && nrDiagnosticLog_.ShouldLog(GetTickCount64(), state)) {
                logger::info("[NR state] session={} frame={} enabledRequest={} eligible={} hostStageEvaluated={} passActive={} failed={} execution={} amdModelState={} reason={} hostEvaluations={} amdSubmissions={} amdComposed={} completed=runtime-log status={}",
                    TRPAmdDiagnostics::Session(), FrameIndex(), options.enabled, eligible, active, actuallyActive,
                    neuralSnapshot_.failed, options.amdWaitForNetwork ? "regular-wait" : "async", state.modelState,
                    NRReasonName(state.reason), neuralSnapshot_.evaluations, amd ? neuralPass_->AMDSubmissions() : 0,
                    amd ? neuralPass_->AMDComposedResults() : 0, neuralSnapshot_.status);
            }
		}
		neuralFrameBegun_ = neuralEvaluatedEarly_ = frameNeuralModelChanged_ = false;
#endif
#if defined(TRP_DLSSG_PASCAL)
        if (NativePascalPresenter()) {
            const auto scene = hudless_.texture12.Get();
            const bool compatible = scene && scene->GetDesc().Format == a_destination->GetDesc().Format &&
                scene->GetDesc().Width == a_destination->GetDesc().Width && scene->GetDesc().Height == a_destination->GetDesc().Height &&
                !hdrNative_ && a_colorSpace == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709 && prepared && nativePascalLayers_ && uiSource_;
            const auto submitted = DlssgPascal::SubmitNative(device11_.Get(),device12_.Get(),queue_.Get(),nativePascalPresentQueue_.Get(),
                scene,depth_.texture12.Get(),motion_.texture12.Get(),ui_.texture12.Get(),frameConstants_,nativePascalFrame_,
                compatible && generationAllowed,nativePascalCount_,nativePascalEpoch_);
            nativePascalGenerated_ = submitted == S_OK;
            if (!Check(submitted,"Pascal finished-scene evaluation")) return fault_;
        }
#endif
		return S_OK;
	}
	HRESULT Backend::AfterPresent(HRESULT a_result)
	{
#if defined(TRP_DLSSG_PASCAL)
        if (PascalSwitchSupport() && DlssgPascal::TraceEnabled()) {
            unsigned multiplier{};
            const int preference = DlssgPascal::PollProviderRequest(multiplier);
            // The original test driver uses presenter IDs. Accept the saved GTX 10
            // choice too, but never send a settings-only ID to the swapchain.
            const int requested = preference == static_cast<int>(FrameGenerationProvider::Pascal) ?
                static_cast<int>(FrameGenerationProvider::NVIDIA) : preference;
            if (multiplier && requested == static_cast<int>(FrameGenerationProvider::NVIDIA)) {
                auto generation = GenerationConfiguration();
                generation.generatedFrames = multiplier - 1;
                ConfigureGeneration(generation);
            }
            if (ValidProvider(requested)) RequestProvider(static_cast<FrameGenerationProvider>(requested));
        }
#endif
		// Preserve DXGI's actual failure before the session records its generic
		// Present fault. Logs and subsequent calls must not replace device loss
		// (or another native error) with an unexplained E_FAIL.
		if (FAILED(a_result)) { Check(a_result, "native Present"); }
		if (FAILED(a_result)) { return a_result; }
		if (const auto ended = frameEnd_.EndFrame(); FAILED(ended)) {
			logger::warn("[SourceDLSSG] hidden D3D11 frame end stopped, fps may stay low after loading a save: 0x{:08X}",
				static_cast<std::uint32_t>(ended));
		}
        if (NativePascalPresenter()) {
            nativePascalPrepared_ = nativePascalLayers_ = false;
            ++nativePascalFrame_;
            // The only cross-API reuse boundary. This queues a GPU dependency;
            // no CPU drain in steady state. It covers the producer snapshots
            // and Evaluate. The presentation worker reads retained snapshots,
            // never the borrowed producer inputs. Its composition retirement
            // is separately checked on each slot's presentation fence timeline.
            if (!Check(interop_.WaitForInputReaders(nullptr,0),"Pascal producer reuse bridge")) return fault_;
            providerSwitchPending_ = PreflightProviderSwitch();
            PollDisplayHDR(false);
            // A queued worker job is not a completed real Present.
            if (!nativePascalGenerated_) ObserveFocusPresent(a_result);
            return a_result;
        }
		if (startupTransport_) {
			if (!Check(interop_.WaitForInputReaders(nullptr, 0), "normal post-Present fence bridge") ||
				!Check(interop_.Drain(), "normal presentation retirement")) { return fault_; }
			++transportFrame_;
			neuralFrameBegun_ = neuralEvaluatedEarly_ = frameNeuralModelChanged_ = false;
			return a_result;
		}
		if (nativePresenterFallback_) {
			fallbackPrepared_ = false;
			++replacementFrame_;
			PollDisplayHDR(false);
			// The native presenter has no SDK input reader/latency owner. Retire
			// output/NR work before the next D3D11 producer reuses shared textures.
			return Check(interop_.WaitForInputReaders(nullptr, 0), "native fallback queue bridge") &&
				Check(interop_.Drain(), "native fallback input retirement") ? a_result : fault_;
		}
		providerSwitchPending_ = PreflightProviderSwitch();
		if (UsesANR()) {
			fallbackPrepared_ = false;
			++replacementFrame_;
			HRESULT reuseError = S_OK;
			const char* reuseStage = nullptr;
			bool neuralActive = false;
#if !defined(TRP_NO_NEURAL_RENDERING)
			{
				std::scoped_lock lock(neuralMutex_);
				neuralActive = neuralSnapshot_.active;
			}
#endif
			if (anr_.TryGpuInputReuse(interop_, providerSwitchPending_, neuralActive,
					AnrInputReuseOverride(), NvidiaOverlapNextFrame(), reuseError, reuseStage)) {
				if (FAILED(reuseError)) { Check(reuseError, reuseStage); return fault_; }
			} else if (!Check(interop_.WaitForInputReaders(nullptr, 0), "ANR queue bridge") ||
				!Check(interop_.Drain(), "ANR input retirement")) { return fault_; }
		} else if (provider_ == FrameGenerationProvider::XeFG) {
			if (!CheckXeFG(xefg_.AfterPresent(a_result))) { return fault_; }
			// ONLY_NOW tags record Intel's input copies in the submitted SwapChain
			// list, whose completion also covers the late output/NR readers. The
			// The default drains every host lane on the CPU. The Lab GPU wait queues
			// that dependency before the next D3D11 frame writes the singleton inputs
			// (waiting for this list is sufficient: later SDK work reads Intel's
			// private copies), but on an RTX 4080 with NR (2026-11-04) it made
			// rendered frames alternate about 20/45 ms with 155-186 ms XeFG hitches,
			// against an even 28 ms with the drain. Resize, recreation and teardown
			// always retain CPU retirement.
			const bool gpuInputWait = XeFGGpuInputWait();
			if (gpuInputWait != xefgReuseWindowGpu_) {
				xefgReuseMs_.clear(); xefgSleepMs_.clear(); xefgReuseWindowGpu_ = gpuInputWait;
				logger::info("[XeFG] input reuse mode now {}", gpuInputWait ? "gpu-fence" : "cpu-drain");
			}
			const auto reuseStart = std::chrono::steady_clock::now();
			if (!Check(gpuInputWait ? interop_.WaitD3D11(Work::SwapChain) : interop_.Drain(),
				gpuInputWait ? "Intel ONLY_NOW input reuse GPU wait" : "retire Intel ONLY_NOW input copies")) { return fault_; }
			xefgFrameReuseMs_ = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - reuseStart).count();
			xefgReuseMs_.push_back(static_cast<float>(xefgFrameReuseMs_));
			const auto& intel = xefg_.Snapshot();
			xefgSleepMs_.push_back(intel.sleepMs);
			if (xefgReuseMs_.size() >= 600) {
				auto percentiles = [](std::vector<float>& v) {
					std::sort(v.begin(), v.end());
					return std::array{ v[(v.size() - 1) / 2], v[(v.size() - 1) * 95 / 100], v.back() };
				};
				const auto reuse = percentiles(xefgReuseMs_), sleep = percentiles(xefgSleepMs_);
				logger::info("[XeFG] input reuse={} cpu ms p50={:.3f} p95={:.3f} max={:.3f}; XeLL sleep ms p50={:.3f} p95={:.3f} max={:.3f} (n={})",
					gpuInputWait ? "gpu-fence" : "cpu-drain", reuse[0], reuse[1], reuse[2], sleep[0], sleep[1], sleep[2], xefgReuseMs_.size());
				xefgReuseMs_.clear(); xefgSleepMs_.clear();
			}
			if (intel.presents <= 3 || intel.presents % 600 == 0) {
				logger::info("[XeFG] frame={} enabled={} presented={} totalOutputs={} generatedPresents={} interpolationResult={} warnings={} epoch={} uiTexture={} uiTexturePresents={} frameTimeMs={:.2f} onlyGenerated={} tagGenerated={} latency=XeLL",
					intel.frameId, intel.enabled, intel.framesPresented, intel.totalOutputs, intel.generatedPresents,
					intel.interpolationResult, intel.warnings, intel.epoch, intel.uiTexture, intel.uiTexturePresents, intel.frameTimeMs, intel.onlyGenerated, intel.tagGenerated);
			}
		} else if (nvidiaNeedsPresent_) {
			// The NVIDIA driver can retain the former Intel swapchain's latency
			// context until this new chain actually presents. Resuming PCL markers
			// immediately after CreateSwapChain reproducibly faults in NVAPI.
			// Use the next normal host output, never an extra/uninitialized Present.
			if (a_result != S_OK) { return a_result; }
			const auto resumeFrame = FrameIndex();
			if (!nvidiaSessionStarted_) {
				if (!CheckSession(session_.Start(api_, 1, resumeFrame))) { return fault_; }
				nvidiaSessionStarted_ = true;
				mfgUnlock_.Tick();
				session_.SetMFGUnlockState(mfgUnlock_.Snapshot().UsesCompatibilityUnlock(), mfgUnlock_.Snapshot().Ready());
			} else if (!CheckSession(session_.ResumeAfterResize(resumeFrame))) { return fault_; }
			nvidiaNeedsPresent_ = false;
			providerStatus_ = "NVIDIA presenter; latency owner=Reflex";
			logger::info("[FrameGeneration] NVIDIA replacement presented; Reflex resumed frame={}", FrameIndex());
		} else if (!CheckSession(session_.AfterPresent(true, false, providerSwitchPending_))) { return fault_; }
		// Between frames: the next Prepare and BeforePresent both see any new
		// display state, and the colour space changes before that frame's Present.
		if (SUCCEEDED(a_result)) { PollDisplayHDR(false); }
		ObserveFocusPresent(a_result);
		const auto& state = session_.Snapshot();
		{
			// Frame generation's cost depends on these. A change restarts the
			// rolling timing window so each configuration's percentiles stand alone.
			const bool active = GenerationActive();
			const bool dynamic = provider_ == FrameGenerationProvider::NVIDIA && state.options.mode == sl::DLSSGMode::eDynamic;
			const auto key = static_cast<std::uint64_t>(provider_) | static_cast<std::uint64_t>(PresetConfiguration()) << 4 |
				static_cast<std::uint64_t>(active ? EffectiveMultiplier() : 0) << 8 | std::uint64_t{dynamic} << 16 |
				std::uint64_t{NvidiaOverlapNextFrame()} << 17;
			if (key != frameGenerationTimingKey_) {
				frameGenerationTimingKey_ = key;
				// Video memory before the change and, once the new configuration
				// has allocated, after it: what frame generation costs on this system.
				const auto& vram = SampleVideoMemory();
				vramChange_ = active ? std::format("{} x{}", ProviderName(provider_), EffectiveMultiplier()) : std::string(ProviderName(provider_)) + " off";
				// The first configuration is chosen before the telemetry has an adapter.
				vramBeforeBytes_ = vram.currentUsage;
				vramEstimatesBefore_ = state.vramEstimates;
				vramSampleDue_ = vram.available ? std::chrono::steady_clock::now() + std::chrono::seconds(5) : std::chrono::steady_clock::time_point{};
				if (vram.available && active && provider_ == FrameGenerationProvider::NVIDIA) { session_.RequestVRAMEstimate(); }
				if (auto* timing = PerformanceTuning::GetSingleton(); timing->TimingEnabled()) {
					timing->ResetTimingWindow();
					logger::info("[Performance] frame generation {} {} preset={} overlap={}; timing window restarted",
						ProviderName(provider_), active ? std::format("x{}{}", EffectiveMultiplier(), dynamic ? " dynamic" : "") : "off",
						PresetLabel(PresetConfiguration()), NvidiaOverlapNextFrame());
				}
			}
		}
		if (vramSampleDue_ != std::chrono::steady_clock::time_point{} && std::chrono::steady_clock::now() >= vramSampleDue_) {
			vramSampleDue_ = {};
			const auto& vram = SampleVideoMemory();
			constexpr double MiB = 1024.0 * 1024.0;
			logger::info("[VRAM] {}: process usage {:.0f} MiB before, {:.0f} MiB 5 s later; budget {:.0f} MiB; DLSS-G estimate {}",
				vramChange_, vramBeforeBytes_ / MiB, vram.currentUsage / MiB, vram.budget / MiB,
				state.vramEstimates > vramEstimatesBefore_ ? std::format("{:.0f} MiB", state.vramEstimateBytes / MiB) : std::string("not reported"));
		}
		if (provider_ == FrameGenerationProvider::NVIDIA && (state.frameIndex <= 3 || state.frameIndex % 600 == 0)) {
			const auto feedback = PresentationFeedback();
			const auto reflex = session_.ReflexTelemetry();
			const auto batches = session_.OutputBatches();
			const auto runtime = RuntimeDiagnosticState();
			const auto neural = NeuralState();
			logger::info("[SourceDLSSG] frame={} enabled={} status={} presented={} maximum={} inputFence={} value={} runtimePresentedTotal={} stateQueries={} stateQueryResult={} stateWarnings={} presentationEpoch={} nativePresentSamples={} nativeOutputs={} nativeBatchedAdditional={} nativeQueryFailures={} outputBatches={} generatedPresented={} interpolatedNotPresented={} batchMismatches={} unknownOutputBatches={} configurationChanges={} reflexQueries={} reflexFailures={} reflexReports={} reflexAvailable={} latencyReportAvailable={} pacerSkips={} presentSkips={} drops={} identityMismatches={} warmupResets={} syncFailures={} nrGpuSamples={} nrGpuFailures={} nrGpuAvgUs={:.2f} nrGpuMaxUs={:.2f} nrCpuSamples={} nrCpuAvgUs={:.2f} nrCpuMaxUs={:.2f}",
				state.frameIndex, state.GenerationActive(), static_cast<int>(state.state.status),
				state.state.numFramesActuallyPresented, state.state.numFramesToGenerateMax,
				state.state.inputsProcessingCompletionFence, state.state.lastPresentInputsProcessingCompletionFenceValue,
				state.runtimePresentedFrames, state.stateQueries, static_cast<int>(state.stateQueryResult), state.stateWarnings, state.presentationEpoch,
				feedback.samples, feedback.observedOutputs, feedback.batchedAdditionalOutputs, feedback.queryFailures,
				batches.validBatches, batches.generatedOutputs, batches.interpolatedNotPresented,
				batches.invalidBatches, batches.unknownBatches, batches.configurationChanges,
				reflex.queries, reflex.queryFailures, reflex.acceptedReports,
				reflex.lowLatencyAvailable, reflex.latencyReportAvailable,
				runtime.Count(RuntimeDiagnosticEvent::PacerSkip), runtime.Count(RuntimeDiagnosticEvent::PresentSkip),
				runtime.Count(RuntimeDiagnosticEvent::DroppedOutput), runtime.Count(RuntimeDiagnosticEvent::IdentityMismatch),
				runtime.Count(RuntimeDiagnosticEvent::WarmupReset), runtime.Count(RuntimeDiagnosticEvent::SynchronizationFailure),
				neural.telemetry.gpuSamples, neural.telemetry.gpuQueryFailures,
				neural.telemetry.AverageGPUMicroseconds(), neural.telemetry.MaximumGPUMicroseconds(),
				neural.telemetry.cpuSamples, neural.telemetry.AverageCPURecordMicroseconds(),
				neural.telemetry.MaximumCPURecordMicroseconds());
		}
		return a_result;
	}

	PresentationFeedbackSnapshot Backend::PresentationFeedback() const
	{
		std::scoped_lock lock(presentationFeedbackMutex_);
		auto snapshot = presentationFeedback_.Snapshot();
		snapshot.queryFailures = presentationQueryFailures_;
		snapshot.qpcFrequency = presentationQpcFrequency_;
		return snapshot;
	}

	void Backend::RecordPresentationFeedback(std::uint32_t a_presentCount,
		std::int64_t a_observedQpc, std::int64_t a_syncQpc)
	{
		std::scoped_lock lock(presentationFeedbackMutex_);
		if (a_observedQpc <= 0) {
			++presentationQueryFailures_;
			return;
		}
		if (!presentationQpcFrequency_) {
			LARGE_INTEGER frequency{};
			if (QueryPerformanceFrequency(&frequency)) {
				presentationQpcFrequency_ = frequency.QuadPart;
			}
		}
		const auto outcome = presentationFeedback_.Sample(a_presentCount, a_observedQpc, a_syncQpc);
		if (outcome == PresentationSampleOutcome::Baseline) {
			logger::info("[SourceDLSSG PresentFeedback] baseline nativeCount={} observedQpc={} syncQpc={} frequency={}",
				a_presentCount, a_observedQpc, a_syncQpc, presentationQpcFrequency_);
		} else if (outcome == PresentationSampleOutcome::Discontinuity) {
			logger::warn("[SourceDLSSG PresentFeedback] counter or QPC discontinuity; correlation restarted at epoch {}",
				presentationFeedback_.Epoch());
		}
	}

	void Backend::ResetPresentationFeedback()
	{
		std::scoped_lock lock(presentationFeedbackMutex_);
		presentationFeedback_.BeginEpoch();
	}

	void Backend::SetTransitionBlocked(bool a_blocked, bool a_neuralBlocked)
	{
		if (neuralTransitionBlocked_.exchange(a_neuralBlocked, std::memory_order_acq_rel) != a_neuralBlocked) {
			logger::info("[SourceDLSSG] NR menu gate {}; world input checks still apply", a_neuralBlocked ? "closed" : "opened");
		}
		const auto previous = transitionBlocked_.exchange(a_blocked, std::memory_order_acq_rel);
		if (previous == a_blocked) { return; }
#if defined(TRP_DLSSG_PASCAL)
        if (NativePascalPresenter()) CancelPascalOutputs();
#endif
		transitionWarmupPresents_.store(
			a_blocked ? 0 : TransitionWarmupPresents, std::memory_order_release);
		if (a_blocked) {
			anr_.AdvanceTransitionEpoch();
			logger::info("[SourceDLSSG] transition gate closed; generated presentation is suspended");
		} else {
			logger::info("[SourceDLSSG] transition gate opened; waiting for three real presents before generation resumes");
		}
	}
    void Backend::ObserveFocusPresent(HRESULT result)
    {
		if (result == S_OK) {
			CountRealPresentForTransition();
			if (focusResumeGuard_.CountRealPresent()) {
				logger::info("[SourceDLSSG] focus/gap warm-up complete; generation may resume on the next frame");
			}
		} else if (result == DXGI_STATUS_OCCLUDED) {
			if (focusResumeGuard_.OnOccluded()) {
				anr_.AdvanceTransitionEpoch();
#if defined(TRP_DLSSG_PASCAL)
                if (NativePascalPresenter()) CancelPascalOutputs();
#endif
				logger::info("[SourceDLSSG] swapchain occluded; generated presentation suspended");
			}
		}
    }

#if defined(TRP_DLSSG_PASCAL)
    void Backend::CancelPascalOutputs()
    {
        DlssgPascal::NativeSceneChanged();
        nativePascalPresent_.Cancel();
    }

    bool Backend::StartPascalPresenter()
    {
        if (pascalAdmissionReason_) return false;
        if (nativePascalPresentFence_) return true;
        if (!DlssgPascal::StartResident(device11_.Get(), device12_.Get(), queue_.Get())) {
            pascalAdmissionReason_ = DlssgPascal::NativeUnavailable(1920, 1080, DXGI_FORMAT_R8G8B8A8_UNORM);
            return false;
        }
        D3D12_COMMAND_QUEUE_DESC desc{};
        desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (FAILED(device12_->CreateCommandQueue(&desc, IID_PPV_ARGS(&nativePascalPresentQueue_))) ||
            FAILED(nativePascalOutputInterop_.Initialize(device11_.Get(), device12_.Get(), nativePascalPresentQueue_.Get())) ||
            FAILED(device12_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&nativePascalCopyFence_))) ||
            FAILED(device12_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&nativePascalPresentFence_)))) {
            pascalAdmissionReason_ = "GTX 10 DLSS-G could not create its presentation queue or fences.";
            return false;
        }
        return true;
    }
#endif

	void Backend::CountRealPresentForTransition()
	{
		if (TransitionBlocked()) { return; }
		auto remaining = transitionWarmupPresents_.load(std::memory_order_acquire);
		while (remaining && !transitionWarmupPresents_.compare_exchange_weak(
			remaining, remaining - 1, std::memory_order_acq_rel)) {}
		if (remaining == 1) {
			logger::info("[SourceDLSSG] transition warm-up complete; generation may resume on the next frame");
		}
	}
	HRESULT Backend::PresentANRAsync(UINT sync, UINT flags)
	{
		const auto result = anr_.Present(sync, flags);
		if (FAILED(result)) { Check(result, "ANR presenting thread"); }
		return result;
	}
	bool Backend::Quiesce(RetirementPurpose purpose)
	{
#if defined(TRP_DLSSG_PASCAL)
        // A deferred native Present must finish/cancel before any fault return,
        // retirement, resize or release can detach its destination.
        if (NativePascalPresenter()) {
            const auto result = nativePascalPresent_.Collect(true);
            if (FAILED(result)) Check(result, "Pascal asynchronous Present retirement");
            if (nativePascalLastPresent_ && !Check(queue_->Wait(nativePascalPresentFence_.Get(),nativePascalLastPresent_),
                "Pascal presentation retirement bridge")) return false;
        }
#endif
		if (!Reflex2::PostFgPresentHook::Get().Drain()) {
			return Check(E_FAIL, "retire Frame Warp before host changes");
		}
		xefgModelBeat_.Reset(); xefgBeatPaced_ = false;
		lastHostFrame_ = {};
		focusResumeGuard_.Reset();
		enabled_ = false;
		ResetPresentationFeedback();
		if (FAILED(fault_)) { return false; } // Never destroy a failed, unsubmitted NR recording.
#if defined(TRP_DLSSG_PASCAL)
        if (NativePascalPresenter() && !DlssgPascal::RetireNative()) { Check(E_FAIL,"Pascal lifecycle retirement"); return false; }
#endif
        nativePascalPrepared_ = nativePascalLayers_ = nativePascalGenerated_ = false;
		if (!ready_) { return SUCCEEDED(interop_.Drain()); }
		if (!NativePascalPresenter() && !nativePresenterFallback_ && !presenterReplacement_.Pending() && provider_ == FrameGenerationProvider::XeFG) {
			if (!CheckXeFG(xefg_.Disable())) { return false; }
		} else if (!nativePresenterFallback_ && !presenterReplacement_.Pending() && UsesANR()) {
			if (const auto flushed = anr_.Flush(); FAILED(flushed)) { return Check(flushed, "flush the ANR presenting thread"); }
		} else if (!NativePascalPresenter() && !nativePresenterFallback_ && !presenterReplacement_.Pending() &&
			session_.Snapshot().stage != SessionStage::Stopped && !CheckSession(session_.Stop())) { return false; }
		bool retainedNeural = false;
#if !defined(TRP_NO_NEURAL_RENDERING)
		retainedNeural = purpose == RetirementPurpose::UpscalerReplacement && neuralPass_;
#endif
		const auto retired = RetireSharedResources(purpose, [&] {
			return Check(interop_.SignalD3D11(Work::SwapChain), "last D3D11 work before host retirement") &&
				Check(interop_.Drain(), "retire shared host work");
		}, [&] {
#if !defined(TRP_NO_NEURAL_RENDERING)
		if (neuralPass_) {
			neuralPass_->RetireTelemetry();
			std::scoped_lock lock(neuralMutex_);
			neuralSnapshot_.telemetry = neuralPass_->Telemetry();
		}
#endif
		}, [&] {
#if !defined(TRP_NO_NEURAL_RENDERING)
		if (neuralPass_ && !neuralPass_->ReleaseAfterRetirement()) {
            if (!FailNeuralRecording()) { return; }
        }
        neuralPass_.reset(); // The presenting queue and NVIDIA input readers are retired.
#endif
        ReleaseGuides();
		hdrPass_.reset();
		hdrOutputPass_.reset();
		worldUIComposePass_.reset();
		reflex2Pass_.reset();
		reflex2PrevCameraValid_ = false;
		reflex2FramePrevCameraValid_ = false;
		reflex2FramePrevPolledValidX_ = false;
		reflex2FramePrevPolledValidY_ = false;
		reflex2PollHist_.fill({});
		reflex2FramePrepared_ = false;
		reflex2HudlessCurrent_ = false;
		reflex2ObjectsCurrent_ = false;
		reflex2PrevOrbitArm_ = {};
		reflex2FramePrevOrbitArm_ = {};
		reflex2FrameCurOrbitArm_ = {};
		{
			std::scoped_lock lock(reflex2Mutex_);
			reflex2Calibrator_.BreakContinuity();
		}
		}, [&] {
		hdrFrameTagged_ = false;
		neuralHistory_.Invalidate();
		neuralEligible_ = false;
		neuralFrameBegun_ = neuralEvaluatedEarly_ = frameNeuralModelChanged_ = false;
		{
			std::scoped_lock lock(neuralMutex_);
			neuralSnapshot_.active = false;
			neuralSnapshot_.status = neuralPass_ && neuralPass_->Preparing() ? NeuralRendering::kPreparingVulkan : neuralSnapshot_.sessionDisabled ? neuralSnapshot_.reason : purpose == RetirementPurpose::Resize ?
				"NR retired for resize; next eligible frame recreates the feature" :
				"NR retained for fixed-size upscaler replacement; next eligible frame resets history";
		}
		});
		if (retired) {
			logger::info("[SourceHostRetirement] purpose={} resourcesRetained={} neuralFeatureRetained={}",
				purpose == RetirementPurpose::Resize ? "resize" : "upscaler", purpose != RetirementPurpose::Resize, retainedNeural);
		}
		return retired;
	}
	void Backend::PollDisplayHDR(bool a_force)
	{
		if (!hdrNative_) { return; }
		if (!a_force && hdrPollCountdown_ && --hdrPollCountdown_) { return; }
		hdrPollCountdown_ = 120;
		// Windows' SDR content brightness can change without a new DXGI factory.
		const bool refreshSDR = ++hdrSDRPolls_ % 5 == 0 && HDROutputConfiguration().matchWindowsSDR;
		const auto monitor = MonitorFromWindow(window_, MONITOR_DEFAULTTONEAREST);
		if (!a_force && hdrFactory_ && hdrFactory_->IsCurrent() && monitor == hdrMonitor_ && hdrColorSpaceApplied_) {
			if (refreshSDR) { RefreshSDRWhite(); }
			return;
		}
		// A fresh factory reports the current Windows HDR state of each output.
		const auto start = std::chrono::steady_clock::now();
		ComPtr<IDXGIFactory1> factory;
		const auto created = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
		const auto display = SUCCEEDED(created) ? QueryDisplayHDR(factory.Get(), window_) : DisplayHDR{};
		const double queryUs = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count();
		hdrFactory_ = factory;
		hdrMonitor_ = display.monitor ? display.monitor : monitor;
		hdrDeviceName_ = display.deviceName;
		const bool changed = display.active != hdrDisplay_ || !hdrColorSpaceApplied_;
		hdrDisplay_ = display.active;
		{
			std::scoped_lock lock(hdrMutex_);
			++hdrState_.displayQueries; hdrState_.displayQueryTotalUs += queryUs;
			hdrState_.displayQueryMaxUs = (std::max)(hdrState_.displayQueryMaxUs, queryUs);
			if (!a_force && (hdrState_.displayQueries <= 3 || hdrState_.displayQueries % 50 == 0)) {
				logger::info("[HDROutput] display re-query {} took {:.0f} us (factory was not current or the monitor changed)",
					hdrState_.displayQueries, queryUs);
			}
			hdrState_.display = hdrDisplay_; hdrState_.displayKnown = display.known;
			hdrState_.displayMaxNits = display.maxLuminance;
			hdrState_.reason = HDRDisplayReason(display.known);
		}
		if (HDROutputConfiguration().matchWindowsSDR) { RefreshSDRWhite(); }
		if (changed) {
			ApplyNativeColorSpace();
			logger::info("[HDROutput] display known={} hdr={} maxLuminance={:.0f} colourSpace={} factory=0x{:08X}",
				display.known, hdrDisplay_, display.maxLuminance, HDRSignalled() ? "PQ BT.2020" : "sRGB BT.709",
				static_cast<std::uint32_t>(created));
		}
	}
	const char* Backend::HDRDisplayReason(bool a_known) const
	{
		if (!hdrRequested_) { return "off; RGB10A2 swapchain kept until restart"; }
		return hdrDisplay_ ? "HDR10 output" : a_known ?
			"Windows HDR is off for this display; SDR output" : "display HDR state unavailable; SDR output";
	}
	bool Backend::UpdateHDRRequest(DXGI_FORMAT a_gameFormat)
	{
		const bool requested = HDROutputConfiguration().enabled;
		if (requested == hdrRequested_ || !Ready()) { return false; }
		const char* refused = !requested || hdrNative_ ? nullptr :
			CommunityShaders::Active() ? "Community Shaders owns HDR on this route" :
			!HDROutputEligibleFormat(a_gameFormat) ? "producer does not finish in 8-bit SDR" :
			UsesANR() && !anr_.SupportsHDR10() ? "ANR B19 supports SDR only (upgrade to B20 or newer for HDR10)" :
			// The RGB10A2 swapchain stays until restart and would end generation with it.
			NativePascalPresenter() ? "GTX 10 DLSS-G requires 8-bit SDR output." :
			nullptr;
		if (requested && !hdrNative_ && !refused) { return true; } // FinishHDRStart publishes the result.
		hdrRequested_ = requested;
		logger::info("[HDROutput] live requested={} native={} {}", requested, hdrNative_,
			refused ? refused : hdrNative_ ? "colour space follows the display" : "not requested");
		if (hdrNative_) {
			{ std::scoped_lock lock(hdrMutex_); hdrState_.requested = requested; }
			hdrColorSpaceApplied_ = false;
			PollDisplayHDR(true); // Signals the colour space for the next frame and publishes the reason.
			return false;
		}
		std::scoped_lock lock(hdrMutex_);
		hdrState_.requested = requested; hdrState_.reason = refused ? refused : "not requested";
		return false;
	}
	void Backend::FinishHDRStart(HRESULT a_reallocated, bool a_generation)
	{
		hdrRequested_ = true;
		if (FAILED(a_reallocated)) {
			logger::warn("[HDROutput] RGB10A2 swapchain reallocation failed (0x{:08X}); SDR output continues",
				static_cast<std::uint32_t>(a_reallocated));
			std::scoped_lock lock(hdrMutex_);
			hdrState_.requested = true; hdrState_.native = false;
			hdrState_.reason = "swapchain could not be reallocated for HDR; SDR output";
		} else {
			logger::info("[HDROutput] native swapchain reallocated as RGB10A2 without a restart");
			{ std::scoped_lock lock(hdrMutex_); hdrState_.requested = true; hdrState_.native = true; }
			hdrColorSpaceApplied_ = false;
			PollDisplayHDR(true);
		}
		// Quiesce stopped generation without the host knowing; resume it after
		// the same real-frame warm-up as a transition.
		enabled_ = a_generation;
		if (!TransitionBlocked()) { transitionWarmupPresents_.store(TransitionWarmupPresents, std::memory_order_release); }
	}
	void Backend::RefreshSDRWhite()
	{
		const auto start = std::chrono::steady_clock::now();
		const float queried = QuerySDRWhiteNits(hdrDeviceName_.data());
		const double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count();
		// A failed read during a display-config change keeps the last level for
		// the same display; a different display starts from its own reading.
		const bool sameDisplay = hdrSDRDevice_ == hdrDeviceName_;
		const float nits = queried > 0.0f || !sameDisplay ? queried : hdrSDRWhiteNits_;
		hdrSDRDevice_ = hdrDeviceName_;
		const bool changed = std::fabs(nits - hdrSDRWhiteNits_) >= 1.0f;
		hdrSDRWhiteNits_ = nits;
		std::scoped_lock lock(hdrMutex_);
		++hdrState_.sdrWhiteQueries;
		if (queried <= 0.0f) { ++hdrState_.sdrWhiteFailures; }
		hdrState_.sdrWhiteQueryMaxUs = (std::max)(hdrState_.sdrWhiteQueryMaxUs, us);
		hdrState_.windowsSDRWhiteNits = nits;
		if (changed) {
			logger::info("[HDROutput] Windows SDR content brightness={:.0f} nits display={} query={:.0f} us",
				nits, std::filesystem::path(hdrDeviceName_.data()).string(), us);
		}
	}
	void Backend::ApplyNativeColorSpace()
	{
		hdrColorSpaceApplied_ = false;
		ComPtr<IDXGISwapChain3> chain;
		if (!hdrNative_ || !retainedNative_ || FAILED(retainedNative_.As(&chain))) { return; }
		auto space = HDRSignalled() ? DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
		UINT support{};
		const auto setColorSpace = [&](DXGI_COLOR_SPACE_TYPE target) {
			if (UsesANR() && anr_.Active()) { return anr_.SetColorSpace1(chain.Get(), target); }
			return chain->SetColorSpace1(target);
		};
		HRESULT result = chain->CheckColorSpaceSupport(space, &support);
		if (SUCCEEDED(result) && (support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT)) { result = setColorSpace(space); }
		else if (SUCCEEDED(result)) { result = DXGI_ERROR_UNSUPPORTED; }
		if (FAILED(result) && HDRSignalled()) {
			logger::warn("[HDROutput] HDR10 colour space rejected (0x{:08X}); SDR output", static_cast<std::uint32_t>(result));
			hdrDisplay_ = false;
			space = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
			result = setColorSpace(space);
			std::scoped_lock lock(hdrMutex_);
			hdrState_.display = false; hdrState_.reason = "display rejected the HDR10 colour space; SDR output";
		}
		if (FAILED(result)) {
			logger::warn("[HDROutput] colour space {} not applied (0x{:08X})", static_cast<int>(space), static_cast<std::uint32_t>(result));
		}
		hdrColorSpaceApplied_ = SUCCEEDED(result);
	}
	bool Backend::EnsureHDRTargets(UINT a_width, UINT a_height)
	{
		if (!hdrOutputPass_) { hdrOutputPass_ = std::make_unique<HDROutputPass>(); }
		if (hdrOutputPass_->TargetsMatch(a_width, a_height)) { return true; }
		if (hdrOutputPass_->HudlessTarget() && (!Check(interop_.SignalD3D11(Work::FrameGeneration), "retire HDR output targets") ||
			!Check(interop_.Drain(), "drain HDR output targets"))) { return false; }
		return Check(hdrOutputPass_->CreateTargets(device12_.Get(), a_width, a_height), "HDR output target allocation");
	}
	HRESULT Backend::RecordOutput(ID3D12GraphicsCommandList* a_list, ID3D12Resource* a_source, ID3D12Resource* a_destination,
		bool a_prepared, DXGI_COLOR_SPACE_TYPE& a_colorSpace)
	{
		if (!hdrOutputPass_) { hdrOutputPass_ = std::make_unique<HDROutputPass>(); }
		if (hdrTimestampFrequency_) {
			if (const auto timing = hdrOutputPass_->EnableTiming(device12_.Get(), hdrTimestampFrequency_); FAILED(timing)) {
				logger::warn("[HDROutput] GPU timing unavailable (0x{:08X}); output continues", static_cast<std::uint32_t>(timing));
				hdrTimestampFrequency_ = 0;
			}
		}
		// Display state changes only between frames (AfterPresent), so tags,
		// encoding and colour space agree within a frame.
		const bool compose = a_prepared && hdrFrameTagged_;
		const bool hdr = HDRSignalled();
		// A prepared world frame without both layers (for example native UI off)
		// still expands; menus and loading without generation stay at UI brightness.
		const bool expandWholeFrame = hdr && !compose && a_prepared;
		const auto constants = HDROutput::MakeShaderConstants(HDROutput::Effective(HDROutputConfiguration(), hdrSDRWhiteNits_),
			!hdr, expandWholeFrame);
		const auto slot = interop_.CurrentSlot(Work::SwapChain);
		const auto result = compose ?
			hdrOutputPass_->RecordCompose(device12_.Get(), a_list, slot, constants, a_source, ui_.texture12.Get(), hudless_.texture12.Get(), a_destination) :
			hdrOutputPass_->RecordEncode(device12_.Get(), a_list, slot, constants, a_source, a_destination);
		a_colorSpace = hdr ? DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
		if (SUCCEEDED(result)) {
			std::scoped_lock lock(hdrMutex_);
			++(compose ? hdrState_.composedFrames : hdrState_.encodedFrames);
			hdrState_.gpu.Add(hdrOutputPass_->TakeTiming());
			const auto total = hdrState_.composedFrames + hdrState_.encodedFrames;
			if (total <= 3 || total % 3600 == 0) {
				const auto& q = hdrState_;
				logger::info("[HDROutput] frames composed={} encoded={} hdr={} gpuSamples={} gpuAvgUs={:.1f} gpuMaxUs={:.1f} displayQueries={} displayQueryAvgUs={:.0f} displayQueryMaxUs={:.0f} sdrWhiteNits={:.0f} sdrWhiteQueries={} sdrWhiteQueryMaxUs={:.0f} {}",
					q.composedFrames, q.encodedFrames, hdr, q.gpu.samples, q.gpu.AverageUs(), q.gpu.maxUs, q.displayQueries,
					q.displayQueries ? q.displayQueryTotalUs / static_cast<double>(q.displayQueries) : 0.0, q.displayQueryMaxUs,
					q.windowsSDRWhiteNits, q.sdrWhiteQueries, q.sdrWhiteQueryMaxUs, q.reason);
			}
		}
		return result;
	}
	bool Backend::ResumeAfterResize()
	{
		if (startupTransport_ || nativePresenterFallback_ || NativePascalPresenter() || UsesANR()) { return Ready(); }
		if (nvidiaNeedsPresent_) { return Ready(); }
		if (provider_ == FrameGenerationProvider::XeFG) { xefg_.ResetHistory(); return Ready(); }
		return Ready() && CheckSession(session_.ResumeAfterResize());
	}
	bool Backend::ResumeAfterUpscalerReplacement()
	{
		if (!ResumeAfterResize()) { return false; }
		// Stop submitted Off without a real Present. Keep it Off while the new
		// algorithm republishes reset guides; only successful real Presents count.
		// Reuse the existing transition gate rather than discard option changes.
		if (!TransitionBlocked()) {
			transitionWarmupPresents_.store(TransitionWarmupPresents, std::memory_order_release);
		}
		logger::info("[SourceUpscaler] resumed with generation gated for three real presents");
		return true;
	}

	bool Backend::PreflightProviderSwitch()
	{
		if (nativePresenterFallback_ || presenterReplacement_.Pending()) { return false; }
#if defined(TRP_DLSSG_PASCAL)
        if (PascalSwitchSupport() && (NativePascalPresenter() || RequestedProvider() == FrameGenerationProvider::NVIDIA)) {
            const auto request = RequestedProvider();
            const auto reason = PascalSwitchUnavailable();
            const auto action = DlssgPascal::PlanSwitch(provider_,request,TransitionBlocked(),cameraAvailable_,
                FAILED(fault_) || DlssgPascal::Failed(),request != FrameGenerationProvider::NVIDIA || !reason,false);
            if (action == DlssgPascal::SwitchAction::Refuse) {
                providerStatus_ = reason ? reason : "GTX 10 DLSS-G initialization or evaluation failed. Restart to retry.";
                RequestProvider(provider_);return false;
            }
            if (action != DlssgPascal::SwitchAction::Replace && !recreateXeFG_) return false;
            if (request == FrameGenerationProvider::NVIDIA && !StartPascalPresenter()) {
                providerStatus_ = pascalAdmissionReason_;
                RequestProvider(provider_);
                return false;
            }
        }
#endif
		// Normalize before transition/camera gates, including a later Apply of a
		// saved NVIDIA default on unsupported hardware. No INI is written here.
		RequestProvider(RequestedProvider());
		if (nvidiaNeedsPresent_) { return false; }
		const auto request = RequestedProvider();
		if ((request == provider_ && !recreateXeFG_) || !cameraAvailable_ || TransitionBlocked()) { return false; }
		if (request == FrameGenerationProvider::NVIDIA && !NvidiaFrameGenerationAvailable()) {
			providerStatus_ = "NVIDIA frame generation unavailable; current presenter retained";
			RequestProvider(provider_); return false;
		}
		if (request == FrameGenerationProvider::NVIDIA && NvidiaSwitchBlocked()) {
			providerStatus_ = "NVIDIA switch needs a restart (NGX started first); current presenter retained";
			logger::warn("[FrameGeneration] NGX started before Streamline. Save NVIDIA and restart to switch.");
			RequestProvider(provider_); return false;
		}
		if (request == FrameGenerationProvider::ANR && !anr_.PreflightSwitch(providerStatus_)) {
			RequestProvider(provider_); return false;
		}
		if (request == FrameGenerationProvider::XeFG) {
			const bool compatible = XeFGPresenter::SupportsFormat(presenterDesc_.BufferDesc.Format) &&
				hudless_.texture12 && XeFGPresenter::SupportsFormat(hudless_.desc.Format);
			const auto result = compatible ? xefg_.Probe(device12_.Get(), PluginPaths::IntelDirectory(), xefgTensorRequested_) : DXGI_ERROR_UNSUPPORTED;
			if (PascalSwitchSupport() && compatible) pascalXeFGRefusal_ = FAILED(result) ? xefg_.Status() : "";
			if (FAILED(result)) {
				providerStatus_ = std::format("XeFG unavailable: {} (0x{:08X}); current presenter retained",
					compatible ? xefg_.Status() : "requires compatible SDR/HDR10 inputs", static_cast<unsigned>(result));
				logger::warn("[FrameGeneration] {}", providerStatus_);
				RequestProvider(provider_); recreateXeFG_ = false;
				return false;
			}
		}
		return true;
	}
	const VideoMemoryTelemetry::Snapshot& Backend::SampleVideoMemory()
	{
		auto* memory = VideoMemoryTelemetry::GetSingleton();
		memory->Update(); // Rate-limited internally.
		const auto& vram = memory->GetSnapshot();
		if (vram.available && vram.budget && vram.currentUsage >= vram.budget) { MarkVideoMemoryFull(); }
		return vram;
	}
	void Backend::MarkVideoMemoryFull()
	{
		videoMemoryFullAt_.store(std::chrono::steady_clock::now().time_since_epoch().count(), std::memory_order_relaxed);
	}
	bool Backend::VideoMemoryFullRecently() const
	{
		const auto at = videoMemoryFullAt_.load(std::memory_order_relaxed);
		return at && std::chrono::steady_clock::now() - std::chrono::steady_clock::time_point(std::chrono::steady_clock::duration(at)) < std::chrono::seconds(10);
	}
	std::uint32_t Backend::UpdateFrameLimit()
	{
		const auto mode = EffectiveFrameLimit(static_cast<FrameLimitMode>(frameLimit_.load(std::memory_order_relaxed)),
			provider_ == FrameGenerationProvider::XeFG || UsesANR(), SteadyWithXeFG());
		const auto now = std::chrono::steady_clock::now();
		const bool measured = steadyLast_.time_since_epoch().count() != 0;
		const double intervalUs = measured ? std::chrono::duration<double, std::micro>(now - steadyLast_).count() : 0;
		steadyLast_ = now;
		if (mode != FrameLimitMode::Steady) {
			steadyPacing_.Reset();
			steadyRenderedFPS_.store(0, std::memory_order_relaxed);
			return frameOutputIntervalUs_ = mode == FrameLimitMode::Fixed ? OutputFrameLimitUs(outputFPSLimit_.load(std::memory_order_relaxed)) : 0;
		}
		// The limiters cap output, so scale the rendered cap by this frame's multiplier.
		const unsigned outputs = NativePascalPresenter() ? EffectiveMultiplier() : provider_ == FrameGenerationProvider::XeFG ?
			(xefg_.Snapshot().enabled ? xefg_.Snapshot().generatedFrames + 1 : 1u) :
			UsesANR() ? anr_.EffectiveMultiplier() :
			(GenerationEnabled(session_.Snapshot().options.mode) ? session_.Snapshot().options.numFramesToGenerate + 1 : 1u);
		// Generation turning on, off or changing multiplier changes the cost and
		// starts with stalls; measure afresh once they have passed.
		if (outputs != steadyOutputs_) {
			if (steadyOutputs_) { steadyPacing_.Restart(); }
			steadyOutputs_ = outputs;
		}
		if (measured && steadyPacing_.Observe(intervalUs)) {
			logger::info("[FrameLimit] steady cap {:.1f} rendered FPS; held frames may arrive {:.1f}% late",
				steadyPacing_.TargetFPS(), (steadyPacing_.Allowance() - 1) * 100);
		}
		steadyRenderedFPS_.store(static_cast<float>(steadyPacing_.TargetFPS()), std::memory_order_relaxed);
		return frameOutputIntervalUs_ = SteadyOutputIntervalUs(steadyPacing_.TargetUs(), outputs);
	}
    void Backend::PaceNativePascalOutput()
    {
        // Native output limiter: each actual release gets its own deadline.
        // VSync is independently selected by the ordinary DXGI policy.
        if (!NativePascalPresenter()) return;
        const auto now=std::chrono::steady_clock::now();
        if (frameOutputIntervalUs_ && nativePascalRelease_ != std::chrono::steady_clock::time_point{}) {
            const auto deadline=nativePascalRelease_+std::chrono::microseconds(frameOutputIntervalUs_);
            if(deadline>now) std::this_thread::sleep_until(deadline);
        }
        nativePascalRelease_=std::chrono::steady_clock::now();
    }
	HRESULT Backend::CreatePresenter(FrameGenerationProvider provider, IDXGISwapChain** result)
	{
		auto desc = presenterDesc_;
		if (NativePascalPresenter()) desc.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
		desc.BufferCount = 2;
		desc.Flags &= ~UINT(DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT);
		if (provider == FrameGenerationProvider::ANR) {
			if (const auto opened = anr_.OpenForSwitch(device12_.Get()); FAILED(opened)) { return opened; }
			desc.BufferCount = NativeBufferCount();
			return nativeFactory_->CreateSwapChain(anr_.Queue(), &desc, result);
		}
#if defined(TRP_DLSSG_PASCAL)
        if (PascalSwitchSupport() && provider == FrameGenerationProvider::NVIDIA) {
            if (!replacementNative_) {
                desc.Flags |= DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
                return nativeFactory_->CreateSwapChain(nativePascalPresentQueue_.Get(), &desc, result);
            }
            const auto rebound = PresenterFactory::NativeFallbackAfterRetirement(replacementNative_.Get(),nativePascalPresentQueue_.Get());
            return FAILED(rebound) ? rebound : replacementNative_.CopyTo(result);
        }
#endif
		std::unique_ptr<MFGUnlock::StartupScope> nvidiaStartup;
		if (provider == FrameGenerationProvider::NVIDIA) {
			nvidiaStartup = std::make_unique<MFGUnlock::StartupScope>(mfgUnlock_);
			if (!InitializeNvidia(PluginPaths::FromUtf8(SourceFrameGeneration::GetSingleton()->settings.sourceDLSSGStreamlineDirectory)) ||
				!UpgradeNvidiaFactory()) { return fault_; }
		}
		return provider == FrameGenerationProvider::XeFG ?
			xefg_.Create(device12_.Get(), queue_.Get(), nativeFactory_.Get(), desc,
				frameConstants_.depthInverted == sl::eTrue, result, replacementFrame_, XeFGConfiguration(),
				IntelPipelines(XeFGPipelineCache(), xefg_.PipelineCacheName(), xefg_.RuntimeModule()), replacementNative_.Get(), XeFGVSyncCadence()) :
			streamlineFactory_->CreateSwapChain(queue_.Get(), &desc, result);
	}
	HRESULT Backend::ReleasePresenter(SwapChain& wrapper)
	{
		if (!Reflex2::PostFgPresentHook::Get().Detach()) {
			Check(E_FAIL, "retire Frame Warp before presenter release");
			return fault_;
		}
		reflex2Chain_ = nullptr;
		reflex2Queue_.Reset();
		if (const auto detached = anr_.Detach(); FAILED(detached)) {
			return Check(detached, "detach the ANR presenting thread"), fault_;
		}
		// Probe the actual DXGI object, never Intel's proxy: a retained proxy
		// makes xefgSwapChainDestroy fail even when no external owner exists.
		auto* native = xefg_.NativeSwapChain();
		if (!native && (nativePresenterFallback_ || UsesANR() || provider_ == FrameGenerationProvider::NVIDIA)) { native = retainedNative_.Get(); }
		PresenterReleaseProbe probe(native);
		logger::info("[Presenter release] before hwnd={} windowed={} describe=0x{:08X} fullscreenQuery=0x{:08X} native={} buffers={} "
			"wrapperInterfaces={}/{}/{}/{}/{} wrapperBuffers={}/{} retainedProxy={} sdk={} xell={} hdrPass={} hdrOutput={} reuseNative={}",
			static_cast<void*>(probe.desc.OutputWindow), probe.windowed, static_cast<unsigned>(probe.described), static_cast<unsigned>(probe.fullscreenResult),
			static_cast<void*>(native), probe.desc.BufferCount, bool(wrapper.inner_), bool(wrapper.inner1_), bool(wrapper.inner2_), bool(wrapper.inner3_), bool(wrapper.inner4_),
			bool(wrapper.nativeBuffers_[0]), bool(wrapper.nativeBuffers_[1]), bool(retainedNative_), xefg_.HasContext(), xefg_.HasLatencyContext(),
			hdrPass_ ? hdrPass_->FrameReferenceCount() : 0, hdrOutputPass_ ? hdrOutputPass_->FrameReferenceCount() : 0, bool(replacementNative_));
		const auto released = ReleasePresenterAfterRetirement([&] {
			// The facade textures are independent shared allocations, not native
			// swapchain buffers. Keep their game-visible identities and views.
			if (hdrOutputPass_) { hdrOutputPass_->ReleaseFrameReferencesAfterRetirement(); }
			if (hdrPass_) { hdrPass_->ReleaseFrameReferencesAfterRetirement(); }
			wrapper.ReleaseInnerAfterRetirement();
			retainedNative_.Reset();
			hdrFrameTagged_ = false;
		}, [&] { return xefg_.Destroy(); }, [&] {
			// DXGI flip-model replacement requires deferred D3D11 destruction to
			// complete after *all* references (including the SDK's) are released.
			context11_->ClearState();
			context11_->Flush();
		}, [&] {
			if (!Check(interop_.SignalD3D11(Work::SwapChain), "flush deferred presenter destruction") ||
				!Check(interop_.WaitForInputReaders(nullptr, 0), "released presenter queue bridge") ||
				!Check(interop_.Drain(), "drain released presenter")) { return fault_; }
			return S_OK;
		});
		probe.Release([&](UINT i, void* identity, HRESULT hr, ULONG count) {
			logger::info("[Presenter release] buffer={} native={} probe=0x{:08X} remaining={}", i, identity, static_cast<unsigned>(hr), count);
		}, [&](void* identity, ULONG count) {
			logger::info("[Presenter release] after native={} remaining={} release=0x{:08X} reuseNative={} "
				"wrapperInterfaces={}/{}/{}/{}/{} wrapperBuffers={}/{} retainedProxy={} sdk={} xell={} hdrPass={} hdrOutput={}", identity, count, static_cast<unsigned>(released),
				bool(replacementNative_), bool(wrapper.inner_), bool(wrapper.inner1_), bool(wrapper.inner2_), bool(wrapper.inner3_), bool(wrapper.inner4_),
				bool(wrapper.nativeBuffers_[0]), bool(wrapper.nativeBuffers_[1]), bool(retainedNative_), xefg_.HasContext(), xefg_.HasLatencyContext(),
				hdrPass_ ? hdrPass_->FrameReferenceCount() : 0, hdrOutputPass_ ? hdrOutputPass_->FrameReferenceCount() : 0);
		});
		// Probes themselves postpone final native destruction. Flush/drain once
		// more after their last Release, before another HWND creation is allowed.
		if (FAILED(released)) { return released; }
		anr_.ReleaseAfterDetach();
		context11_->ClearState(); context11_->Flush();
		if (!Check(interop_.WaitForInputReaders(nullptr, 0), "post-probe queue bridge") ||
			!Check(interop_.Drain(), "post-probe presenter retirement")) { return fault_; }
		return S_OK;
	}
	bool Backend::ApplyProviderSwitch(SwapChain& wrapper)
	{
		if (!Ready()) { return false; }
		if (startupTransport_) { return true; } // Partial startup ownership is retained until restart.
		if (!presenterReplacement_.Pending()) {
            if (providerSwitchPending_ && PascalSwitchSupport()) {
                // Apply or loading may cancel the request between preflight and
                // retirement. The existing XeFG context still needs BeginFrame.
                providerSwitchPending_ = PreflightProviderSwitch();
            }
			if (!providerSwitchPending_) {
				return nativePresenterFallback_ || provider_ != FrameGenerationProvider::XeFG || CheckXeFG(xefg_.BeginFrame());
			}
			// A final asynchronous flip may have initialized NGX after preflight.
			// Check again with the hook disarmed, before releasing the current owner.
			if (RequestedProvider() == FrameGenerationProvider::NVIDIA && !nvidiaInitialized_ && !PascalSwitchSupport()) {
				if (!Reflex2::PostFgPresentHook::Get().Drain()) {
					return Check(E_FAIL, "retire Frame Warp before Streamline startup");
				}
				if (NvidiaSwitchBlocked()) {
					providerSwitchPending_ = false;
					RequestProvider(provider_);
					providerStatus_ = "NVIDIA switch needs a restart (NGX started first); current presenter retained";
					return nativePresenterFallback_ || provider_ != FrameGenerationProvider::XeFG || CheckXeFG(xefg_.BeginFrame());
				}
			}
			replacementProvider_ = RequestedProvider();
			replacementFrame_ = FrameIndex();
			logger::info("[FrameGeneration] replacing presenter current={} requested={} depth={}->{} mfgRecreate={} tensorRecreate={}",
				ProviderName(provider_), ProviderName(replacementProvider_), xefg_.Snapshot().invertedDepth,
				frameConstants_.depthInverted == sl::eTrue, XeFGNeedsRecreation(xefg_.Snapshot().experimentalMFG, XeFGConfiguration(),
                    xefg_.Snapshot().vsyncCadence, XeFGVSyncCadence()),
				xefg_.ProbedTensorRequest() != xefgTensorRequested_.load());
#if defined(TRP_DLSSG_PASCAL)
            if (NativePascalPresenter()) {
                DlssgPascal::NativeSceneChanged();
                const auto retired = DlssgPascal::RetireForSwitch(
                    [&] {return nativePascalPresent_.Collect(true);},
                    [&] {return nativePascalLastPresent_ ? queue_->Wait(nativePascalPresentFence_.Get(),nativePascalLastPresent_) : S_OK;},
                    [&] {return DlssgPascal::RetireNative() ? S_OK : E_FAIL;});
                if (!Check(retired,"Pascal provider-switch retirement")) return false;
            }
#endif
			if (provider_ == FrameGenerationProvider::XeFG && !CheckXeFG(xefg_.Disable())) { return false; }
			if (!Check(interop_.SignalD3D11(Work::SwapChain), "last producer work before provider change") ||
				!Check(interop_.WaitForInputReaders(nullptr, 0), "provider queue retirement bridge") ||
				!Check(interop_.Drain(), "retire shared work before provider change")) { return false; }
			// The factory reuses the retired native transport while Intel replaces
			// its proxy, instead of asking DXGI for a second flip chain on HWND.
			bool reuseNative = provider_ == FrameGenerationProvider::XeFG && replacementProvider_ == FrameGenerationProvider::XeFG;
#if defined(TRP_DLSSG_PASCAL)
            reuseNative |= PascalSwitchSupport() && DlssgPascal::ReuseWithXeFG(provider_, replacementProvider_, true);
#endif
			if (reuseNative) {
                replacementNative_ = NativePascalPresenter() ? retainedNative_.Get() : xefg_.NativeSwapChain();
				if (!replacementNative_) { return Check(E_UNEXPECTED, "missing native XeFG rebuild owner"); }
			}
			if (!Check(ReleasePresenter(wrapper), "release old presenter and SDK ownership")) { return false; }
			presenterReplacement_.Start();
		}
		const auto result = presenterReplacement_.Advance([&](bool native) {
			ComPtr<IDXGISwapChain> replacement;
			HRESULT created;
			IDXGISwapChain* capturedRealChain = nullptr;
			ComPtr<ID3D12CommandQueue> capturedRealQueue;
			if (native && replacementNative_) {
				// Intel can change the physical buffer count. Restore the facade's
				// two-buffer native contract only after failed SDK owners retire.
				created = PresenterFactory::NativeFallbackAfterRetirement(replacementNative_.Get(), queue_.Get());
				if (SUCCEEDED(created)) {
					replacement = replacementNative_;
					capturedRealChain = replacementNative_.Get();
					capturedRealQueue = queue_;
				}
			} else {
				const bool streamline = !native && replacementProvider_ == FrameGenerationProvider::NVIDIA && !PascalSwitchSupport();
				DxgiEntryHook::NativeSwapChainCaptureScope capture(streamline ? nativeFactory_.Get() : nullptr, window_);
				auto nativeDesc = presenterDesc_;
				nativeDesc.BufferCount = 2;
				nativeDesc.Flags &= ~UINT(DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT);
				created = native ? nativeFactory_->CreateSwapChain(queue_.Get(), &nativeDesc, &replacement) :
					CreatePresenter(replacementProvider_, &replacement);
				capturedRealChain = capture.chain;
				capturedRealQueue = capture.queue;
				if (streamline && SUCCEEDED(created)) { LogStreamlineCapture(capture, "replacement"); }
			}
			// Retain partial creation until the discard callback proves retirement.
			retainedNative_ = replacement;
			if (SUCCEEDED(created)) { created = wrapper.AttachInner(replacement.Get()); }
			if (SUCCEEDED(created) && !native && replacementProvider_ == FrameGenerationProvider::ANR && anr_.Active()) {
				created = anr_.Attach(replacement.Get());
			}
			if (SUCCEEDED(created)) {
				const bool pascalReplacement = !native && PascalSwitchSupport() && replacementProvider_ == FrameGenerationProvider::NVIDIA;
				if (!native && replacementProvider_ == FrameGenerationProvider::XeFG) {
					reflex2Chain_ = xefg_.NativeSwapChain();
					reflex2Queue_ = xefg_.NativeQueue();
				} else if (native || replacementProvider_ == FrameGenerationProvider::ANR || pascalReplacement) {
					reflex2Chain_ = replacement.Get();
					reflex2Queue_ = !native && replacementProvider_ == FrameGenerationProvider::ANR ? anr_.Queue() : queue_.Get();
#if defined(TRP_DLSSG_PASCAL)
					if (pascalReplacement) { reflex2Queue_ = nativePascalPresentQueue_; }
#endif
				} else {
					reflex2Chain_ = capturedRealChain;
					reflex2Queue_ = capturedRealQueue;
				}
				DXGI_SWAP_CHAIN_DESC attached{};
				if (SUCCEEDED(replacement->GetDesc(&attached))) { presenterDesc_ = attached; }
			}
			if (FAILED(created)) {
				const std::string detail = replacementProvider_ == FrameGenerationProvider::XeFG ? xefg_.Status() :
					replacementProvider_ == FrameGenerationProvider::ANR ? anr_.Status() :
					std::string{};
				logger::warn("[FrameGeneration] {} presenter creation attempt={} failed HRESULT=0x{:08X}; {}",
					native ? "native fallback" : ProviderName(replacementProvider_), presenterReplacement_.Attempts(),
					static_cast<unsigned>(created), detail);
			}
			// A failed host/vendor initialization may retain unpublished GPU owners.
			// Do not let a generic E_FAIL authorize the discard/retry callbacks.
			return Ready() ? created : E_UNEXPECTED;
		}, [&] { return ReleasePresenter(wrapper); });
		if (!Ready()) { return false; } // A vendor initialization/queue fault keeps its retained-owner boundary.
		if (result == S_FALSE) {
			providerStatus_ = "Presenter replacement waiting for DXGI; retry on the next frame";
			return true; // The facade remains valid while no native chain exists.
		}
		if (!Check(result, "presenter recovery exhausted or retirement failed")) { return false; }
		nativePresenterFallback_ = presenterReplacement_.Native();
		replacementNative_.Reset();
		provider_ = replacementProvider_; recreateXeFG_ = providerSwitchPending_ = false;
#if defined(TRP_DLSSG_PASCAL)
        if (PascalSwitchSupport()) {
            nativePascalPresenter_ = provider_ == FrameGenerationProvider::NVIDIA && !nativePresenterFallback_;
            nativePascalFrame_ = replacementFrame_ + 1;
            nativePascalPrepared_ = nativePascalLayers_ = nativePascalGenerated_ = false;
            nativePascalRelease_ = {};
            nativePascalPresent_.Reset();
            if (NativePascalPresenter()) { wrapper.gameIndex_ = wrapper.inner3_ ? wrapper.inner3_->GetCurrentBackBufferIndex() : 0; }
            xefgSettle_.Reset();xefgModelBeat_.Reset();xefgBeatPaced_=false;
            xefgPreviousHostUs_=xefgPreviousInnerUs_=0;xefgReuseMs_.clear();xefgSleepMs_.clear();
            lastHostFrame_={};steadyPacing_.Reset();steadyLast_={};steadyOutputs_=0;steadyRenderedFPS_.store(0);
            DlssgPascal::NativeSceneChanged();
        }
#endif
		if (nativePresenterFallback_) { RequestProvider(provider_); }
		anr_.ResetSessionTracking();
		presenterPresents_ = 0; presenterReplaced_ = true;
		ResetPresentationFeedback();
		transitionWarmupPresents_.store(TransitionWarmupPresents);
		neuralHistory_.Invalidate();
		hdrColorSpaceApplied_ = false; ApplyNativeColorSpace();
		nvidiaNeedsPresent_ = !startupTransport_ && !NativePascalPresenter() && !nativePresenterFallback_ && provider_ == FrameGenerationProvider::NVIDIA;
		providerStatus_ = nativePresenterFallback_ ? "Native presentation restored; frame generation unavailable until restart" :
			provider_ == FrameGenerationProvider::ANR ? anr_.Status() :
			std::format("{} presenter; latency owner={}", ProviderName(provider_), provider_ == FrameGenerationProvider::XeFG ? "XeLL" : "Reflex");
        if (NativePascalPresenter()) providerStatus_ = "Experimental GTX 10 DLSS-G; latency/Reflex unmeasured";
		if (nvidiaNeedsPresent_) { providerStatus_ = "NVIDIA replacement waiting for first Present; Reflex suspended"; }
		logger::info("[FrameGeneration] provider change complete {}; shared DLSS/NR resources retained", providerStatus_);
		return true;
	}
	ID3D12PipelineLibrary* Backend::IntelPipelines(PipelineCache& cache, const char* name, HMODULE runtime)
	{
		if (!cache.Opened()) {
			cache.Open(device12_.Get(), PipelineCacheFile(name, adapterVendor_, adapterDevice_, adapterDriver_, runtime));
			logger::info("[PipelineCache] {} {}", name, cache.Status());
		}
		return cache.Library();
	}
	const char* Backend::XeFGVSyncCadenceUnavailable() const
    {
        if (provider_ != FrameGenerationProvider::XeFG) return "Select Intel XeFG.";
        if (!xefg_.TensorInUse()) return "Enable the XeFG tensor helper and Apply.";
        if (!xefg_.VSyncCadenceSupported()) return "This XeFG helper is too old for even pacing. Reinstall Universal.";
        const auto flags = xefg_.PacingStats().flags;
        if (!(flags & XeFGPacing::Registered) || (flags & XeFGPacing::Unsafe)) return "XeFG pacing helper is not ready.";
        if (xefg_.Snapshot().generatedFrames != 2 && xefg_.Snapshot().generatedFrames != 3) return "Select XeFG x3 or x4.";
        if (flags & XeFGPacing::Metered) return "NVIDIA flip metering is active.";
        if (!VSyncState().submission.sync) return "VSync is off; the helper already paces without VSync.";
        return nullptr;
    }
    const char* Backend::XeFGModelBeatUnavailable() const
	{
		if (provider_ != FrameGenerationProvider::XeFG) return "Select Intel XeFG.";
		if (!ready_ || !enabled_) return "Enable frame generation.";
		if (xefg_.TensorInUse()) return "Requires plain XeFG; turn off the tensor model and Apply.";
		if (xefg_.Snapshot().generatedFrames != 1) return "This experiment is for XeFG x2 only.";
		if (XeFGGpuInputWait()) return "Turn off Input reuse: GPU fence wait for this experiment.";
		if (static_cast<FrameLimitMode>(frameLimit_.load(std::memory_order_relaxed)) != FrameLimitMode::Off)
			return "Set Frame limit to Off for this experiment.";
#if !defined(TRP_NO_NEURAL_RENDERING)
		const auto options = NeuralConfiguration();
		if (!options.enabled) return "Enable Neural Rendering and Apply.";
		if (NeuralRendering::EffectiveModelRate(options.reconstruction.modelRate) != NeuralRendering::ModelRate::EveryOtherFrame)
			return "Select Model rate: Every other frame and Apply.";
		if (options.compare.freeze) return "Turn off Freeze frame.";
		{ std::scoped_lock lock(neuralMutex_);
			if (!neuralSnapshot_.active) return "Requires NR running in the world.";
		}
		return nullptr;
#else
		return "Neural Rendering is unavailable in this build.";
#endif
	}
	void Backend::ObservePresentTiming(double a_prepareMs, double a_presentMs, double a_finishMs, double hostStartUs, double innerStartUs)
	{
		++presenterPresents_;
		if (!NativePascalPresenter() && provider_ == FrameGenerationProvider::XeFG && !xefg_.TensorInUse() && !presenterReplaced_) {
			// Correlate actual model activity with this host frame; never infer it
			// from frame parity or the (delayed) telemetry query results. Bound log
			// work to 48 consecutive frames per 600, also with the experiment off.
			const double interval = xefgPreviousHostUs_ ? (hostStartUs - xefgPreviousHostUs_) / 1000 : 0;
			const double innerInterval = xefgPreviousInnerUs_ ? (innerStartUs - xefgPreviousInnerUs_) / 1000 : 0;
			xefgPreviousHostUs_ = hostStartUs; xefgPreviousInnerUs_ = innerStartUs;
			if (!xefgFrameAlternate_ || xefgTraceRequested_ != XeFGModelBeatRequested()) xefgTraceFrames_ = 0;
			xefgTraceRequested_ = XeFGModelBeatRequested();
			if (xefgFrameAlternate_ && xefgTraceFrames_++ % 600 < 48) {
				const auto& s = xefg_.Snapshot();
				const auto vsync = VSyncState();
				logger::info("[XeFG beat] epoch={} frame={} model={} hostDtMs={:.3f} innerDtMs={:.3f} innerPresentMs={:.3f} reuse={} reuseCpuMs={:.3f} "
					"submitUs={} holdMs={:.3f} targetMs={:.3f} phaseSkewMs={:.3f} pairSamples={} requested={} paced={} xellSleepMs={:.3f} outputs={} "
					"vsync={} incomingSync={} submittedSync={} flags=0x{:X} batchStart=unavailable outputSpacing=unavailable",
					s.epoch, xefgFrameId_, ModelActivityName(xefgFrameModel_), interval, innerInterval, a_presentMs,
					XeFGGpuInputWait() ? "gpu-fence" : "cpu-drain", xefgFrameReuseMs_,
					std::chrono::duration_cast<std::chrono::microseconds>(xefgSubmitTime_.time_since_epoch()).count(),
					xefgBeatHoldMs_, xefgModelBeat_.TargetUs() / 1000, xefgModelBeat_.PhaseDifferenceUs() / 1000,
					xefgModelBeat_.PairSamples(), XeFGModelBeatRequested(), xefgBeatPaced_, s.sleepMs,
					s.framesPresented, VSyncName(vsync.submission.mode), vsync.submission.incomingSync,
					vsync.submission.sync, vsync.submission.flags);
			}
		} else { xefgPreviousHostUs_ = xefgPreviousInnerUs_ = 0; xefgTraceFrames_ = 0; }
		// Intel stores pipelines as it first uses them; persist what has grown.
		if (presenterPresents_ % 600 == 0) {
			for (auto* cache : {&xefgPipelines_, &xefgTensorPipelines_, &xessPipelines_}) {
				const auto before = cache->Status();
				cache->SaveIfGrown();
				if (cache->Status() != before) {
					logger::info("[PipelineCache] {} {}", cache == &xefgPipelines_ ? "xefg" : cache == &xefgTensorPipelines_ ? "xefg-tensor" : "xess",
						cache->Status());
				}
			}
		}
		const bool replaced = std::exchange(presenterReplaced_, false);
		const double total = a_prepareMs + a_presentMs + a_finishMs;
		const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
			std::chrono::steady_clock::now().time_since_epoch()).count();
		if (!slowPresent_.Admit(total, now)) { return; }
		const bool intel = provider_ == FrameGenerationProvider::XeFG;
		const auto& state = xefg_.Snapshot();
		logger::warn("[Present] slow host Present total={:.1f} ms prepare={:.1f} present={:.1f} finish={:.1f} provider={} "
			"presenterEpoch={} presentsSinceCreation={} presenterReplaced={} generation={} multiplier=x{} xellSleepMs={:.1f} "
			"suppressedSinceLast={}",
			total, a_prepareMs, a_presentMs, a_finishMs, ProviderName(provider_),
			intel ? state.epoch : session_.Snapshot().presentationEpoch, presenterPresents_, replaced,
			GenerationActive(), EffectiveMultiplier(), intel ? state.sleepMs : 0.0f, slowPresent_.TakeSuppressed());
	}
    unsigned Backend::PascalMaximumGeneratedFrames(const char*& reason) const
    {
        reason = nullptr;
#if defined(TRP_DLSSG_PASCAL)
        if (PascalSwitchSupport())
            return DlssgPascal::NativeGeneratedCount(3, hdrNative_ ? 0u : unsigned(presenterDesc_.BufferDesc.Format), &reason);
#endif
        return 1;
    }

    const char* Backend::PascalSwitchLocked() const
    {
        if (PascalSwitchSupport() && (startupTransport_ || nativePresenterFallback_ || FAILED(fault_)))
            return "Presenter replacement unavailable until restart.";
        return nullptr;
    }

    const char* Backend::PascalXeFGUnavailable() const
    {
        if (!PascalSwitchSupport() || provider_ == FrameGenerationProvider::XeFG) return nullptr;
        if (const auto* reason = PascalSwitchLocked()) return reason;
        if (!XeFGPresenter::SupportsFormat(presenterDesc_.BufferDesc.Format) ||
            (hudless_.texture12 && !XeFGPresenter::SupportsFormat(hudless_.desc.Format)))
            return "XeFG requires compatible SDR or HDR10 inputs.";
        if (!pascalXeFGRefusal_.empty() && xefg_.ProbedTensorRequest() == XeFGTensorRequested())
            return pascalXeFGRefusal_.c_str();
        return nullptr;
    }

    const char* Backend::PascalSwitchUnavailable() const
    {
#if defined(TRP_DLSSG_PASCAL)
        if (PascalSwitchSupport()) {
            if (pascalAdmissionReason_) return pascalAdmissionReason_;
            if (const auto* locked = PascalSwitchLocked()) return locked;
            if (const auto* layers = PascalLayersUnavailable()) return layers;
            return DlssgPascal::NativeUnavailable(presenterDesc_.BufferDesc.Width,presenterDesc_.BufferDesc.Height,
                hdrNative_ || !pascalSDRColorSpace_ ? 0u : static_cast<unsigned>(presenterDesc_.BufferDesc.Format),motion_.desc.Width,motion_.desc.Height);
        }
#elif !defined(TRP_NO_NEURAL_RENDERING)
        if (PascalDisplayAdapter(neuralCapability_.nvidia, neuralCapability_.architecture, adapterDevice_))
            return "GTX 10 DLSS-G requires the Universal edition.";
#endif
        return nullptr;
    }
	bool Backend::NvidiaSwitchBlocked() const
	{
        if (PascalSwitchSupport()) return false; // Direct NGX owner never enters Streamline.
		bool nrInitialized = false;
#if !defined(TRP_NO_NEURAL_RENDERING)
		nrInitialized = NeuralRendering::PublicNGXInitializedInProcess();
#endif
		return NvidiaSwitchNeedsRestart(nvidiaInitialized_, nrInitialized, Reflex2::LatewarpPass::PublicNgxInitialized());
	}

	void Backend::ConfigureReflex2(const Reflex2::Settings& a_settings)
	{
		const auto sanitized = Reflex2::SanitizeSettings(a_settings);
		bool pathChanged = false;
		{
			std::scoped_lock lock(reflex2Mutex_);
			pathChanged = reflex2Settings_.runtimePath != sanitized.runtimePath;
			reflex2Settings_ = sanitized;
			if (pathChanged) { reflex2ProbeDone_ = false; }
		}
#if !defined(TRP_NO_NEURAL_RENDERING)
		NeuralObjects::ConfigureWarp(
			sanitized.enabled && sanitized.noWarpDistance > 0.0f,
			sanitized.enabled && sanitized.allowThirdPerson);
#endif
		if (!sanitized.enabled) {
			Reflex2::RawMouseInput::Get().SetArmed(false);
			Reflex2::PostFgPresentHook::Get().Pause();
		}
	}

	Reflex2::Settings Backend::Reflex2Configuration() const
	{
		std::scoped_lock lock(reflex2Mutex_);
		return reflex2Settings_;
	}

	Reflex2::Telemetry Backend::Reflex2State()
	{
		// Discover an optional DLL on the first menu query or active frame.
		bool needProbe;
		{
			std::scoped_lock lock(reflex2Mutex_);
			needProbe = !reflex2ProbeDone_;
		}
		if (needProbe) { RefreshReflex2Probe(); }
		const auto postFg = Reflex2::PostFgPresentHook::Get().Telemetry();
		const auto rawCounts = Reflex2::RawMouseInput::Get().Snapshot();
		std::scoped_lock lock(reflex2Mutex_);
		auto t = reflex2Telemetry_;
		const auto cal = reflex2Calibrator_.State();
		t.calibratedX = cal.calibratedX;
		t.calibratedY = cal.calibratedY;
		t.degPerCountX = cal.radPerCountX * Reflex2::kRadToDeg;
		t.degPerCountY = cal.radPerCountY * Reflex2::kRadToDeg;
		t.r2X = cal.r2X;
		t.r2Y = cal.r2Y;
		t.lagX = cal.lagX;
		t.lagY = cal.lagY;
		t.samplesX = cal.samplesX;
		t.samplesY = cal.samplesY;
		t.rawInputActive = Reflex2::RawMouseInput::Get().Active();
		t.rawPackets = rawCounts.rawPackets;
		t.gamePolls = rawCounts.gamePolls;
		t.fgWarpedFrames = postFg.warpedPresents;
		t.fgSkippedFrames = postFg.skippedPresents;
		if (postFg.activeLastPresent && t.enabled) {
			t.activeLastFrame = true;
			t.activeBackend = postFg.activeBackend;
			t.nvidiaRuntimeReady = t.nvidiaRuntimeReady || postFg.nvidiaRuntimeReady;
			if (!postFg.status.empty()) { t.status = postFg.status + " (post-FG)"; }
			t.lastYawDegrees = postFg.lastYawDegrees;
			t.lastPitchDegrees = postFg.lastPitchDegrees;
			t.lastLateRawX = postFg.lastLateRawX;
			t.lastLateRawY = postFg.lastLateRawY;
		}
		return t;
	}

	void Backend::ResetReflex2Calibration()
	{
		std::scoped_lock lock(reflex2Mutex_);
		reflex2Calibrator_.Reset();
		logger::info("[Reflex2] mouse sensitivity calibration reset");
	}

	void Backend::RefreshReflex2Probe()
	{
		std::filesystem::path configured;
		Reflex2::StreamlineDiscovery discovery;
		{
			std::scoped_lock lock(reflex2Mutex_);
			configured = PluginPaths::FromUtf8(reflex2Settings_.runtimePath);
			discovery = reflex2Discovery_;
		}
		Reflex2::RuntimeProbeResult probe;
		if (NvidiaAdapter()) {
			probe = Reflex2::ProbeRuntime(configured, PluginPaths::Directory(), directory_);
			discovery.Check(probe, directory_);
		} else {
			probe.rejectionReason = "NVIDIA Reflex 2 requires an NVIDIA GPU.";
		}
		const auto logDir = PluginPaths::Directory() / L"TheosRenderPipeline" / L"Logs";
		{
			std::scoped_lock lock(reflex2Mutex_);
			reflex2Probe_ = probe;
			reflex2ProbeDone_ = true;
			reflex2Telemetry_.nvidiaRuntimeFound = probe.Available();
			reflex2Telemetry_.nvidiaRestartRequired = probe.restartRequired;
			reflex2Telemetry_.runtimeSummary = probe.Available() ? probe.summary : probe.rejectionReason;
		}
		if (reflex2Pass_) {
			reflex2Pass_->ConfigureRuntime(probe, logDir);
		}
		Reflex2::PostFgPresentHook::Get().ConfigureRuntime(probe, logDir);
		logger::info("[Reflex2] runtime probe available={} summary={}",
			probe.Available(), probe.Available() ? probe.summary : probe.rejectionReason);
	}

	void Backend::RecordReflex2Warp(ID3D12GraphicsCommandList* list, ID3D12Resource* destination, ID3D12Resource* composed,
		bool prepared, bool generationAllowed, bool transitionBlocked, bool windowFocused,
		bool rendererHDR, bool hdrLayersComposed, Reflex2MatrixUpdate& outMatrixUpdate,
		int& outPostFgSnapshotSlot)
	{
		outMatrixUpdate = {};
		outPostFgSnapshotSlot = -1;
		const auto settings = Reflex2Configuration();
		auto& rawInput = Reflex2::RawMouseInput::Get();
		auto& postFg = Reflex2::PostFgPresentHook::Get();
		if (!settings.enabled) {
			rawInput.SetArmed(false);
			postFg.Pause();
			std::scoped_lock lock(reflex2Mutex_);
			reflex2Telemetry_.enabled = false;
			reflex2Telemetry_.activeLastFrame = false;
			reflex2Telemetry_.requestedBackend = settings.backend;
			reflex2Telemetry_.status = "Off";
			return;
		}

		bool needProbe = false;
		Reflex2::RuntimeProbeResult probeCopy;
		{
			std::scoped_lock lock(reflex2Mutex_);
			needProbe = !reflex2ProbeDone_;
			probeCopy = reflex2Probe_;
		}
		if (needProbe) {
			RefreshReflex2Probe();
			std::scoped_lock lock(reflex2Mutex_);
			probeCopy = reflex2Probe_;
		}

		Reflex2::EnsureRawInputObserverInstalled();
		rawInput.Start(window_);
		const bool overlayVisible = OverlayUI::GetSingleton()->IsVisible();
		auto* uiMgr = RE::UI::GetSingleton();
		auto* playerCam = RE::PlayerCamera::GetSingleton();
		auto* controlMap = RE::ControlMap::GetSingleton();
		const bool gamePaused = uiMgr && (uiMgr->GameIsPaused() ||
			uiMgr->IsMenuOpen(RE::MainMenu::MENU_NAME) || uiMgr->IsMenuOpen(RE::LoadingMenu::MENU_NAME));
		const bool lookingEnabled = !controlMap || controlMap->IsLookingControlsEnabled();
		const bool inFirstPerson = playerCam && playerCam->IsInFirstPerson();
		const bool dialogue = DialogueOpen();
		rawInput.SetArmed(reflex2FramePrepared_ && !dialogue && windowFocused && !overlayVisible &&
			!transitionBlocked && !gamePaused && lookingEnabled);

		auto logStatusIfChanged = [&](const std::string& statusText) {
			if (statusText != reflex2LastLoggedStatus_) {
				reflex2LastLoggedStatus_ = statusText;
				logger::info("[Reflex2] status: {}", statusText);
			}
			if (++reflex2LogCounter_ % 600 == 0) {
				const auto st = Reflex2State();
				const auto pf = postFg.Telemetry();
				logger::info("[Reflex2] stats warped={} fgWarped={} fgSkip={}(lock={} noSnap={} busy={} fail={}) skipped={} rawPkts={} polls={} "
					"calX={:.4f}(r2={:.2f},lag={},n={}) calY={:.4f}(r2={:.2f},lag={},n={}) last=({:+.2f},{:+.2f}) hudCopies={} status={}",
					st.warpedFrames, st.fgWarpedFrames, pf.skippedPresents, pf.skipLock, pf.skipNoSnapshot, pf.skipSlotBusy, pf.skipPassFailed,
					st.skippedFrames, st.rawPackets, st.gamePolls,
					st.degPerCountX, st.r2X, st.lagX, st.samplesX,
					st.degPerCountY, st.r2Y, st.lagY, st.samplesY,
					st.lastYawDegrees, st.lastPitchDegrees, postFg.AllocatedHudSnapshots(), st.status);
			}
		};

		auto recordSkip = [&](const char* reason, bool pausePostFg = true) {
			if (pausePostFg) { postFg.Pause(); }
			std::string reasonStr(reason ? reason : "Skipped");
			{
				std::scoped_lock lock(reflex2Mutex_);
				reflex2Telemetry_.enabled = true;
				reflex2Telemetry_.activeLastFrame = false;
				reflex2Telemetry_.requestedBackend = settings.backend;
				reflex2Telemetry_.nvidiaRuntimeFound = probeCopy.Available();
				reflex2Telemetry_.nvidiaRuntimeReady = (reflex2Pass_ && reflex2Pass_->NvidiaReady()) || postFg.Telemetry().nvidiaRuntimeReady;
				reflex2Telemetry_.runtimeSummary = probeCopy.Available() ? probeCopy.summary : probeCopy.rejectionReason;
				reflex2Telemetry_.status = reasonStr;
				++reflex2Telemetry_.skippedFrames;
			}
			logStatusIfChanged(reasonStr);
		};

		if (dialogue) {
			recordSkip("Paused during dialogue");
			return;
		}
		if (settings.backend == Reflex2::BackendMode::NvidiaLatewarp && !probeCopy.CanInitialize()) {
			recordSkip(probeCopy.restartRequired ? "Restart required" : "NVIDIA Reflex 2 unavailable");
			return;
		}
		if (!prepared || !reflex2FramePrepared_ || transitionBlocked || !windowFocused || gamePaused) {
			recordSkip("Waiting for active gameplay frame");
			return;
		}
		const bool hasTestOffset = std::abs(settings.testYawDegrees) > 1e-4f || std::abs(settings.testPitchDegrees) > 1e-4f;
		if (!hasTestOffset && !lookingEnabled) {
			recordSkip("Paused while menu or cursor controls are active");
			return;
		}
		if (!hasTestOffset && !settings.allowThirdPerson && !inFirstPerson) {
			recordSkip("Paused in 3rd person (enable 3rd person on Frame generation page)");
			return;
		}

		const bool hdr10Layers = rendererHDR && hdrOutputPass_ != nullptr && hdrLayersComposed;
		ID3D12Resource* warpHudless = hdr10Layers ? hdrOutputPass_->HudlessTarget() : hudless_.texture12.Get();
		ID3D12Resource* warpUI = (uiSource_ != nullptr) ?
			(hdr10Layers ? hdrOutputPass_->UITarget() : ui_.texture12.Get()) : nullptr;
		ID3D12Resource* warpDepth = depth_.texture12.Get();
		// CS supplies the finished frame and a matching scene without menus, not a
		// separate HUD. Keep the pair local to Frame Warp, out of provider UI tags.
		const bool compositedUI = !warpUI && CommunityShaders::Active();
		if (compositedUI) {
			if (!reflex2HudlessCurrent_ || !Reflex2::LatewarpPass::CanCompareUI(composed, warpHudless, destination)) {
				recordSkip("Waiting for matching Community Shaders HUD and scene");
				return;
			}
			warpUI = composed;
		}

		// When frame generation is active, never warp BeforePresent's input (that would corrupt
		// DLSS-G/XeFG/ANR optical flow). Instead stage private snapshot copies for the post-FG
		// native swapchain Present hook so every generated and real frame warps right before flip.
		if (generationAllowed) {
			if (!settings.allowWithFrameGen) {
				recordSkip("Paused while frame generation is active (AllowWithFrameGen=false)");
				return;
			}
			if (!postFg.Attached() && (!reflex2Chain_ || !reflex2Queue_ ||
				!postFg.SetEnabled(true, device12_.Get(), reflex2Chain_, reflex2Queue_.Get()))) {
				// A failed attachment must leave the original presenter usable.
				reflex2Chain_ = nullptr;
				recordSkip("Post-FG hook unavailable on this presenter");
				return;
			}
			if (!warpDepth) {
				recordSkip("Waiting for depth guide");
				return;
			}
			Reflex2::PostFgFrameParams fgParams{};
			fgParams.settings = settings;
			{
				std::scoped_lock lock(reflex2Mutex_);
				fgParams.calibration = reflex2Calibrator_.State();
			}
			fgParams.curCamera = frameConstants_;
			fgParams.prevCamera = reflex2FramePrevCamera_;
			fgParams.prevCameraValid = reflex2FramePrevCameraValid_;
			fgParams.prevOrbitArm = reflex2FramePrevOrbitArm_;
			fgParams.curOrbitArm = reflex2FrameCurOrbitArm_;
			fgParams.prevPolledX = reflex2FramePrevPolledX_;
			fgParams.prevPolledY = reflex2FramePrevPolledY_;
			fgParams.prevPolledQpcX = reflex2FramePrevPolledQpcX_;
			fgParams.prevPolledQpcY = reflex2FramePrevPolledQpcY_;
			fgParams.prevPolledValidX = reflex2FramePrevPolledValidX_;
			fgParams.prevPolledValidY = reflex2FramePrevPolledValidY_;
			fgParams.polledX = reflex2FramePolledX_;
			fgParams.polledY = reflex2FramePolledY_;
			fgParams.polledQpcX = reflex2FramePolledQpcX_;
			fgParams.polledQpcY = reflex2FramePolledQpcY_;
			fgParams.captureQpc = reflex2FrameCaptureQpc_;
			fgParams.expectedMultiplier = (std::max)(1u, EffectiveMultiplier());
			fgParams.source = FrameIndex() + 1;
			fgParams.tagged = UsesANR() && anr_.Active();
			fgParams.allowBurstMode = (provider_ == FrameGenerationProvider::NVIDIA && !NativePascalPresenter());
			fgParams.flipMeteringActive = (provider_ == FrameGenerationProvider::XeFG)
				? (XeFGFlipMetering() && (xefg_.PacingStats().flags & XeFGPacing::Metered) != 0)
				: (provider_ == FrameGenerationProvider::NVIDIA && !NativePascalPresenter());
			fgParams.inFirstPerson = inFirstPerson;
			fgParams.overlayVisible = overlayVisible || !lookingEnabled;
			fgParams.depthInverted = frameConstants_.depthInverted == sl::eTrue;
			fgParams.depth = warpDepth;
			fgParams.ui = warpUI;
			fgParams.compositedUI = compositedUI;
			fgParams.clean = (hdr10Layers || reflex2HudlessCurrent_) ? warpHudless : nullptr;
			fgParams.objects = ((inFirstPerson || settings.allowThirdPerson) && reflex2ObjectsCurrent_)
				? warpObjectMask_.texture12.Get() : nullptr;

			outPostFgSnapshotSlot = postFg.RecordFrameSnapshot(device12_.Get(), list, fgParams);
			if (outPostFgSnapshotSlot < 0) {
				recordSkip("Post-FG snapshot busy", false);
				return;
			}
			const auto fgTel = postFg.Telemetry();
			const std::string statusStr = fgTel.activeLastPresent && !fgTel.status.empty()
				? (fgTel.status + " (post-FG)")
				: "Armed (post-FG)";
			{
				std::scoped_lock lock(reflex2Mutex_);
				reflex2Telemetry_.enabled = true;
				reflex2Telemetry_.activeLastFrame = fgTel.activeLastPresent;
				reflex2Telemetry_.requestedBackend = settings.backend;
				reflex2Telemetry_.activeBackend = fgTel.activeBackend;
				reflex2Telemetry_.nvidiaRuntimeFound = probeCopy.Available();
				reflex2Telemetry_.nvidiaRuntimeReady = fgTel.nvidiaRuntimeReady;
				reflex2Telemetry_.runtimeSummary = probeCopy.Available() ? probeCopy.summary : probeCopy.rejectionReason;
				reflex2Telemetry_.status = statusStr;
			}
			logStatusIfChanged(statusStr);
			return;
		}

		// Frame generation is off: warp natively in BeforePresent.
		postFg.Pause();
		if ((!hdr10Layers && !reflex2HudlessCurrent_) || !warpHudless || !warpDepth || !destination) {
			recordSkip("Waiting for HUD-less color and depth guides", false);
			return;
		}
		const auto dstDesc = destination->GetDesc();
		const auto hudDesc = warpHudless->GetDesc();
		if (hudDesc.Width != dstDesc.Width || hudDesc.Height != dstDesc.Height) {
			recordSkip("HUD-less extent does not match swapchain", false);
			return;
		}
		if (warpUI) {
			const auto uiDesc = warpUI->GetDesc();
			if (uiDesc.Width != dstDesc.Width || uiDesc.Height != dstDesc.Height) { warpUI = nullptr; }
		}

		const auto counts = rawInput.Snapshot();
		double sampleX = static_cast<double>(counts.totalX);
		double sampleY = static_cast<double>(counts.totalY);
		const int activeLeadMs = inFirstPerson ? settings.maxLeadMs : settings.thirdPersonLeadMs;
		if (settings.inputDelayMs > 0 || activeLeadMs > 0) {
			LARGE_INTEGER nowQpc{}, freq{};
			::QueryPerformanceCounter(&nowQpc);
			::QueryPerformanceFrequency(&freq);
			if (freq.QuadPart > 0) {
				const std::int64_t backQpc = (freq.QuadPart * static_cast<std::int64_t>(settings.inputDelayMs)) / 1000;
				const std::int64_t baseTarget = nowQpc.QuadPart - backQpc;
				std::int64_t targetQpcX = (activeLeadMs > 0 && reflex2FramePolledQpcX_ > 0)
					? Reflex2::ClampLeadQpc(baseTarget, reflex2FramePolledQpcX_, activeLeadMs, freq.QuadPart)
					: baseTarget;
				std::int64_t targetQpcY = (activeLeadMs > 0 && reflex2FramePolledQpcY_ > 0)
					? Reflex2::ClampLeadQpc(baseTarget, reflex2FramePolledQpcY_, activeLeadMs, freq.QuadPart)
					: baseTarget;
				if (targetQpcX < nowQpc.QuadPart) {
					double ignoredY = 0.0;
					rawInput.SampleAtQpcInterp(targetQpcX, reflex2FramePolledQpcX_, sampleX, ignoredY);
				}
				if (targetQpcY < nowQpc.QuadPart) {
					double ignoredX = 0.0;
					rawInput.SampleAtQpcInterp(targetQpcY, reflex2FramePolledQpcY_, ignoredX, sampleY);
				}
			}
		}
		const bool suppressMouse = overlayVisible || !lookingEnabled;
		const double lateDxD = suppressMouse ? 0.0 : (sampleX - static_cast<double>(reflex2FramePolledX_));
		const double lateDyD = suppressMouse ? 0.0 : (sampleY - static_cast<double>(reflex2FramePolledY_));
		const std::int64_t lateDx = static_cast<std::int64_t>(std::llround(lateDxD));
		const std::int64_t lateDy = static_cast<std::int64_t>(std::llround(lateDyD));
		float yawRad = 0.0f;
		float pitchRad = 0.0f;
		bool calibrated = false;
		{
			std::scoped_lock lock(reflex2Mutex_);
			calibrated = reflex2Calibrator_.Predict(lateDxD, lateDyD,
				settings.strength, settings.maxWarpDegrees, yawRad, pitchRad);
		}
		yawRad += settings.testYawDegrees * Reflex2::kDegToRad;
		pitchRad += settings.testPitchDegrees * Reflex2::kDegToRad;
		if (std::abs(yawRad) < 0.0002f && std::abs(pitchRad) < 0.0002f) {
			const std::string statusStr = (!calibrated && !hasTestOffset)
				? "Calibrating mouse — look around briefly"
				: "Armed (idle)";
			{
				std::scoped_lock lock(reflex2Mutex_);
				reflex2Telemetry_.enabled = true;
				reflex2Telemetry_.activeLastFrame = false;
				reflex2Telemetry_.requestedBackend = settings.backend;
				reflex2Telemetry_.nvidiaRuntimeFound = probeCopy.Available();
				reflex2Telemetry_.nvidiaRuntimeReady = reflex2Pass_ && reflex2Pass_->NvidiaReady();
				reflex2Telemetry_.runtimeSummary = probeCopy.Available() ? probeCopy.summary : probeCopy.rejectionReason;
				reflex2Telemetry_.status = statusStr;
				reflex2Telemetry_.lastYawDegrees = 0.0f;
				reflex2Telemetry_.lastPitchDegrees = 0.0f;
				reflex2Telemetry_.lastLateRawX = lateDx;
				reflex2Telemetry_.lastLateRawY = lateDy;
			}
			logStatusIfChanged(statusStr);
			return;
		}

		const auto renderedCam = Reflex2::ReconstructCameraRelativeMatrices(frameConstants_);
		const auto targetCam = Reflex2::BuildRotatedCamera(frameConstants_, yawRad, pitchRad, reflex2FrameCurOrbitArm_);
		if (!renderedCam.valid || !targetCam.valid) {
			recordSkip("Invalid camera constants", false);
			return;
		}

		if (!reflex2Pass_) {
			reflex2Pass_ = std::make_unique<Reflex2::LatewarpPass>();
			reflex2Pass_->ConfigureRuntime(probeCopy, PluginPaths::Directory() / L"TheosRenderPipeline" / L"Logs");
		}

		Reflex2::WarpInputs inputs{};
		inputs.hudless = warpHudless;
		inputs.depth = warpDepth;
		inputs.objects = ((inFirstPerson || settings.allowThirdPerson) && reflex2ObjectsCurrent_)
			? warpObjectMask_.texture12.Get() : nullptr;
		inputs.objectMaskGroup = inFirstPerson ? 1u : 2u;
		inputs.ui = warpUI;
		inputs.uiReference = compositedUI ? warpHudless : nullptr;
		inputs.destination = destination;
		inputs.depthInverted = renderedCam.depthInverted;
		inputs.premultipliedUI = true;
		inputs.useMatrixBuffer = settings.useMatrixBuffer;
		inputs.edgeBlend = settings.edgeBlend;
		inputs.fillEdgesAndHoles = settings.fillEdgesAndHoles;
		inputs.debugView = settings.debugView;
		inputs.noWarpDistance = inFirstPerson ? settings.noWarpDistance : 0.0f;
		inputs.maskMarginPx = settings.maskMarginPx;
		inputs.renderedCamera = frameConstants_;
		if (settings.fillEdgesAndHoles && warpHudless && warpDepth) {
			inputs.bgSourceColor = warpHudless;
			inputs.bgSourceDepth = warpDepth;
			inputs.bgSourceCamera = frameConstants_;
			inputs.bgSourceSeq = FrameIndex() + 1;
			inputs.hasBgSource = true;
		}
		inputs.renderedWorldToView = renderedCam.worldToView;
		inputs.renderedViewToClip = renderedCam.viewToClip;
		inputs.targetWorldToView = targetCam.worldToView;
		inputs.targetViewToClip = targetCam.viewToClip;

		const auto slot = interop_.CurrentSlot(Work::SwapChain);
		Reflex2::BackendMode usedBackend = Reflex2::BackendMode::BuiltinShader;
		std::string passStatus;
		const HRESULT hr = reflex2Pass_->Record(device12_.Get(), list, slot, settings.backend, inputs, &usedBackend, &passStatus);
		if (hr == S_OK) {
			if (settings.useMatrixBuffer && usedBackend == Reflex2::BackendMode::NvidiaLatewarp) {
				outMatrixUpdate.active = true;
				outMatrixUpdate.slot = slot;
				outMatrixUpdate.settings = settings;
				outMatrixUpdate.renderedWorldToView = renderedCam.worldToView;
				outMatrixUpdate.renderedViewToClip = renderedCam.viewToClip;
			}
			if (!reflex2LoggedActive_) {
				reflex2LoggedActive_ = true;
				logger::info("[Reflex2] Frame Warp active: backend={} {}x{} depth={}x{} ui={} compositedUI={} depthInverted={} matrixBuffer={} maskDist={:.0f}",
					Reflex2::BackendModeName(usedBackend),
					static_cast<UINT>(dstDesc.Width), dstDesc.Height,
					static_cast<UINT>(warpDepth->GetDesc().Width), warpDepth->GetDesc().Height,
					warpUI != nullptr, compositedUI, renderedCam.depthInverted, settings.useMatrixBuffer, inputs.noWarpDistance);
			}
			const std::string statusStr = passStatus.empty() ? "Active" : passStatus;
			{
				std::scoped_lock lock(reflex2Mutex_);
				reflex2Telemetry_.enabled = true;
				reflex2Telemetry_.activeLastFrame = true;
				reflex2Telemetry_.requestedBackend = settings.backend;
				reflex2Telemetry_.activeBackend = usedBackend;
				reflex2Telemetry_.nvidiaRuntimeFound = probeCopy.Available();
				reflex2Telemetry_.nvidiaRuntimeReady = reflex2Pass_->NvidiaReady();
				reflex2Telemetry_.runtimeSummary = probeCopy.Available() ? probeCopy.summary : probeCopy.rejectionReason;
				reflex2Telemetry_.status = statusStr;
				reflex2Telemetry_.lastYawDegrees = yawRad * Reflex2::kRadToDeg;
				reflex2Telemetry_.lastPitchDegrees = pitchRad * Reflex2::kRadToDeg;
				reflex2Telemetry_.lastLateRawX = lateDx;
				reflex2Telemetry_.lastLateRawY = lateDy;
				++reflex2Telemetry_.warpedFrames;
			}
			logStatusIfChanged(statusStr);
		} else {
			recordSkip(passStatus.empty() ? "Warp pass skipped" : passStatus.c_str(), false);
		}
	}

	void Backend::RefreshReflex2MatrixBeforeSubmit(const Reflex2MatrixUpdate& update)
	{
		if (!update.active || !reflex2Pass_) { return; }
		const bool dialogue = DialogueOpen();
		const bool overlayVisible = OverlayUI::GetSingleton()->IsVisible();
		auto* controlMap = RE::ControlMap::GetSingleton();
		const bool lookingEnabled = !controlMap || controlMap->IsLookingControlsEnabled();
		auto& rawInput = Reflex2::RawMouseInput::Get();
		const auto counts = rawInput.Snapshot();
		double sampleX = static_cast<double>(counts.totalX);
		double sampleY = static_cast<double>(counts.totalY);
		auto* playerCam = RE::PlayerCamera::GetSingleton();
		const bool inFirstPerson = playerCam && playerCam->IsInFirstPerson();
		const int activeLeadMs = inFirstPerson ? update.settings.maxLeadMs : update.settings.thirdPersonLeadMs;
		if (update.settings.inputDelayMs > 0 || activeLeadMs > 0) {
			LARGE_INTEGER nowQpc{}, freq{};
			::QueryPerformanceCounter(&nowQpc);
			::QueryPerformanceFrequency(&freq);
			if (freq.QuadPart > 0) {
				const std::int64_t backQpc = (freq.QuadPart * static_cast<std::int64_t>(update.settings.inputDelayMs)) / 1000;
				const std::int64_t baseTarget = nowQpc.QuadPart - backQpc;
				std::int64_t targetQpcX = (activeLeadMs > 0 && reflex2FramePolledQpcX_ > 0)
					? Reflex2::ClampLeadQpc(baseTarget, reflex2FramePolledQpcX_, activeLeadMs, freq.QuadPart)
					: baseTarget;
				std::int64_t targetQpcY = (activeLeadMs > 0 && reflex2FramePolledQpcY_ > 0)
					? Reflex2::ClampLeadQpc(baseTarget, reflex2FramePolledQpcY_, activeLeadMs, freq.QuadPart)
					: baseTarget;
				if (targetQpcX < nowQpc.QuadPart) {
					double ignoredY = 0.0;
					rawInput.SampleAtQpcInterp(targetQpcX, reflex2FramePolledQpcX_, sampleX, ignoredY);
				}
				if (targetQpcY < nowQpc.QuadPart) {
					double ignoredX = 0.0;
					rawInput.SampleAtQpcInterp(targetQpcY, reflex2FramePolledQpcY_, ignoredX, sampleY);
				}
			}
		}
		const bool suppressMouse = dialogue || overlayVisible || !lookingEnabled;
		const double lateDxD = suppressMouse ? 0.0 : (sampleX - static_cast<double>(reflex2FramePolledX_));
		const double lateDyD = suppressMouse ? 0.0 : (sampleY - static_cast<double>(reflex2FramePolledY_));
		const std::int64_t lateDx = static_cast<std::int64_t>(std::llround(lateDxD));
		const std::int64_t lateDy = static_cast<std::int64_t>(std::llround(lateDyD));
		float yawRad = 0.0f;
		float pitchRad = 0.0f;
		{
			std::scoped_lock lock(reflex2Mutex_);
			reflex2Calibrator_.Predict(lateDxD, lateDyD,
				update.settings.strength, update.settings.maxWarpDegrees, yawRad, pitchRad);
		}
		if (!dialogue) {
			yawRad += update.settings.testYawDegrees * Reflex2::kDegToRad;
			pitchRad += update.settings.testPitchDegrees * Reflex2::kDegToRad;
		}
		const auto targetCam = Reflex2::BuildRotatedCamera(frameConstants_, yawRad, pitchRad, reflex2FrameCurOrbitArm_);
		if (!targetCam.valid) { return; }
		if (reflex2Pass_->UpdateMatrixBufferForSlot(update.slot,
				targetCam.worldToView, targetCam.viewToClip,
				update.renderedWorldToView, update.renderedViewToClip)) {
			reflex2Pass_->UpdateShaderMatricesForSlot(update.slot,
				targetCam.worldToView, targetCam.viewToClip,
				update.renderedWorldToView, update.renderedViewToClip);
			std::scoped_lock lock(reflex2Mutex_);
			reflex2Telemetry_.lastYawDegrees = yawRad * Reflex2::kRadToDeg;
			reflex2Telemetry_.lastPitchDegrees = pitchRad * Reflex2::kRadToDeg;
			reflex2Telemetry_.lastLateRawX = lateDx;
			reflex2Telemetry_.lastLateRawY = lateDy;
		}
	}
}
