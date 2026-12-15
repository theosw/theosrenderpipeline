// Render hooks derived from PureDark's MIT-licensed Skyrim-Upscaler
// (https://github.com/PureDark/Skyrim-Upscaler).

#include "UpscalerHooks.h"
#include "WorldAttachedUIHooks.h"
#include "UpscalerTextureHook.h"
#include "UpscalerDeviceHooks.h"
#include "UpscalerSamplerHooks.h"
#include "NeuralObjectHooks.h"

#include <PCH.h>
#include "HookInstallation.h"
#include "CommunityShaderIntegration.h"

#include "DLSSBackend.h"
#include "DRS.h"
#include "RenderPipeline.h"
#include "FrameGen/SourceFrameGeneration.h"
#include "FrameGen/DeviceContextRoute.h"
#include "FrameGen/LoadingArtwork.h"
#include "EngineScreenshot.h"
#include "SaveThumbnailTAA.h"
#include "FrameGen/NativeUICopyRoute.h"
#include "FrameGen/NvidiaHost.h"
#include "FrameGen/SourceHostBoundary.h"
#include "FrameGen/StartupUIClipping.h"
#include "NativeInput.h"
#include "NativeInputThunks.h"
#include "OverlayUI.h"
#include "PerformanceTuning.h"
#include "PluginPaths.h"
#include "SkyrimRuntime.h"

#include <d3d11_1.h>
#include <dxgi1_6.h>

#include "../compatibility/ImGuiCompat/ModexMenuScope.h"
#include "D3D11ContextSlots.h"

#include <map>
#include <vector>

decltype(&GetClientRect)                      ptrGetClientRect;
decltype(&ID3D11DeviceContext::PSSetShaderResources) ptrPSSetShaderResources;
decltype(&ID3D11DeviceContext::OMSetRenderTargets) ptrOMSetRenderTargets;
decltype(&ID3D11DeviceContext::OMSetBlendState) ptrOMSetBlendState;
decltype(&ID3D11DeviceContext::RSSetViewports) ptrRSSetViewports;
decltype(&ID3D11DeviceContext::RSSetScissorRects) ptrRSSetScissorRects;
decltype(&ID3D11DeviceContext::DrawIndexed) ptrDrawIndexed;
decltype(&ID3D11DeviceContext::Draw) ptrDraw;
decltype(&ID3D11DeviceContext::CopySubresourceRegion) ptrCopySubresourceRegion;
decltype(&ID3D11DeviceContext1::ClearView) ptrClearView;

namespace
{
	struct ConsoleDiagnosticCounters
	{
		std::uint64_t generation{ 0 };
		std::uint32_t renderTargets{ 0 };
		std::uint32_t viewports{ 0 };
		std::uint32_t scissors{ 0 };
	};

	ConsoleDiagnosticCounters consoleDiagnostics;

	struct Inventory3DDiagnosticState
	{
		bool active{ false };
		bool logStateEvents{ false };
		std::uint32_t call{ 0 };
		std::uint32_t event{ 0 };
	};

	struct Inventory3DDrawIsolationState
	{
		bool active{ false };
		int mode{ 0 };
		std::uint32_t observed{ 0 };
		std::uint32_t skipped{ 0 };
	};

	thread_local Inventory3DDiagnosticState inventory3DDiagnostics;
	thread_local Inventory3DDrawIsolationState inventory3DDrawIsolation;
	thread_local bool inventory3DNativeDraw{};
	std::atomic<std::uint32_t> inventory3DDiagnosticCalls{ 0 };

	struct RenderDimensionsScopeState
	{
		std::uint32_t depth{ 0 };
		std::uint32_t savedWindowWidth{ 0 };
		std::uint32_t savedWindowHeight{ 0 };
	};

	thread_local RenderDimensionsScopeState renderDimensionsScope;
	thread_local bool nativeUIRenderSpaceViewport{ false };
	thread_local TheosRenderPipeline::StartupUIClipping sourceStartupUIClipping;

	// Skyrim's render calculations need to
	// see the reduced extent, but the real borderless HWND must remain native.
	// Keep the renderer cache reduced only while known render entry points are
	// executing. Focus/window-management code runs outside these scopes and
	// therefore cannot accidentally restore the HWND at the render size.
	class ScopedRenderDimensions
	{
	public:
		ScopedRenderDimensions()
		{
			auto* host = NvidiaHost::GetSingleton();
			auto* rendererData = RE::BSGraphics::Renderer::GetRendererDataSingleton();
			if (!host->ProxyActive() || !host->UpscalerReady() ||
				!host->RenderWidth() || !host->RenderHeight() || !rendererData) {
				return;
			}

			if (renderDimensionsScope.depth == 0) {
				renderDimensionsScope.savedWindowWidth = rendererData->renderWindows[0].windowWidth;
				renderDimensionsScope.savedWindowHeight = rendererData->renderWindows[0].windowHeight;
				rendererData->renderWindows[0].windowWidth = host->RenderWidth();
				rendererData->renderWindows[0].windowHeight = host->RenderHeight();
			}
			++renderDimensionsScope.depth;
			engaged_ = true;
		}

		~ScopedRenderDimensions()
		{
			if (!engaged_ || !renderDimensionsScope.depth) {
				return;
			}
			if (--renderDimensionsScope.depth != 0) {
				return;
			}
			if (auto* rendererData = RE::BSGraphics::Renderer::GetRendererDataSingleton()) {
				rendererData->renderWindows[0].windowWidth = renderDimensionsScope.savedWindowWidth;
				rendererData->renderWindows[0].windowHeight = renderDimensionsScope.savedWindowHeight;
			}
		}

		static bool Active()
		{
			return renderDimensionsScope.depth != 0;
		}

	private:
		bool engaged_{ false };
	};

	bool SubmitInventory3DDraw()
	{
		if (!inventory3DDrawIsolation.active) {
			return true;
		}
		const auto ordinal = ++inventory3DDrawIsolation.observed;
		const auto mode = inventory3DDrawIsolation.mode;
		const bool submit = mode >= 1 && mode <= 4 ? ordinal == static_cast<std::uint32_t>(mode) :
			mode >= 5 && mode <= 8 ? ordinal != static_cast<std::uint32_t>(mode - 4) : true;
		if (!submit) {
			++inventory3DDrawIsolation.skipped;
		}
		return submit;
	}

	bool TakeConsoleDiagnosticSlot(std::uint32_t& a_counter)
	{
		auto upscaler = RenderPipeline::GetSingleton();
		if (!upscaler->mConsoleDiagnosticsActive.load(std::memory_order_relaxed)) {
			return false;
		}
		const auto generation = upscaler->mConsoleDiagnosticGeneration.load(std::memory_order_relaxed);
		if (consoleDiagnostics.generation != generation) {
			consoleDiagnostics = {};
			consoleDiagnostics.generation = generation;
		}
		if (a_counter >= 12) {
			return false;
		}
		++a_counter;
		return true;
	}

	std::pair<UINT, UINT> GetViewSize(ID3D11View* a_view)
	{
		if (!a_view) {
			return {};
		}
		ID3D11Resource* resource = nullptr;
		a_view->GetResource(&resource);
		if (!resource) {
			return {};
		}
		ID3D11Texture2D* texture = nullptr;
		resource->QueryInterface(IID_PPV_ARGS(&texture));
		resource->Release();
		if (!texture) {
			return {};
		}
		D3D11_TEXTURE2D_DESC desc{};
		texture->GetDesc(&desc);
		texture->Release();
		return { desc.Width, desc.Height };
	}

	std::pair<UINT, UINT> GetRenderTargetSize(ID3D11RenderTargetView* a_rtv)
	{
		return GetViewSize(a_rtv);
	}

	bool ViewReferencesTexture(ID3D11View* a_view, ID3D11Texture2D* a_texture)
	{
		if (!a_view || !a_texture) {
			return false;
		}
		Microsoft::WRL::ComPtr<ID3D11Resource> resource;
		a_view->GetResource(&resource);
		Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
		return resource && SUCCEEDED(resource.As(&texture)) && texture.Get() == a_texture;
	}

	bool TakeInventory3DDiagnosticSlot()
	{
		if (!inventory3DDiagnostics.active || !inventory3DDiagnostics.logStateEvents ||
			inventory3DDiagnostics.event >= 32) {
			return false;
		}
		++inventory3DDiagnostics.event;
		return true;
	}

