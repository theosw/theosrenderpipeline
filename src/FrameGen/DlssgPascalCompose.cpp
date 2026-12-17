#include "DlssgPascalCompose.h"
#include <d3dcompiler.h>
#include <cstring>

namespace TheosRenderPipeline::DlssgPascal
{
	using Microsoft::WRL::ComPtr;
	namespace
	{
        constexpr const char* shader = R"(
Texture2D<float4> scene : register(t0);
Texture2D<float4> ui : register(t1);
float4 VS(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2,-2) + float2(-1,1), 0, 1);
}
float4 PS(float4 position : SV_Position) : SV_Target {
    int3 p = int3(position.xy,0);
    float4 s = scene.Load(p), u = ui.Load(p);
    return float4(s.rgb * (1-u.a) + u.rgb, max(s.a,u.a));
})";

		void Transition(ID3D12GraphicsCommandList* list, ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
		{
			D3D12_RESOURCE_BARRIER b{}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			b.Transition = { resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after };
			list->ResourceBarrier(1, &b);
		}
	}

	HRESULT ComposePass::Initialize(ID3D12Device* device, DXGI_FORMAT format)
	{
		if (pipeline_) { return format == format_ ? S_OK : E_INVALIDARG; }
        D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV,2,0,0,0};
        D3D12_ROOT_PARAMETER parameter{};
        parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        parameter.DescriptorTable = {1,&range}; parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_ROOT_SIGNATURE_DESC desc{1,&parameter,0,nullptr,D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT};
		ComPtr<ID3DBlob> serialized, error, vs, ps;
		auto hr = D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, &error);
		if (FAILED(hr)) { return hr; }
		hr = device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(), IID_PPV_ARGS(&root_));
		if (FAILED(hr)) { return hr; }
		hr = D3DCompile(shader, std::strlen(shader), "DlssgPascalCompose", nullptr, nullptr, "VS", "vs_5_1", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &vs, &error);
		if (FAILED(hr)) { return hr; }
		hr = D3DCompile(shader, std::strlen(shader), "DlssgPascalCompose", nullptr, nullptr, "PS", "ps_5_1", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &ps, &error);
		if (FAILED(hr)) { return hr; }
		D3D12_GRAPHICS_PIPELINE_STATE_DESC pso{};
		pso.pRootSignature = root_.Get(); pso.VS = { vs->GetBufferPointer(), vs->GetBufferSize() }; pso.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
		auto& blend = pso.BlendState.RenderTarget[0];
		blend.SrcBlend = blend.SrcBlendAlpha = D3D12_BLEND_ONE; blend.DestBlend = blend.DestBlendAlpha = D3D12_BLEND_ZERO;
		blend.BlendOp = blend.BlendOpAlpha = D3D12_BLEND_OP_ADD; blend.LogicOp = D3D12_LOGIC_OP_NOOP;
		blend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
		pso.SampleMask = UINT_MAX; pso.SampleDesc.Count = 1;
		pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID; pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		pso.RasterizerState.DepthClipEnable = TRUE;
		pso.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
		pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		pso.NumRenderTargets = 1; pso.RTVFormats[0] = format;
		// Publish pipeline last so partial initialization cannot look ready.
		for (std::size_t slot = 0; slot < srv_.size(); ++slot) {
			D3D12_DESCRIPTOR_HEAP_DESC heap{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
			hr = device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(srv_[slot].ReleaseAndGetAddressOf())); if (FAILED(hr)) { return hr; }
			heap.NumDescriptors = 1; heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; heap.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
			hr = device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(rtv_[slot].ReleaseAndGetAddressOf())); if (FAILED(hr)) { return hr; }
		}
		format_ = format;
        return device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&pipeline_));
	}

	HRESULT ComposePass::Record(ID3D12Device* device, ID3D12GraphicsCommandList* list, std::size_t slot, ID3D12Resource* source, ID3D12Resource* ui, ID3D12Resource* destination)
	{
		if (!device || !list || !source || !ui || !destination || source == destination || ui == destination || source == ui || slot >= srv_.size()) { return E_INVALIDARG; }
		const auto src = source->GetDesc(), dst = destination->GetDesc(), u = ui->GetDesc();
		if (src.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || dst.Dimension != src.Dimension ||
			src.Width != dst.Width || src.Height != dst.Height || src.DepthOrArraySize != 1 || dst.DepthOrArraySize != 1 ||
			src.MipLevels != 1 || dst.MipLevels != 1 || src.SampleDesc.Count != 1 || dst.SampleDesc.Count != 1 ||
			(src.Format != DXGI_FORMAT_R8G8B8A8_UNORM && src.Format != DXGI_FORMAT_B8G8R8A8_UNORM) ||
            dst.Format != src.Format || u.Format != src.Format || u.Width != src.Width || u.Height != src.Height ||
            u.Dimension != src.Dimension || u.DepthOrArraySize != 1 || u.MipLevels != 1 || u.SampleDesc.Count != 1 ||
            (u.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) ||
			(src.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) || !(dst.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)) { return E_INVALIDARG; }
		const auto initialized = Initialize(device, dst.Format); if (FAILED(initialized)) { return initialized; }
		// The owner has retired this command-ring slot before updating its views.
		source_[slot] = source; ui_[slot] = ui; destination_[slot] = destination;
		D3D12_SHADER_RESOURCE_VIEW_DESC view{}; view.Format = src.Format;
		view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		view.Texture2D.MipLevels = 1;
		auto cpu = srv_[slot]->GetCPUDescriptorHandleForHeapStart();
        device->CreateShaderResourceView(source, &view, cpu);
        cpu.ptr += device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        device->CreateShaderResourceView(ui, &view, cpu);
		const auto rtv = rtv_[slot]->GetCPUDescriptorHandleForHeapStart();
		device->CreateRenderTargetView(destination, nullptr, rtv);
		Transition(list, source, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        Transition(list, ui, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
		Transition(list, destination, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);
		auto* heap = srv_[slot].Get(); list->SetDescriptorHeaps(1, &heap);
		list->SetGraphicsRootSignature(root_.Get()); list->SetPipelineState(pipeline_.Get());
		list->SetGraphicsRootDescriptorTable(0, heap->GetGPUDescriptorHandleForHeapStart());
		const D3D12_VIEWPORT viewport{ 0, 0, static_cast<float>(dst.Width), static_cast<float>(dst.Height), 0, 1 };
		const D3D12_RECT scissor{ 0, 0, static_cast<LONG>(dst.Width), static_cast<LONG>(dst.Height) };
		list->RSSetViewports(1, &viewport); list->RSSetScissorRects(1, &scissor);
		list->OMSetRenderTargets(1, &rtv, FALSE, nullptr); list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		list->DrawInstanced(3, 1, 0, 0);
		Transition(list, source, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        Transition(list, ui, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
		Transition(list, destination, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON);
		return S_OK;
	}
}
