#include "FrameGen/NeuralObjectCapture.h"
#include "FrameGen/D3D11EntryObservers.h"
#include <d3dcompiler.h>
#include <d3d11sdklayers.h>
#include <array>
#include <string_view>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
using Microsoft::WRL::ComPtr;
using namespace TheosRenderPipeline;
using namespace TheosRenderPipeline::NeuralRendering;
static void Require(bool value,const char* why) { if(!value){std::fprintf(stderr,"FAIL: %s\n",why);std::exit(1);} }
static void Check(HRESULT hr,const char* why) { if(FAILED(hr)){std::fprintf(stderr,"FAIL: %s %08lX\n",why,(unsigned long)hr);std::exit(1);} }
static std::vector<float> Read(ID3D11Device* device,ID3D11DeviceContext* context,ID3D11Texture2D* texture,unsigned channels)
{
    D3D11_TEXTURE2D_DESC d{};texture->GetDesc(&d);d.BindFlags=0;d.Usage=D3D11_USAGE_STAGING;d.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> staging;Check(device->CreateTexture2D(&d,nullptr,&staging),"staging");context->CopyResource(staging.Get(),texture);
    D3D11_MAPPED_SUBRESOURCE map{};Check(context->Map(staging.Get(),0,D3D11_MAP_READ,0,&map),"map");
    std::vector<float> result(d.Width*d.Height*channels);for(UINT y=0;y<d.Height;++y)std::memcpy(result.data()+y*d.Width*channels,(const char*)map.pData+y*map.RowPitch,d.Width*channels*4);
    context->Unmap(staging.Get(),0);return result;
}
// Exercise the same draw boundary as CS without the Skyrim pass classifier.
static void TestWarpDraws(ID3D11Device* device, ID3D11DeviceContext* context,
    ID3D11Texture2D* color, ID3D11Texture2D* depth, ID3D11DepthStencilView* dsv)
{
    static ObjectCapture warp;
    static ID3D11Resource* sceneDepth = depth;
    static unsigned frame = 30, observations{};
    const auto observe = +[](ID3D11DeviceContext* ctx, const std::function<void()>& replay) {
        ++observations;
        Require(warp.Record(ctx, ObjectGroup::Player, frame, {16,16}, sceneDepth, nullptr,
            replay, true, true) == S_OK, "player draw accepted");
    };
    Require(D3D11EntryObservers::EnsureDraws(context, observe), "install CS draw observers");
    Require(D3D11EntryObservers::EnsureDraws(context, observe), "same observer installs only once");
    Require(!D3D11EntryObservers::EnsureDraws(context, +[](ID3D11DeviceContext*, const std::function<void()>&) {}),
        "conflicting observer rejected");

    context->OMSetBlendState(nullptr, nullptr, ~0u);
    context->ClearDepthStencilView(dsv, D3D11_CLEAR_DEPTH, 1, 0);
    context->Draw(3, 0);
    Require(observations == 1 && warp.Current(frame) && !warp.LastBlended(), "one opaque replay");
    for (float pixel : Read(device, context, warp.Current(frame), 1))
        Require(PackedObjectGroup(pixel) == ObjectGroup::Player, "replay sees depth from the original draw");

    // An outer hair shell passes reverse Z but leaves background depth intact.
    // Additive color makes a missing or duplicate game draw visible in readback.
    D3D11_DEPTH_STENCIL_DESC reverse{};
    reverse.DepthEnable = TRUE;
    reverse.DepthFunc = D3D11_COMPARISON_GREATER_EQUAL;
    reverse.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    ComPtr<ID3D11DepthStencilState> state;
    Check(device->CreateDepthStencilState(&reverse, &state), "read-only reverse depth");
    context->OMSetDepthStencilState(state.Get(), 0);
    D3D11_BLEND_DESC blend{};
    auto& rt = blend.RenderTarget[0];
    rt.BlendEnable = TRUE;
    rt.SrcBlend = rt.DestBlend = rt.SrcBlendAlpha = rt.DestBlendAlpha = D3D11_BLEND_ONE;
    rt.BlendOp = rt.BlendOpAlpha = D3D11_BLEND_OP_ADD;
    rt.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    ComPtr<ID3D11BlendState> additive;
    Check(device->CreateBlendState(&blend, &additive), "hair blend");
    context->OMSetBlendState(additive.Get(), nullptr, ~0u);
    const UINT indices[]{3,0,1,2};
    D3D11_BUFFER_DESC ib{};
    ib.ByteWidth = sizeof(indices);
    ib.BindFlags = D3D11_BIND_INDEX_BUFFER;
    ib.Usage = D3D11_USAGE_IMMUTABLE;
    D3D11_SUBRESOURCE_DATA initial{indices};
    ComPtr<ID3D11Buffer> buffer;
    Check(device->CreateBuffer(&ib, &initial, &buffer), "hair indices");
    context->IASetIndexBuffer(buffer.Get(), DXGI_FORMAT_R32_UINT, 0);
    ComPtr<ID3D11RenderTargetView> target;
    context->OMGetRenderTargets(1, &target, nullptr);
    const float black[4]{};
    context->ClearRenderTargetView(target.Get(), black);
    context->ClearDepthStencilView(dsv, D3D11_CLEAR_DEPTH, 0.125f, 0);
    ++frame;
    context->DrawIndexed(3, 1, 0);
    Require(observations == 2 && warp.Current(frame) && warp.LastBlended(), "one blended replay");
    auto pixels = Read(device, context, color, 4);
    auto hair = Read(device, context, warp.Current(frame), 1);
    for (float pixel : hair)
        Require(static_cast<unsigned>(PackedObjectGroup(pixel)) == 6 && PackedObjectDepth(pixel) == 0.25f,
            "blended hair carries player group plus four and shell depth");
    for (float z : Read(device, context, depth, 1)) Require(z == 0.125f, "hair leaves background depth intact");
    for (unsigned i = 0; i < pixels.size(); i += 4) Require(pixels[i] == 0.25f, "original hair drawn once");
    ComPtr<ID3D11BlendState> restored;
    context->OMGetBlendState(&restored, nullptr, nullptr);
    Require(restored == additive, "hair blend state restored");
    warp.Reset();
    sceneDepth = nullptr;
}
int main(int argc, char** argv)
{
    const bool hardware = argc == 2 && std::string_view(argv[1]) == "--hardware";
    Require(argc == 1 || hardware, "supported arguments");
    const auto driver = hardware ? D3D_DRIVER_TYPE_HARDWARE : D3D_DRIVER_TYPE_WARP;
    ComPtr<ID3D11Device> device;ComPtr<ID3D11DeviceContext> context;
    auto hr=D3D11CreateDevice(nullptr,driver,nullptr,D3D11_CREATE_DEVICE_DEBUG,nullptr,0,D3D11_SDK_VERSION,&device,nullptr,&context);
    if(hr==DXGI_ERROR_SDK_COMPONENT_MISSING)hr=D3D11CreateDevice(nullptr,driver,nullptr,0,nullptr,0,D3D11_SDK_VERSION,&device,nullptr,&context);
    Check(hr,"D3D11 device");
    constexpr char source[]=R"(
float4 vs(uint id:SV_VertexID):SV_Position {float2 p=float2((id<<1)&2,id&2);return float4(p*float2(2,-2)+float2(-1,1),0.25,1);}
float4 ps():SV_Target {return float4(0.25,0.5,0.75,1);})";
    ComPtr<ID3DBlob> v,p,e;Check(D3DCompile(source,sizeof(source)-1,nullptr,nullptr,nullptr,"vs","vs_5_0",0,0,&v,&e),"VS");
    Check(D3DCompile(source,sizeof(source)-1,nullptr,nullptr,nullptr,"ps","ps_5_0",0,0,&p,&e),"PS");
    ComPtr<ID3D11VertexShader> vs;ComPtr<ID3D11PixelShader> ps;
    Check(device->CreateVertexShader(v->GetBufferPointer(),v->GetBufferSize(),nullptr,&vs),"create VS");
    Check(device->CreatePixelShader(p->GetBufferPointer(),p->GetBufferSize(),nullptr,&ps),"create PS");
    D3D11_TEXTURE2D_DESC desc{};desc.Width=desc.Height=16;desc.MipLevels=desc.ArraySize=desc.SampleDesc.Count=1;
    desc.Format=DXGI_FORMAT_R32G32B32A32_FLOAT;desc.BindFlags=D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> color,depth;ComPtr<ID3D11RenderTargetView> rtv;ComPtr<ID3D11DepthStencilView> dsv;
    Check(device->CreateTexture2D(&desc,nullptr,&color),"color");Check(device->CreateRenderTargetView(color.Get(),nullptr,&rtv),"RTV");
    desc.Format=DXGI_FORMAT_D32_FLOAT;desc.BindFlags=D3D11_BIND_DEPTH_STENCIL;
    Check(device->CreateTexture2D(&desc,nullptr,&depth),"depth");Check(device->CreateDepthStencilView(depth.Get(),nullptr,&dsv),"DSV");
    D3D11_VIEWPORT viewport{0,0,16,16,0,1};context->RSSetViewports(1,&viewport);
    auto* target=rtv.Get();context->OMSetRenderTargets(1,&target,dsv.Get());
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->VSSetShader(vs.Get(),nullptr,0);context->PSSetShader(ps.Get(),nullptr,0);
    context->ClearDepthStencilView(dsv.Get(),D3D11_CLEAR_DEPTH,1,0);context->Draw(3,0);
    const auto before=Read(device.Get(),context.Get(),color.Get(),4);
    ObjectCapture capture;
    Require(!capture.Current(9),"no uninitialized mask");
    for(unsigned group=1;group<=4;++group){
        const auto frame=10+group;
        Check(capture.Record(context.Get(),static_cast<ObjectGroup>(group),frame,{16,16},depth.Get(),nullptr,[&]{context->Draw(3,0);}),"record opaque group");
        auto* mask=capture.Current(frame);Require(mask&&capture.Draws()==1,"current frame has one captured draw");
        const auto pixels=Read(device.Get(),context.Get(),mask,1);
        for(unsigned i=0;i<256;++i){Require(PackedObjectGroup(pixels[i])==static_cast<ObjectGroup>(group)&&PackedObjectDepth(pixels[i])==0.25f,
            "every pixel packs the exact group and depth");}
        // A warp-only attachment may cover the very same pixels as an NR draw.
        ObjectCapture warp;
        Check(warp.Record(context.Get(),ObjectGroup::Player,frame,{16,16},depth.Get(),nullptr,
            [&]{context->Draw(3,0);},true,true),"record overlapping warp attachment");
        Require(warp.Current(frame) && warp.Current(frame)!=mask,"independent warp capture");
        Require(Read(device.Get(),context.Get(),mask,1)==pixels,"NR guide unchanged by Frame Warp");
        Require(!capture.Current(frame+1),"stale capture rejected");
        ComPtr<ID3D11PixelShader> restored;context->PSGetShader(&restored,nullptr,nullptr);Require(restored.Get()==ps.Get(),"pixel shader restored");
        ComPtr<ID3D11RenderTargetView> restoredTarget;ComPtr<ID3D11DepthStencilView> restoredDepth;
        context->OMGetRenderTargets(1,&restoredTarget,&restoredDepth);Require(restoredTarget.Get()==rtv.Get()&&restoredDepth.Get()==dsv.Get(),"targets restored");
        ComPtr<ID3D11DepthStencilState> restoredState;UINT stencil{};context->OMGetDepthStencilState(&restoredState,&stencil);Require(!restoredState,"default depth state restored");
        Require(Read(device.Get(),context.Get(),color.Get(),4)==before,"capture never changes original color");
    }
    unsigned draws{};
    D3D11_TEXTURE2D_DESC uavDesc{};uavDesc.Width=uavDesc.Height=16;uavDesc.MipLevels=uavDesc.ArraySize=uavDesc.SampleDesc.Count=1;
    uavDesc.Format=DXGI_FORMAT_R32_FLOAT;uavDesc.BindFlags=D3D11_BIND_UNORDERED_ACCESS;
    ComPtr<ID3D11Texture2D> sideEffect;ComPtr<ID3D11UnorderedAccessView> uav;
    Check(device->CreateTexture2D(&uavDesc,nullptr,&sideEffect),"UAV texture");Check(device->CreateUnorderedAccessView(sideEffect.Get(),nullptr,&uav),"UAV");
    auto* rawUav=uav.Get();
    // A count of eight restored RTV slots would make a following UAV at slot 1
    // invalid, even when seven of those RTV pointers were null.
    context->OMSetRenderTargetsAndUnorderedAccessViews(D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL,nullptr,nullptr,1,1,&rawUav,nullptr);
    Require(capture.Record(context.Get(),ObjectGroup::Player,20,{16,16},depth.Get(),nullptr,[&]{++draws;})==S_FALSE&&!draws,"pixel UAV draw is not replayed");
    ID3D11UnorderedAccessView* nullUav{};
    context->OMSetRenderTargetsAndUnorderedAccessViews(D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL,nullptr,nullptr,1,1,&nullUav,nullptr);
    Require(capture.Record(context.Get(),ObjectGroup::World,20,{16,16},depth.Get(),nullptr,[&]{++draws;})==S_FALSE&&!draws,"unclassified objects never replay");
    Require(capture.Record(context.Get(),ObjectGroup::Player,20,{8,8},depth.Get(),nullptr,[&]{++draws;})==S_FALSE&&!draws&&
        capture.LastSkip()==ObjectCapture::Skip::Viewport&&capture.LastViewport().Width==16,"other viewport rejected and reported");
    Require(capture.Record(context.Get(),ObjectGroup::Player,20,{16,16},color.Get(),nullptr,[&]{++draws;})==S_FALSE&&!draws&&
        capture.LastSkip()==ObjectCapture::Skip::DepthTarget,"unrelated depth rejected and reported");
    // Skyrim scales its viewport by the render ratio: 5120 x 2/3 is 3413.33 where
    // the render extent is 3413. A sub-pixel difference is the same viewport.
    D3D11_VIEWPORT fractional{0,0,16.333f,15.6f,0,1};context->RSSetViewports(1,&fractional);
    Require(capture.Record(context.Get(),ObjectGroup::Player,21,{16,16},depth.Get(),nullptr,[&]{++draws;})==S_OK&&draws==1&&
        capture.LastSkip()==ObjectCapture::Skip::None,"fractional render-ratio viewport is captured");
    draws=0;
    D3D11_VIEWPORT oneOff{0,0,17,16,0,1};context->RSSetViewports(1,&oneOff);
    Require(capture.Record(context.Get(),ObjectGroup::Player,21,{16,16},depth.Get(),nullptr,[&]{++draws;})==S_FALSE&&!draws,"a whole-pixel difference is rejected");
    D3D11_VIEWPORT exact{0,0,16,16,0,1};context->RSSetViewports(1,&exact);
    // Lighting draws after a depth prepass test without writing; they are captured.
    // A draw that does not depth-test at all cannot be matched to its pixels.
    D3D11_DEPTH_STENCIL_DESC tested{};tested.DepthEnable=TRUE;tested.DepthWriteMask=D3D11_DEPTH_WRITE_MASK_ZERO;tested.DepthFunc=D3D11_COMPARISON_LESS_EQUAL;
    ComPtr<ID3D11DepthStencilState> testedState;Check(device->CreateDepthStencilState(&tested,&testedState),"prepass depth state");
    context->OMSetDepthStencilState(testedState.Get(),0);draws=0;
    Require(capture.Record(context.Get(),ObjectGroup::Creature,22,{16,16},depth.Get(),nullptr,[&]{++draws;})==S_OK&&draws==1,"depth-tested draw without depth writes is captured");
    ComPtr<ID3D11DepthStencilState> restored;UINT ref{};context->OMGetDepthStencilState(&restored,&ref);
    Require(restored.Get()==testedState.Get(),"prepass depth state restored after replay");
    D3D11_DEPTH_STENCIL_DESC untested{};untested.DepthEnable=FALSE;untested.DepthWriteMask=D3D11_DEPTH_WRITE_MASK_ZERO;untested.DepthFunc=D3D11_COMPARISON_ALWAYS;
    ComPtr<ID3D11DepthStencilState> untestedState;Check(device->CreateDepthStencilState(&untested,&untestedState),"no-depth state");
    context->OMSetDepthStencilState(untestedState.Get(),0);draws=0;
    Require(capture.Record(context.Get(),ObjectGroup::Creature,22,{16,16},depth.Get(),nullptr,[&]{++draws;})==S_FALSE&&!draws&&
        capture.LastSkip()==ObjectCapture::Skip::DepthState,"a draw without depth testing is rejected");
    context->OMSetDepthStencilState(nullptr,0);
    D3D11_BLEND_DESC blendDesc{};blendDesc.RenderTarget[0].BlendEnable=TRUE;blendDesc.RenderTarget[0].SrcBlend=blendDesc.RenderTarget[0].SrcBlendAlpha=D3D11_BLEND_ONE;
    blendDesc.RenderTarget[0].DestBlend=blendDesc.RenderTarget[0].DestBlendAlpha=D3D11_BLEND_ZERO;blendDesc.RenderTarget[0].BlendOp=blendDesc.RenderTarget[0].BlendOpAlpha=D3D11_BLEND_OP_ADD;
    blendDesc.RenderTarget[0].RenderTargetWriteMask=D3D11_COLOR_WRITE_ENABLE_ALL;ComPtr<ID3D11BlendState> blend;Check(device->CreateBlendState(&blendDesc,&blend),"blend");
    context->OMSetBlendState(blend.Get(),nullptr,~0u);
    Require(capture.Record(context.Get(),ObjectGroup::Player,20,{16,16},depth.Get(),nullptr,[&]{++draws;})==S_FALSE&&!draws,"transparent draw rejected");
    TestWarpDraws(device.Get(),context.Get(),color.Get(),depth.Get(),dsv.Get());
    context->ClearState();capture.Reset();Require(!capture.Current(14),"reset clears classification");
    ComPtr<ID3D11InfoQueue> info;if(SUCCEEDED(device.As(&info))){for(UINT64 i=0;i<info->GetNumStoredMessages();++i){SIZE_T length{};info->GetMessage(i,nullptr,&length);std::vector<char> bytes(length);auto* m=reinterpret_cast<D3D11_MESSAGE*>(bytes.data());info->GetMessage(i,m,&length);if(m->Severity==D3D11_MESSAGE_SEVERITY_ERROR||m->Severity==D3D11_MESSAGE_SEVERITY_CORRUPTION){std::fprintf(stderr,"%s\n",m->pDescription);Require(false,"D3D11 debug error");}}}
    std::printf("PASS object capture on %s including opaque groups, reverse-depth blended hair, draw replay and state restoration\n", hardware ? "hardware" : "WARP");
}
