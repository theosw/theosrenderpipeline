#pragma once

#include "Reflex2CameraPredictor.h"
#include "Reflex2LatewarpPass.h"
#include "Reflex2RuntimeProbe.h"
#include "Reflex2Settings.h"

#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <mutex>
#include <string>

namespace TheosRenderPipeline::Reflex2
{
    // Installs passive observer detours on USER32!GetRawInputData and GetRawInputBuffer
    // once per process so raw mouse packets read by DirectInput8 (or Skyrim/mods) are
    // observed at full USB polling rate without ever stealing RegisterRawInputDevices.
    void EnsureRawInputObserverInstalled();

    // Scoped vtable intercept on the real IDXGIFactory / IDXGIFactory2 around
    // presenter swapchain creation (Streamline DLSS-G, Intel XeFG, or ANR) to
    // capture the actual underlying DXGI swapchain and the exact D3D12 command
    // queue that submits its Presents. Restores the factory vtable on scope exit.
    class NativeSwapChainCaptureScope final
    {
    public:
        explicit NativeSwapChainCaptureScope(IDXGIFactory* factory);
        ~NativeSwapChainCaptureScope();
        NativeSwapChainCaptureScope(const NativeSwapChainCaptureScope&) = delete;
        NativeSwapChainCaptureScope& operator=(const NativeSwapChainCaptureScope&) = delete;

        // Non-owning swapchain pointer (never AddRef'd, so presenter refcount probes stay exact).
        IDXGISwapChain* SwapChain() const noexcept { return capturedChain_; }
        ID3D12CommandQueue* Queue() const noexcept { return capturedQueue_.Get(); }

    private:
        static HRESULT STDMETHODCALLTYPE HookCreateSwapChain(
            IDXGIFactory* self, IUnknown* pDevice, DXGI_SWAP_CHAIN_DESC* pDesc, IDXGISwapChain** ppSwapChain);
        static HRESULT STDMETHODCALLTYPE HookCreateSwapChainForHwnd(
            IDXGIFactory2* self, IUnknown* pDevice, HWND hWnd, const DXGI_SWAP_CHAIN_DESC1* pDesc,
            const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pFullscreenDesc, IDXGIOutput* pRestrictToOutput,
            IDXGISwapChain1** ppSwapChain);

        using FnCreateSwapChain = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
        using FnCreateSwapChainForHwnd = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, HWND,
            const DXGI_SWAP_CHAIN_DESC1*, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);

