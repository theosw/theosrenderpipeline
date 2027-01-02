#pragma once

#include <d3d11.h>
#include <dxgi1_3.h>
#include <wrl/client.h>

namespace TheosRenderPipeline
{
    // Frames leave through D3D12, so the game's D3D11 device never presents. NVIDIA's D3D11
    // driver frees old Map(WRITE_DISCARD) copies as that device presents. Without that they can
    // fill its pool after a save load, and every Map that needs another copy then waits for the
    // GPU until the game is restarted. One hidden present per game frame keeps the pool drained.
    // It is a video (decode) swap chain on purpose: RTSS hooks IDXGISwapChain::Present but not
    // PresentBuffer, and a second Present per frame next to RTSS costs most of the fps.
    class D3D11FrameEnd
    {
    public:
        HRESULT Create(ID3D11Device* device, IDXGIAdapter* adapter)
        {
            chain_.Reset();
            if (!device || !adapter) { return E_INVALIDARG; }
            // DXGI only takes a decoder texture with at least two slices here. Nothing is decoded or shown.
            D3D11_TEXTURE2D_DESC desc{};
            desc.Width = desc.Height = 64;
            desc.MipLevels = 1;
            desc.ArraySize = 2;
            desc.Format = DXGI_FORMAT_NV12;
            desc.SampleDesc.Count = 1;
            desc.BindFlags = D3D11_BIND_DECODER;
            Microsoft::WRL::ComPtr<IDXGIFactoryMedia> factory;
            Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
            Microsoft::WRL::ComPtr<IDXGIResource> resource;
            auto result = adapter->GetParent(IID_PPV_ARGS(&factory));
            if (SUCCEEDED(result)) { result = device->CreateTexture2D(&desc, nullptr, &texture); }
            if (SUCCEEDED(result)) { result = texture.As(&resource); }
            if (FAILED(result)) { return result; }
            // DXGI takes a null surface handle; the SDK header marks it optional, its documentation does not.
            DXGI_DECODE_SWAP_CHAIN_DESC chain{};
            return factory->CreateDecodeSwapChainForCompositionSurfaceHandle(
                device, nullptr, &chain, resource.Get(), nullptr, &chain_);
        }

        // Once per game frame, on the thread that presents the game's frames. Never waits: a refused
        // present only means earlier ones are still queued. Any other failure stops it and is returned once.
        HRESULT EndFrame()
        {
            if (!chain_) { return S_OK; }
            const auto result = chain_->PresentBuffer(0, 0, DXGI_PRESENT_DO_NOT_WAIT);
            if (SUCCEEDED(result) || result == DXGI_ERROR_WAS_STILL_DRAWING) { return S_OK; }
            chain_.Reset();
            return result;
        }

        bool Ready() const { return chain_ != nullptr; }

    private:
        Microsoft::WRL::ComPtr<IDXGIDecodeSwapChain> chain_;
    };
}