	void LogInventory3DState(const char* a_stage)
	{
		if (!TakeInventory3DDiagnosticSlot()) {
			return;
		}
		auto upscaler = RenderPipeline::GetSingleton();
		auto context = upscaler ? upscaler->mContext : nullptr;
		if (!context) {
			return;
		}

		Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv;
		Microsoft::WRL::ComPtr<ID3D11DepthStencilView> dsv;
		context->OMGetRenderTargets(1, rtv.GetAddressOf(), dsv.GetAddressOf());
		UINT viewportCount = 1;
		D3D11_VIEWPORT viewport{};
		context->RSGetViewports(&viewportCount, &viewport);
		UINT scissorCount = 1;
		D3D11_RECT scissor{};
		context->RSGetScissorRects(&scissorCount, &scissor);

		const auto [rtWidth, rtHeight] = GetViewSize(rtv.Get());
		const auto [depthWidth, depthHeight] = GetViewSize(dsv.Get());
		logger::info(
			"[Inventory3DProbe] call {} event {} {} target={}x{} depth={}x{} viewport=({:.1f},{:.1f} {:.1f}x{:.1f}) scissor=({},{} {}x{}) uiActive={} targetBound={}",
			inventory3DDiagnostics.call,
			inventory3DDiagnostics.event,
			a_stage,
			rtWidth,
			rtHeight,
			depthWidth,
			depthHeight,
			viewport.TopLeftX,
			viewport.TopLeftY,
			viewport.Width,
			viewport.Height,
			scissor.left,
			scissor.top,
			scissor.right - scissor.left,
			scissor.bottom - scissor.top,
			NvidiaHost::GetSingleton()->NativeUIPassActive(),
			NvidiaHost::GetSingleton()->NativeUITargetBound());
	}
}

// Render-size proxy: rendering/layout queries must tell the render-size
// story, but focus/window-management queries must retain the native HWND
// extent. Scope the override to known render entry points; the stable
// outer swapchain otherwise exposes the native presentation contract.
BOOL WINAPI hk_GetClientRect(HWND hWnd, LPRECT lpRect)
{
	auto* nvidiaHost = NvidiaHost::GetSingleton();
	if (ScopedRenderDimensions::Active() &&
		nvidiaHost->ProxyActive() && nvidiaHost->UpscalerReady() && lpRect &&
		hWnd == nvidiaHost->GameWindow()) {
		lpRect->left = 0;
		lpRect->top = 0;
		lpRect->right = static_cast<LONG>(nvidiaHost->RenderWidth());
		lpRect->bottom = static_cast<LONG>(nvidiaHost->RenderHeight());
		return TRUE;
	}

	return ptrGetClientRect(hWnd, lpRect);
}

void TheosRenderPipeline::ObserveInventoryTextureCreation(const D3D11_TEXTURE2D_DESC* pDesc)
{
	if (pDesc && inventory3DDiagnostics.active && TakeInventory3DDiagnosticSlot()) {
		logger::info(
			"[Inventory3DProbe] call {} event {} CreateTexture2D {}x{} format={} bind=0x{:X} usage={} samples={}",
			inventory3DDiagnostics.call,
			inventory3DDiagnostics.event,
			pDesc->Width,
			pDesc->Height,
			static_cast<std::uint32_t>(pDesc->Format),
			pDesc->BindFlags,
			static_cast<std::uint32_t>(pDesc->Usage),
			pDesc->SampleDesc.Count);
	}
}

// UI-at-native: while the source coordinator redirects the game UI pass, rebinds of the fake backbuffer are remapped to the
// native present source and render-space viewports are scaled up, so the
// whole pass rasterizes at display resolution.
void WINAPI hk_ID3D11DeviceContext_PSSetShaderResources(ID3D11DeviceContext* This, UINT StartSlot, UINT NumViews, ID3D11ShaderResourceView* const* views)
{
	auto* host = NvidiaHost::GetSingleton();
	host->LogSourceContextHook(2, This);
	if (host->SourceContext(This) && host->NativeUIPassActive() && !host->NativeUIInternalBind()) {
		Microsoft::WRL::ComPtr<ID3D11Resource> backgroundDepth;
		if (auto* view = host->NativeUIBackgroundDepth()) { view->GetResource(&backgroundDepth); }
		ID3D11ShaderResourceView* replacements[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT]{};
		const auto* guides = host->WorldGuides();
		const auto replaced = host->UIAttachments().SubstituteDepths(NumViews, views, replacements,
			guides ? guides->depth.Get() : nullptr, backgroundDepth.Get());
		if (replaced) {
			static unsigned logged = 0;
			if (logged < 3) {
				++logged;
				logger::info("[InventoryPreview] PS depth binding start={} count={} replaced={} background={}",
					StartSlot, NumViews, replaced, static_cast<void*>(backgroundDepth.Get()));
			}
			(This->*ptrPSSetShaderResources)(StartSlot, NumViews, replacements);
			return;
		}
	}
	(This->*ptrPSSetShaderResources)(StartSlot, NumViews, views);
}

namespace
{
	using TheosRenderPipeline::DeviceContextRoute::Forwarding;

	// The routing below runs at two interfaces of one immediate context: the one
	// the game holds and, when a third-party wrapper sits on it, the device context that
	// overlays get from the swapchain. A layer supplies the unhooked setters.
	struct GameLayer
	{
		static void OMSetRenderTargets(ID3D11DeviceContext* context, UINT count, ID3D11RenderTargetView* const* views, ID3D11DepthStencilView* depth)
		{ Forwarding forwarding; (context->*ptrOMSetRenderTargets)(count, views, depth); }
		static void OMSetBlendState(ID3D11DeviceContext* context, ID3D11BlendState* state, const FLOAT* factors, UINT mask)
		{ Forwarding forwarding; (context->*ptrOMSetBlendState)(state, factors, mask); }
		static void RSSetViewports(ID3D11DeviceContext* context, UINT count, const D3D11_VIEWPORT* viewports)
		{ Forwarding forwarding; (context->*ptrRSSetViewports)(count, viewports); }
		static void RSSetScissorRects(ID3D11DeviceContext* context, UINT count, const D3D11_RECT* rects)
		{ Forwarding forwarding; (context->*ptrRSSetScissorRects)(count, rects); }
		static bool ReducesStartupViewport(NvidiaHost*, ID3D11DeviceContext*) { return true; }
	};
	struct DeviceLayer
	{
		static void OMSetRenderTargets(ID3D11DeviceContext* context, UINT count, ID3D11RenderTargetView* const* views, ID3D11DepthStencilView* depth)
		{ Forwarding forwarding; context->OMSetRenderTargets(count, views, depth); }
		static void OMSetBlendState(ID3D11DeviceContext* context, ID3D11BlendState* state, const FLOAT* factors, UINT mask)
		{ Forwarding forwarding; context->OMSetBlendState(state, factors, mask); }
		static void RSSetViewports(ID3D11DeviceContext* context, UINT count, const D3D11_VIEWPORT* viewports)
		{ Forwarding forwarding; context->RSSetViewports(count, viewports); }
		static void RSSetScissorRects(ID3D11DeviceContext* context, UINT count, const D3D11_RECT* rects)
		{ Forwarding forwarding; context->RSSetScissorRects(count, rects); }
		// Overlays also render into their own textures here, at their own sizes.
		static bool ReducesStartupViewport(NvidiaHost* host, ID3D11DeviceContext* context)
		{
			if (!host->NativeFrame().ReduceStartupViewport(true)) { return false; }
			Microsoft::WRL::ComPtr<ID3D11RenderTargetView> first;
			context->OMGetRenderTargets(1, &first, nullptr);
			return ViewReferencesTexture(first.Get(), host->GameFacingTexture());
		}
	};
}

template<class Layer> static void RouteRenderTargets(ID3D11DeviceContext* This, UINT NumViews, ID3D11RenderTargetView* const* ppRenderTargetViews, ID3D11DepthStencilView* pDepthStencilView)
{
	auto* nvidiaHost = NvidiaHost::GetSingleton();
	nvidiaHost->LogSourceContextHook(0, This);
	if (nvidiaHost->SourceContext(This) && nvidiaHost->StartupOverlay().Active() && !nvidiaHost->NativeUIInternalBind()) {
		if (NumViews == 1 && ppRenderTargetViews && ViewReferencesTexture(ppRenderTargetViews[0], nvidiaHost->GameFacingTexture())) {
			auto* target = nvidiaHost->StartupOverlay().RTV();
			Layer::OMSetRenderTargets(This, 1, &target, nullptr);
		} else {
			Layer::OMSetRenderTargets(This, NumViews, ppRenderTargetViews, pDepthStencilView);
		}
		return;
	}
	if (inventory3DDiagnostics.active && TakeInventory3DDiagnosticSlot()) {
		const auto [width, height] = GetRenderTargetSize(
			NumViews > 0 && ppRenderTargetViews ? ppRenderTargetViews[0] : nullptr);
		const auto [depthWidth, depthHeight] = GetViewSize(pDepthStencilView);
		logger::info(
			"[Inventory3DProbe] call {} event {} OMSetRenderTargets input={}x{} depth={}x{} views={} uiActive={} targetBound={}",
			inventory3DDiagnostics.call,
			inventory3DDiagnostics.event,
			width,
			height,
			depthWidth,
			depthHeight,
			NumViews,
			NvidiaHost::GetSingleton()->NativeUIPassActive(),
			NvidiaHost::GetSingleton()->NativeUITargetBound());
	}
	if (TakeConsoleDiagnosticSlot(consoleDiagnostics.renderTargets)) {
		const auto [width, height] = GetRenderTargetSize(
			NumViews > 0 && ppRenderTargetViews ? ppRenderTargetViews[0] : nullptr);
		logger::info(
			"[ConsoleDiag] OM {} input target={}x{} views={} uiActive={} targetBound={} internal={} hasDSV={}",
			consoleDiagnostics.renderTargets,
			width,
			height,
			NumViews,
			NvidiaHost::GetSingleton()->NativeUIPassActive(),
			NvidiaHost::GetSingleton()->NativeUITargetBound(),
			NvidiaHost::GetSingleton()->NativeUIInternalBind(),
			pDepthStencilView != nullptr);
	}
	if (nvidiaHost->SourceContext(This) && nvidiaHost->NativeUIPassActive() && !nvidiaHost->NativeUIInternalBind()) {
		auto* first = NumViews && ppRenderTargetViews ? ppRenderTargetViews[0] : nullptr;
		const bool gameFacing = ViewReferencesTexture(first, nvidiaHost->GameFacingTexture());
		const bool enbUI = nvidiaHost->UIAttachments().IsENBTarget(first);
		const bool ownUI = ViewReferencesTexture(first, nvidiaHost->NativeUIRenderTexture());
		nvidiaHost->SetNativeUITargetBound(gameFacing || enbUI || ownUI);
		if (!nvidiaHost->NativeUITargetBound()) { nativeUIRenderSpaceViewport = false; }
		if (gameFacing || enbUI || ownUI) {
			ID3D11RenderTargetView* targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
			if (nvidiaHost->UIAttachments().RedirectTargets(NumViews, ppRenderTargetViews, nvidiaHost->NativeUIRenderRTV(), targets)) {
				Layer::OMSetRenderTargets(This, NumViews, targets, pDepthStencilView ? nvidiaHost->NativeUIDepthDSV() : nullptr);
				nvidiaHost->LogNativeUIState(enbUI ? "OM-enb-native" : "OM-native", false);
				return;
			}
			nvidiaHost->SetNativeUITargetBound(false);
			nativeUIRenderSpaceViewport = false;
			if (nvidiaHost->TakeNativeUITraceSlot()) { logger::warn("[NativeUIRoute] frame={} unsupported native attachment set views={}; original binding retained", nvidiaHost->PresentCount(), NumViews); }
		}
	}

	Layer::OMSetRenderTargets(This, NumViews, ppRenderTargetViews, pDepthStencilView);
}

