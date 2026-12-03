#pragma once

#include "SourceDLSSGInterop.h"
#include "WorldAttachedUIPolicy.h"
#include <d3d12.h>
#include <wrl/client.h>
#include <array>
#include <cstddef>
#include <span>

namespace TheosRenderPipeline::SourceDLSSG
{
    // Composes a premultiplied world-attached UI layer into HUD-less in place
    // (preserving Streamline's tagged HUD-less resource identity), after any
    // late Neural Rendering pass and before HDR output / frame generation.
    // Optionally stamps tracked icon motion vectors and foreground depth into
    // FG's motion/depth copies (post-NR, pre-FG) inside the worldUI alpha mask.
    // All input/output resources enter and leave D3D12_RESOURCE_STATE_COMMON.
    class WorldUIComposePass
    {
    public:
        WorldUIComposePass() = default;
        WorldUIComposePass(const WorldUIComposePass&) = delete;
        WorldUIComposePass& operator=(const WorldUIComposePass&) = delete;

        bool TargetsMatch(UINT width, UINT height, DXGI_FORMAT format) const;
        bool HasTargets() const { return scratch_ != nullptr; }
        HRESULT EnsureTargets(ID3D12Device* device, UINT width, UINT height, DXGI_FORMAT format);

        bool GuideTargetsMatch(UINT width, UINT height, DXGI_FORMAT motionFormat, DXGI_FORMAT depthFormat) const;
        bool HasGuideTargets() const { return motionScratch_ != nullptr || depthScratch_ != nullptr; }
        HRESULT EnsureGuideTargets(ID3D12Device* device, UINT width, UINT height,
            DXGI_FORMAT motionFormat, DXGI_FORMAT depthFormat);

        // If `ui` is non-null, recomposes `ui over (worldUI over hudless)` into
        // `composed_` and writes `composed_.Get()` to `*outComposed`.
        HRESULT Record(ID3D12Device* device, ID3D12GraphicsCommandList* list, std::size_t slot,
            ID3D12Resource* hudless, ID3D12Resource* worldUI,
            ID3D12Resource* ui = nullptr, ID3D12Resource** outComposed = nullptr);

        // Stamps tracked world-UI motion vectors and foreground depth into
        // `motion` and `depth` in place where `worldUI` has coverage.
        HRESULT RecordStampGuides(ID3D12Device* device, ID3D12GraphicsCommandList* list, std::size_t slot,
            ID3D12Resource* worldUI, ID3D12Resource* motion, ID3D12Resource* depth,
            bool depthInverted, std::span<const WorldAttachedUI::MotionEntry> entries);

        // Caller must retire GPU work referencing these textures before calling.
        void ResetAfterRetirement();

    private:
        HRESULT InitializePipeline(ID3D12Device* device);
        HRESULT InitializeStampPipeline(ID3D12Device* device);

        UINT width_{};
        UINT height_{};
        DXGI_FORMAT format_{DXGI_FORMAT_UNKNOWN};
        UINT guideWidth_{};
        UINT guideHeight_{};
        DXGI_FORMAT motionFormat_{DXGI_FORMAT_UNKNOWN};
        DXGI_FORMAT depthFormat_{DXGI_FORMAT_UNKNOWN};
        Microsoft::WRL::ComPtr<ID3D12RootSignature> root_;
        Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline_;
        Microsoft::WRL::ComPtr<ID3D12RootSignature> stampRoot_;
        Microsoft::WRL::ComPtr<ID3D12PipelineState> stampPipeline_;
        std::array<Microsoft::WRL::ComPtr<ID3D12DescriptorHeap>, kCommandSlots> heaps_;
        std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, kCommandSlots> stampCB_;
        Microsoft::WRL::ComPtr<ID3D12Resource> scratch_;
        Microsoft::WRL::ComPtr<ID3D12Resource> composed_;
        Microsoft::WRL::ComPtr<ID3D12Resource> motionScratch_;
        Microsoft::WRL::ComPtr<ID3D12Resource> depthScratch_;
    };
}