        void** vtable_{};
        FnCreateSwapChain origCreateSwapChain_{};
        FnCreateSwapChainForHwnd origCreateSwapChainForHwnd_{};
        bool hookedCreate_{};
        bool hookedCreateForHwnd_{};
        IDXGISwapChain* capturedChain_{};
        Microsoft::WRL::ComPtr<ID3D12CommandQueue> capturedQueue_;
    };

    struct PostFgFrameParams
    {
        Settings settings{};
        SensitivityCalibrator::Snapshot calibration{};
        sl::Constants curCamera{};
        sl::Constants prevCamera{};
        bool prevCameraValid{};
        float frameDeltaYawRad{};
        float frameDeltaPitchRad{};
        std::int64_t polledX{};
        std::int64_t polledY{};
        unsigned expectedMultiplier{ 1 };
        bool inFirstPerson{};
        bool overlayVisible{};
        bool depthInverted{};
        ID3D12Resource* depth{};
        ID3D12Resource* ui{};
    };

    struct PostFgTelemetry
    {
        bool attached{};
        bool activeLastPresent{};
        bool nvidiaRuntimeReady{};
        BackendMode activeBackend{ BackendMode::BuiltinShader };
        std::string status;
        std::uint64_t warpedPresents{};
        std::uint64_t skippedPresents{};
        float lastYawDegrees{};
        float lastPitchDegrees{};
        std::int64_t lastLateRawX{};
        std::int64_t lastLateRawY{};
    };

    // Intercepts Present / Present1 on the real DXGI swapchain underneath DLSS-G,
    // XeFG, or ANR so every generated frame and every real frame is warped to the
    // latest raw mouse orientation right before display flip:
    //   - Uses a lock-free GPU-completed FIFO batch queue (zero queue->Wait deadlocks,
    //     exact per-flip phase cancellation for zero sawtooth/double-counting).
    //   - Un-composites baked HUD out of the flipped backbuffer into a clean HUD-less
    //     texture before Latewarp so neighboring world pixels never smear HUD elements.
    class PostFgPresentHook final
    {
    public:
        static PostFgPresentHook& Get();

        // Attaches to the active real DXGI swapchain (non-owning) and its present queue.
        bool Attach(ID3D12Device* device, IDXGISwapChain* realChain, ID3D12CommandQueue* realQueue,
            const RuntimeProbeResult& probe, const std::filesystem::path& logDir);

        void ConfigureRuntime(const RuntimeProbeResult& probe, const std::filesystem::path& logDir);

        // Records GPU-to-GPU copies of depth/UI into a private snapshot slot on the
        // caller's command list (all inputs enter and leave COMMON state).
        // Returns the snapshot slot index (>= 0) to publish after Submit, or -1 if skipped.
        int RecordFrameSnapshot(ID3D12Device* device, ID3D12GraphicsCommandList* list,
            const PostFgFrameParams& params);

        // Publishes the recorded snapshot slot into the FIFO once the caller's command
        // list has been submitted with (readyFence, readyFenceValue).
        void PublishFrameSnapshot(int snapshotSlot, ID3D12Fence* readyFence, UINT64 readyFenceValue);

        // Lock-free pause for upcoming presents (safe to call on Alt-Tab / menu open).
        void Pause() noexcept
        {
            warpArmed_.store(false, std::memory_order_release);
            resetFifoPending_.store(true, std::memory_order_release);
        }

        // Drains all in-flight post-FG warp GPU work (must be called in Quiesce / Resize).
        void Drain();

        // Detaches from the current swapchain and releases all owned GPU resources.
        void Detach();

        bool Attached() const noexcept { return activeChain_.load(std::memory_order_acquire) != nullptr; }
        PostFgTelemetry Telemetry() const;

    private:
        PostFgPresentHook() = default;
        ~PostFgPresentHook();
        PostFgPresentHook(const PostFgPresentHook&) = delete;
        PostFgPresentHook& operator=(const PostFgPresentHook&) = delete;

        static HRESULT STDMETHODCALLTYPE HookPresent(IDXGISwapChain* self, UINT syncInterval, UINT flags);
        static HRESULT STDMETHODCALLTYPE HookPresent1(IDXGISwapChain1* self, UINT syncInterval, UINT flags,
            const DXGI_PRESENT_PARAMETERS* presentParams);

        void OnBeforeNativePresent(IDXGISwapChain* chain, UINT flags);
        HRESULT EnsureCommandRing(ID3D12Device* device);
        HRESULT EnsureBackbufferTargets(ID3D12Device* device, UINT width, UINT height, DXGI_FORMAT format);
        HRESULT EnsureCleanHudlessPipeline(ID3D12Device* device);
        HRESULT RecordCleanHudless(ID3D12Device* device, ID3D12GraphicsCommandList* list,
            std::size_t slot, ID3D12Resource* backbufferCopy, ID3D12Resource* uiTex,
            UINT width, UINT height);
        HRESULT EnsureSnapshotTextures(ID3D12Device* device, std::size_t idx,
            ID3D12Resource* depth, ID3D12Resource* ui);
        void WaitForFenceValue(UINT64 target);

        static constexpr std::size_t kCommandRingSlots = LatewarpPass::kWarpSlots; // 8 slots (handles up to x6 FG)
        static constexpr std::size_t kSnapshotSlots = 6;

        struct SnapshotSlot
        {
            Microsoft::WRL::ComPtr<ID3D12Resource> depth;
            Microsoft::WRL::ComPtr<ID3D12Resource> ui;
            bool hasUI{};
            PostFgFrameParams params{};
            Microsoft::WRL::ComPtr<ID3D12Fence> readyFence;
            UINT64 readyFenceValue{};
            UINT64 lastReadFenceValue{};
            std::uint64_t seq{};
            bool valid{};
        };

        std::atomic<IDXGISwapChain*> activeChain_{ nullptr };
        std::atomic<bool> warpArmed_{ false };
        std::atomic<bool> resetFifoPending_{ false };

        mutable std::mutex mutex_;
        Microsoft::WRL::ComPtr<ID3D12Device> device_;
        Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue_;
        std::array<Microsoft::WRL::ComPtr<ID3D12CommandAllocator>, kCommandRingSlots> allocators_;
        Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list_;
        Microsoft::WRL::ComPtr<ID3D12Fence> fence_;
        HANDLE fenceEvent_{};
        UINT64 fenceValue_{ 0 };
        std::array<UINT64, kCommandRingSlots> slotFenceValues_{};
        std::size_t slotCursor_{ 0 };

        Microsoft::WRL::ComPtr<ID3D12Resource> backbufferCopy_;
        Microsoft::WRL::ComPtr<ID3D12Resource> cleanHudless_;
        UINT copyWidth_{};
        UINT copyHeight_{};
        DXGI_FORMAT copyFormat_{ DXGI_FORMAT_UNKNOWN };

        // HUD un-composite compute pass (removes baked HUD from backbufferCopy_ before Latewarp).
        Microsoft::WRL::ComPtr<ID3D12RootSignature> cleanRoot_;
        Microsoft::WRL::ComPtr<ID3D12PipelineState> cleanPso_;
        std::array<Microsoft::WRL::ComPtr<ID3D12DescriptorHeap>, kCommandRingSlots> cleanHeaps_;
        std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, kCommandRingSlots> cleanCBs_;
        std::array<void*, kCommandRingSlots> cleanCBMapped_{};

        LatewarpPass pass_;
        RuntimeProbeResult probe_{};
        std::filesystem::path logDir_;

        std::array<SnapshotSlot, kSnapshotSlots> snapshots_{};
        std::deque<int> batchFifo_;
        int activeBatchSlot_{ -1 };
        unsigned flipInBatch_{ 0 };
        std::uint64_t nextSnapshotSeq_{ 0 };
        std::size_t recordCursor_{ 0 };
        bool loggedFirstActive_{ false };
        bool loggedFirstFailure_{ false };

        PostFgTelemetry telemetry_{};
    };
}
