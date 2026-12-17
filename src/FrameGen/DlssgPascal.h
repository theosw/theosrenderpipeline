#pragma once
#include <d3d11.h>
#include <d3d12.h>
#include <sl_consts.h>
#include <cstdint>
#include <functional>

namespace TheosRenderPipeline::DlssgPascal
{
    const char* AdmissionReason(const LUID& luid);
    bool TraceEnabled();
    bool StartResident(ID3D11Device*, ID3D12Device*, ID3D12CommandQueue*);
    int PollProviderRequest(unsigned& multiplier); // Explicit startup diagnostic file; -1 means no new request.
    const char* NativeUnavailable(unsigned width, unsigned height, unsigned format,
        unsigned renderWidth = 0, unsigned renderHeight = 0);
    unsigned NativeGeneratedCount(unsigned requested, unsigned format, const char** reason = nullptr);
    // Readers enqueue on the evaluator queue before returning. Its final signal
    // covers all index readers before this slot can be reused.
    using OffscreenReader = std::function<void(unsigned index, ID3D12Resource*)>;
    unsigned MaximumOffscreenGeneratedFrames();
    bool EvaluateOffscreen(ID3D11Device*, ID3D12Device*, ID3D12CommandQueue*,
        ID3D11Texture2D* color, ID3D11Texture2D* depth, ID3D11Texture2D* motion,
        const sl::Constants&, bool reset, unsigned renderWidth, unsigned renderHeight,
        unsigned generatedCount = 1, const OffscreenReader& reader = {});
    // Call after the finished-scene/UI list is submitted on the SAME queue.
    // S_OK publishes a complete queued group; S_FALSE is current-frame passthrough.
    HRESULT SubmitNative(ID3D11Device*, ID3D12Device*, ID3D12CommandQueue*, ID3D12CommandQueue* presentationQueue,
        ID3D12Resource* scene, ID3D12Resource* depth, ID3D12Resource* motion, ID3D12Resource* ui,
        const sl::Constants&, std::uint64_t applicationFrame, bool eligible, unsigned generatedCount, std::uint64_t sceneEpoch);
    bool NativePairPending();
    void NativeSceneChanged(); // Thread-safe invalidation notification only.
    std::uint64_t NativeSceneEpoch();
    void CancelNativePair(std::uint64_t detached = 0);
    HRESULT CopyNativeOutput(ID3D12Resource* destination, unsigned nativeIndex, unsigned count, std::uint64_t detached = 0);
    std::uint64_t DetachNativeOutput(); // Complete evaluated group retained for the presentation worker.
    HRESULT NativeReady(std::uint64_t detached, double* gpuTimeUs);
    HRESULT NativePresented(HRESULT, std::uint64_t detached = 0);
    bool RetireNative(); // May wait: lifecycle boundary only, never the hot path.
    bool Failed();
}
