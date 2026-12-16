// The second routing layer on the native device context: an overlay drawing
// there directly is routed, a setter forwarded by a wrapper is routed
// once, and the wrapper's and host's own passes are left alone. Native WARP
// runtime, no debug layer, so D3D11's real (mutable) dispatch table is used.
#include "FrameGen/DeviceContextRoute.h"
#include "D3D11ContextSlots.h"
#include <d3d11_4.h>
#include <wrl/client.h>
#include <array>
#include <cstdio>
#include <cstdlib>

using Microsoft::WRL::ComPtr;
namespace Route = TheosRenderPipeline::DeviceContextRoute;
namespace Slots = TheosRenderPipeline::D3D11ContextSlots;

static void Require(bool ok, const char* why)
{
    if (!ok) { std::fprintf(stderr, "FAIL: %s\n", why); std::exit(1); }
}

static ID3D11DeviceContext* hostContext{};
static ID3D11RenderTargetView* backBuffer{};
static ID3D11RenderTargetView* uiLayer{};
static ID3D11BlendState* producerBlend{};
static ID3D11BlendState* coverageBlend{};
static unsigned routed{};
static const void* lastCaller{};

static D3D11_VIEWPORT Scaled(const D3D11_VIEWPORT& in) { return {in.TopLeftX * 2, in.TopLeftY * 2, in.Width * 2, in.Height * 2, in.MinDepth, in.MaxDepth}; }
static D3D11_RECT Scaled(const D3D11_RECT& in) { return {in.left * 2, in.top * 2, in.right * 2, in.bottom * 2}; }

static bool RouteTargets(ID3D11DeviceContext* context, UINT count, ID3D11RenderTargetView* const* views, ID3D11DepthStencilView* depth, const void* caller)
{
    if (context != hostContext) { return false; }
    ++routed; lastCaller = caller;
    auto* target = count && views && views[0] == backBuffer ? uiLayer : count && views ? views[0] : nullptr;
    Route::Forwarding forwarding;
    context->OMSetRenderTargets(count, count ? &target : nullptr, depth);
    return true;
}
static bool RouteBlend(ID3D11DeviceContext* context, ID3D11BlendState* state, const FLOAT* factors, UINT mask, const void*)
{
    if (context != hostContext) { return false; }
    ++routed;
    Route::Forwarding forwarding;
    context->OMSetBlendState(state == producerBlend ? coverageBlend : state, factors, mask);
    return true;
}
static bool RouteViewports(ID3D11DeviceContext* context, UINT count, const D3D11_VIEWPORT* viewports, const void*)
{
    if (context != hostContext) { return false; }
    ++routed;
    const auto scaled = Scaled(viewports[0]);
    Route::Forwarding forwarding;
    context->RSSetViewports(count, &scaled);
    return true;
}
static bool RouteScissors(ID3D11DeviceContext* context, UINT count, const D3D11_RECT* rects, const void*)
{
    if (context != hostContext) { return false; }
    ++routed;
    const auto scaled = Scaled(rects[0]);
    Route::Forwarding forwarding;
    context->RSSetScissorRects(count, &scaled);
    return true;
}

// A wrapping context in the two setters measured here: record, then forward to the
// device context before returning.
struct Wrapper
{
    ID3D11DeviceContext* inner;
    void RSSetViewports(UINT count, const D3D11_VIEWPORT* viewports) const { inner->RSSetViewports(count, viewports); }
    void RSSetScissorRects(UINT count, const D3D11_RECT* rects) const { inner->RSSetScissorRects(count, rects); }
};
// The first layer's hooks on that wrapper.
static void GameViewport(const Wrapper& wrapper, const D3D11_VIEWPORT& viewport, bool guarded)
{
    const auto scaled = Scaled(viewport);
    if (guarded) { Route::Forwarding forwarding; wrapper.RSSetViewports(1, &scaled); }
    else { wrapper.RSSetViewports(1, &scaled); }
}

static ID3D11RenderTargetView* Bound(ID3D11DeviceContext* context)
{
    ComPtr<ID3D11RenderTargetView> view;
    context->OMGetRenderTargets(1, &view, nullptr);
    return view.Get();
}
static float ViewportWidth(ID3D11DeviceContext* context)
{
    UINT count = 1; D3D11_VIEWPORT viewport{};
    context->RSGetViewports(&count, &viewport);
    return viewport.Width;
}

