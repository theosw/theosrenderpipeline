#pragma once
#include <d3d12.h>
#include <wrl/client.h>
#include <array>

namespace TheosRenderPipeline::DlssgPascal
{
    // Additional destinations are created only on demand on an acquired slot,
    // before any input snapshots or Evaluate commands. Keep a successfully
    // allocated prefix when the driver's next allocation is refused.
    class ExtraGroupOutputs
    {
    public:
        template<class Allocate>
        HRESULT Ensure(unsigned generatedCount, Allocate allocate)
        {
            if (!generatedCount || generatedCount > 3) return E_INVALIDARG;
            for (unsigned index = 2; index <= generatedCount; ++index) {
                auto& output = resources_[index-2];
                if (output) continue;
                const auto hr = allocate(output.GetAddressOf());
                if (FAILED(hr)) return hr;
            }
            return S_OK;
        }
        ID3D12Resource* Get(unsigned index) const { return resources_.at(index-2).Get(); }
    private:
        std::array<Microsoft::WRL::ComPtr<ID3D12Resource>,2> resources_;
    };

    // One descriptor set per release in the group. Caller retires
    // all readers before reusing descriptors or releasing these references.
    class ComposePass
    {
    public:
        HRESULT Record(ID3D12Device*, ID3D12GraphicsCommandList*, std::size_t output,
            ID3D12Resource* scene, ID3D12Resource* ui, ID3D12Resource* destination);
        void ReleaseAfterRetirement() { source_ = {}; ui_ = {}; destination_ = {}; }
    private:
        HRESULT Initialize(ID3D12Device*, DXGI_FORMAT);
        DXGI_FORMAT format_{DXGI_FORMAT_UNKNOWN};
        Microsoft::WRL::ComPtr<ID3D12RootSignature> root_;
        Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline_;
        std::array<Microsoft::WRL::ComPtr<ID3D12DescriptorHeap>,4> srv_,rtv_;
        std::array<Microsoft::WRL::ComPtr<ID3D12Resource>,4> source_,ui_,destination_;
    };
}
