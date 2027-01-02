#include "FrameGen/D3D11FrameEnd.h"
#include <cstdio>
#include <cstdlib>

using Microsoft::WRL::ComPtr;
using TheosRenderPipeline::D3D11FrameEnd;
static void Require(bool ok, const char* why) { if (!ok) { std::fprintf(stderr, "FAIL: %s\n", why); std::exit(1); } }
static void Check(HRESULT hr, const char* why) { Require(SUCCEEDED(hr), why); }

int main()
{
    D3D11FrameEnd empty;
    Require(!empty.Ready() && empty.EndFrame() == S_OK, "without a chain a frame end does nothing");
    Require(empty.Create(nullptr, nullptr) == E_INVALIDARG && !empty.Ready(), "missing device is refused");

    ComPtr<IDXGIFactory1> factory;
    Check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "factory");
    ComPtr<IDXGIAdapter1> adapter;
    for (UINT i = 0; factory->EnumAdapters1(i, &adapter) == S_OK; ++i) {
        // DXGI refuses a decode swap chain on an adapter without a connected screen.
        DXGI_ADAPTER_DESC1 desc{};
        ComPtr<IDXGIOutput> screen;
        if (SUCCEEDED(adapter->GetDesc1(&desc)) && desc.VendorId == 0x10DE &&
            SUCCEEDED(adapter->EnumOutputs(0, &screen))) { break; }
        adapter.Reset();
    }
    if (!adapter) { std::puts("SKIP hidden presents (no NVIDIA adapter with a screen)"); return 0; }

    // The same kind of device the game creates: no video support flag.
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    Check(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0,
        D3D11_SDK_VERSION, &device, nullptr, &context), "device");
    D3D11FrameEnd frameEnd;
    Check(frameEnd.Create(device.Get(), adapter.Get()), "create hidden chain");
    Require(frameEnd.Ready(), "chain is ready");

    D3D11_BUFFER_DESC desc{};
    desc.ByteWidth = 4096;
    desc.Usage = D3D11_USAGE_DYNAMIC;
    desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    ComPtr<ID3D11Buffer> buffer;
    Check(device->CreateBuffer(&desc, nullptr, &buffer), "dynamic buffer");
    // Far more frames than DXGI queues, without pacing, so refused presents are covered too.
    for (int frame = 0; frame < 2000; ++frame) {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        Check(context->Map(buffer.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped), "map");
        context->Unmap(buffer.Get(), 0);
        Check(frameEnd.EndFrame(), "end frame");
    }
    Require(frameEnd.Ready(), "chain survives the run");
    Check(device->GetDeviceRemovedReason(), "device still works");

    Check(frameEnd.Create(device.Get(), adapter.Get()), "create again");
    Check(frameEnd.EndFrame(), "end frame on the new chain");
    std::puts("PASS D3D11 frame end");
    return 0;
}
