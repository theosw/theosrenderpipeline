// Production native SDR UI compositor, explicitly on CPU WARP (no physical GPU).
#include "FrameGen/DlssgPascalCompose.h"
#include "FrameGen/DlssgPascalSchedule.h"
#include "FrameGen/DlssgPascalRuntimeState.h"
#include <dxgi1_6.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
using Microsoft::WRL::ComPtr;
using namespace TheosRenderPipeline::DlssgPascal;
static void Require(bool ok,const char* why) {if(!ok) {std::fprintf(stderr,"FAIL: %s\n",why);std::exit(1);}}
static void Check(HRESULT hr,const char* why) {if(FAILED(hr)) {std::fprintf(stderr,"FAIL: %s 0x%08lX\n",why,static_cast<unsigned long>(hr));std::exit(1);}}
constexpr UINT W=17,H=9;
    struct GPU
    {
        ComPtr<ID3D12Device> device;
        ComPtr<ID3D12CommandQueue> queue;
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> list;
        ComPtr<ID3D12Fence> fence;
        UINT64 value{};
        std::vector<ComPtr<ID3D12Resource>> keep;

        void Submit()
        {
            Check(list->Close(), "close list");
            ID3D12CommandList* lists[]{ list.Get() };
            queue->ExecuteCommandLists(1, lists);
            Check(queue->Signal(fence.Get(), ++value), "signal");
            HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            Check(fence->SetEventOnCompletion(value, event), "fence event");
            WaitForSingleObject(event, INFINITE);
            CloseHandle(event);
            Check(device->GetDeviceRemovedReason(), "device not removed");
            Check(allocator->Reset(), "reset allocator");
            Check(list->Reset(allocator.Get(), nullptr), "reset list");
            keep.clear();
        }

        ComPtr<ID3D12Resource> Texture(DXGI_FORMAT format, bool renderTarget)
        {
            D3D12_RESOURCE_DESC desc{};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; desc.Width = W; desc.Height = H;
            desc.DepthOrArraySize = 1; desc.MipLevels = 1; desc.SampleDesc.Count = 1; desc.Format = format;
            desc.Flags = renderTarget ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET : D3D12_RESOURCE_FLAG_NONE;
            D3D12_HEAP_PROPERTIES heap{}; heap.Type = D3D12_HEAP_TYPE_DEFAULT;
            ComPtr<ID3D12Resource> texture;
            Check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON,
                nullptr, IID_PPV_ARGS(&texture)), "texture");
            return texture;
        }

        static void Barrier(ID3D12GraphicsCommandList* list, ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b)
        {
            D3D12_RESOURCE_BARRIER barrier{}; barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Transition = { r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a, b };
            list->ResourceBarrier(1, &barrier);
        }

        ComPtr<ID3D12Resource> Buffer(UINT64 size, D3D12_HEAP_TYPE type)
        {
            D3D12_RESOURCE_DESC desc{};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; desc.Width = size; desc.Height = 1;
            desc.DepthOrArraySize = 1; desc.MipLevels = 1; desc.SampleDesc.Count = 1; desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            D3D12_HEAP_PROPERTIES heap{}; heap.Type = type;
            ComPtr<ID3D12Resource> buffer;
            Check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                type == D3D12_HEAP_TYPE_UPLOAD ? D3D12_RESOURCE_STATE_GENERIC_READ : D3D12_RESOURCE_STATE_COPY_DEST,
                nullptr, IID_PPV_ARGS(&buffer)), "buffer");
            return buffer;
        }

        void Upload(ID3D12Resource* texture, const std::vector<std::uint32_t>& rgba8)
        {
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{}; UINT64 total{};
            const auto desc = texture->GetDesc();
            device->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, nullptr, nullptr, &total);
            auto upload = Buffer(total, D3D12_HEAP_TYPE_UPLOAD);
            std::uint8_t* mapped{};
            Check(upload->Map(0, nullptr, reinterpret_cast<void**>(&mapped)), "map upload");
            for (UINT y = 0; y < H; ++y) { std::memcpy(mapped + y * footprint.Footprint.RowPitch, &rgba8[y * W], W * 4); }
            upload->Unmap(0, nullptr);
            D3D12_TEXTURE_COPY_LOCATION dst{ texture, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {} };
            D3D12_TEXTURE_COPY_LOCATION src{ upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
            src.PlacedFootprint = footprint;
            Barrier(list.Get(), texture, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
            list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            Barrier(list.Get(), texture, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
            keep.push_back(upload);
        }

        // Returns rows of raw texels (4 or 8 bytes each).
        std::vector<std::uint8_t> Read(ID3D12Resource* texture, UINT bytesPerTexel)
        {
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{}; UINT64 total{};
            const auto desc = texture->GetDesc();
            device->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, nullptr, nullptr, &total);
            auto readback = Buffer(total, D3D12_HEAP_TYPE_READBACK);
            D3D12_TEXTURE_COPY_LOCATION src{ texture, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {} };
            D3D12_TEXTURE_COPY_LOCATION dst{ readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
            dst.PlacedFootprint = footprint;
            Barrier(list.Get(), texture, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
            list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            Barrier(list.Get(), texture, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
            keep.push_back(readback);
            Submit();
            std::vector<std::uint8_t> out(W * H * bytesPerTexel);
            std::uint8_t* mapped{};
            D3D12_RANGE range{ 0, static_cast<SIZE_T>(total) };
            Check(readback->Map(0, &range, reinterpret_cast<void**>(&mapped)), "map readback");
            for (UINT y = 0; y < H; ++y) { std::memcpy(&out[y * W * bytesPerTexel], mapped + y * footprint.Footprint.RowPitch, W * bytesPerTexel); }
            readback->Unmap(0, nullptr);
            return out;
        }
    };

int main()
{
    GPU gpu;
    ComPtr<IDXGIFactory4> factory;ComPtr<IDXGIAdapter> adapter;
    Check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)),"factory");
    Check(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter)),"WARP only");
    Check(D3D12CreateDevice(adapter.Get(),D3D_FEATURE_LEVEL_11_0,IID_PPV_ARGS(&gpu.device)),"WARP D3D12");
    D3D12_COMMAND_QUEUE_DESC q{};q.Type=D3D12_COMMAND_LIST_TYPE_DIRECT;
    Check(gpu.device->CreateCommandQueue(&q,IID_PPV_ARGS(&gpu.queue)),"queue");
    Check(gpu.device->CreateCommandAllocator(q.Type,IID_PPV_ARGS(&gpu.allocator)),"allocator");
    Check(gpu.device->CreateCommandList(0,q.Type,gpu.allocator.Get(),nullptr,IID_PPV_ARGS(&gpu.list)),"list");
    Check(gpu.device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&gpu.fence)),"fence");
    ExtraGroupOutputs extra;
    unsigned calls{};
    const auto allocate = [&](ID3D12Resource** out) -> HRESULT {
        if (++calls == 2) return E_OUTOFMEMORY;
        *out = gpu.Texture(DXGI_FORMAT_R8G8B8A8_UNORM,false).Detach();
        return S_OK;
    };
    SlotLease lease;
    Require(lease.Acquire() && extra.Ensure(1,allocate)==S_OK && calls==0,"x2 allocates no extra images");
    Require(extra.Ensure(3,allocate)==E_OUTOFMEMORY && extra.Get(2) && !extra.Get(3) &&
        !lease.whole && !lease.reader && lease.RefuseUnsubmitted(),"partial WARP allocation refused before group publication");
    Require(extra.Ensure(3,allocate)==S_OK && extra.Get(2)!=extra.Get(3) && calls==3,"retry reuses allocated prefix");
    for(auto format:{DXGI_FORMAT_R8G8B8A8_UNORM,DXGI_FORMAT_B8G8R8A8_UNORM}) {
        ComposePass pass;
        auto real=gpu.Texture(format,false),generated=gpu.Texture(format,false),ui=gpu.Texture(format,false);
        auto out0=gpu.Texture(format,true),out1=gpu.Texture(format,true);
        auto wrong=gpu.Texture(DXGI_FORMAT_R10G10B10A2_UNORM,true);
        std::vector<std::uint32_t> r(W*H),g(W*H),u(W*H);
        // Both native outputs use CURRENT retained UI. Include transparent,
        // opaque, translucent and additive pixels across odd-sized edges.
        for(unsigned i=0;i<W*H;++i) {
            const unsigned alpha=(i%4==0)?0:(i%4==1)?255:128;
            r[i]=0xff204080u+i%16;g[i]=0xff804020u+i%16;
            u[i]=(alpha<<24)|(alpha/4<<16)|(alpha/3<<8)|((i%4==0)?12:alpha/2);
        }
        gpu.Upload(real.Get(),r);gpu.Upload(generated.Get(),g);gpu.Upload(ui.Get(),u);
        Check(pass.Record(gpu.device.Get(),gpu.list.Get(),0,generated.Get(),ui.Get(),out0.Get()),"generated composition");
        Check(pass.Record(gpu.device.Get(),gpu.list.Get(),1,real.Get(),ui.Get(),out1.Get()),"real composition");
        Require(FAILED(pass.Record(gpu.device.Get(),gpu.list.Get(),0,real.Get(),nullptr,out0.Get())),"missing UI rejected");
        Require(FAILED(pass.Record(gpu.device.Get(),gpu.list.Get(),0,real.Get(),ui.Get(),wrong.Get())),"format change rejected before recording");
        Require(FAILED(pass.Record(gpu.device.Get(),gpu.list.Get(),4,real.Get(),ui.Get(),out0.Get())),"invalid output slot rejected");
        const auto a=gpu.Read(out0.Get(),4),b=gpu.Read(out1.Get(),4);
        for(unsigned i=0;i<W*H;++i) for(unsigned k=0;k<4;++k) {
            const auto channel=[&](std::uint32_t v,unsigned c) {return (v>>(c*8))&255u;};
            const auto expected=[&](std::uint32_t scene) {
                if(k==3) return std::max(channel(scene,3),channel(u[i],3));
                return static_cast<unsigned>(std::min(255.0,std::round(channel(scene,k)*(1-channel(u[i],3)/255.0)+channel(u[i],k))));
            };
            Require(std::abs(int(a[4*i+k])-int(expected(g[i])))<=1,"generated pixel with retained UI");
            Require(std::abs(int(b[4*i+k])-int(expected(r[i])))<=1,"real pixel with same retained UI");
        }
        pass.ReleaseAfterRetirement();
        // Reuse with a different current scene/UI cannot display old descriptors.
        std::fill(r.begin(),r.end(),0xff000000u);std::fill(u.begin(),u.end(),0xffffffffu);
        gpu.Upload(real.Get(),r);gpu.Upload(ui.Get(),u);
        Check(pass.Record(gpu.device.Get(),gpu.list.Get(),0,real.Get(),ui.Get(),out0.Get()),"retired slot reuse");
        const auto reused=gpu.Read(out0.Get(),4);for(auto v:reused) Require(v==255,"new UI fully replaces old frame");
        pass.ReleaseAfterRetirement();
        u[0]=0; gpu.Upload(ui.Get(),u);
        for (unsigned count : {1u, 3u, 2u, 1u}) {
            NativeSchedule schedule;
            const auto ticket = *schedule.Begin(1,true,false,true,count,71);
            Require(ticket.epoch == 71 && schedule.Submitted(ticket,1),"whole group published");
            std::array<ComPtr<ID3D12Resource>,4> scenes, destinations;
            for (unsigned i=0; i<=count; ++i) {
                scenes[i]=gpu.Texture(format,false);
                destinations[i]=gpu.Texture(format,true);
                gpu.Upload(scenes[i].Get(),std::vector<std::uint32_t>(W*H,0xff000040+i));
                auto release=*schedule.NextQueued(ticket,1,i%2,2);
                Require(release.ordinal==i && (release.image==NativeSchedule::Image::Real)==(i==count),"ordered group cursor");
                Check(pass.Record(gpu.device.Get(),gpu.list.Get(),i,scenes[i].Get(),ui.Get(),destinations[i].Get()),"compose all group descriptors before executing");
                Require(schedule.Presented(release,i+1,true),"acknowledge each reader");
            }
            // Pixel zero sees transparent UI. All later pixels see opaque white.
            for (unsigned i=0; i<=count; ++i) {
                const auto pixels=gpu.Read(destinations[i].Get(),4);
                Require(pixels[0]==0x40+i && pixels[4]==255,"distinct group source with retained UI");
            }
            Require(schedule.Retire(1,count+1),"last reader retires group");
            pass.ReleaseAfterRetirement();
        }
    }
    Check(gpu.list->Close(),"final close");
    ComPtr<ID3D12Device5> removable;
    Check(gpu.device.As(&removable),"WARP device removal interface");
    removable->RemoveDevice();
    Require(FAILED(gpu.device->GetDeviceRemovedReason()),"injected device loss");
    NativeSchedule lost;
    const auto ticket=*lost.Begin(1,true,false,true,3);
    Require(lost.Submitted(ticket,1) && !lost.Next(ticket,gpu.fence->GetCompletedValue(),0,2) &&
        !lost.Retire(gpu.fence->GetCompletedValue()),"lost device retains group");
    std::puts("PASS: WARP real/generated UI pixels, RGBA/BGRA, rejection, retired reuse");
}
