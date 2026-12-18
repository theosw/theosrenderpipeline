#include "FrameGen/CommunityShaderFrame.h"
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

using Microsoft::WRL::ComPtr;
using TheosRenderPipeline::CommunityShaderFrame;
using TheosRenderPipeline::D3D11ContextIsolation;
static void Require(bool ok, const char* why) { if (!ok) { std::fprintf(stderr, "FAIL: %s\n", why); std::exit(1); } }
static void Check(HRESULT hr, const char* why) { if (FAILED(hr)) { std::fprintf(stderr, "%08lx: ", hr); } Require(SUCCEEDED(hr), why); }

static ComPtr<ID3D11Texture2D> Texture(ID3D11Device* device, UINT width, UINT height, UINT bindings,
    const std::vector<float>& values = {}, DXGI_FORMAT format = DXGI_FORMAT_R32_FLOAT)
{
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width; desc.Height = height; desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
    desc.Format = format; desc.BindFlags = bindings;
    D3D11_SUBRESOURCE_DATA initial{values.data(), width * 4, 0};
    ComPtr<ID3D11Texture2D> result;
    Check(device->CreateTexture2D(&desc, values.empty() ? nullptr : &initial, &result), "texture");
    return result;
}

static std::vector<float> Pixels(ID3D11DeviceContext* context, ID3D11Texture2D* texture)
{
    Require(texture != nullptr, "readback texture exists");
    ComPtr<ID3D11Device> device; context->GetDevice(&device);
    D3D11_TEXTURE2D_DESC desc{}; texture->GetDesc(&desc);
    desc.Usage = D3D11_USAGE_STAGING; desc.BindFlags = desc.MiscFlags = 0; desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> staging; Check(device->CreateTexture2D(&desc, nullptr, &staging), "staging");
    context->CopyResource(staging.Get(), texture);
    D3D11_MAPPED_SUBRESOURCE mapped{}; Check(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped), "map");
    std::vector<float> result(desc.Width * desc.Height);
    for (UINT y = 0; y < desc.Height; ++y) {
        std::memcpy(result.data() + y * desc.Width, static_cast<const char*>(mapped.pData) + y * mapped.RowPitch, desc.Width * 4);
    }
    context->Unmap(staging.Get(), 0);
    return result;
}

static unsigned dispatches{};
static void STDMETHODCALLTYPE Dispatch(ID3D11DeviceContext* context, UINT x, UINT y, UINT z)
{
    ++dispatches; context->Dispatch(x, y, z);
}