template<class Layer> static void RouteViewports(ID3D11DeviceContext* This, UINT NumViewports, const D3D11_VIEWPORT* pViewports)
{
	auto* nvidiaHost = NvidiaHost::GetSingleton();
	// Clips belong to the one underlying context, whichever interface set them.
	const void* clipOwner = nvidiaHost;
	nvidiaHost->LogSourceContextHook(1, This);
	if (nvidiaHost->SourceContext(This) && nvidiaHost->StartupOverlay().Active() && !nvidiaHost->NativeUIInternalBind()) {
		sourceStartupUIClipping.Reset();
		auto& overlay = nvidiaHost->StartupOverlay();
		const auto previous = overlay.EndViewport(clipOwner);
		if (previous.count) { Layer::RSSetScissorRects(This, previous.count, previous.rects.data()); }
		D3D11_VIEWPORT native{};
		if (overlay.Viewport(clipOwner, NumViewports, pViewports, nvidiaHost->RenderWidth(), nvidiaHost->RenderHeight(), native)) {
			D3D11_RECT clips[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
			if (overlay.Scissors(clipOwner, previous.count, previous.rects.data(), clips)) {
				Layer::RSSetScissorRects(This, previous.count, clips);
			}
			Layer::RSSetViewports(This, 1, &native);
		} else {
			Layer::RSSetViewports(This, NumViewports, pViewports);
		}
		return;
	}
	// A producer's new viewport (including a restore/internal bind) supersedes
	// the previous startup clip space. Keep it tied to this context and frame.
	TheosRenderPipeline::StartupUIClipping::Clips startupClips;
	if (nvidiaHost->SourceContext(This)) {
		startupClips = sourceStartupUIClipping.EndViewport(clipOwner, nvidiaHost->PresentCount());
		if (startupClips.count) { Layer::RSSetScissorRects(This, startupClips.count, startupClips.rects.data()); }
	}
	if (nvidiaHost->SourceContext(This) && nvidiaHost->NativeUIInternalBind()) {
		Layer::RSSetViewports(This, NumViewports, pViewports);
		return;
	}
	if (inventory3DDiagnostics.active && TakeInventory3DDiagnosticSlot()) {
		logger::info(
			"[Inventory3DProbe] call {} event {} RSSetViewports input=({:.1f},{:.1f} {:.1f}x{:.1f}) count={} uiActive={} targetBound={}",
			inventory3DDiagnostics.call,
			inventory3DDiagnostics.event,
			pViewports && NumViewports ? pViewports[0].TopLeftX : 0.0f,
			pViewports && NumViewports ? pViewports[0].TopLeftY : 0.0f,
			pViewports && NumViewports ? pViewports[0].Width : 0.0f,
			pViewports && NumViewports ? pViewports[0].Height : 0.0f,
			NumViewports,
			NvidiaHost::GetSingleton()->NativeUIPassActive(),
			NvidiaHost::GetSingleton()->NativeUITargetBound());
	}

	if (TakeConsoleDiagnosticSlot(consoleDiagnostics.viewports)) {
		const bool renderSpace = NumViewports > 0 && pViewports && NvidiaHost::GetSingleton()->NativeUIPassActive() &&
			NvidiaHost::GetSingleton()->NativeUITargetBound() && NvidiaHost::GetSingleton()->RenderWidth() > 0 &&
			static_cast<UINT>(pViewports[0].Width) == NvidiaHost::GetSingleton()->RenderWidth() &&
			static_cast<UINT>(pViewports[0].Height) == NvidiaHost::GetSingleton()->RenderHeight();
		const float sx = NvidiaHost::GetSingleton()->RenderWidth() > 0 ?
			static_cast<float>(NvidiaHost::GetSingleton()->OutputWidth()) / static_cast<float>(NvidiaHost::GetSingleton()->RenderWidth()) : 1.0f;
		const float sy = NvidiaHost::GetSingleton()->RenderHeight() > 0 ?
			static_cast<float>(NvidiaHost::GetSingleton()->OutputHeight()) / static_cast<float>(NvidiaHost::GetSingleton()->RenderHeight()) : 1.0f;
		logger::info(
			"[ConsoleDiag] viewport {} input=({:.1f},{:.1f} {:.1f}x{:.1f}) uiActive={} targetBound={} renderSpace={} output={:.1f}x{:.1f}",
			consoleDiagnostics.viewports,
			pViewports && NumViewports ? pViewports[0].TopLeftX : 0.0f,
			pViewports && NumViewports ? pViewports[0].TopLeftY : 0.0f,
			pViewports && NumViewports ? pViewports[0].Width : 0.0f,
			pViewports && NumViewports ? pViewports[0].Height : 0.0f,
			NvidiaHost::GetSingleton()->NativeUIPassActive(),
			NvidiaHost::GetSingleton()->NativeUITargetBound(),
			renderSpace,
			pViewports && NumViewports ? pViewports[0].Width * (renderSpace ? sx : 1.0f) : 0.0f,
			pViewports && NumViewports ? pViewports[0].Height * (renderSpace ? sy : 1.0f) : 0.0f);
	}
	if (nvidiaHost->SourceContext(This) && nvidiaHost->UpscalerReady()) {
		auto* ui = RE::UI::GetSingleton();
		const bool mainOrLoading = ui && (ui->IsMenuOpen(RE::MainMenu::MENU_NAME) || ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME)) &&
			Layer::ReducesStartupViewport(nvidiaHost, This);
		D3D11_VIEWPORT changed{};
		const auto change = TheosRenderPipeline::NativeUIViewport(nvidiaHost->NativeFrame(), mainOrLoading,
			nvidiaHost->NativeUIPassActive() && nvidiaHost->NativeUITargetBound(), nvidiaHost->NativeUIInternalBind(),
			NumViewports, pViewports, nvidiaHost->RenderWidth(), nvidiaHost->RenderHeight(), nvidiaHost->OutputWidth(), nvidiaHost->OutputHeight(), changed);
		if (change != TheosRenderPipeline::ViewportChange::None) {
			nativeUIRenderSpaceViewport = change == TheosRenderPipeline::ViewportChange::NativeUI;
			sourceStartupUIClipping.Observe(clipOwner, nvidiaHost->PresentCount(), change, *pViewports, changed,
				nvidiaHost->OutputWidth(), nvidiaHost->OutputHeight());
			if (startupClips.count) {
				D3D11_RECT clips[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
				if (sourceStartupUIClipping.Transform(clipOwner, nvidiaHost->PresentCount(), nvidiaHost->NativeFrame(),
					startupClips.count, startupClips.rects.data(), clips)) {
					Layer::RSSetScissorRects(This, startupClips.count, clips);
				}
			}
			Layer::RSSetViewports(This, 1, &changed);
			if (nvidiaHost->TakeNativeUITraceSlot()) {
				logger::info("[NativeUIRoute] frame={} viewport route={} input=({:.1f},{:.1f} {:.1f}x{:.1f}) output=({:.1f},{:.1f} {:.1f}x{:.1f})",
					nvidiaHost->PresentCount(), nativeUIRenderSpaceViewport ? "native-ui" : "startup-render",
					pViewports[0].TopLeftX, pViewports[0].TopLeftY, pViewports[0].Width, pViewports[0].Height,
					changed.TopLeftX, changed.TopLeftY, changed.Width, changed.Height);
			}
			return;
		}
		if (!nvidiaHost->NativeUIInternalBind()) { nativeUIRenderSpaceViewport = false; }
	}

	Layer::RSSetViewports(This, NumViewports, pViewports);
}

// Render target 0 is the dedicated, transparent UI layer.
static bool UILayerBound(NvidiaHost* host, ID3D11DeviceContext* context)
{
    auto* layer = host->CoverageUITarget();
    if (!layer || !host->NativeUIPassActive()) { return false; }
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> first;
    context->OMGetRenderTargets(1, &first, nullptr);
    return first.Get() == layer;
}

// Each distinct producer state on the UI layer, once: which ones are corrected,
// and which unblended ones would need a coverage replay instead.
static void LogUIBlend(ID3D11BlendState* state, TheosRenderPipeline::UIBlendCoverage kind)
{
    static unsigned logged = 0;
    if (!state || logged >= 32) { return; }
    ++logged;
    D3D11_BLEND_DESC desc{};
    state->GetDesc(&desc);
    const auto& rt = desc.RenderTarget[0];
    auto* ui = RE::UI::GetSingleton();
    const bool stats = ui && ui->IsMenuOpen(RE::StatsMenu::MENU_NAME);
    const bool levelUp = ui && ui->IsMenuOpen(RE::LevelUpMenu::MENU_NAME);
    logger::info("[NativeUI] UI layer blend {} blend={} rgb={}/{}/op{} alpha={}/{}/op{} mask=0x{:X} a2c={} stats={} levelUp={}",
        kind == TheosRenderPipeline::UIBlendCoverage::SourceOver ? "source-over alpha corrected to coverage" :
        kind == TheosRenderPipeline::UIBlendCoverage::Additive ? "additive alpha corrected to keep coverage" : "unchanged",
        static_cast<bool>(rt.BlendEnable), static_cast<int>(rt.SrcBlend), static_cast<int>(rt.DestBlend), static_cast<int>(rt.BlendOp),
        static_cast<int>(rt.SrcBlendAlpha), static_cast<int>(rt.DestBlendAlpha), static_cast<int>(rt.BlendOpAlpha),
        rt.RenderTargetWriteMask, static_cast<bool>(desc.AlphaToCoverageEnable), stats, levelUp);
}

template<class Layer> static void RouteBlendState(ID3D11DeviceContext* This, ID3D11BlendState* state, const FLOAT factors[4], UINT mask)
{
    auto* host = NvidiaHost::GetSingleton();
    auto* mapped = state;
    if (host->SourceContext(This)) {
        mapped = host->StartupOverlay().ForegroundBlend(This, state);
        if (mapped != state) {
            static unsigned logged = 0;
            if (logged++ < 3) { logger::info("[StartupOverlay] legacy ImGui alpha corrected for transparent foreground; RGB unchanged"); }
        } else if (host->NativeUIInternalBind()) {
            host->UIBlendCoverage().Internal(state);
        } else {
            const bool layer = UILayerBound(host, This);
            Microsoft::WRL::ComPtr<ID3D11Device> device;
            if (layer) { This->GetDevice(&device); }
            const auto result = host->UIBlendCoverage().Producer(device.Get(), state, layer);
            mapped = result.state;
            if (result.firstSeen) { LogUIBlend(state, result.kind); }
        }
    }
    Layer::OMSetBlendState(This, mapped, factors, mask);
}

// After any render-target change on the source context: bind the coverage-correct
// blend state only while the UI layer is target 0. Cheap outside the UI pass.
template<class Layer> static void SyncUIBlend(NvidiaHost* host, ID3D11DeviceContext* context)
{
    auto& coverage = host->UIBlendCoverage();
    if (!coverage.NeedsSync(host->NativeUIPassActive())) { return; }
    coverage.Sync(context, host->CoverageUITarget(), [context](ID3D11BlendState* state, const FLOAT* factors, UINT mask) {
        Layer::OMSetBlendState(context, state, factors, mask);
    });
}

template<class Layer> static void RouteTargetsAndBlend(ID3D11DeviceContext* This, UINT NumViews, ID3D11RenderTargetView* const* ppRenderTargetViews, ID3D11DepthStencilView* pDepthStencilView)
{
    RouteRenderTargets<Layer>(This, NumViews, ppRenderTargetViews, pDepthStencilView);
    // Producer bindings, and the UI pass's own Enter/End: ending the pass must
    // restore the producer's state. Other host passes restore their own bindings.
    auto* host = NvidiaHost::GetSingleton();
    if (host->SourceContext(This) && (!host->NativeUIInternalBind() || host->NativeUIPassInternalBind())) {
        SyncUIBlend<Layer>(host, This);
    }
}

// Scaleform clips masked HUD elements (compass strip, lists) with scissor
// rects in render-size space; they need the same scaling as viewports while
// the UI pass rasterizes at native.
template<class Layer> static void RouteScissorRects(ID3D11DeviceContext* This, UINT NumRects, const D3D11_RECT* pRects)
{
	auto* nvidiaHost = NvidiaHost::GetSingleton();
	// Clips belong to the one underlying context, whichever interface set them.
	const void* clipOwner = nvidiaHost;
	if (nvidiaHost->SourceContext(This) && (nvidiaHost->StartupOverlay().Active() || nvidiaHost->NativeUIInternalBind())) {
		D3D11_RECT mapped[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
		const bool changed = !nvidiaHost->NativeUIInternalBind() && nvidiaHost->StartupOverlay().Scissors(clipOwner, NumRects, pRects, mapped);
		Layer::RSSetScissorRects(This, NumRects, changed ? mapped : pRects);
		return;
	}
	if (nvidiaHost->SourceContext(This) && !nvidiaHost->NativeUIInternalBind()) {
		D3D11_RECT mapped[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
		if (sourceStartupUIClipping.Transform(clipOwner, nvidiaHost->PresentCount(), nvidiaHost->NativeFrame(), NumRects, pRects, mapped)) {
			Layer::RSSetScissorRects(This, NumRects, mapped);
			if (nvidiaHost->TakeNativeUITraceSlot()) {
				logger::info("[NativeUIRoute] frame={} scissor route=startup-render count={} input=({},{},{},{}) output=({},{},{},{})",
					nvidiaHost->PresentCount(), NumRects, pRects[0].left, pRects[0].top, pRects[0].right, pRects[0].bottom,
					mapped[0].left, mapped[0].top, mapped[0].right, mapped[0].bottom);
			}
			return;
		}
	}
	if (inventory3DDiagnostics.active && TakeInventory3DDiagnosticSlot()) {
		logger::info(
			"[Inventory3DProbe] call {} event {} RSSetScissorRects input=({},{} {}x{}) count={} uiActive={} targetBound={}",
			inventory3DDiagnostics.call,
			inventory3DDiagnostics.event,
			pRects && NumRects ? pRects[0].left : 0,
			pRects && NumRects ? pRects[0].top : 0,
			pRects && NumRects ? pRects[0].right - pRects[0].left : 0,
			pRects && NumRects ? pRects[0].bottom - pRects[0].top : 0,
			NumRects,
			NvidiaHost::GetSingleton()->NativeUIPassActive(),
			NvidiaHost::GetSingleton()->NativeUITargetBound());
	}

	if (TakeConsoleDiagnosticSlot(consoleDiagnostics.scissors)) {
		const bool renderSpace = NumRects > 0 && pRects && NvidiaHost::GetSingleton()->NativeUIPassActive() && NvidiaHost::GetSingleton()->NativeUITargetBound() &&
			NvidiaHost::GetSingleton()->RenderWidth() > 0 && pRects[0].right <= static_cast<LONG>(NvidiaHost::GetSingleton()->RenderWidth()) + 2 &&
			pRects[0].bottom <= static_cast<LONG>(NvidiaHost::GetSingleton()->RenderHeight()) + 2;
		const float sx = NvidiaHost::GetSingleton()->RenderWidth() > 0 ?
			static_cast<float>(NvidiaHost::GetSingleton()->OutputWidth()) / static_cast<float>(NvidiaHost::GetSingleton()->RenderWidth()) : 1.0f;
		const float sy = NvidiaHost::GetSingleton()->RenderHeight() > 0 ?
			static_cast<float>(NvidiaHost::GetSingleton()->OutputHeight()) / static_cast<float>(NvidiaHost::GetSingleton()->RenderHeight()) : 1.0f;
		logger::info(
			"[ConsoleDiag] scissor {} input=({},{} {}x{}) uiActive={} targetBound={} renderSpace={} output={}x{}",
			consoleDiagnostics.scissors,
			pRects && NumRects ? pRects[0].left : 0,
			pRects && NumRects ? pRects[0].top : 0,
			pRects && NumRects ? pRects[0].right - pRects[0].left : 0,
			pRects && NumRects ? pRects[0].bottom - pRects[0].top : 0,
			NvidiaHost::GetSingleton()->NativeUIPassActive(),
			NvidiaHost::GetSingleton()->NativeUITargetBound(),
			renderSpace,
			pRects && NumRects ? static_cast<LONG>((pRects[0].right - pRects[0].left) * (renderSpace ? sx : 1.0f)) : 0,
			pRects && NumRects ? static_cast<LONG>((pRects[0].bottom - pRects[0].top) * (renderSpace ? sy : 1.0f)) : 0);
	}
	if (nvidiaHost->NativeUIPassActive() && nvidiaHost->NativeUITargetBound() &&
		nativeUIRenderSpaceViewport && !nvidiaHost->NativeUIInternalBind() &&
		NumRects > 0 && pRects &&
		nvidiaHost->RenderWidth() > 0 && nvidiaHost->RenderHeight() > 0) {
		const float sx = static_cast<float>(nvidiaHost->OutputWidth()) / static_cast<float>(nvidiaHost->RenderWidth());
		const float sy = static_cast<float>(nvidiaHost->OutputHeight()) / static_cast<float>(nvidiaHost->RenderHeight());
		D3D11_RECT scaled[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
		const UINT n = (std::min)(NumRects, static_cast<UINT>(D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE));
		for (UINT i = 0; i < n; ++i) {
			scaled[i].left = static_cast<LONG>(pRects[i].left * sx);
			scaled[i].top = static_cast<LONG>(pRects[i].top * sy);
			scaled[i].right = static_cast<LONG>(pRects[i].right * sx);
			scaled[i].bottom = static_cast<LONG>(pRects[i].bottom * sy);
		}
		Layer::RSSetScissorRects(This, n, scaled);
		return;
	}

	Layer::RSSetScissorRects(This, NumRects, pRects);
}

void WINAPI hk_ID3D11DeviceContext_OMSetRenderTargets(ID3D11DeviceContext* This, UINT NumViews, ID3D11RenderTargetView* const* ppRenderTargetViews, ID3D11DepthStencilView* pDepthStencilView)
{ RouteTargetsAndBlend<GameLayer>(This, NumViews, ppRenderTargetViews, pDepthStencilView); }
void WINAPI hk_ID3D11DeviceContext_OMSetBlendState(ID3D11DeviceContext* This, ID3D11BlendState* state, const FLOAT factors[4], UINT mask)
{ RouteBlendState<GameLayer>(This, state, factors, mask); }
void WINAPI hk_ID3D11DeviceContext_RSSetViewports(ID3D11DeviceContext* This, UINT NumViewports, const D3D11_VIEWPORT* pViewports)
{ RouteViewports<GameLayer>(This, NumViewports, pViewports); }
void WINAPI hk_ID3D11DeviceContext_RSSetScissorRects(ID3D11DeviceContext* This, UINT NumRects, const D3D11_RECT* pRects)
{ RouteScissorRects<GameLayer>(This, NumRects, pRects); }

namespace
{
	namespace DeviceRoute = TheosRenderPipeline::DeviceContextRoute;

	// Once per module and outcome: which overlays reach the UI layer through the
	// device context, and which bind the game's back buffer where it is not shown.
	void LogOverlayRoute(const void* caller, bool routed)
	{
		struct Seen { DeviceRoute::ModuleRange module; bool routed; };
		static std::vector<Seen> seen;
		for (const auto& entry : seen) { if (entry.routed == routed && entry.module.Contains(caller)) { return; } }
		if (seen.size() >= 32) { return; }
		const auto module = DeviceRoute::ModuleRange::Of(caller);
		seen.push_back({module, routed});
		const auto name = module.begin ? TheosRenderPipeline::PluginPaths::ToUtf8(TheosRenderPipeline::PluginPaths::RawModulePath(
			reinterpret_cast<HMODULE>(module.begin)).filename()) : std::string("code outside any module");
		if (routed) {
			logger::info("[OverlayRoute] {} draws on the device context; routed to the native UI layer", name);
		} else {
			logger::warn("[OverlayRoute] {} bound the game's back buffer on the device context outside the UI pass; that drawing may not be visible", name);
		}
	}

	// Called for the device context below the wrapper, never for the wrapper's own
	// passes, this plugin's, or calls forwarded from the game's context.
	bool RouteDeviceTargets(ID3D11DeviceContext* context, UINT count, ID3D11RenderTargetView* const* views, ID3D11DepthStencilView* depth, const void* caller)
	{
		auto* host = NvidiaHost::GetSingleton();
		if (!host->SourceContext(context)) { return false; }
		RouteTargetsAndBlend<DeviceLayer>(context, count, views, depth);
		if (count && views && ViewReferencesTexture(views[0], host->GameFacingTexture())) {
			LogOverlayRoute(caller, host->NativeUITargetBound() || host->StartupOverlay().Active());
		}
		return true;
	}
	bool RouteDeviceBlend(ID3D11DeviceContext* context, ID3D11BlendState* state, const FLOAT* factors, UINT mask, const void*)
	{
		if (!NvidiaHost::GetSingleton()->SourceContext(context)) { return false; }
		RouteBlendState<DeviceLayer>(context, state, factors, mask);
		return true;
	}
	bool RouteDeviceViewports(ID3D11DeviceContext* context, UINT count, const D3D11_VIEWPORT* viewports, const void*)
	{
		if (!NvidiaHost::GetSingleton()->SourceContext(context)) { return false; }
		RouteViewports<DeviceLayer>(context, count, viewports);
		return true;
	}
	bool RouteDeviceScissors(ID3D11DeviceContext* context, UINT count, const D3D11_RECT* rects, const void*)
	{
		if (!NvidiaHost::GetSingleton()->SourceContext(context)) { return false; }
		RouteScissorRects<DeviceLayer>(context, count, rects);
		return true;
	}

	bool deviceRouteConfigured{};

	void ConfigureDeviceRoute(ID3D11DeviceContext* gameContext)
	{
		auto* deviceContext = NvidiaHost::GetSingleton()->DeviceContext();
		if (!deviceContext) { return; }
		if (deviceContext == gameContext) {
			logger::info("[OverlayRoute] the game holds the device context itself; no second layer needed");
			return;
		}
		if (RenderPipeline::GetSingleton()->mReShadeGameDevice) {
			// That route owns the same native OMSetRenderTargets entry.
			logger::warn("[OverlayRoute] off while ReShadeGameDevice is on; overlays on the device context are not routed");
			return;
		}
		void* const* gameTable = *reinterpret_cast<void* const* const*>(gameContext);
		const auto wrapper = DeviceRoute::ModuleRange::Of(gameTable[TheosRenderPipeline::D3D11ContextSlots::kGetDevice]);
		DeviceRoute::Configure({&RouteDeviceTargets, &RouteDeviceBlend, &RouteDeviceViewports, &RouteDeviceScissors},
			wrapper, DeviceRoute::ModuleRange::Of(reinterpret_cast<const void*>(&RouteDeviceTargets)));
		deviceRouteConfigured = DeviceRoute::Ensure(deviceContext);
		const auto name = wrapper.begin ? TheosRenderPipeline::PluginPaths::ToUtf8(TheosRenderPipeline::PluginPaths::RawModulePath(
			reinterpret_cast<HMODULE>(wrapper.begin))) : std::string("unknown module");
		if (deviceRouteConfigured) {
			logger::info("[OverlayRoute] game context is wrapped by {}; overlays on the device context are routed too", name);
		} else {
			logger::warn("[OverlayRoute] game context is wrapped by {}; the device context could not be hooked, so overlays drawing on it may not be visible", name);
		}
	}

	// D3D11 may have moved the context to another table since the last frame.
	void RefreshDeviceRoute()
	{
		if (!deviceRouteConfigured) { return; }
		const auto before = DeviceRoute::Entries();
		const bool routed = DeviceRoute::Ensure(NvidiaHost::GetSingleton()->DeviceContext());
		static bool lost{};
		if (!routed && !lost) { logger::warn("[OverlayRoute] D3D11 changed the device context's table and it could not be hooked again"); }
		else if (DeviceRoute::Entries() != before) { logger::info("[OverlayRoute] followed D3D11 to another context table; {} entries", DeviceRoute::Entries()); }
		lost = !routed;
	}
}

namespace
{
	template<class Draw> void DrawNativeInventoryPreview(ID3D11DeviceContext* context, const Draw& original)
	{
		auto* host = NvidiaHost::GetSingleton();
		if (!inventory3DNativeDraw || !host->SourceContext(context) ||
			!host->NativeUITargetBound() || host->NativeUIInternalBind()) { original(); return; }
		Microsoft::WRL::ComPtr<ID3D11Resource> backgroundDepth;
		if (auto* view = host->NativeUIBackgroundDepth()) { view->GetResource(&backgroundDepth); }
		const auto* guides = host->WorldGuides();
		auto* guide = guides ? guides->depth.Get() : nullptr;
		auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
		auto* declaredMain = renderer ? renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGET_DEPTHSTENCIL::kMAIN].texture : nullptr;
		const auto result = host->PreviewDraw().Draw(context, host->NativeUIRenderRTV(), original,
			{&host->UIAttachments(), guide, backgroundDepth.Get()});
		static unsigned depthLogged = 0;
		if (host->PreviewDraw().DepthSubstitutions() && depthLogged < 3) {
			++depthLogged;
			logger::info("[InventoryPreview] draw-time depth replaced={} background={} guide={} declaredMain={}",
				host->PreviewDraw().DepthSubstitutions(), static_cast<void*>(backgroundDepth.Get()),
				static_cast<void*>(guide), static_cast<void*>(declaredMain));
		}
		static bool correctedLogged = false, unsupportedLogged = false;
		if (result == S_OK && !correctedLogged) {
			correctedLogged = true; logger::info("[InventoryPreview] native geometry coverage correction active");
		} else if (result != S_OK && !unsupportedLogged) {
			unsupportedLogged = true;
			logger::warn("[InventoryPreview] draw coverage unavailable for a preview state (0x{:08X}); original drawing retained", static_cast<unsigned>(result));
		}
	}
}

namespace {
    // Armed only around the menu interface producer with LogMenuMetrics on.
    // Zero counts distinguish a skipped producer/erased hook from wrong routing.
    thread_local struct MenuDrawProbe {
        bool active{};
        unsigned draws{}, indexed{}, layer{}, rejected{};
        void Record(ID3D11DeviceContext* context, bool index) {
            if (!active) { return; }
            if (index) { ++indexed; } else { ++draws; }
            auto* host = NvidiaHost::GetSingleton();
            layer += UILayerBound(host,context);
            rejected += !host->SourceContext(context);
        }
    } menuDrawProbe;
}

void WINAPI hk_ID3D11DeviceContext_DrawIndexed(
	ID3D11DeviceContext* This,
	UINT IndexCount,
	UINT StartIndexLocation,
	INT BaseVertexLocation)
{
	menuDrawProbe.Record(This, true);
	if (SubmitInventory3DDraw()) {
		const auto original = [&] {
			(This->*ptrDrawIndexed)(IndexCount, StartIndexLocation, BaseVertexLocation);
		};
		DrawNativeInventoryPreview(This, original);
        if (TheosRenderPipeline::NeuralObjects::Active()) { TheosRenderPipeline::NeuralObjects::RecordDraw(This, original); }
	}
}

void WINAPI hk_ID3D11DeviceContext_Draw(
	ID3D11DeviceContext* This,
	UINT VertexCount,
	UINT StartVertexLocation)
{
	// The coverage stamp is a host draw, outside the game's draw isolation and
	// preview correction. The original geometry callbacks use the saved vtable.
	if (NvidiaHost::GetSingleton()->PreviewDraw().Internal()) {
		(This->*ptrDraw)(VertexCount, StartVertexLocation); return;
	}
	menuDrawProbe.Record(This, false);
	if (SubmitInventory3DDraw()) {
		const auto original = [&] {
			(This->*ptrDraw)(VertexCount, StartVertexLocation);
		};
		DrawNativeInventoryPreview(This, original);
        if (TheosRenderPipeline::NeuralObjects::Active()) { TheosRenderPipeline::NeuralObjects::RecordDraw(This, original); }
	}
}

namespace
{
	// Redirect only inside a producer's own draw scope. The native UI texture
	// holds just the UI layer, so engine or host copies of the frame must keep
	// their original surface.
	bool ProducerSurfaceRedirect(ID3D11DeviceContext* context)
	{
		auto* host = NvidiaHost::GetSingleton();
		return TheosRenderPipeline::ModexMenuScope::DisplayActive() && host->SourceContext(context) &&
			host->NativeUIPassActive() && !host->NativeUIInternalBind();
	}

	void LogProducerCopy(TheosRenderPipeline::NativeUICopyRoute::Decision a_decision, const TheosRenderPipeline::NativeUICopyRoute::Copy& a_copy)
	{
		using Decision = TheosRenderPipeline::NativeUICopyRoute::Decision;
		static std::atomic_uint32_t redirected{ 0 }, dropped{ 0 };
		auto& count = a_decision == Decision::Redirected ? redirected : dropped;
		const auto sample = count.fetch_add(1, std::memory_order_relaxed) + 1;
		if (sample > 3 && sample % 1000 != 0) { return; }
		const auto box = a_copy.box ? *a_copy.box : D3D11_BOX{};
		const auto message = std::format("[NativeUICopy] {} copy {} dst=({},{}) box=({},{})-({},{}) full={}",
			a_decision == Decision::Redirected ? "producer" : "out-of-range", sample,
			a_copy.dstX, a_copy.dstY, box.left, box.top, box.right, box.bottom, a_copy.box == nullptr);
		if (a_decision == Decision::Redirected) {
			logger::info("{} redirected to the native UI target", message);
		} else {
			logger::warn("{} dropped; the region does not fit its resources", message);
		}
	}
}

void WINAPI hk_ID3D11DeviceContext_CopySubresourceRegion(ID3D11DeviceContext* This, ID3D11Resource* pDstResource, UINT DstSubresource,
	UINT DstX, UINT DstY, UINT DstZ, ID3D11Resource* pSrcResource, UINT SrcSubresource, const D3D11_BOX* pSrcBox)
{
	using namespace TheosRenderPipeline::NativeUICopyRoute;
	auto* host = NvidiaHost::GetSingleton();
	ID3D11Resource* const surfaces[]{ host->GameFacingTexture(), host->UIAttachments().ENBResource() };
	Copy copy{ pDstResource, DstSubresource, DstX, DstY, DstZ, pSrcResource, SrcSubresource, pSrcBox };
	const auto decision = Route(copy, ProducerSurfaceRedirect(This), surfaces, host->NativeUIRenderTexture());
	if (decision != Decision::Original) { LogProducerCopy(decision, copy); }
	if (decision == Decision::Dropped) { return; }
	(This->*ptrCopySubresourceRegion)(copy.dst, copy.dstSubresource, copy.dstX, copy.dstY, copy.dstZ,
		copy.src, copy.srcSubresource, copy.box);
}

void WINAPI hk_ID3D11DeviceContext1_ClearView(ID3D11DeviceContext1* This, ID3D11View* pView, const FLOAT Color[4],
	const D3D11_RECT* pRect, UINT NumRects)
{
	auto* view = pView;
	if (ProducerSurfaceRedirect(This)) {
		auto* host = NvidiaHost::GetSingleton();
		ID3D11Resource* const surfaces[]{ host->GameFacingTexture(), host->UIAttachments().ENBResource() };
		view = TheosRenderPipeline::NativeUICopyRoute::RouteClearView(pView, true, surfaces, host->NativeUIRenderRTV());
		static std::atomic_uint32_t logged{ 0 };
		if (view != pView && logged.fetch_add(1, std::memory_order_relaxed) < 3) {
			logger::info("[NativeUICopy] producer ClearView redirected to the native UI target rects={}", NumRects);
		}
	}
	(This->*ptrClearView)(view, Color, pRect, NumRects);
}

// When frame generation proxies the swapchain, the game's swapchain request
// is satisfied with a D3D12-backed proxy (doodlum's ENBFrameGeneration
// architecture, ffx_api runtime).
void InstallUpscalerContextHooks(ID3D11Device* device, ID3D11DeviceContext* deviceContext)
{
    namespace Slots = TheosRenderPipeline::D3D11ContextSlots;
    ConfigureDeviceRoute(deviceContext);
    TheosRenderPipeline::InstallVTableHook(device, 5, &hk_ID3D11Device_CreateTexture2D, ptrCreateTexture2D);
    TheosRenderPipeline::InstallPixelSamplerHook(deviceContext);
    TheosRenderPipeline::InstallVTableHook(deviceContext, Slots::kPSSetShaderResources, &hk_ID3D11DeviceContext_PSSetShaderResources, ptrPSSetShaderResources);
    TheosRenderPipeline::InstallAdditionalSamplerHooks(deviceContext);
    TheosRenderPipeline::InstallVTableHook(deviceContext, Slots::kOMSetRenderTargets, &hk_ID3D11DeviceContext_OMSetRenderTargets, ptrOMSetRenderTargets);
    TheosRenderPipeline::InstallVTableHook(deviceContext, Slots::kOMSetBlendState, &hk_ID3D11DeviceContext_OMSetBlendState, ptrOMSetBlendState);
    TheosRenderPipeline::InstallVTableHook(deviceContext, Slots::kRSSetViewports, &hk_ID3D11DeviceContext_RSSetViewports, ptrRSSetViewports);
    TheosRenderPipeline::InstallVTableHook(deviceContext, Slots::kRSSetScissorRects, &hk_ID3D11DeviceContext_RSSetScissorRects, ptrRSSetScissorRects);
    TheosRenderPipeline::InstallVTableHook(deviceContext, Slots::kDrawIndexed, &hk_ID3D11DeviceContext_DrawIndexed, ptrDrawIndexed);
    TheosRenderPipeline::InstallVTableHook(deviceContext, Slots::kDraw, &hk_ID3D11DeviceContext_Draw, ptrDraw);
    // Copy routing is a compatibility layer, not part of the required render
    // path: without it, producers keep their original copies and clears.
    if (!TheosRenderPipeline::TryInstallVTableHook(deviceContext, Slots::kCopySubresourceRegion,
            &hk_ID3D11DeviceContext_CopySubresourceRegion, ptrCopySubresourceRegion)) {
        logger::warn("[NativeUICopy] CopySubresourceRegion hook unavailable; producer copies are neither routed nor range-checked");
    }
    // Producers reach ClearView through ID3D11DeviceContext1; hook the table
    // that QueryInterface returns for this same context.
    Microsoft::WRL::ComPtr<ID3D11DeviceContext1> context1;
    if (FAILED(deviceContext->QueryInterface(IID_PPV_ARGS(&context1))) ||
        !TheosRenderPipeline::TryInstallVTableHook(context1.Get(), Slots::kClearView, &hk_ID3D11DeviceContext1_ClearView, ptrClearView)) {
        logger::warn("[NativeUICopy] ClearView hook unavailable; producer ClearView calls keep their original target");
    }
}

struct UpscalerHooks
{
	struct Inventory3DManagerRender
	{
		static std::uint32_t thunk(RE::Inventory3DManager* a_manager)
		{
			auto upscaler = RenderPipeline::GetSingleton();
			auto ui = RE::UI::GetSingleton();
			const bool magicMenuOpen = ui && ui->IsMenuOpen(RE::MagicMenu::MENU_NAME);
			const auto isolationMode = std::clamp(upscaler->mInventory3DDrawIsolationMode, 0, 8);
			const bool isolateDraws = magicMenuOpen && isolationMode != 0;
			if (isolateDraws) {
				inventory3DDrawIsolation = { true, isolationMode, 0, 0 };
			}
			const auto stateCall = magicMenuOpen && upscaler->mLogMenuMetrics ?
				inventory3DDiagnosticCalls.fetch_add(1, std::memory_order_relaxed) + 1 : 0;
			const bool stateProbe = stateCall > 0 && stateCall <= 12;

			if (stateProbe) {
				inventory3DDiagnostics = {};
				inventory3DDiagnostics.active = true;
				inventory3DDiagnostics.logStateEvents = true;
				inventory3DDiagnostics.call = stateCall;
			}
			if (stateProbe) {
				LogInventory3DState("begin");
			}

			auto* host = NvidiaHost::GetSingleton();
			const bool savedNativeDraw = inventory3DNativeDraw;
			// Modex renders item previews through this manager from its own menu.
			inventory3DNativeDraw = ui && host->DedicatedUITextureMode() && host->NativeUIPassActive() &&
				(magicMenuOpen || TheosRenderPipeline::ModexMenuScope::DisplayActive() || ui->IsMenuOpen(RE::InventoryMenu::MENU_NAME) ||
					ui->IsMenuOpen(RE::ContainerMenu::MENU_NAME) || ui->IsMenuOpen(RE::BarterMenu::MENU_NAME));
			const auto result = func(a_manager);
			inventory3DNativeDraw = savedNativeDraw;
			if (isolateDraws) {
				upscaler->mInventory3DLastObservedDraws.store(
					inventory3DDrawIsolation.observed,
					std::memory_order_relaxed);
				upscaler->mInventory3DLastSkippedDraws.store(
					inventory3DDrawIsolation.skipped,
					std::memory_order_relaxed);
				inventory3DDrawIsolation = {};
			}

			if (stateProbe) {
				LogInventory3DState("end");
			}
			if (stateProbe) {
				inventory3DDiagnostics = {};
			}
			return result;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BSGraphics_Renderer_Init_InitD3D
	{
		static void thunk()
		{
			func();
			MenuOpenCloseEventHandler::Register();
			if (TheosRenderPipeline::CommunityShaders::Active()) { return; }
			// Stepped aside (NVIDIA Smooth Motion): keep Skyrim's own sizes and TAA.
			if (NvidiaHost::GetSingleton()->SteppedAside()) { return; }
			RenderPipeline::GetSingleton()->InitUpscaler();
			// Establish native engine dimensions immediately after renderer
			// initialization. These fields are distinct from the HWND cache
			// and from the cursor's movement bounds.
			if (TheosRenderPipeline::NativeInput::Active()) {
				const auto extent = std::atomic_ref(TheosRenderPipeline::NativeInput::extentWord)
					.load(std::memory_order_acquire);
				auto* state = RE::BSGraphics::State::GetSingleton();
				state->screenWidth = static_cast<std::uint32_t>(extent);
				state->screenHeight = static_cast<std::uint32_t>(extent >> 32);
				state->frameBufferViewport[0] = state->screenWidth;
				state->frameBufferViewport[1] = state->screenHeight;
				logger::info("[NativeInput] initial engine screen and viewport set to {}x{}",
					state->screenWidth, state->screenHeight);
			}
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// After the world finishes rendering: copy depth/motion vectors into the
	// frame-generation shared buffers while their contents are this frame's.
	struct Main_RenderWorld
	{
		static void thunk(bool a1)
		{
			ScopedRenderDimensions renderSizeScope;
			func(a1);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	static bool MainOrLoadingMenuOpen()
	{
		auto* ui = RE::UI::GetSingleton();
		return ui &&
			(ui->IsMenuOpen(RE::MainMenu::MENU_NAME) || ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME));
	}

	// Evaluate after the inner world draw completes. The enclosing function
	// has other work outside this boundary; preserve both thunk arguments.
	struct MainDrawWorldCompletion
	{
		static void thunk(std::uint64_t a1, std::uint32_t a2)
		{
			func(a1, a2);
			if (NvidiaHost::GetSingleton()->SteppedAside()) { return; }
			RefreshDeviceRoute();
			TheosRenderPipeline::ObserveNativeWorldCompletion(*NvidiaHost::GetSingleton(), MainOrLoadingMenuOpen());
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// The alternative completion boundary runs after the loading background.
	struct MistMenuPostDisplayBackground
	{
		static void thunk(std::uint64_t a1, std::uint32_t a2, std::uint32_t a3, std::uint32_t a4)
		{
			func(a1, a2, a3, a4);
			if (NvidiaHost::GetSingleton()->SteppedAside()) { return; }
			RefreshDeviceRoute();
			NvidiaHost::GetSingleton()->OnBackgroundReady(
				TheosRenderPipeline::BackgroundBoundary::Mist, MainOrLoadingMenuOpen());
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

    struct MenuManagerDrawInterfaceStart
    {
        static void thunk(int64_t a1)
        {
            ScopedRenderDimensions renderSizeScope;
            auto* host = NvidiaHost::GetSingleton();
            auto* ui = RE::UI::GetSingleton();
            const bool inspect = RenderPipeline::GetSingleton()->mLogMenuMetrics && ui &&
                (ui->IsMenuOpen(RE::StatsMenu::MENU_NAME) || ui->IsMenuOpen(RE::MagicMenu::MENU_NAME));
            static unsigned previous{}, remaining{};
            const unsigned menus = inspect ? unsigned(ui->IsMenuOpen(RE::StatsMenu::MENU_NAME)) |
                (unsigned(ui->IsMenuOpen(RE::MagicMenu::MENU_NAME)) << 1) : 0;
            if (menus != previous) { previous = menus; remaining = 4; }
            const bool sample = inspect && (remaining || host->PresentCount() % 600 == 0);
            if (sample) {
                if (remaining) { --remaining; }
                menuDrawProbe = {}; menuDrawProbe.active = true;
                host->LogNativeUIState("menu-interface-begin", false);
            }
            {
                TheosRenderPipeline::WorldAttachedUI::ScopedInterfaceDraw worldUIScope;
                func(a1);
            }
            if (sample) {
                menuDrawProbe.active = false;
                logger::info("[MenuDraw] frame={} stats={} magic={} draws={} indexed={} onLayer={} rejectedContext={} passActive={} targetBound={}",
                    host->PresentCount(), bool(menus & 1), bool(menus & 2), menuDrawProbe.draws, menuDrawProbe.indexed,
                    menuDrawProbe.layer, menuDrawProbe.rejected, host->NativeUIPassActive(), host->NativeUITargetBound());
                host->LogNativeUIState("menu-interface-end", false);
            }
        }
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BSGraphics_Renderer_Begin_UpdateJitter
	{
		static void thunk(BSGraphics::State* a_state)
		{
			ScopedRenderDimensions renderSizeScope;
			func(a_state);
			// Stepped aside (NVIDIA Smooth Motion): Skyrim keeps its own TAA and jitter.
			if (NvidiaHost::GetSingleton()->SteppedAside()) { return; }
			auto upscaler = RenderPipeline::GetSingleton();
			auto* performance = PerformanceTuning::GetSingleton();
			performance->BeginRouteFrame();
			performance->BeginD3D11Frame(
				upscaler->mDevice,
				upscaler->mContext,
				upscaler->mRenderedFrameCount + 1);
			upscaler->mGraphicsState = a_state;
			++upscaler->mRenderedFrameCount;
			TheosRenderPipeline::EngineScreenshot::OnFrameBegin();
			// The TAA singleton is unavailable during early initialization. Keep
			// its pass disabled once it exists; NVIDIA receives jittered input.
			// While Skyrim asks for a save's thumbnail it may run (SaveThumbnailTAA.h).
			static TheosRenderPipeline::SaveThumbnailTAA saveThumbnail;
			static REL::Relocation<std::uint32_t*> saveScreenshotRequested{ REL::RelocationID(517224, 403755) };
			auto* saveUI = RE::UI::GetSingleton();
			const bool gameplay = !(saveUI && saveUI->GameIsPaused());
			const auto save = saveThumbnail.Next(gameplay && *saveScreenshotRequested != 0);
			using SaveEvent = TheosRenderPipeline::SaveThumbnailTAA::Event;
			if (save.event == SaveEvent::Started) {
				logger::info("[Save] Skyrim asked for a save thumbnail; its TAA runs until it is drawn");
			} else if (save.event == SaveEvent::Finished) {
				logger::info("[Save] save thumbnail drawn after {} frame(s); game TAA off again", save.frames);
			} else if (save.event == SaveEvent::GaveUp) {
				logger::warn("[Save] save thumbnail still pending after {} frames with TAA on; game TAA off again. "
					"A save may wait for a menu (bDoDepthOfField=1 works around it)", save.frames - 1);
			}
			if (save.taa) {
				if (!GetGameTAA()) { SetGameTAA(true); }
			} else if (GetGameTAA()) {
				SetGameTAA(false);
				static bool logged = false;
				if (!logged) {
					logged = true;
					logger::info("Game TAA disabled for the NVIDIA host");
				}
			}
			if (upscaler->IsEnabled() && upscaler->mEnableJitter) {
				float x = 0.0f;
				float y = 0.0f;
				upscaler->GetJitters(&x, &y);
				float w = float(upscaler->mRenderSizeX);
				float h = float(upscaler->mRenderSizeY);
				a_state->jitter[0] = -2 * x / w;
				a_state->jitter[1] = 2 * y / h;
				upscaler->SetJitterOffsets(-x, -y);
			} else {
				a_state->jitter[0] = 0;
				a_state->jitter[1] = 0;
				upscaler->SetJitterOffsets(0, 0);
			}
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// Override only the renderer's GetClientRect call, changing its width and
	// height to the source render extent. Scaleform layout and renderer setup
	// therefore agree without lying to focus, resize, or window-management code.
	struct BSGraphics_Renderer_GetClientRect
	{
		static BOOL WINAPI thunk(HWND a_window, LPRECT a_rect)
		{
			const auto result = func(a_window, a_rect);
			auto* nvidiaHost = NvidiaHost::GetSingleton();
			if (nvidiaHost->ProxyActive() && nvidiaHost->UpscalerReady() && a_rect &&
				a_window == nvidiaHost->GameWindow()) {
				const auto nativeWidth = a_rect->right - a_rect->left;
				const auto nativeHeight = a_rect->bottom - a_rect->top;
				a_rect->right = a_rect->left + static_cast<LONG>(nvidiaHost->RenderWidth());
				a_rect->bottom = a_rect->top + static_cast<LONG>(nvidiaHost->RenderHeight());

				static std::atomic_bool logged{ false };
				if (!logged.exchange(true)) {
					logger::info(
						"[NvidiaHost] renderer client extent overridden {}x{} -> {}x{} at renderer callsite",
						nativeWidth,
						nativeHeight,
						nvidiaHost->RenderWidth(),
						nvidiaHost->RenderHeight());
				}
			}
			return result;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	static void Install()
	{
		const auto* profile = TheosRenderPipeline::SkyrimRuntime::Find(REL::Module::get().version());
		if (!profile) {
			util::report_and_fail("No verified hook profile for this Skyrim runtime.");
		}
		const auto& offsets = profile->hooks;
		if (TheosRenderPipeline::CommunityShaders::Active()) {
			stl::write_thunk_call<BSGraphics_Renderer_Init_InitD3D>(REL::RelocationID(75595, 77226).address() + offsets.initD3D);
			TheosRenderPipeline::InstallUpscalerDeviceHooks(reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr)));
			TheosRenderPipeline::LoadingArtwork::Install();
			TheosRenderPipeline::EngineScreenshot::Install();

			return;
		}
		{
			// Validate all sites before publishing
			// any patch; retain the original calling convention through a tail jump.
			const auto mouseSite = REL::RelocationID(50604, 51498).address() + offsets.cursorBounds;
			const auto screenSite = REL::RelocationID(75590, 77397).address() + offsets.screenSize;
			const auto dimensionsSite = REL::RelocationID(99938, 106583).address() + offsets.engineDimensions;
			const auto mistSite = REL::RelocationID(51855, 52727).address() + offsets.mistBackground;
			const auto worldSite = REL::RelocationID(79947, 82084).address() + offsets.worldCompletion;
			if (*reinterpret_cast<const std::uint8_t*>(mouseSite) != 0xE8 ||
				*reinterpret_cast<const std::uint8_t*>(screenSite) != 0xE8 ||
				*reinterpret_cast<const std::uint8_t*>(dimensionsSite) != 0xE8 ||
				*reinterpret_cast<const std::uint8_t*>(mistSite) != 0xE8 ||
				*reinterpret_cast<const std::uint8_t*>(worldSite) != 0xE8) {
				util::report_and_fail("Native input/loading call sites do not match this Skyrim runtime; refusing an incomplete source host.");
			}
			const auto originalTarget = [](std::uintptr_t site) {
				std::int32_t relative{};
				std::memcpy(&relative, reinterpret_cast<const void*>(site + 1), sizeof(relative));
				return site + 5 + relative;
			};
			using namespace TheosRenderPipeline::NativeInput;
			static Thunk mouse{ Target::CursorBounds, &extentWord, originalTarget(mouseSite) };
			static Thunk screen{ Target::ScreenSize, &extentWord, originalTarget(screenSite) };
			static_assert(offsetof(RE::BSGraphics::State, screenWidth) == 0x24);
			static_assert(offsetof(RE::BSGraphics::State, screenHeight) == 0x28);
			static_assert(offsetof(RE::BSGraphics::State, frameBufferViewport) == 0x2C);
			static EngineDimensionsThunk dimensions{ &extentWord,
				&RE::BSGraphics::State::GetSingleton()->screenWidth, originalTarget(dimensionsSite) };
			SKSE::GetTrampoline().write_call<5>(mouseSite, mouse.getCode());
			SKSE::GetTrampoline().write_call<5>(screenSite, screen.getCode());
			SKSE::GetTrampoline().write_call<5>(dimensionsSite, dimensions.getCode());
			hooksInstalled = true;
			logger::info("[NativeInput] cursor bounds, screen-size and engine dimension hooks installed");
			stl::write_thunk_call<MistMenuPostDisplayBackground>(mistSite);
			stl::write_thunk_call<MainDrawWorldCompletion>(worldSite);
			logger::info("[NativeUIRoute] world completion boundary installed at runtime RVA 0x{:X}",
				worldSite - REL::Module::get().base());
			logger::info("[LoadingUI] MistMenu background boundary installed at runtime RVA 0x{:X}",
				mistSite - REL::Module::get().base());
		}
		// InitD3D runs after the swapchain exists; used to register the menu
		// handler and create the DLSS feature.
		stl::write_thunk_call<BSGraphics_Renderer_Init_InitD3D>(REL::RelocationID(75595, 77226).address() + offsets.initD3D);
		// Hook swapchain creation through the IAT so CreateTexture2D is
		// detoured before the depth and motion vector targets are created.
		auto moduleBase = (uintptr_t)GetModuleHandleW(nullptr);
		TheosRenderPipeline::InstallUpscalerDeviceHooks(moduleBase);
		const auto clientRectOffset = offsets.rendererClientRect;
		stl::write_thunk_call<BSGraphics_Renderer_GetClientRect, 6>(
			REL::RelocationID(75460, 77245).address() + clientRectOffset);
		TheosRenderPipeline::InstallImportHook(moduleBase, "user32.dll", "GetClientRect", &hk_GetClientRect, ptrGetClientRect);

		// Setup our own jitters
		stl::write_thunk_call<BSGraphics_Renderer_Begin_UpdateJitter>(REL::RelocationID(75460, 77245).address() + offsets.updateJitter);
		// Always enable TAA jitters, even without TAA
		static REL::Relocation<uintptr_t> updateJitterHook{ REL::RelocationID(75709, 77518) };          // D7CFB0, DB96E0
		static REL::Relocation<uintptr_t> buildCameraStateDataHook{ REL::RelocationID(75711, 77520) };  // D7D130, DB9850
		uint8_t                           patch1[] = { 0x90, 0x90, 0x90, 0x90, 0x90, 0x90 };
		uint8_t                           patch2[] = { 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90 };
		REL::safe_write<uint8_t>(updateJitterHook.address() + offsets.jitterBranch, patch1);
		REL::safe_write<uint8_t>(buildCameraStateDataHook.address() + offsets.cameraBranch, patch2);

		// Frame generation input capture points.
		stl::write_thunk_call<Main_RenderWorld>(REL::RelocationID(35560, 36559).address() + offsets.renderWorld);
		stl::detour_thunk<MenuManagerDrawInterfaceStart>(REL::RelocationID(79947, 82084));
		stl::detour_thunk<Inventory3DManagerRender>(REL::RelocationID(50882, 51755));
		TheosRenderPipeline::LoadingArtwork::Install();
		TheosRenderPipeline::EngineScreenshot::Install();
		TheosRenderPipeline::WorldAttachedUI::InstallStartupHooks();


			logger::info("[NvidiaHost] source NVIDIA runtime selected");

		logger::info("Installed upscaler hooks");
	}
};

void InstallUpscalerHooks()
{
	UpscalerHooks::Install();
}
