#include "WorldUIComposePass.h"
#include "SourceDLSSGNeuralComposeShader.h"
#include <d3dcompiler.h>
#include <algorithm>
#include <cstring>

namespace TheosRenderPipeline::SourceDLSSG
{
    namespace
    {
        bool Plain2D(const D3D12_RESOURCE_DESC& d)
        {
            return d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
                d.DepthOrArraySize == 1 && d.MipLevels == 1 && d.SampleDesc.Count == 1;
        }

        bool SameExtent(const D3D12_RESOURCE_DESC& a, const D3D12_RESOURCE_DESC& b)
        {
            return Plain2D(a) && Plain2D(b) && a.Width == b.Width && a.Height == b.Height;
        }

        struct StampConstantsBuffer
        {
            std::uint32_t guideWidth{};
            std::uint32_t guideHeight{};
            std::uint32_t worldUIWidth{};
            std::uint32_t worldUIHeight{};
            std::uint32_t entryCount{};
            std::uint32_t depthInverted{};
            std::uint32_t pad[2]{};
            WorldAttachedUI::MotionEntry entries[WorldAttachedUI::kMaxWorldUIMotionEntries]{};
        };
        static_assert(sizeof(StampConstantsBuffer) == 32 + 32 * WorldAttachedUI::kMaxWorldUIMotionEntries);
        constexpr UINT kStampCBAlignedSize = (sizeof(StampConstantsBuffer) + 255u) & ~255u;

        constexpr char kStampGuidesShader[] = R"(
struct Entry {
    float2 centerUV;
    float2 mvUV;
    float radiusSq;
    float3 pad;
};
cbuffer StampConstants : register(b0) {
    uint GuideWidth;
    uint GuideHeight;
    uint WorldUIWidth;
    uint WorldUIHeight;
    uint EntryCount;
    uint DepthInverted;
    uint2 Pad;
    Entry Entries[32];
};
Texture2D<float4> WorldUI : register(t0);
Texture2D<float2> MotionIn : register(t1);
Texture2D<float> DepthIn : register(t2);
RWTexture2D<float2> MotionOut : register(u0);
RWTexture2D<float> DepthOut : register(u1);

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= GuideWidth || id.y >= GuideHeight) return;
    const int3 p = int3(id.xy, 0);
    float2 mv = MotionIn.Load(p);
    float depth = DepthIn.Load(p);

    const float2 uv = (float2(id.xy) + 0.5) / float2(GuideWidth, GuideHeight);
    const int2 centerTex = int2(uv * float2(WorldUIWidth, WorldUIHeight));
    float maxAlpha = 0.0;
    [unroll]
    for (int dy = -1; dy <= 1; ++dy) {
        [unroll]
        for (int dx = -1; dx <= 1; ++dx) {
            int2 q = clamp(centerTex + int2(dx, dy), int2(0, 0), int2(int(WorldUIWidth) - 1, int(WorldUIHeight) - 1));
            maxAlpha = max(maxAlpha, WorldUI.Load(int3(q, 0)).a);
        }
    }

    if (maxAlpha > 0.02 && EntryCount > 0) {
        float bestDistSq = 1e9;
        uint bestIdx = 0xFFFFFFFFu;
        for (uint i = 0; i < EntryCount; ++i) {
            float2 d = uv - Entries[i].centerUV;
            float distSq = dot(d, d);
            if (distSq <= Entries[i].radiusSq && distSq < bestDistSq) {
                bestDistSq = distSq;
                bestIdx = i;
            }
        }
        if (bestIdx != 0xFFFFFFFFu) {
            mv = Entries[bestIdx].mvUV;
            depth = DepthInverted != 0 ? 0.999 : 0.001;
        }
    }

