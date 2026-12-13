#include "FrameGen/DlssgPascal.h"
#include "FrameGen/DlssgPascalContract.h"
#include "FrameGen/DlssgPascalCandidate.h"
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <vector>
#include <cstdio>
#include <fstream>
#include <cstring>
#include <algorithm>
using Microsoft::WRL::ComPtr;
using namespace TheosRenderPipeline;
static void Check(HRESULT hr) { if(FAILED(hr)) { std::printf("HRESULT=%08X\n",static_cast<unsigned>(hr));std::exit(2); } }
static void Telemetry() {
 static HMODULE lib=LoadLibraryW(L"nvml.dll");static void* device{};static bool tried{};
 if(!lib)return;
 if(!tried) {tried=true;auto init=reinterpret_cast<int(*)()>(GetProcAddress(lib,"nvmlInit_v2"));auto get=reinterpret_cast<int(*)(unsigned,void**)>(GetProcAddress(lib,"nvmlDeviceGetHandleByIndex_v2"));if(!init||!get||init()||get(0,&device))device=nullptr;}
 if(!device)return;auto clock=reinterpret_cast<int(*)(void*,unsigned,unsigned*)>(GetProcAddress(lib,"nvmlDeviceGetClockInfo"));unsigned sm{},memory{};if(clock&&!clock(device,1,&sm)&&!clock(device,2,&memory))std::printf("CLOCK smMHz=%u memoryMHz=%u\n",sm,memory);
}
int wmain(int argc,wchar_t** argv)
{
    if(argc==3 && std::wstring_view(argv[1])==L"--validate-only") {
        try {std::ifstream f(argv[2],std::ios::binary);std::vector<unsigned char> bytes{std::istreambuf_iterator<char>(f),{}};auto c=DlssgPascal::ReadCandidate(bytes);std::printf("PASS compiled ABI/bounds programs=71 exactDescriptors=%zu\n",c.rules.size());return 0;}catch(const std::exception& e){std::fprintf(stderr,"REJECT %s\n",e.what());return 6;}
    }
    if(argc<5 || argc>8) { std::puts("Usage: TRPDlssgPascalProbe provider.dll candidate.trpk outputWidth outputHeight [sequences [multiplier [timing|switch]]]");return 1; }
    SetEnvironmentVariableW(L"TRP_DLSSG_PASCAL_PROVIDER",argv[1]);SetEnvironmentVariableW(L"TRP_DLSSG_PASCAL_PACK",argv[2]);
    const unsigned w=_wtoi(argv[3]),h=_wtoi(argv[4]);if(!w || !h || w>2560 || h>1440)return 1;
    ComPtr<IDXGIFactory4> factory;Check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)));ComPtr<IDXGIAdapter1> adapter;
    for(unsigned i=0;factory->EnumAdapters1(i,&adapter)==S_OK;++i) { DXGI_ADAPTER_DESC1 d{};Check(adapter->GetDesc1(&d));if(d.VendorId==0x10de && d.DeviceId==0x1b82)break;adapter.Reset(); }if(!adapter)return 3;
    ComPtr<ID3D11Device> d11;ComPtr<ID3D11DeviceContext> context;Check(D3D11CreateDevice(adapter.Get(),D3D_DRIVER_TYPE_UNKNOWN,nullptr,0,nullptr,0,D3D11_SDK_VERSION,&d11,nullptr,&context));
    ComPtr<ID3D12Device> d12;Check(D3D12CreateDevice(adapter.Get(),D3D_FEATURE_LEVEL_12_0,IID_PPV_ARGS(&d12)));ComPtr<ID3D12CommandQueue> queue;D3D12_COMMAND_QUEUE_DESC q{};Check(d12->CreateCommandQueue(&q,IID_PPV_ARGS(&queue)));
    const auto texture=[&](unsigned width,unsigned height,DXGI_FORMAT format) { D3D11_TEXTURE2D_DESC d{};d.Width=width;d.Height=height;d.MipLevels=1;d.ArraySize=1;d.Format=format;d.SampleDesc.Count=1;d.BindFlags=D3D11_BIND_SHADER_RESOURCE;ComPtr<ID3D11Texture2D> t;Check(d11->CreateTexture2D(&d,nullptr,&t));return t; };
    // Deliberately larger guide allocations exercise the real host's active rectangle.
    auto depth=texture(1344,768,DXGI_FORMAT_R32_FLOAT),motion=texture(1344,768,DXGI_FORMAT_R16G16_FLOAT);
    std::vector<unsigned> rgba(w*h),mv(1344*768,0x3c00);std::vector<float> z(1344*768);
    for(unsigned y=0;y<768;++y)for(unsigned x=0;x<1344;++x)z[y*1344+x]=0.2f+0.6f*y/720;
    context->UpdateSubresource(depth.Get(),0,nullptr,z.data(),1344*4,0);context->UpdateSubresource(motion.Get(),0,nullptr,mv.data(),1344*4,0);
    sl::Constants camera{};float identity[16]={1,0,0,0,0,1,0,0,0,0,1,0,0,0,0,1};
    for(auto* matrix:{&camera.clipToPrevClip,&camera.prevClipToClip,&camera.cameraViewToClip,&camera.clipToCameraView})std::memcpy(matrix,identity,64);
    camera.mvecScale={1.f/1280,1.f/720};camera.cameraNear=.1f;camera.cameraFar=1000;camera.cameraFOV=1.04719755f;camera.cameraAspectRatio=float(w)/h;camera.cameraMotionIncluded=sl::eTrue;camera.depthInverted=sl::eFalse;camera.cameraUp={0,1,0};camera.cameraRight={1,0,0};camera.cameraFwd={0,0,1};
    auto readOutput=[&](ID3D12Resource* output) {
    // Independent output readback after the production owner's retirement.
    auto desc=output->GetDesc();D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};UINT64 bytes{};d12->GetCopyableFootprints(&desc,0,1,0,&fp,nullptr,nullptr,&bytes);
    D3D12_HEAP_PROPERTIES heap{};heap.Type=D3D12_HEAP_TYPE_READBACK;desc={};desc.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;desc.Width=bytes;desc.Height=1;desc.DepthOrArraySize=1;desc.MipLevels=1;desc.SampleDesc.Count=1;desc.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;ComPtr<ID3D12Resource> readback;Check(d12->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&readback)));
    ComPtr<ID3D12CommandAllocator> allocator;Check(d12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&allocator)));ComPtr<ID3D12GraphicsCommandList> list;Check(d12->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,allocator.Get(),nullptr,IID_PPV_ARGS(&list)));
    D3D12_RESOURCE_BARRIER b{};b.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;b.Transition.pResource=output;b.Transition.Subresource=D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;b.Transition.StateBefore=D3D12_RESOURCE_STATE_COMMON;b.Transition.StateAfter=D3D12_RESOURCE_STATE_COPY_SOURCE;list->ResourceBarrier(1,&b);
    D3D12_TEXTURE_COPY_LOCATION dst{};dst.pResource=readback.Get();dst.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;dst.PlacedFootprint=fp;D3D12_TEXTURE_COPY_LOCATION src{};src.pResource=output;src.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;list->CopyTextureRegion(&dst,0,0,0,&src,nullptr);std::swap(b.Transition.StateBefore,b.Transition.StateAfter);list->ResourceBarrier(1,&b);Check(list->Close());ID3D12CommandList* lists[]={list.Get()};queue->ExecuteCommandLists(1,lists);
    ComPtr<ID3D12Fence> fence;Check(d12->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&fence)));Check(queue->Signal(fence.Get(),1));auto event=CreateEventW(nullptr,FALSE,FALSE,nullptr);Check(fence->SetEventOnCompletion(1,event));if(WaitForSingleObject(event,30000)!=WAIT_OBJECT_0)std::exit(5);CloseHandle(event);Check(d12->GetDeviceRemovedReason());
    unsigned char* pixels{};D3D12_RANGE range{0,static_cast<SIZE_T>(bytes)};Check(readback->Map(0,&range,reinterpret_cast<void**>(&pixels)));std::vector<unsigned char> tight;for(unsigned y=0;y<h;++y)tight.insert(tight.end(),pixels+fp.Offset+y*fp.Footprint.RowPitch,pixels+fp.Offset+y*fp.Footprint.RowPitch+w*4);
    D3D12_RANGE none{};readback->Unmap(0,&none);
    return tight;
    };
    const unsigned sequences=argc>=6?_wtoi(argv[5]):1;
    const unsigned multiplier=argc>=7?_wtoi(argv[6]):2;
    if(!sequences || sequences>10 || multiplier<2 || multiplier>4)return 1;
    const bool timing=argc==8 && std::wstring_view(argv[7])==L"timing";
    const bool switching=argc==8 && std::wstring_view(argv[7])==L"switch";
    if(argc==8 && !timing && !switching)return 1;
    std::array<ComPtr<ID3D11Texture2D>,12> inputs;
    for(unsigned frame=0;frame<inputs.size();++frame) {
        inputs[frame]=texture(w,h,DXGI_FORMAT_R8G8B8A8_UNORM);
        for(unsigned y=0;y<h;++y)for(unsigned x=0;x<w;++x) {
            const auto fx=std::max(0.f,float(x)-1.5f*frame);
            rgba[y*w+x]=unsigned(32+180*fx/w)|(unsigned(32+180*y/h)<<8)|
                ((unsigned((unsigned(fx)/48+y/48)%2)*96+32)<<16)|0xff000000;
        }
        context->UpdateSubresource(inputs[frame].Get(),0,nullptr,rgba.data(),w*4,0);
    }
    ComPtr<ID3D12Fence> retired;
    Check(d12->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&retired)));
    auto event=CreateEventW(nullptr,FALSE,FALSE,nullptr);
    if (!event) return 5;
    for(unsigned step=0;step<12*sequences;++step) {
        const unsigned frame=step%12;
        const unsigned count=switching ? std::array{1u,2u,3u,1u}[(step/12)%4] : multiplier-1;
        camera.reset=frame==0 && !switching ? sl::eTrue : sl::eFalse;
        DlssgPascal::OffscreenReader reader;
        unsigned captured=0;
        if (!timing && (switching ? frame>=4 : step>=12*sequences-8)) {
            reader=[&](unsigned index,ID3D12Resource* output) {
                auto tight=readOutput(output);
                const std::string prefix=switching ? "switch-"+std::to_string(step/12)+"-" : "";
                const auto name=prefix+"trp-output-"+std::to_string(frame)+"-i"+std::to_string(index)+".rgba";
                std::ofstream file(name,std::ios::binary);
                file.write(reinterpret_cast<const char*>(tight.data()),tight.size());
                if(!file) throw std::runtime_error("pixel write failed");
                ++captured;
            };
        }
        if(!DlssgPascal::EvaluateOffscreen(d11.Get(),d12.Get(),queue.Get(),inputs[frame].Get(),
               depth.Get(),motion.Get(),camera,camera.reset==sl::eTrue,1280,720,count,reader) ||
               (reader && captured!=count))return 4;
        if (count>DlssgPascal::MaximumOffscreenGeneratedFrames())return 4;
        Check(queue->Signal(retired.Get(),step+1));
        Check(retired->SetEventOnCompletion(step+1,event));
        if(WaitForSingleObject(event,30000)!=WAIT_OBJECT_0)return 5;
        Check(d12->GetDeviceRemovedReason());
        Telemetry();
    }
    CloseHandle(event);
    if(!DlssgPascal::RetireNative())return 4;
    std::printf("PASS output=%ux%u multiplier=%u sequences=%u\n",w,h,multiplier,sequences);
    return 0;
}