static void TestBottledMotion(ID3D11Device* device, ID3D11DeviceContext* context)
{
    // The game and Bottled own full-size textures. Only the top left 10x4
    // region of these 16x8 allocations is active at this render scale.
    constexpr auto rg = DXGI_FORMAT_R16G16_FLOAT;
    auto motion = Texture(device, 16, 8, D3D11_BIND_SHADER_RESOURCE, std::vector<float>(128, 0), rg);
    auto depth = Texture(device, 16, 8, D3D11_BIND_SHADER_RESOURCE, std::vector<float>(128, 1));
    auto mask = Texture(device, 16, 8, D3D11_BIND_UNORDERED_ACCESS, {}, DXGI_FORMAT_R8_UNORM);
    auto alpha = Texture(device, 16, 8, D3D11_BIND_UNORDERED_ACCESS, {}, DXGI_FORMAT_R8_UNORM);
    auto filtered = Texture(device, 16, 8, D3D11_BIND_UNORDERED_ACCESS, {}, rg);
    ComPtr<ID3D11ShaderResourceView> motionView, depthView;
    Check(device->CreateShaderResourceView(motion.Get(), nullptr, &motionView), "Bottled motion SRV");
    Check(device->CreateShaderResourceView(depth.Get(), nullptr, &depthView), "Bottled depth SRV");
    ComPtr<ID3D11UnorderedAccessView> maskView, alphaView, filteredView;
    Check(device->CreateUnorderedAccessView(mask.Get(), nullptr, &maskView), "mask UAV");
    Check(device->CreateUnorderedAccessView(alpha.Get(), nullptr, &alphaView), "transparency UAV");
    Check(device->CreateUnorderedAccessView(filtered.Get(), nullptr, &filteredView), "motion UAV");
    constexpr char program[] = R"(
        Texture2D<float2> motion : register(t2);
        Texture2D<float> depth : register(t3);
        RWTexture2D<float2> result : register(u2);
        [numthreads(8,8,1)] void main(uint3 p : SV_DispatchThreadID) {
            if (p.x < 10 && p.y < 4) result[p.xy] = motion[p.xy] + float2(depth[p.xy], 0);
        })";
    ComPtr<ID3DBlob> code;
    Check(D3DCompile(program, sizeof(program) - 1, nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &code, nullptr), "encode shader");
    ComPtr<ID3D11ComputeShader> shader;
    Check(device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &shader), "encode CS");
    ID3D11ShaderResourceView* inputs[]{motionView.Get(), depthView.Get()};
    ID3D11UnorderedAccessView* outputs[]{maskView.Get(), alphaView.Get(), filteredView.Get()};
    const auto bind = [&] {
        context->CSSetShader(shader.Get(), nullptr, 0);
        context->CSSetShaderResources(2, 2, inputs);
        context->CSSetUnorderedAccessViews(0, 3, outputs, nullptr);
    };
    CommunityShaderFrame frame;
    const auto begin = [&](unsigned id, bool watch) {
        Check(frame.CaptureGuides(context, id, motion.Get(), depth.Get(), {10, 4}, {16, 8}, watch), "Bottled guides");
        bind();
    };
    begin(1, false);
    frame.ObserveBottledMotion(context, 2, 1, 1);
    Require(!frame.BottledMotion(), "disabled by default");
    begin(2, true);
    frame.ObserveBottledMotion(context, 1, 1, 1);
    context->CSSetShaderResources(3, 1, inputs);
    frame.ObserveBottledMotion(context, 2, 1, 1);
    bind();
    ID3D11UnorderedAccessView* missing{};
    context->CSSetUnorderedAccessViews(2, 1, &missing, nullptr);
    frame.ObserveBottledMotion(context, 2, 1, 1);
    Require(!frame.BottledMotion(), "wrong dispatch, unrelated depth and absent DLSS output rejected");
    bind();
    frame.ObserveBottledMotion(context, 2, 1, 1);
    context->Dispatch(2, 1, 1);
    context->ClearState();
    Require(frame.BottledMotion() == filtered.Get(), "Bottled output retained after the producer unbinds");
    auto shared = Texture(device, 10, 4, D3D11_BIND_SHADER_RESOURCE, {}, rg);
    Check(TheosRenderPipeline::D3D11FrameCopy::Color(context, frame.BottledMotion(), shared.Get(), {10, 4}), "FG motion copy");
    for (float pixel : Pixels(context, shared.Get())) {
        Require(std::bit_cast<unsigned>(pixel) == 0x00003c00u, "FG receives the new half-float (1,0) from this dispatch");
    }
    Require(Pixels(context, frame.Motion()) == std::vector<float>(40, 0), "original NR motion stays unchanged");
    frame.Consume();
    Require(!frame.BottledMotion(), "consumed output released");
    begin(3, true);
    frame.ObserveBottledMotion(context, 2, 1, 1);
    frame.ObserveBottledMotion(context, 2, 1, 1);
    Require(!frame.BottledMotion(), "ambiguous match falls back");
    begin(4, true);
    frame.ObserveBottledMotion(context, 2, 1, 1);
    begin(5, true);
    Require(!frame.BottledMotion(), "skipped frame cannot supply stale motion");
    frame.ObserveBottledMotion(context, 2, 1, 1);
    frame.ResetAfterRetirement();
    Require(!frame.BottledMotion(), "resize releases producer references");
    context->ClearState();
}