int main()
{
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    Require(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context)), "native WARP device");
    hostContext = context.Get();
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = desc.Height = 8; desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM; desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> textures[2];
    ComPtr<ID3D11RenderTargetView> views[2];
    for (int i = 0; i < 2; ++i) {
        Require(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &textures[i])) &&
            SUCCEEDED(device->CreateRenderTargetView(textures[i].Get(), nullptr, &views[i])), "targets");
    }
    backBuffer = views[0].Get(); uiLayer = views[1].Get();
    ComPtr<ID3D11BlendState> blends[2];
    D3D11_BLEND_DESC blend{};
    blend.RenderTarget[0] = {TRUE, D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_ZERO, D3D11_BLEND_OP_ADD, 0xF};
    Require(SUCCEEDED(device->CreateBlendState(&blend, &blends[0])), "producer blend");
    blend.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE; blend.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    Require(SUCCEEDED(device->CreateBlendState(&blend, &blends[1])), "coverage blend");
    producerBlend = blends[0].Get(); coverageBlend = blends[1].Get();

    const D3D11_VIEWPORT viewport{0, 0, 4, 4, 0, 1};
    const D3D11_RECT rect{1, 1, 3, 3};
    const auto thisModule = Route::ModuleRange::Of(reinterpret_cast<const void*>(&RouteTargets));
    const auto otherModule = Route::ModuleRange::Of(reinterpret_cast<const void*>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetTickCount")));
    Require(thisModule.Contains(reinterpret_cast<const void*>(&RouteBlend)) && otherModule.begin && !otherModule.Contains(reinterpret_cast<const void*>(&RouteBlend)), "module ranges");
    int onStack{};
    Require(!Route::ModuleRange::Of(&onStack).begin, "memory outside any image has no module");

    Require(!Route::Ensure(hostContext), "nothing is hooked before configuration");
    const Route::Callbacks callbacks{&RouteTargets, &RouteBlend, &RouteViewports, &RouteScissors};
    Route::Configure(callbacks, otherModule, otherModule);
    Require(Route::Ensure(hostContext) && Route::Entries() == 4, "four native entries");
    Require(Route::Ensure(hostContext) && Route::Entries() == 4, "an unchanged table installs nothing");

    const auto overlayDraws = [&](const char* why) {
        routed = 0;
        hostContext->OMSetRenderTargets(1, &backBuffer, nullptr);
        Require(Bound(hostContext) == uiLayer && thisModule.Contains(lastCaller), why);
        hostContext->RSSetViewports(1, &viewport);
        Require(ViewportWidth(hostContext) == 8, why);
        hostContext->RSSetScissorRects(1, &rect);
        UINT count = 1; D3D11_RECT clip{};
        hostContext->RSGetScissorRects(&count, &clip);
        Require(clip.left == 2 && clip.right == 6, why);
        const float factors[4]{};
        hostContext->OMSetBlendState(producerBlend, factors, ~0u);
        ComPtr<ID3D11BlendState> bound; FLOAT got[4]{}; UINT mask{};
        hostContext->OMGetBlendState(&bound, got, &mask);
        Require(bound.Get() == coverageBlend, why);
        Require(routed == 4, why);
    };
    overlayDraws("an overlay on the device context is routed once per call");

    // A call that entered through the game's wrapped context.
    const Wrapper wrapper{hostContext};
    routed = 0;
    GameViewport(wrapper, viewport, true);
    Require(routed == 0 && ViewportWidth(hostContext) == 8, "a forwarded call keeps the first layer's result");
    GameViewport(wrapper, viewport, false);
    Require(routed == 1 && ViewportWidth(hostContext) == 16, "control: without the scope the viewport is scaled twice");

    // D3D11 resets the pipeline through these same entries, with null arguments.
    routed = 0;
    hostContext->ClearState();
    Require(routed == 0 && !Bound(hostContext), "the runtime's own calls are not overlays");

    // Another context of the same device.
    ComPtr<ID3D11DeviceContext> deferred;
    Require(SUCCEEDED(device->CreateDeferredContext(0, &deferred)), "deferred context");
    routed = 0;
    deferred->OMSetRenderTargets(1, &backBuffer, nullptr);
    deferred->RSSetViewports(1, &viewport);
    Require(routed == 0 && Bound(deferred.Get()) == backBuffer && ViewportWidth(deferred.Get()) == 4, "unrelated contexts are untouched");

    // The wrapper's and the host's own passes, recognised by their module.
    for (const bool asWrapper : {true, false}) {
        Route::Configure(callbacks, asWrapper ? thisModule : otherModule, asWrapper ? otherModule : thisModule);
        routed = 0;
        hostContext->OMSetRenderTargets(1, &backBuffer, nullptr);
        hostContext->RSSetViewports(1, &viewport);
        Require(routed == 0 && Bound(hostContext) == backBuffer && ViewportWidth(hostContext) == 4, "own passes reach the real back buffer unscaled");
    }
    Route::Configure(callbacks, otherModule, otherModule);

    // D3D11 moves the context to another table for these.
    ComPtr<ID3D11Multithread> multithread;
    Require(SUCCEEDED(context.As(&multithread)), "multithread interface");
    for (const BOOL enabled : {TRUE, FALSE}) {
        multithread->SetMultithreadProtected(enabled);
        Require(Route::Ensure(hostContext), "followed a protection change");
        overlayDraws("routing survives a protection change");
    }
    ComPtr<ID3D11Device1> device1; ComPtr<ID3D11DeviceContext1> context1;
    Require(SUCCEEDED(device.As(&device1)) && SUCCEEDED(context.As(&context1)), "D3D11.1");
    ComPtr<ID3DDeviceContextState> state, previous;
    const auto level = device->GetFeatureLevel();
    Require(SUCCEEDED(device1->CreateDeviceContextState(0, &level, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device), nullptr, &state)), "context state");
    context1->SwapDeviceContextState(state.Get(), &previous);
    Require(Route::Ensure(hostContext), "followed a state swap");
    overlayDraws("routing survives a state swap");
    context1->SwapDeviceContextState(previous.Get(), nullptr);
    Require(Route::Ensure(hostContext), "followed the swap back");
    overlayDraws("routing survives the swap back");
    context->ClearState();
    std::printf("Device context routing PASS (%zu native entries)\n", Route::Entries());
}
