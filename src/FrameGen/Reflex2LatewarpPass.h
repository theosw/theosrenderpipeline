#pragma once

#include "Reflex2CameraPredictor.h"
#include "Reflex2RuntimeProbe.h"
#include "Reflex2Settings.h"
#include "SourceDLSSGInterop.h"

#include <d3d12.h>
#include <nvsdk_ngx_params.h>
#include <wrl/client.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>

struct NVSDK_NGX_Handle;

namespace TheosRenderPipeline::Reflex2
{
    struct WarpInputs
    {
        // All input/output textures enter and leave D3D12_RESOURCE_STATE_COMMON.
        ID3D12Resource* hudless{};
        ID3D12Resource* depth{};
        ID3D12Resource* ui{};          // Optional premultiplied UI layer (same extent/format as hudless)
        ID3D12Resource* noWarpMask{};  // Optional mask (red > 0 skips warp)
        ID3D12Resource* destination{}; // Swapchain backbuffer or output target
        bool depthInverted{};
        bool premultipliedUI{ true };
        bool useMatrixBuffer{ false };
        DirectX::XMFLOAT4X4 renderedWorldToView{};
        DirectX::XMFLOAT4X4 renderedViewToClip{};
        DirectX::XMFLOAT4X4 targetWorldToView{};
        DirectX::XMFLOAT4X4 targetViewToClip{};
    };

    struct NgxEvalBinding
    {
        ID3D12Resource* hudless{};
        ID3D12Resource* depth{};
        ID3D12Resource* ui{};
        ID3D12Resource* noWarpMask{};
        ID3D12Resource* output{};
        ID3D12Resource* matrixBuffer{};
        UINT outputWidth{};
        UINT outputHeight{};
        UINT depthWidth{};
        UINT depthHeight{};
        UINT maskWidth{};
        UINT maskHeight{};
        bool depthInverted{};
        bool premultipliedUI{ true };
        std::uint32_t frameId{};
        void* targetWorldToView{};
        void* targetViewToClip{};
        void* renderedWorldToView{};
        void* renderedViewToClip{};
    };

    // Populates NVSDK_NGX_Parameter with the verified nvngx_latewarp.dll parameter contract.
    // Exposed as a free function so offline tests can assert the exact NGX contract via ResearchParameters.
    void PopulateNgxParameters(NVSDK_NGX_Parameter* params, const NgxEvalBinding& binding);

    struct Telemetry
    {
        bool enabled{};
        bool activeLastFrame{};
        bool nvidiaRuntimeFound{};
        bool nvidiaRuntimeReady{};
        bool rawInputActive{};
        BackendMode requestedBackend{ BackendMode::Auto };
        BackendMode activeBackend{ BackendMode::BuiltinShader };
        std::string runtimeSummary;
        std::string status{ "Off" };
        std::uint64_t warpedFrames{};
        std::uint64_t skippedFrames{};
        float lastYawDegrees{};
        float lastPitchDegrees{};
        std::int64_t lastLateRawX{};
        std::int64_t lastLateRawY{};
        SensitivityCalibrator::Snapshot calibration{};
    };

    // Dual-backend Reflex 2 Frame Warp pass for D3D12:
    //   1. NVIDIA nvngx_latewarp.dll (NGX feature 15, BYOR — initialized lazily after Streamline).
    //   2. Built-in D3D12 compute shader fallback (depth-based camera reprojection + UI composite).
    class LatewarpPass
    {
    public:
        LatewarpPass() = default;
        ~LatewarpPass();
        LatewarpPass(const LatewarpPass&) = delete;
        LatewarpPass& operator=(const LatewarpPass&) = delete;

        void ConfigureRuntime(const RuntimeProbeResult& probe, const std::filesystem::path& logDir);