int main()
{
    ComPtr<ID3D11Device> device; ComPtr<ID3D11DeviceContext> context;
    const D3D_FEATURE_LEVEL levels[]{D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    Check(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, levels, 2,
        D3D11_SDK_VERSION, &device, nullptr, &context), "WARP device");
    TestBottledMotion(device.Get(), context.Get());
    {
        // Bottled's reverse-Z path replaces kMAIN with float depth plus stencil.
        // Exercise the entire guide capture, including its source DSV isolation.
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = 8; desc.Height = 4; desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
        desc.Format = DXGI_FORMAT_R32G8X24_TYPELESS;
        desc.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
        ComPtr<ID3D11Texture2D> reversed;
        Check(device->CreateTexture2D(&desc, nullptr, &reversed), "reverse-Z depth texture");
        D3D11_DEPTH_STENCIL_VIEW_DESC view{};
        view.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT; view.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
        ComPtr<ID3D11DepthStencilView> dsv;
        Check(device->CreateDepthStencilView(reversed.Get(), &view, &dsv), "reverse-Z depth view");
        auto motion = Texture(device.Get(), 8, 4, D3D11_BIND_SHADER_RESOURCE, std::vector<float>(32, 0.125f));
        CommunityShaderFrame frame;
        for (unsigned index = 0; index < 2; ++index) {
            const float value = index ? 0.125f : 0.875f;
            context->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, value, 0xAB);
            context->OMSetRenderTargets(0, nullptr, dsv.Get());
            Check(frame.CaptureGuides(context.Get(), index + 1, motion.Get(), reversed.Get(), {5, 3}, {8, 4}),
                "reverse-Z guides available");
            const auto copied = Pixels(context.Get(), frame.Depth());
            Require(copied.size() == 15, "reverse-Z active rectangle cropped");
            for (float pixel : copied) { Require(pixel == value, "depth copied unchanged with stencil excluded"); }
            ComPtr<ID3D11DepthStencilView> restored;
            context->OMGetRenderTargets(0, nullptr, &restored);
            Require(restored == dsv, "producer reverse-Z DSV binding restored");
            frame.Consume();
        }
        Require(frame.GuideRefusal().empty(), "accepted guides record no refusal");
        // A producer depth layout the capture has no view for must be named in
        // the log, as the first reverse-Z build's was not (0.3.0).
        desc.Format = DXGI_FORMAT_R16_TYPELESS;
        ComPtr<ID3D11Texture2D> shallow;
        Check(device->CreateTexture2D(&desc, nullptr, &shallow), "16-bit depth texture");
        Require(frame.CaptureGuides(context.Get(), 3, motion.Get(), shallow.Get(), {5, 3}, {8, 4}) == E_INVALIDARG &&
            !frame.Depth(), "unsupported producer depth refused");
        const auto& refusal = frame.GuideRefusal();
        Require(refusal.starts_with("depth copy hr=0x80070057 at source depth format") &&
            refusal.find("source=[8x4 format=53") != std::string::npos &&
            refusal.find("sourceDevice=same") != std::string::npos, "the refusal names the stage, the check and the producer's layout");
        context->ClearState();
    }
    std::vector<float> values(32);
    for (UINT i = 0; i < values.size(); ++i) { values[i] = float(i + 1) / 64; }
    auto motion = Texture(device.Get(), 8, 4, D3D11_BIND_SHADER_RESOURCE, values);
    auto depth = Texture(device.Get(), 8, 4, D3D11_BIND_SHADER_RESOURCE, values);
    auto world = Texture(device.Get(), 8, 4, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, values);
    auto ui = Texture(device.Get(), 8, 4, D3D11_BIND_SHADER_RESOURCE, std::vector<float>(32, 2));
    auto output = Texture(device.Get(), 8, 4, D3D11_BIND_UNORDERED_ACCESS, std::vector<float>(32, -7));
    ComPtr<ID3D11RenderTargetView> worldRTV; Check(device->CreateRenderTargetView(world.Get(), nullptr, &worldRTV), "world RTV");
    ComPtr<ID3D11ShaderResourceView> sceneSRV, uiSRV;
    Check(device->CreateShaderResourceView(world.Get(), nullptr, &sceneSRV), "scene SRV");
    Check(device->CreateShaderResourceView(ui.Get(), nullptr, &uiSRV), "UI SRV");
    ComPtr<ID3D11UnorderedAccessView> outputUAV; Check(device->CreateUnorderedAccessView(output.Get(), nullptr, &outputUAV), "output UAV");
    constexpr char program[] = "Texture2D<float> scene:register(t0); Texture2D<float> ui:register(t1); RWTexture2D<float> result:register(u0); cbuffer C:register(b0){float gain;}; [numthreads(4,2,1)] void main(uint3 p:SV_DispatchThreadID){result[p.xy]=scene.Load(int3(p.xy,0))*gain+ui.Load(int3(p.xy,0));}";
    ComPtr<ID3DBlob> code;
    Check(D3DCompile(program, sizeof(program) - 1, nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &code, nullptr), "display shader code");
    ComPtr<ID3D11ComputeShader> shader;
    Check(device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &shader), "display shader");
    const float constants[]{3, 0, 0, 0};
    D3D11_BUFFER_DESC bufferDesc{}; bufferDesc.ByteWidth = sizeof(constants); bufferDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_SUBRESOURCE_DATA constantData{constants, 0, 0};
    ComPtr<ID3D11Buffer> cb; Check(device->CreateBuffer(&bufferDesc, &constantData, &cb), "display constants");
    const D3D11_VIEWPORT viewport{1, 2, 3, 4, 0.2f, 0.8f};
    context->RSSetViewports(1, &viewport);
    context->OMSetRenderTargets(1, worldRTV.GetAddressOf(), nullptr);
    context->PSSetShaderResources(4, 1, uiSRV.GetAddressOf());
    context->CSSetShader(shader.Get(), nullptr, 0);
    context->CSSetConstantBuffers(0, 1, cb.GetAddressOf());
    context->CSSetUnorderedAccessViews(0, 1, outputUAV.GetAddressOf(), nullptr);

    CommunityShaderFrame frame;
    Check(frame.CaptureGuides(context.Get(), 1, motion.Get(), depth.Get(), {4, 2}, {8, 4}), "guides");
    Check(frame.CaptureScene(context.Get(), world.Get()), "scene bound as producer RTV");
    ComPtr<ID3D11RenderTargetView> restoredRTV; ComPtr<ID3D11ShaderResourceView> restoredPS;
    ComPtr<ID3D11ComputeShader> restoredShader; ComPtr<ID3D11Buffer> restoredCB;
    ComPtr<ID3D11UnorderedAccessView> restoredUAV;
    context->OMGetRenderTargets(1, &restoredRTV, nullptr); context->PSGetShaderResources(4, 1, &restoredPS);
    context->CSGetShader(&restoredShader, nullptr, nullptr); context->CSGetConstantBuffers(0, 1, &restoredCB);
    context->CSGetUnorderedAccessViews(0, 1, &restoredUAV);
    D3D11_VIEWPORT restoredViewport{}; UINT count = 1; context->RSGetViewports(&count, &restoredViewport);
    Require(restoredRTV == worldRTV && restoredPS == uiSRV && restoredShader == shader && restoredCB == cb &&
        restoredUAV == outputUAV && count == 1 && std::memcmp(&viewport, &restoredViewport, sizeof(viewport)) == 0,
        "graphics and compute state restored after both captures");
    {
        D3D11ContextIsolation::Scope first{frame.Isolation(), context.Get()}; Require(bool(first), "outer isolation");
        D3D11ContextIsolation::Scope nested{frame.Isolation(), context.Get()}; Require(!nested, "nested isolation rejected without restoring outer state");
    }
    ComPtr<ID3D11DeviceContext> deferred; Check(device->CreateDeferredContext(0, &deferred), "deferred context");
    Require(!frame.Isolation().Begin(deferred.Get()), "deferred context rejected");
    const std::vector<float> overwritten(32, 666);
    context->UpdateSubresource(motion.Get(), 0, nullptr, overwritten.data(), 32, 0);
    context->UpdateSubresource(depth.Get(), 0, nullptr, overwritten.data(), 32, 0);
    context->UpdateSubresource(world.Get(), 0, nullptr, overwritten.data(), 32, 0);
    const auto motionPixels = Pixels(context.Get(), frame.Motion());
    const auto depthPixels = Pixels(context.Get(), frame.Depth());
    Require(motionPixels.size() == 8 && depthPixels == motionPixels, "tight guide snapshots");
    for (UINT y = 0; y < 2; ++y) { for (UINT x = 0; x < 4; ++x) {
        Require(motionPixels[y * 4 + x] == values[y * 8 + x], "guides survive producer overwrite");
    } }
    D3D11_TEXTURE2D_DESC presentation{}; output->GetDesc(&presentation);
    Require(Pixels(context.Get(), frame.Hudless(presentation)) == values, "world snapshot survives later writes");
    Require(frame.CaptureGuides(context.Get(), 1, motion.Get(), depth.Get(), {4, 2}, {8, 4}) == S_FALSE, "duplicate boundary preserves original frame");

    context->OMSetRenderTargets(0, nullptr, nullptr);
    ID3D11ShaderResourceView* sourceViews[]{sceneSRV.Get(), uiSRV.Get()};
    context->CSSetShaderResources(0, 2, sourceViews);
    Require(frame.CaptureDisplayTransform(context.Get(), 2, 2, 1, Dispatch) == S_FALSE,
        "texture slots alone do not identify the producer's UI");
    frame.SetUIBoundary(ui.Get());
    Require(!frame.Hudless(presentation), "separate UI requires a confirmed display conversion even with identical formats");
    Require(frame.CaptureDisplayTransform(deferred.Get(), 2, 2, 1, Dispatch) == S_FALSE, "deferred dispatch ignored");
    Require(frame.CaptureDisplayTransform(context.Get(), 2, 2, 2, Dispatch) == S_FALSE, "unrelated dispatch shape ignored");
    auto extra = Texture(device.Get(), 8, 4, D3D11_BIND_UNORDERED_ACCESS, std::vector<float>(32, 41));
    ComPtr<ID3D11UnorderedAccessView> extraUAV; Check(device->CreateUnorderedAccessView(extra.Get(), nullptr, &extraUAV), "extra UAV");
    context->CSSetUnorderedAccessViews(1, 1, extraUAV.GetAddressOf(), nullptr);
    Require(frame.CaptureDisplayTransform(context.Get(), 2, 2, 1, Dispatch) == S_FALSE && dispatches == 0, "multi-output pass never replayed");
    ID3D11UnorderedAccessView* nullUAV{}; context->CSSetUnorderedAccessViews(1, 1, &nullUAV, nullptr);
    Check(frame.CaptureDisplayTransform(context.Get(), 2, 2, 1, Dispatch), "UI-free display conversion");
    Require(dispatches == 1, "one private replay");
    ComPtr<ID3D11ShaderResourceView> restoredScene, restoredUI;
    context->CSGetShaderResources(0, 1, &restoredScene); context->CSGetShaderResources(1, 1, &restoredUI);
    context->CSGetUnorderedAccessViews(0, 1, restoredUAV.ReleaseAndGetAddressOf());
    Require(restoredScene == sceneSRV && restoredUI == uiSRV && restoredUAV == outputUAV, "producer dispatch bindings restored");
    Require(Pixels(context.Get(), output.Get()) == std::vector<float>(32, -7), "private replay never writes original destination");
    Require(!frame.ConfirmPresentationCopy(extra.Get()), "unrelated presentation copy not accepted");
    Require(!frame.Hudless(presentation), "unconfirmed conversion not published");
    Dispatch(context.Get(), 2, 2, 1);
    Require(frame.ConfirmPresentationCopy(output.Get()), "conversion selected by actual presentation source");
    auto encoded = Pixels(context.Get(), frame.Hudless(presentation));
    for (UINT i = 0; i < values.size(); ++i) { Require(encoded[i] == values[i] * 3, "same color conversion without UI"); }
    Require(dispatches == 2 && Pixels(context.Get(), output.Get()) == std::vector<float>(32, 2000), "original composite evaluated once with original scene and UI");
    Require(Pixels(context.Get(), ui.Get()) == std::vector<float>(32, 2) &&
        Pixels(context.Get(), extra.Get()) == std::vector<float>(32, 41), "UI and other producer resources unchanged");
    presentation.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    Require(!frame.Hudless(presentation), "different display encoding rejected");
    frame.Consume(); Require(!frame.Ready() && !frame.Hudless(presentation), "completed frame consumed once");
    Require(frame.CaptureDisplayTransform(context.Get(), 2, 2, 1, Dispatch) == S_FALSE, "consumed frame not replayed");
    Require(FAILED(frame.CaptureGuides(context.Get(), 2, motion.Get(), depth.Get(), {9, 2}, {8, 4})) && !frame.Motion(), "invalid new frame cannot expose old guides");
    Require(frame.GuideRefusal().starts_with("inputs: render=9x2 output=8x4"), "an impossible extent is named");
    context->ClearState();
    Check(frame.CaptureGuides(context.Get(), 3, motion.Get(), depth.Get(), {3, 2}, {6, 4}), "resize guides");
    Check(frame.CaptureScene(context.Get(), world.Get()), "resize scene");
    presentation.Width = 6; presentation.Height = 4; presentation.Format = DXGI_FORMAT_R32_FLOAT;
    Require(Pixels(context.Get(), frame.Hudless(presentation)) == std::vector<float>(24, 666), "resized frame uses fresh scene without old conversion");
    frame.ResetAfterRetirement(); Require(!frame.Ready() && !frame.Motion() && !frame.Depth(), "retired resources no longer exposed");
    {
        // The engine's screen blood and a producer's lens effects are drawn on
        // the completed scene after its capture. One refresh before the menus
        // takes them; nothing later may, because menus share a direct framebuffer.
        const auto fill = [&](float value) {
            const std::vector<float> pixels(32, value);
            context->UpdateSubresource(world.Get(), 0, nullptr, pixels.data(), 32, 0);
        };
        D3D11_TEXTURE2D_DESC full{}; world->GetDesc(&full);
        CommunityShaderFrame late;
        Require(late.RefreshScene(context.Get()) == S_FALSE, "no captured scene, nothing to refresh");
        fill(1);
        Check(late.CaptureGuides(context.Get(), 1, motion.Get(), depth.Get(), {4, 2}, {8, 4}), "late guides");
        Check(late.CaptureScene(context.Get(), world.Get()), "late scene");
        fill(9);
        context->OMSetRenderTargets(1, worldRTV.GetAddressOf(), nullptr);
        context->CSSetShader(shader.Get(), nullptr, 0);
        Require(Pixels(context.Get(), late.Hudless(full)) == std::vector<float>(32, 1), "snapshot predates the lens");
        Require(late.RefreshScene(context.Get()) == S_OK, "refresh from the scene bound as render target");
        Require(late.RefreshScene(context.Get()) == S_FALSE, "one refresh per captured scene");
        ComPtr<ID3D11RenderTargetView> boundRTV; ComPtr<ID3D11ComputeShader> boundShader;
        context->OMGetRenderTargets(1, &boundRTV, nullptr); context->CSGetShader(&boundShader, nullptr, nullptr);
        Require(boundRTV == worldRTV && boundShader == shader, "refresh leaves the pipeline untouched");
        Require(Pixels(context.Get(), late.Hudless(full)) == std::vector<float>(32, 9), "snapshot holds what was drawn after the capture");
        fill(666);
        Require(late.RefreshScene(context.Get()) == S_FALSE &&
            Pixels(context.Get(), late.Hudless(full)) == std::vector<float>(32, 9), "menus drawn later never reach the snapshot");
        late.Consume();

        // The interface completed without a refresh: the scene may hold menus.
        fill(2);
        Check(late.CaptureGuides(context.Get(), 2, motion.Get(), depth.Get(), {4, 2}, {8, 4}), "guides before a closed scene");
        Check(late.CaptureScene(context.Get(), world.Get()), "scene before a closed scene");
        late.SetUIBoundary(world.Get());
        fill(666);
        Require(late.RefreshScene(context.Get()) == S_FALSE &&
            Pixels(context.Get(), late.Hudless(full)) == std::vector<float>(32, 2), "UI boundary closes the scene");
        late.Consume();

        // A foreign context fails once and keeps the earlier snapshot.
        fill(3);
        Check(late.CaptureGuides(context.Get(), 3, motion.Get(), depth.Get(), {3, 2}, {6, 4}), "guides for a cropped scene");
        Check(late.CaptureScene(context.Get(), world.Get()), "cropped scene");
        fill(4);
        Require(late.RefreshScene(deferred.Get()) == E_NOINTERFACE && late.RefreshScene(context.Get()) == S_FALSE,
            "deferred context rejected without another attempt");
        full.Width = 6;
        Require(Pixels(context.Get(), late.Hudless(full)) == std::vector<float>(24, 3), "failed refresh keeps the snapshot");
        late.Consume();
        Check(late.CaptureGuides(context.Get(), 4, motion.Get(), depth.Get(), {3, 2}, {6, 4}), "guides for a cropped refresh");
        Check(late.CaptureScene(context.Get(), world.Get()), "cropped scene before the lens");
        fill(5);
        Require(late.RefreshScene(context.Get()) == S_OK, "cropped refresh");
        Require(Pixels(context.Get(), late.Hudless(full)) == std::vector<float>(24, 5), "active rectangle refreshed");
        late.Consume();
        Require(late.RefreshScene(context.Get()) == S_FALSE, "consumed frame not refreshed");
        context->ClearState();
    }
    std::puts("CS frame snapshots: guide/scene overwrite, graphics/compute restoration, isolated display conversion, presentation confirmation, single consumption, resize and late scene refresh passed.");
}