    MotionOut[id.xy] = mv;
    DepthOut[id.xy] = depth;
}
)";
    }

    bool WorldUIComposePass::TargetsMatch(UINT width, UINT height, DXGI_FORMAT format) const
    {
        return scratch_ && composed_ && width_ == width && height_ == height && format_ == format;
    }

    bool WorldUIComposePass::GuideTargetsMatch(UINT width, UINT height,
        DXGI_FORMAT motionFormat, DXGI_FORMAT depthFormat) const
    {
        return motionScratch_ && depthScratch_ &&
            guideWidth_ == width && guideHeight_ == height &&
            motionFormat_ == motionFormat && depthFormat_ == depthFormat;
    }

    HRESULT WorldUIComposePass::InitializePipeline(ID3D12Device* device)
    {
        if (root_ && pipeline_ && heaps_[0]) { return S_OK; }
        if (!device) { return E_INVALIDARG; }

        D3D12_DESCRIPTOR_RANGE ranges[2]{};
        ranges[0] = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0 };
        ranges[1] = { D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 2 };
        D3D12_ROOT_PARAMETER parameter{};
        parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        parameter.DescriptorTable = { 2, ranges };
        D3D12_ROOT_SIGNATURE_DESC rootDesc{};
        rootDesc.NumParameters = 1;
        rootDesc.pParameters = &parameter;

        Microsoft::WRL::ComPtr<ID3DBlob> signature, errors, shader;
        HRESULT hr = D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &signature, &errors);
        if (FAILED(hr)) { return hr; }
        hr = device->CreateRootSignature(0, signature->GetBufferPointer(), signature->GetBufferSize(), IID_PPV_ARGS(&root_));
        if (FAILED(hr)) { return hr; }

        hr = D3DCompile(kNeuralComposeShader, sizeof(kNeuralComposeShader) - 1, "TRPWorldUIComposeCS",
            nullptr, nullptr, "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &shader, &errors);
        if (FAILED(hr)) { return hr; }

        D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
        pso.pRootSignature = root_.Get();
        pso.CS = { shader->GetBufferPointer(), shader->GetBufferSize() };
        hr = device->CreateComputePipelineState(&pso, IID_PPV_ARGS(&pipeline_));
        if (FAILED(hr)) { return hr; }

        for (auto& heap : heaps_) {
            D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
            heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            // 0..2: hudless + worldUI -> scratch
            // 3..5: scratch + ui -> composed
            // 6..10: worldUI + motion + depth -> motionScratch + depthScratch
            heapDesc.NumDescriptors = 11;
            heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            hr = device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&heap));
            if (FAILED(hr)) { return hr; }
        }
        return S_OK;
    }

    HRESULT WorldUIComposePass::InitializeStampPipeline(ID3D12Device* device)
    {
        if (stampRoot_ && stampPipeline_ && stampCB_[0]) { return S_OK; }
        if (const auto hr = InitializePipeline(device); FAILED(hr)) { return hr; }

        D3D12_DESCRIPTOR_RANGE ranges[2]{};
        ranges[0] = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0, 0, 0 };
        ranges[1] = { D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 3 };
        D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        params[0].Descriptor = { 0, 0 };
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable = { 2, ranges };
        D3D12_ROOT_SIGNATURE_DESC rootDesc{};
        rootDesc.NumParameters = 2;
        rootDesc.pParameters = params;

        Microsoft::WRL::ComPtr<ID3DBlob> signature, errors, shader;
        HRESULT hr = D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &signature, &errors);
        if (FAILED(hr)) { return hr; }
        hr = device->CreateRootSignature(0, signature->GetBufferPointer(), signature->GetBufferSize(), IID_PPV_ARGS(&stampRoot_));
        if (FAILED(hr)) { return hr; }

        hr = D3DCompile(kStampGuidesShader, sizeof(kStampGuidesShader) - 1, "TRPWorldUIStampGuidesCS",
            nullptr, nullptr, "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &shader, &errors);
        if (FAILED(hr)) { return hr; }

        D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
        pso.pRootSignature = stampRoot_.Get();
        pso.CS = { shader->GetBufferPointer(), shader->GetBufferSize() };
        hr = device->CreateComputePipelineState(&pso, IID_PPV_ARGS(&stampPipeline_));
        if (FAILED(hr)) { return hr; }

        D3D12_HEAP_PROPERTIES uploadHeap{};
        uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC cbDesc{};
        cbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        cbDesc.Width = kStampCBAlignedSize;
        cbDesc.Height = 1;
        cbDesc.DepthOrArraySize = 1;
        cbDesc.MipLevels = 1;
        cbDesc.SampleDesc.Count = 1;
        cbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        for (auto& cb : stampCB_) {
            hr = device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &cbDesc,
                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&cb));
            if (FAILED(hr)) { return hr; }
        }
        return S_OK;
    }

    HRESULT WorldUIComposePass::EnsureTargets(ID3D12Device* device, UINT width, UINT height, DXGI_FORMAT format)
    {
        if (!device || !width || !height || format == DXGI_FORMAT_UNKNOWN) { return E_INVALIDARG; }
        if (const auto hr = InitializePipeline(device); FAILED(hr)) { return hr; }
        if (TargetsMatch(width, height, format)) { return S_OK; }

        scratch_.Reset();
        composed_.Reset();
        width_ = 0;
        height_ = 0;
        format_ = DXGI_FORMAT_UNKNOWN;

        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = width;
        desc.Height = height;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = format;
        desc.SampleDesc.Count = 1;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        Microsoft::WRL::ComPtr<ID3D12Resource> scratch, composed;
        HRESULT hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&scratch));
        if (FAILED(hr)) { return hr; }
        hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&composed));
        if (FAILED(hr)) { return hr; }

        scratch_ = std::move(scratch);
        composed_ = std::move(composed);
        width_ = width;
        height_ = height;
        format_ = format;
        return S_OK;
    }

    HRESULT WorldUIComposePass::EnsureGuideTargets(ID3D12Device* device, UINT width, UINT height,
        DXGI_FORMAT motionFormat, DXGI_FORMAT depthFormat)
    {
        if (!device || !width || !height || motionFormat == DXGI_FORMAT_UNKNOWN || depthFormat == DXGI_FORMAT_UNKNOWN) {
            return E_INVALIDARG;
        }
        if (const auto hr = InitializeStampPipeline(device); FAILED(hr)) { return hr; }
        if (GuideTargetsMatch(width, height, motionFormat, depthFormat)) { return S_OK; }

        motionScratch_.Reset();
        depthScratch_.Reset();
        guideWidth_ = 0;
        guideHeight_ = 0;
        motionFormat_ = DXGI_FORMAT_UNKNOWN;
        depthFormat_ = DXGI_FORMAT_UNKNOWN;

        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = width;
        desc.Height = height;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        Microsoft::WRL::ComPtr<ID3D12Resource> motionScratch, depthScratch;
        desc.Format = motionFormat;
        HRESULT hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&motionScratch));
        if (FAILED(hr)) { return hr; }
        desc.Format = depthFormat;
        hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&depthScratch));
        if (FAILED(hr)) { return hr; }

        motionScratch_ = std::move(motionScratch);
        depthScratch_ = std::move(depthScratch);
        guideWidth_ = width;
        guideHeight_ = height;
        motionFormat_ = motionFormat;
        depthFormat_ = depthFormat;
        return S_OK;
    }

    HRESULT WorldUIComposePass::Record(ID3D12Device* device, ID3D12GraphicsCommandList* list, std::size_t slot,
        ID3D12Resource* hudless, ID3D12Resource* worldUI,
        ID3D12Resource* ui, ID3D12Resource** outComposed)
    {
        if (outComposed) { *outComposed = nullptr; }
        if (!device || !list || slot >= heaps_.size() || !hudless || !worldUI) { return E_INVALIDARG; }

        const auto hudlessDesc = hudless->GetDesc();
        const auto worldUIDesc = worldUI->GetDesc();
        if (!SameExtent(hudlessDesc, worldUIDesc)) { return E_INVALIDARG; }
        if (ui && !SameExtent(hudlessDesc, ui->GetDesc())) { return E_INVALIDARG; }

        const auto width = static_cast<UINT>(hudlessDesc.Width);
        const auto height = hudlessDesc.Height;
        if (!TargetsMatch(width, height, hudlessDesc.Format)) { return E_FAIL; }

        auto* heap = heaps_[slot].Get();
        const auto stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        auto cpu = heap->GetCPUDescriptorHandleForHeapStart();
        auto gpu = heap->GetGPUDescriptorHandleForHeapStart();

        auto writeSRV = [&](ID3D12Resource* resource, D3D12_CPU_DESCRIPTOR_HANDLE handle) {
            D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
            srv.Format = resource->GetDesc().Format;
            srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            srv.Texture2D.MipLevels = 1;
            device->CreateShaderResourceView(resource, &srv, handle);
        };
        auto writeUAV = [&](ID3D12Resource* resource, D3D12_CPU_DESCRIPTOR_HANDLE handle) {
            D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
            uav.Format = resource->GetDesc().Format;
            uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            device->CreateUnorderedAccessView(resource, nullptr, &uav, handle);
        };

        // Pass 1: scratch_ = worldUI over hudless
        writeSRV(hudless, cpu); cpu.ptr += stride;
        writeSRV(worldUI, cpu); cpu.ptr += stride;
        writeUAV(scratch_.Get(), cpu); cpu.ptr += stride;

        {
            D3D12_RESOURCE_BARRIER barriers[3]{};
            barriers[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barriers[0].Transition = { hudless, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE };
            barriers[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barriers[1].Transition = { worldUI, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE };
            barriers[2].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barriers[2].Transition = { scratch_.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS };
            list->ResourceBarrier(3, barriers);
        }

        list->SetDescriptorHeaps(1, &heap);
        list->SetComputeRootSignature(root_.Get());
        list->SetPipelineState(pipeline_.Get());
        list->SetComputeRootDescriptorTable(0, gpu);
        list->Dispatch((width + 7) / 8, (height + 7) / 8, 1);

        {
            D3D12_RESOURCE_BARRIER barriers[3]{};
            barriers[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barriers[0].Transition = { hudless, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON };
            barriers[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barriers[1].Transition = { worldUI, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON };
            barriers[2].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barriers[2].Transition = { scratch_.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON };
            list->ResourceBarrier(3, barriers);
        }

        // Preserve Streamline's tagged HUD-less resource identity by copying into hudless.
        const HRESULT copyHr = Interop::RecordCopy(list, scratch_.Get(), hudless);
        if (FAILED(copyHr)) { return copyHr; }

        if (!ui) { return S_OK; }

        // Pass 2 (Late NR rebuild): composed_ = ui over scratch_ (the new HUD-less)
        writeSRV(scratch_.Get(), cpu); cpu.ptr += stride;
        writeSRV(ui, cpu); cpu.ptr += stride;
        writeUAV(composed_.Get(), cpu);
        gpu.ptr += static_cast<UINT64>(stride) * 3;

        {
            D3D12_RESOURCE_BARRIER barriers[3]{};
            barriers[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barriers[0].Transition = { scratch_.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE };
            barriers[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barriers[1].Transition = { ui, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE };
            barriers[2].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barriers[2].Transition = { composed_.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS };
            list->ResourceBarrier(3, barriers);
        }

        list->SetDescriptorHeaps(1, &heap);
        list->SetComputeRootSignature(root_.Get());
        list->SetPipelineState(pipeline_.Get());
        list->SetComputeRootDescriptorTable(0, gpu);
        list->Dispatch((width + 7) / 8, (height + 7) / 8, 1);

        {
            D3D12_RESOURCE_BARRIER barriers[3]{};
            barriers[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barriers[0].Transition = { scratch_.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON };
            barriers[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barriers[1].Transition = { ui, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON };
            barriers[2].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barriers[2].Transition = { composed_.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON };
            list->ResourceBarrier(3, barriers);
        }

        if (outComposed) { *outComposed = composed_.Get(); }
        return S_OK;
    }

    HRESULT WorldUIComposePass::RecordStampGuides(ID3D12Device* device, ID3D12GraphicsCommandList* list, std::size_t slot,
        ID3D12Resource* worldUI, ID3D12Resource* motion, ID3D12Resource* depth,
        bool depthInverted, std::span<const WorldAttachedUI::MotionEntry> entries)
    {
        if (!device || !list || slot >= heaps_.size() || !worldUI || !motion || !depth) { return E_INVALIDARG; }
        if (entries.empty()) { return S_OK; }

        const auto worldDesc = worldUI->GetDesc();
        const auto motionDesc = motion->GetDesc();
        const auto depthDesc = depth->GetDesc();
        if (!Plain2D(worldDesc) || !SameExtent(motionDesc, depthDesc)) { return E_INVALIDARG; }

        const auto gw = static_cast<UINT>(motionDesc.Width);
        const auto gh = motionDesc.Height;
        if (!stampRoot_ || !stampPipeline_ || !stampCB_[slot] ||
            !GuideTargetsMatch(gw, gh, motionDesc.Format, depthDesc.Format)) {
            return E_FAIL;
        }

        StampConstantsBuffer cbData{};
        cbData.guideWidth = gw;
        cbData.guideHeight = gh;
        cbData.worldUIWidth = static_cast<UINT>(worldDesc.Width);
        cbData.worldUIHeight = worldDesc.Height;
        const auto count = (std::min)(entries.size(), WorldAttachedUI::kMaxWorldUIMotionEntries);
        cbData.entryCount = static_cast<std::uint32_t>(count);
        cbData.depthInverted = depthInverted ? 1u : 0u;
        std::memcpy(cbData.entries, entries.data(), count * sizeof(WorldAttachedUI::MotionEntry));

        void* mapped = nullptr;
        const D3D12_RANGE readRange{ 0, 0 };
        HRESULT hr = stampCB_[slot]->Map(0, &readRange, &mapped);
        if (FAILED(hr)) { return hr; }
        std::memcpy(mapped, &cbData, sizeof(cbData));
        stampCB_[slot]->Unmap(0, nullptr);

        auto* heap = heaps_[slot].Get();
        const auto stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        auto cpu = heap->GetCPUDescriptorHandleForHeapStart();
        auto gpu = heap->GetGPUDescriptorHandleForHeapStart();
        cpu.ptr += static_cast<SIZE_T>(stride) * 6;
        gpu.ptr += static_cast<UINT64>(stride) * 6;

        auto writeSRV = [&](ID3D12Resource* resource, D3D12_CPU_DESCRIPTOR_HANDLE handle) {
            D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
            srv.Format = resource->GetDesc().Format;
            srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            srv.Texture2D.MipLevels = 1;
            device->CreateShaderResourceView(resource, &srv, handle);
        };
        auto writeUAV = [&](ID3D12Resource* resource, D3D12_CPU_DESCRIPTOR_HANDLE handle) {
            D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
            uav.Format = resource->GetDesc().Format;
            uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            device->CreateUnorderedAccessView(resource, nullptr, &uav, handle);
        };

        writeSRV(worldUI, cpu); cpu.ptr += stride;
        writeSRV(motion, cpu); cpu.ptr += stride;
        writeSRV(depth, cpu); cpu.ptr += stride;
        writeUAV(motionScratch_.Get(), cpu); cpu.ptr += stride;
        writeUAV(depthScratch_.Get(), cpu);

        {
            D3D12_RESOURCE_BARRIER barriers[5]{};
            barriers[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barriers[0].Transition = { worldUI, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE };
            barriers[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barriers[1].Transition = { motion, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE };
            barriers[2].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barriers[2].Transition = { depth, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE };
            barriers[3].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barriers[3].Transition = { motionScratch_.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS };
            barriers[4].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barriers[4].Transition = { depthScratch_.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS };
            list->ResourceBarrier(5, barriers);
        }

        list->SetDescriptorHeaps(1, &heap);
        list->SetComputeRootSignature(stampRoot_.Get());
        list->SetPipelineState(stampPipeline_.Get());
        list->SetComputeRootConstantBufferView(0, stampCB_[slot]->GetGPUVirtualAddress());
        list->SetComputeRootDescriptorTable(1, gpu);
        list->Dispatch((gw + 7) / 8, (gh + 7) / 8, 1);

        {
            D3D12_RESOURCE_BARRIER barriers[5]{};
            barriers[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barriers[0].Transition = { worldUI, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON };
            barriers[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barriers[1].Transition = { motion, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON };
            barriers[2].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barriers[2].Transition = { depth, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON };
            barriers[3].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barriers[3].Transition = { motionScratch_.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON };
            barriers[4].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barriers[4].Transition = { depthScratch_.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON };
            list->ResourceBarrier(5, barriers);
        }

        if (FAILED(hr = Interop::RecordCopy(list, motionScratch_.Get(), motion))) { return hr; }
        if (FAILED(hr = Interop::RecordCopy(list, depthScratch_.Get(), depth))) { return hr; }
        return S_OK;
    }

    void WorldUIComposePass::ResetAfterRetirement()
    {
        width_ = 0;
        height_ = 0;
        format_ = DXGI_FORMAT_UNKNOWN;
        guideWidth_ = 0;
        guideHeight_ = 0;
        motionFormat_ = DXGI_FORMAT_UNKNOWN;
        depthFormat_ = DXGI_FORMAT_UNKNOWN;
        scratch_.Reset();
        composed_.Reset();
        motionScratch_.Reset();
        depthScratch_.Reset();
        for (auto& cb : stampCB_) { cb.Reset(); }
        for (auto& heap : heaps_) { heap.Reset(); }
        pipeline_.Reset();
        root_.Reset();
        stampPipeline_.Reset();
        stampRoot_.Reset();
    }
}