        // Records one warp pass into `list` and copies the result to `inputs.destination`.
        // Returns S_OK on success, S_FALSE if skipped (e.g. unsupported format), or failure HRESULT.
        // Failures are non-fatal to the host swapchain; the caller keeps unwarped output.
        HRESULT Record(ID3D12Device* device, ID3D12GraphicsCommandList* list, std::size_t slot,
            BackendMode requestedBackend, const WarpInputs& inputs,
            BackendMode* outUsedBackend = nullptr, std::string* outStatus = nullptr);

        // Updates the persistently mapped GPU Latewarp.MatrixBuffer for `slot` right before
        // command list submission (effective when Record was called with useMatrixBuffer=true).
        bool UpdateMatrixBufferForSlot(std::size_t slot,
            const DirectX::XMFLOAT4X4& targetWorldToView,
            const DirectX::XMFLOAT4X4& targetViewToClip,
            const DirectX::XMFLOAT4X4& renderedWorldToView,
            const DirectX::XMFLOAT4X4& renderedViewToClip) noexcept;

        // Caller must retire GPU work referencing owned textures/handles before calling.
        void ResetAfterRetirement();

        bool NvidiaReady() const noexcept { return ngxReady_; }
        const std::string& NvidiaStatus() const noexcept { return ngxStatus_; }
        const std::string& ShaderStatus() const noexcept { return shaderStatus_; }

    private:
        HRESULT EnsureOutputTarget(ID3D12Device* device, UINT width, UINT height, DXGI_FORMAT format);
        HRESULT EnsureMatrixBuffers(ID3D12Device* device);
        HRESULT EnsureShaderPipeline(ID3D12Device* device);
        bool EnsureNvidiaInitialized(ID3D12Device* device);
        HRESULT RecordNvidia(ID3D12Device* device, ID3D12GraphicsCommandList* list, std::size_t slot,
            const WarpInputs& inputs, std::string* outStatus);
        HRESULT RecordBuiltinShader(ID3D12Device* device, ID3D12GraphicsCommandList* list, std::size_t slot,
            const WarpInputs& inputs, std::string* outStatus);

        static DXGI_FORMAT TypedUAVFormat(DXGI_FORMAT format) noexcept;
        static DXGI_FORMAT TypedSRVFormat(DXGI_FORMAT format) noexcept;
        static DXGI_FORMAT DepthSRVFormat(DXGI_FORMAT format) noexcept;

        RuntimeProbeResult runtimeProbe_;
        std::filesystem::path ngxLogDir_;

        // Shared UAV output texture (copied into destination after warp).
        Microsoft::WRL::ComPtr<ID3D12Resource> output_;
        UINT outputWidth_{};
        UINT outputHeight_{};
        DXGI_FORMAT outputFormat_{ DXGI_FORMAT_UNKNOWN };

        // Per-slot 128-byte persistently mapped Latewarp.MatrixBuffer upload buffers.
        std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, SourceDLSSG::kCommandSlots> matrixBuffers_;
        std::array<float*, SourceDLSSG::kCommandSlots> matrixMapped_{};

        // Built-in D3D12 compute shader pipeline.
        Microsoft::WRL::ComPtr<ID3D12RootSignature> shaderRoot_;
        Microsoft::WRL::ComPtr<ID3D12PipelineState> shaderPso_;
        std::array<Microsoft::WRL::ComPtr<ID3D12DescriptorHeap>, SourceDLSSG::kCommandSlots> shaderHeaps_;
        std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, SourceDLSSG::kCommandSlots> shaderCBs_;
        std::array<void*, SourceDLSSG::kCommandSlots> shaderCBMapped_{};
        std::string shaderStatus_{ "not initialized" };

        // NVIDIA NGX Latewarp (feature 15) state.
        bool ngxTried_{};
        bool ngxReady_{};
        NVSDK_NGX_Parameter* ngxParams_{};
        NVSDK_NGX_Handle* ngxFeature_{};
        UINT ngxWidth_{};
        UINT ngxHeight_{};
        std::uint32_t ngxFrameId_{};
        float ngxMatrices_[4][16]{};
        std::string ngxStatus_{ "not initialized" };
    };
}
