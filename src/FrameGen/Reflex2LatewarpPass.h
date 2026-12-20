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
        ID3D12Resource* objects{};     // Optional packed depth+group object classification texture
        std::uint32_t objectMaskGroup{ 1 }; // 1 = Group::FirstPerson, 2 = Group::Player (3rd person)
        ID3D12Resource* ui{};          // UI layer, or the finished real frame when uiReference is present
        ID3D12Resource* uiReference{}; // Same real frame without UI, even on generated presents
        ID3D12Resource* noWarpMask{};  // Optional explicit mask (red > 0 skips warp)
        ID3D12Resource* destination{}; // Swapchain backbuffer or output target
        bool depthInverted{};
        bool premultipliedUI{ true };
        bool useMatrixBuffer{ false };
        bool edgeBlend{ false };
        bool fillEdgesAndHoles{ true };
        bool debugView{ false };
        // Optional real-frame donors for filling uncovered edges and disocclusion holes
        // behind held objects (1P weapons / 3P player) instead of NVIDIA's single-frame inpaint.
        ID3D12Resource* nextRealColor{};
        ID3D12Resource* nextRealDepth{};
        float targetToNext[16]{};
        bool hasNextReal{ false };
        bool nextRealIsBgCache{ false };
        ID3D12Resource* prevRealColor{};
        ID3D12Resource* prevRealDepth{};
        float targetToPrev[16]{};
        bool hasPrevReal{ false };
        // Optional rolling unoccluded background cache update (runs once per new real bgSourceSeq):
        // remembers real world pixels behind wide 1P weapons / 3P character across multiple frames.
        ID3D12Resource* bgSourceColor{};
        ID3D12Resource* bgSourceDepth{};
        sl::Constants bgSourceCamera{};
        sl::Constants renderedCamera{};
        std::uint64_t bgSourceSeq{ 0 };
        bool hasBgSource{ false };
        // Optional generated-frame depth alignment: when true, reprojects `depth` from
        // `depthSource*` (curCamera, phase=1.0) back to `rendered*` (interpolated phase)
        // before running Latewarp so world depth silhouettes match generated frame color.
        bool reprojectDepthFromSource{ false };
        DirectX::XMFLOAT4X4 depthSourceWorldToView{};
        DirectX::XMFLOAT4X4 depthSourceViewToClip{};
        // Optional monotonic snapshot sequence (reuses cached NoWarpMask across all flips of a batch).
        std::uint64_t snapshotSeq{ 0 };
        // Optional depth-based 1st-person no-warp mask (unioned with 1P object mask) and dilation margin.
        float noWarpDistance{};
        int maskMarginPx{ 3 };
        float cameraNear{ 0.1f };
        float cameraFar{ 10000.0f };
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
        ID3D12Resource* backbuffer{};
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
    void PopulateNgxParameters(NVSDK_NGX_Parameter* params, const NgxEvalBinding& binding);

    using Telemetry = TelemetrySnapshot;

    // Dual-backend Reflex 2 Frame Warp pass for D3D12:
    //   1. NVIDIA nvngx_latewarp.dll (NGX feature 15, BYOR — initialized lazily after Streamline).
    //   2. Built-in D3D12 compute shader fallback (depth-based camera reprojection + UI composite).
    // Also generates an optional depth-threshold R8_UNORM NoWarpMask for 1st-person arms/weapons.
    class LatewarpPass
    {
    public:
        static constexpr std::size_t kWarpSlots = 8;

        LatewarpPass() = default;
        ~LatewarpPass();
        LatewarpPass(const LatewarpPass&) = delete;
        LatewarpPass& operator=(const LatewarpPass&) = delete;

        void ConfigureRuntime(const RuntimeProbeResult& probe, const std::filesystem::path& logDir);

        HRESULT Record(ID3D12Device* device, ID3D12GraphicsCommandList* list, std::size_t slot,
            BackendMode requestedBackend, const WarpInputs& inputs,
            BackendMode* outUsedBackend = nullptr, std::string* outStatus = nullptr);

        bool UpdateMatrixBufferForSlot(std::size_t slot,
            const DirectX::XMFLOAT4X4& targetWorldToView,
            const DirectX::XMFLOAT4X4& targetViewToClip,
            const DirectX::XMFLOAT4X4& renderedWorldToView,
            const DirectX::XMFLOAT4X4& renderedViewToClip) noexcept;

        // Updates the persistently mapped compute-shader constant buffer matrices
        // (TargetToRendered, and optionally TargetToNext / TargetToPrev) for `slot`
        // right before command-list submission on the native path.
        bool UpdateShaderMatricesForSlot(std::size_t slot,
            const DirectX::XMFLOAT4X4& targetWorldToView,
            const DirectX::XMFLOAT4X4& targetViewToClip,
            const DirectX::XMFLOAT4X4& renderedWorldToView,
            const DirectX::XMFLOAT4X4& renderedViewToClip,
            const sl::Constants* renderedCamera = nullptr,
            const sl::Constants* nextDonorCamera = nullptr,
            const sl::Constants* prevDonorCamera = nullptr) noexcept;

        // A closed but unsubmitted list never populated its cached GPU textures.
        void DiscardRecording() noexcept;
        static bool PublicNgxInitialized() noexcept;
        static bool CanCompareUI(ID3D12Resource* composed, ID3D12Resource* clean, ID3D12Resource* destination) noexcept;

        // Caller must retire GPU work referencing owned textures/handles before calling.
        void ResetAfterRetirement();

        bool NvidiaReady() const noexcept { return ngxReady_; }
        const std::string& NvidiaStatus() const noexcept { return ngxStatus_; }
        const std::string& ShaderStatus() const noexcept { return shaderStatus_; }

    private:
#if defined(TRP_REFLEX2_STANDALONE)
        friend struct WarpHudTest;
#endif
        HRESULT EnsureOutputTarget(ID3D12Device* device, UINT width, UINT height, DXGI_FORMAT format);
        HRESULT EnsureMaskResources(ID3D12Device* device, UINT width, UINT height);
        HRESULT EnsureDepthReprojResources(ID3D12Device* device, UINT width, UINT height);
        HRESULT EnsureBgCacheResources(ID3D12Device* device, UINT width, UINT height, DXGI_FORMAT format);
        HRESULT EnsureMatrixBuffers(ID3D12Device* device);
        HRESULT EnsureShaderPipeline(ID3D12Device* device);
        bool EnsureNvidiaInitialized(ID3D12Device* device);
        ID3D12Resource* RecordDepthNoWarpMask(ID3D12Device* device, ID3D12GraphicsCommandList* list,
            std::size_t slot, const WarpInputs& inputs);
        void RecordUpdateBgCache(ID3D12Device* device, ID3D12GraphicsCommandList* list,
            std::size_t slot, const WarpInputs& inputs, ID3D12Resource* activeMask);
        ID3D12Resource* RecordReprojectedDepth(ID3D12Device* device, ID3D12GraphicsCommandList* list,
            std::size_t slot, const WarpInputs& inputs, ID3D12Resource* activeMask);
        HRESULT RecordNvidia(ID3D12Device* device, ID3D12GraphicsCommandList* list, std::size_t slot,
            const WarpInputs& inputs, ID3D12Resource* activeMask, std::string* outStatus);
        HRESULT RecordFinishNgx(ID3D12Device* device, ID3D12GraphicsCommandList* list, std::size_t slot,
            const WarpInputs& inputs, ID3D12Resource* activeMask, ID3D12Resource* warped);
        HRESULT RecordBuiltinShader(ID3D12Device* device, ID3D12GraphicsCommandList* list, std::size_t slot,
            const WarpInputs& inputs, ID3D12Resource* activeMask, std::string* outStatus,
            ID3D12Resource* finishNgxSource = nullptr);

        static DXGI_FORMAT TypedUAVFormat(DXGI_FORMAT format) noexcept;
        static DXGI_FORMAT TypedSRVFormat(DXGI_FORMAT format) noexcept;
        static DXGI_FORMAT DepthSRVFormat(DXGI_FORMAT format) noexcept;

        RuntimeProbeResult runtimeProbe_;
        std::filesystem::path ngxLogDir_;

        Microsoft::WRL::ComPtr<ID3D12Resource> output_;
        Microsoft::WRL::ComPtr<ID3D12Resource> finishOutput_;
        UINT outputWidth_{};
        UINT outputHeight_{};
        DXGI_FORMAT outputFormat_{ DXGI_FORMAT_UNKNOWN };

        // Depth-threshold R8_UNORM NoWarpMask pass (1st-person hands/weapon mask).
        Microsoft::WRL::ComPtr<ID3D12RootSignature> maskRoot_;
        Microsoft::WRL::ComPtr<ID3D12PipelineState> maskPso_;
        Microsoft::WRL::ComPtr<ID3D12Resource> maskTex_;
        UINT maskWidth_{};
        UINT maskHeight_{};
        std::uint64_t maskCacheSeq_{ 0 };
        std::uint32_t maskCacheGroup_{ 0 };
        int maskCacheMargin_{ -1 };
        float maskCacheThreshold_{ -1.0f };
        bool maskCacheUsedObjects_{ false };
        ID3D12Resource* maskCacheDepth_{ nullptr };
        std::array<Microsoft::WRL::ComPtr<ID3D12DescriptorHeap>, kWarpSlots> maskHeaps_;
        std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, kWarpSlots> maskCBs_;
        std::array<void*, kWarpSlots> maskCBMapped_{};

        // Generated-frame depth reprojection pass (aligns phase=1.0 depth to phase=(k+1)/N).
        Microsoft::WRL::ComPtr<ID3D12RootSignature> depthReprojRoot_;
        Microsoft::WRL::ComPtr<ID3D12PipelineState> depthReprojPso_;
        Microsoft::WRL::ComPtr<ID3D12Resource> reprojDepthTex_;
        UINT reprojDepthWidth_{};
        UINT reprojDepthHeight_{};
        std::array<Microsoft::WRL::ComPtr<ID3D12DescriptorHeap>, kWarpSlots> depthReprojHeaps_;
        std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, kWarpSlots> depthReprojCBs_;
        std::array<void*, kWarpSlots> depthReprojCBMapped_{};

        // Rolling unoccluded background cache (ping-pong color + R32_FLOAT depth, updated once per real frame).
        Microsoft::WRL::ComPtr<ID3D12RootSignature> bgCacheRoot_;
        Microsoft::WRL::ComPtr<ID3D12PipelineState> bgCachePso_;
        std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, 2> bgCacheColor_;
        std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, 2> bgCacheDepth_;
        std::array<Microsoft::WRL::ComPtr<ID3D12DescriptorHeap>, kWarpSlots> bgCacheHeaps_;
        std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, kWarpSlots> bgCacheCBs_;
        std::array<void*, kWarpSlots> bgCacheCBMapped_{};
        UINT bgCacheWidth_{};
        UINT bgCacheHeight_{};
        DXGI_FORMAT bgCacheFormat_{ DXGI_FORMAT_UNKNOWN };
        std::size_t bgCacheIdx_{ 0 };
        bool bgCacheValid_{ false };
        std::uint64_t bgCacheSeq_{ 0 };
        sl::Constants bgCacheCam_{};

        // Per-slot 128-byte persistently mapped Latewarp.MatrixBuffer upload buffers.
        std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, kWarpSlots> matrixBuffers_;
        std::array<float*, kWarpSlots> matrixMapped_{};

        // Built-in D3D12 compute shader pipeline.
        Microsoft::WRL::ComPtr<ID3D12RootSignature> shaderRoot_;
        Microsoft::WRL::ComPtr<ID3D12PipelineState> shaderPso_;
        std::array<Microsoft::WRL::ComPtr<ID3D12DescriptorHeap>, kWarpSlots> shaderHeaps_;
        std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, kWarpSlots> shaderCBs_;
        std::array<void*, kWarpSlots> shaderCBMapped_{};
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
