#pragma once

#include "Reflex2CameraPredictor.h"
#include "Reflex2LatewarpPass.h"
#include "Reflex2Output.h"
#include "Reflex2RuntimeProbe.h"
#include "Reflex2Settings.h"

#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace TheosRenderPipeline::Reflex2
{
    // Cycle-safe single-slot COM vtable hook state shared by PostFgPresentHook and tests.
    // Restores the vtable slot on Detach() whenever our hook is still at the head so
    // third-party overlays (e.g. Steam's gameoverlayrenderer64.dll) that inspect/re-hook
    // CDXGISwapChain on every CreateSwapChain never record our hook as their original.
    // If another hook chained on top of us, Detach() leaves the chain intact and keeps
    // `live == true` so a subsequent Attach() never re-inserts a cycle.
    struct VtableHookSlot
    {
        void* original{ nullptr };
        bool live{ false };

        static bool ExchangeSlot(void** vtable, std::size_t slot, void* replacement, void** outPrev) noexcept
        {
            if (!vtable) { return false; }
            DWORD oldProtect = 0;
            if (!::VirtualProtect(&vtable[slot], sizeof(void*), PAGE_READWRITE, &oldProtect)) {
                return false;
            }
            void* prev = ::InterlockedExchangePointer(&vtable[slot], replacement);
            if (outPrev) { *outPrev = prev; }
            DWORD ignored = 0;
            ::VirtualProtect(&vtable[slot], sizeof(void*), oldProtect, &ignored);
            return true;
        }

        static bool CompareExchangeSlot(void** vtable, std::size_t slot, void* expectedCurrent, void* replacement) noexcept
        {
            if (!vtable || !replacement) { return false; }
            DWORD oldProtect = 0;
            if (!::VirtualProtect(&vtable[slot], sizeof(void*), PAGE_READWRITE, &oldProtect)) {
                return false;
            }
            void* prev = ::InterlockedCompareExchangePointer(&vtable[slot], replacement, expectedCurrent);
            DWORD ignored = 0;
            ::VirtualProtect(&vtable[slot], sizeof(void*), oldProtect, &ignored);
            return prev == expectedCurrent;
        }

        bool Attach(void** vtable, std::size_t slot, void* hook) noexcept
        {
            if (!vtable || !hook) { return false; }
            if (live) { return true; }
            void* prev = nullptr;
            if (!ExchangeSlot(vtable, slot, hook, &prev)) { return false; }
            if (prev != hook) { original = prev; }
            live = true;
            return true;
        }

        bool Detach(void** vtable, std::size_t slot, void* hook) noexcept
        {
            if (!vtable || !hook || !live || !original) { return false; }
            if (CompareExchangeSlot(vtable, slot, hook, original)) {
                live = false;
                return true;
            }
            return false;
        }
    };

    // Classifies untagged Present cadence (DLSS-G / XeFG) into hardware-burst mode
    // (RTX 50 DLSS-G HFM: 0.2-1.5 ms intra-burst flips followed by an 8-100 ms gap)
    // vs paced mode (XeFG with or without Flip Metering, DLSS-G Flip Metering OFF:
    // every individual flip paced >= 3.5 ms apart). Unit-tested directly.
    struct BurstCadenceTracker
    {
        std::int64_t prevPresentQpc{ 0 };
        std::int64_t lastBurstStartQpc{ 0 };
        std::int64_t smoothedBurstQpc{ 0 };
        bool inBurstMode{ false };
        unsigned intraBurstCount{ 0 };
        unsigned pacedFlipsWithoutBurst{ 0 };

        struct Result
        {
            double dtMs{ 0.0 };
            bool burstStart{ false };
            bool inBurstMode{ false };
        };

        void Reset() noexcept
        {
            prevPresentQpc = 0;
            lastBurstStartQpc = 0;
            smoothedBurstQpc = 0;
            inBurstMode = false;
            intraBurstCount = 0;
            pacedFlipsWithoutBurst = 0;
        }

        Result Observe(std::int64_t nowQpc, std::int64_t qpcFreq, bool allowBurstMode = true) noexcept
        {
            Result out{};
            out.dtMs = (prevPresentQpc > 0 && qpcFreq > 0 && nowQpc >= prevPresentQpc)
                ? (static_cast<double>(nowQpc - prevPresentQpc) * 1000.0 / static_cast<double>(qpcFreq))
                : 0.0;
            prevPresentQpc = nowQpc;

            if (!allowBurstMode) {
                const bool first = (lastBurstStartQpc == 0);
                lastBurstStartQpc = nowQpc;
                inBurstMode = false;
                intraBurstCount = 0;
                smoothedBurstQpc = 0;
                ++pacedFlipsWithoutBurst;
                out.burstStart = first;
                out.inBurstMode = false;
                return out;
            }

            constexpr double kIntraBurstMaxMs = 2.2;
            constexpr double kBurstGapMinMs = 4.0;
            constexpr double kFullFrameGapMinMs = 10.0;

            if (lastBurstStartQpc == 0) {
                lastBurstStartQpc = nowQpc;
                out.burstStart = true;
                out.inBurstMode = false;
                return out;
            }

            if (out.dtMs < kIntraBurstMaxMs) {
                ++intraBurstCount;
                pacedFlipsWithoutBurst = 0;
                inBurstMode = true;
                out.burstStart = false;
                out.inBurstMode = true;
                return out;
            }

            if (out.dtMs >= kBurstGapMinMs) {
                if (intraBurstCount > 0) {
                    if (qpcFreq > 0 && nowQpc > lastBurstStartQpc) {
                        const std::int64_t burstDeltaQpc = nowQpc - lastBurstStartQpc;
                        const double burstMs = static_cast<double>(burstDeltaQpc) * 1000.0 / static_cast<double>(qpcFreq);
                        if (burstMs >= 8.0 && burstMs <= 100.0) {
                            smoothedBurstQpc = (smoothedBurstQpc > 0)
                                ? ((smoothedBurstQpc * 7 + burstDeltaQpc) / 8)
                                : burstDeltaQpc;
                        }
                    }
                    lastBurstStartQpc = nowQpc;
                    intraBurstCount = 0;
                    pacedFlipsWithoutBurst = 0;
                    inBurstMode = true;
                    out.burstStart = true;
                    out.inBurstMode = true;
                    return out;
                }

                // No intra-burst flips occurred since the last gap. If we were already in burst
                // mode and see a full real-frame gap (>= 10 ms, e.g. after a 1-flip burst),
                // keep k=0 aligned while counting toward paced-mode exit after 2 gaps.
                const bool singleFlipBurstGap = inBurstMode && out.dtMs >= kFullFrameGapMinMs;
                lastBurstStartQpc = nowQpc;
                ++pacedFlipsWithoutBurst;
                if (pacedFlipsWithoutBurst >= 2) {
                    inBurstMode = false;
                    smoothedBurstQpc = 0;
                }
                out.burstStart = singleFlipBurstGap;
                out.inBurstMode = inBurstMode;
                return out;
            }

            // Middle band [2.2 ms, 4.0 ms): stay in current mode without forcing burst start.
            if (inBurstMode) {
                ++intraBurstCount;
                pacedFlipsWithoutBurst = 0;
            } else {
                ++pacedFlipsWithoutBurst;
            }
            out.burstStart = false;
            out.inBurstMode = inBurstMode;
            return out;
        }
    };

    // Phase-locked virtual scanout mouse clock for Flip Metering paced providers (e.g. XeFG).
    // Smooths out uneven CPU Present1 submit intervals (e.g. 7.1 / 7.9 / 9.3 / 2.2 ms) into
    // constant-step real mouse timestamps matching Hardware Flip Metering's uniform scanout
    // cadence, while staying strictly <= nowQpc (never extrapolating into the future).
    struct PacedMouseClock
    {
        std::int64_t prevNowQpc{ 0 };
        std::int64_t smoothedStepQpc{ 0 };
        std::int64_t clockQpc{ 0 };

        void Reset() noexcept
        {
            prevNowQpc = 0;
            smoothedStepQpc = 0;
            clockQpc = 0;
        }

        std::int64_t Advance(std::int64_t nowQpc, std::int64_t qpcFreq) noexcept
        {
            if (qpcFreq <= 0 || nowQpc <= 0) { return nowQpc; }
            const std::int64_t dtQpc = (prevNowQpc > 0 && nowQpc >= prevNowQpc)
                ? (nowQpc - prevNowQpc) : 0;
            prevNowQpc = nowQpc;
            const double dtMs = static_cast<double>(dtQpc) * 1000.0 / static_cast<double>(qpcFreq);

            if (dtMs >= 1.5 && dtMs <= 35.0) {
                smoothedStepQpc = (smoothedStepQpc > 0)
                    ? ((smoothedStepQpc * 7 + dtQpc) / 8)
                    : dtQpc;
            }

            const std::int64_t defaultStep = (qpcFreq * 6) / 1000;
            const std::int64_t stepQpc = smoothedStepQpc > 0 ? smoothedStepQpc : defaultStep;
            const std::int64_t maxTargetLag = (qpcFreq * 45) / 10000; // 4.5 ms
            const std::int64_t targetLag = (std::min)(maxTargetLag, (stepQpc * 3) / 4);
            const std::int64_t targetClock = nowQpc - targetLag;

            if (clockQpc <= 0 || dtMs <= 0.0 || dtMs > 50.0) {
                clockQpc = targetClock;
                return clockQpc;
            }

            clockQpc += stepQpc;
            clockQpc += (targetClock - clockQpc) / 16;

            const std::int64_t maxDriftLag = (std::max)((qpcFreq * 12) / 1000, stepQpc * 2);
            const std::int64_t minClock = nowQpc - maxDriftLag;
            if (clockQpc > nowQpc) { clockQpc = nowQpc; }
            if (clockQpc < minClock) { clockQpc = minClock; }
            return clockQpc;
        }
    };

    // Installs passive observer detours on USER32!GetRawInputData and GetRawInputBuffer
    // once per process so raw mouse packets read by DirectInput8 (or Skyrim/mods) are
    // observed at full USB polling rate without ever stealing RegisterRawInputDevices.
    void EnsureRawInputObserverInstalled();

    // Scoped vtable intercept on the real IDXGIFactory / IDXGIFactory2 around
    // presenter swapchain creation (Streamline DLSS-G, Intel XeFG, or ANR) to
    // capture the actual underlying DXGI swapchain and the exact D3D12 command
    // queue that submits its Presents. Unrelated threads always forward cleanly
    // through the preserved original factory methods.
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
        OrbitArm prevOrbitArm{};
        OrbitArm curOrbitArm{};
        std::int64_t prevPolledX{};
        std::int64_t prevPolledY{};
        std::int64_t prevPolledQpcX{};
        std::int64_t prevPolledQpcY{};
        bool prevPolledValidX{};
        bool prevPolledValidY{};
        std::int64_t polledX{};
        std::int64_t polledY{};
        std::int64_t polledQpcX{};
        std::int64_t polledQpcY{};
        std::int64_t captureQpc{};
        unsigned expectedMultiplier{ 1 };
        unsigned source{};
        bool tagged{};
        bool allowBurstMode{ true };
        bool flipMeteringActive{ false };
        bool inFirstPerson{};
        bool overlayVisible{};
        bool depthInverted{};
        ID3D12Resource* depth{};
        ID3D12Resource* ui{};
        ID3D12Resource* clean{};   // Skyrim's clean HUD-less world scene (for SWAP_SOURCE)
        ID3D12Resource* objects{}; // Exact 1st-person object classification texture
    };

    struct PostFgTelemetry
    {
        bool attached{};
        bool activeLastPresent{};
        bool nvidiaRuntimeReady{};
        bool retirementFault{};
        BackendMode activeBackend{ BackendMode::BuiltinShader };
        std::string status;
        std::uint64_t warpedPresents{};
        std::uint64_t skippedPresents{};
        std::uint64_t skipLock{};
        std::uint64_t skipNoSnapshot{};
        std::uint64_t skipSlotBusy{};
        std::uint64_t skipPassFailed{};
        float lastYawDegrees{};
        float lastPitchDegrees{};
        std::int64_t lastLateRawX{};
        std::int64_t lastLateRawY{};
    };

    // Intercepts Present / Present1 on the real DXGI swapchain underneath DLSS-G,
    // XeFG, or ANR so generated and real frames are warped to fresh mouse deltas
    // right before display flip:
    //   - Uses mouse-only continuous interpolation (no FG-motion cancellation).
    //   - Uses separate lock-free telemetry atomics & short-lock FIFO publication so
    //     the render thread never blocks the pacer thread.
    //   - Uses fallible fence retirement (retains resources on timeout/signal fault).
    //   - Logs a compact QPC spacing burst so hardware flip-metering cadence is visible.
    class PostFgPresentHook final
    {
    public:
        static PostFgPresentHook& Get();

        bool Attach(ID3D12Device* device, IDXGISwapChain* realChain, ID3D12CommandQueue* realQueue,
            const RuntimeProbeResult& probe, const std::filesystem::path& logDir);

        void ConfigureRuntime(const RuntimeProbeResult& probe, const std::filesystem::path& logDir);

        int RecordFrameSnapshot(ID3D12Device* device, ID3D12GraphicsCommandList* list,
            const PostFgFrameParams& params);

        void PublishFrameSnapshot(int snapshotSlot, ID3D12Fence* readyFence, UINT64 readyFenceValue);

        void Pause() noexcept
        {
            warpArmed_.store(false, std::memory_order_release);
            resetFifoPending_.store(true, std::memory_order_release);
            telActiveLast_.store(false, std::memory_order_release);
        }

        // Returns true if all in-flight post-FG GPU work retired cleanly.
        bool Drain();

        // Returns true if resources retired cleanly (false retains them until process exit).
        bool Detach();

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
            ID3D12Resource* cleanSceneTex, UINT width, UINT height);
        HRESULT EnsureSnapshotTextures(ID3D12Device* device, std::size_t idx,
            ID3D12Resource* depth, ID3D12Resource* ui, ID3D12Resource* clean, ID3D12Resource* objects);
        bool WaitForFenceValue(UINT64 target);
        void RetainUnretired(Microsoft::WRL::ComPtr<IUnknown> obj);
        void StartJitThreadLocked();
        void FlushPendingJitGates();
        void StopJitThread();

        static constexpr std::size_t kCommandRingSlots = LatewarpPass::kWarpSlots; // 8 slots
        static constexpr std::size_t kSnapshotSlots = 8;

        struct JitJob
        {
            std::size_t slot{};
            UINT64 gateValue{};
            std::int64_t releaseQpc{};
            bool updateMatrixBuffer{ false };
            bool updateShaderCB{ false };
            bool hasNextDonor{ false };
            bool hasPrevDonor{ false };
            bool isGenerated{ false };
            bool inFirstPerson{ true };
            bool overlayVisible{ false };
            float phase{ 1.0f };
            Settings settings{};
            SensitivityCalibrator::Snapshot calibration{};
            std::int64_t prevPolledX{};
            std::int64_t prevPolledY{};
            bool prevPolledValidX{};
            bool prevPolledValidY{};
            std::int64_t polledX{};
            std::int64_t polledY{};
            std::int64_t floorQpcX{};
            std::int64_t floorQpcY{};
            sl::Constants renderedConst{};
            OrbitArm activeArm{};
            DirectX::XMFLOAT4X4 renderedWorldToView{};
            DirectX::XMFLOAT4X4 renderedViewToClip{};
            sl::Constants nextDonorCam{};
            sl::Constants prevDonorCam{};
        };

        void ExecuteJitJob(const JitJob& job);
        void JitThreadMain();

        struct SnapshotSlot
        {
            Microsoft::WRL::ComPtr<ID3D12Resource> depth;
            Microsoft::WRL::ComPtr<ID3D12Resource> ui;
            Microsoft::WRL::ComPtr<ID3D12Resource> clean;
            Microsoft::WRL::ComPtr<ID3D12Resource> objects;
            bool hasUI{};
            bool hasClean{};
            bool hasObjects{};
            PostFgFrameParams params{};
            Microsoft::WRL::ComPtr<ID3D12Fence> readyFence;
            UINT64 readyFenceValue{};
            std::atomic<UINT64> lastReadFenceValue{ 0 };
            std::uint64_t seq{};
            bool valid{};
        };

        std::atomic<IDXGISwapChain*> activeChain_{ nullptr };
        void** attachedVtable_{ nullptr };
        std::atomic<bool> warpArmed_{ false };
        std::atomic<bool> resetFifoPending_{ false };
        std::atomic<bool> retirementFault_{ false };

        // Lock-free telemetry counters (read from UI/render thread without blocking pacer).
        std::atomic<bool> telAttached_{ false };
        std::atomic<bool> telActiveLast_{ false };
        std::atomic<bool> telNvidiaReady_{ false };
        std::atomic<int> telBackend_{ static_cast<int>(BackendMode::BuiltinShader) };
        std::atomic<std::uint64_t> telWarped_{ 0 };
        std::atomic<std::uint64_t> telSkipped_{ 0 };
        std::atomic<std::uint64_t> telSkipLock_{ 0 };
        std::atomic<std::uint64_t> telSkipNoSnap_{ 0 };
        std::atomic<std::uint64_t> telSkipSlotBusy_{ 0 };
        std::atomic<std::uint64_t> telSkipPassFail_{ 0 };
        std::atomic<float> telLastYawDeg_{ 0.0f };
        std::atomic<float> telLastPitchDeg_{ 0.0f };
        std::atomic<std::int64_t> telLastLateX_{ 0 };
        std::atomic<std::int64_t> telLastLateY_{ 0 };
        mutable std::mutex statusMutex_;
        std::string telStatus_;

        // Short-lived lock protecting only snapshot handoff between render and pacer threads.
        std::mutex fifoMutex_;
        std::array<SnapshotSlot, kSnapshotSlots> snapshots_{};
        std::deque<int> batchFifo_;
        int activeBatchSlot_{ -1 };
        int lastCompletedSlot_{ -1 };
        int prevRealSlot_{ -1 };
        std::atomic<int> readingSlot_{ -1 };
        std::atomic<int> readingPrevSlot_{ -1 };
        unsigned flipInBatch_{ 0 };
        std::uint64_t nextSnapshotSeq_{ 0 };
        std::size_t recordCursor_{ 0 };

        // Pacer-side GPU state lock (acquired with try_to_lock in OnBeforeNativePresent; blocking only in Drain/Detach).
        std::mutex gpuMutex_;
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
        bool loggedFirstActive_{ false };
        bool loggedFirstFailure_{ false };
        // Failure-burst circuit breaker: 6 failed warps in 32 attempts pauses warp for 1 s
        // so the display never flickers between warped and unwarped frames.
        std::uint32_t failWindowMask_{ 0 };
        std::int64_t circuitBreakUntilQpc_{ 0 };

        // Per-Present QPC cadence tracking (detects HFM burst boundaries vs paced providers).
        std::int64_t qpcFreq_{ 0 };
        std::atomic<bool> providerAllowsBurst_{ true };
        BurstCadenceTracker cadence_{};
        PacedMouseClock pacedClock_{};
        std::uint64_t totalNativePresents_{ 0 };
        std::uint32_t qpcBurstLogged_{ 0 };
        std::string qpcBurstLine_;

        // Just-In-Time HFM GPU fence gate: delays GPU execution of burst frames k>=1 until
        // ~1.5 ms before their HFM scanout target, updating their warp matrices with live
        // 1000 Hz mouse input right before signaling jitGateFence_.
        // Locking invariant: jitThread_ NEVER acquires gpuMutex_ or fifoMutex_.
        Microsoft::WRL::ComPtr<ID3D12Fence> jitGateFence_;
        UINT64 jitGateValue_{ 0 };
        std::int64_t lastJitReleaseQpc_{ 0 };
        std::mutex jitMutex_;
        std::condition_variable jitCv_;
        std::deque<JitJob> jitQueue_;
        bool jitBusy_{ false };
        bool jitStop_{ false };
        std::atomic<bool> jitWakeFlag_{ false };
        HANDLE jitWakeEvent_{ nullptr };
        HANDLE jitTimer_{ nullptr };
        std::thread jitThread_;

        // Process-retained objects if a fence wait ever times out (never free GPU-referenced memory).
        std::vector<Microsoft::WRL::ComPtr<IUnknown>> retainedOnFault_;
    };
}
