#include "AnrAsyncPresenter.h"

#include "AnrAsyncStats.h"
#include "Reflex2Output.h"
#include "AnrCompanionTransport.h"
#include "AnrD3D12Primitives.h"
#include "AnrDisplayWindow.h"
#include "../PluginPaths.h"

#include <Windows.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <format>
#include <mutex>
#include <optional>
#include <thread>

namespace TheosRenderPipeline::ANR
{
    namespace
    {
        using Microsoft::WRL::ComPtr;
        using Clock = std::chrono::steady_clock;

        constexpr unsigned kSlots = 3; // rendering, evaluating, presenting

        struct ListDiscardGuard
        {
            CommandListPool* pool{};
            ~ListDiscardGuard() { if (pool) { pool->Discard(); } }
            void Disarm() { pool = nullptr; }
        };
    }

    struct AsyncPresenter::State
    {
        struct Slot
        {
            std::array<ComPtr<ID3D12Resource>, kAsyncImages> local; // on the game GPU
            std::array<D3D12_RESOURCE_DESC, kAsyncImages> desc{};
            CompanionSlotState companion;
            UINT64 lastUse{};
            bool guides{};
        };

        struct Packet
        {
            unsigned slot{};
            ComPtr<ID3D12Fence> fence;
            UINT64 value{};
            UINT64 sequence{};
            AsyncFrame frame;
            UINT sync{ 1 };
            UINT flags{};
            Clock::time_point arrival{};
            double intervalMs{}; // since the previous hand-off
        };

        struct Batch
        {
            Packet packet;
            unsigned phases{};
            unsigned held{};
            std::array<ID3D12Resource*, kAsyncImages> inputs{};
            std::array<ID3D12Resource*, MaxPhases> outputs{};
            UINT64 evaluatedValue{}; // ANR's queue value covering this batch's work
            Clock::time_point readyAt{}; // when the evaluator handed it to pacing
            double evalMs{};
            Decision decision{};
        };

        struct HeldReservationGuard
        {
            State* state{};
            std::optional<unsigned> index;

            ~HeldReservationGuard() { Release(); }

            void Arm(State* s, unsigned idx)
            {
                state = s;
                index = idx;
            }

            void Release()
            {
                if (!state || !index) { return; }
                {
                    std::scoped_lock lock(state->mutex);
                    state->heldBusy[*index] = false;
                }
                state->wake.notify_all();
                index.reset();
                state = nullptr;
            }

            void Disarm()
            {
                index.reset();
                state = nullptr;
            }
        };

        ComPtr<ID3D12Device> game;
        ComPtr<ID3D12Device> device;
        CompanionTransport companion;
        std::string description{ "game GPU" };
        // queue presents (the swapchain's queue); evalQueue runs ANR, so present
        // copies never wait behind the next frame's evaluation.
        ComPtr<ID3D12CommandQueue> queue;
        ComPtr<ID3D12CommandQueue> evalQueue;
        FenceTimeline presented;
        FenceTimeline evaluated;
        FenceTimeline slotFree;
        FenceTimeline idleEval;
        FenceTimeline idlePresent;
        // Always evaluate ANR on evalQueue (from x2 up) so 10-20 ms ANR compute
        // never sits in front of PresentImage backbuffer copies on the swapchain
        // queue and breaks hardware flip-metering deadlines.
        std::atomic<unsigned> separateFrom{ 2 }; // multiplier from which ANR uses its own queue; 0 never
        ID3D12CommandQueue* lastTarget{};
        std::mutex idleMutex;
        CommandListPool presentLists;
        CommandListPool evalLists;
        // Approved phases, double-buffered so ANR can overwrite its outputs.
        std::array<std::array<ComPtr<ID3D12Resource>, MaxPhases>, 2> held;
        std::array<bool, 2> heldBusy{};
        // Presenting-queue value after the last copy from each set; ANR's queue waits
        // for it before writing that set again.
        std::array<UINT64, 2> heldRetire{};
        unsigned heldNext{};

        Presenter anr;
        bool anrReady{};
        unsigned activeMultiplier{};
        D3D12_RESOURCE_DESC evaluatedReal{};
        D3D12_RESOURCE_DESC evaluatedUI{};
        D3D12_RESOURCE_DESC evaluatedGuide{};
        HANDLE releaseEvent{}; // render thread's wait for a released slot
        std::array<Slot, kSlots> slots;

        // Render thread.
        UINT64 sequence{};
        std::optional<unsigned> acquired;
        std::optional<Packet> staged;
        Clock::time_point lastHandoff{};

        // Shared.
        std::mutex mutex;
        std::condition_variable wake;
        std::deque<Packet> pending;
        std::deque<Batch> ready;
        bool evaluating{};
        bool presenting{};
        std::atomic<bool> stop{ false };
        std::atomic<bool> flushing{ false };
        bool heldWait{}; // the evaluator waits for pacing to free a held set
        std::thread evaluator;
        std::thread pacer;
        std::atomic<unsigned> multiplier{ 2 };
        std::atomic<unsigned> lastBatch{};
        std::atomic<bool> generating{};
        std::atomic<HRESULT> fault{ S_OK };
        std::atomic<std::uint64_t> transitionEpoch{ 0 };
        mutable std::mutex statusMutex;
        std::string status{ "ANR async presenter not opened" };
        // The pacing thread's progress, and whether the render thread is waiting
        // for a slot that pacing has not presented yet (pacing is behind).
        std::atomic<UINT64> presentedSequence{};
        std::atomic<std::uint64_t> presentedBatches{};
        std::atomic<std::uint64_t> presentedOutputs{};
        std::atomic<bool> renderBlocked{};

        // Presenting thread.
        mutable std::mutex presentMutex; // serializes chain access between pacing and render thread
        ComPtr<IDXGISwapChain3> chain;
        std::array<ComPtr<ID3D12Resource>, 4> buffers;
        std::atomic<bool> cachedFullscreen{ false };
        std::atomic<long long> fullscreenCheckedNs{ 0 };
        double intervalMs{};
        std::array<double, 9> produced{};
        unsigned producedCount{};
        unsigned lastBatchCount{};
        double tighten{ 1.0 }; // pacing's share of the interval; drops while the game is ahead
        std::atomic<double> paceDown{ 0.95 };
        std::atomic<double> paceUp{ 1.01 };
        std::atomic<double> paceFloor{ 0.4 };
        // On: with VSync, x2 presents bunched (2.7/11.5 ms gaps) without it (2026-11-24).
        std::atomic<bool> paceVSync{ true };
        std::atomic<bool> flipMeteringEnabled{ true };
        std::atomic<bool> lagCatchUp{ true };
        std::atomic<std::uint32_t> outputFrameLimitUs{ 0 };
        std::atomic<bool> occluded{ false };
        Clock::time_point lastPresent{};
        Clock::time_point lastMeteredFlipTarget{};
        FlipMeteringController flipMetering;
        bool flipMeterLogged{};
        struct PendingCopy
        {
            UINT64 fenceValue{};
            Clock::time_point submittedAt{};
        };
        std::deque<PendingCopy> pendingCopies;
        AsyncStats stats;

        void PollCopyCompletions()
        {
            if (pendingCopies.empty() || !presented.fence) { return; }
            const UINT64 completed = presented.fence->GetCompletedValue();
            if (completed == UINT64_MAX) {
                pendingCopies.clear();
                return;
            }
            const auto now = Clock::now();
            while (!pendingCopies.empty() && completed >= pendingCopies.front().fenceValue) {
                const double waitMs = std::chrono::duration<double, std::milli>(
                    now - pendingCopies.front().submittedAt).count();
                stats.ObserveCopyGpuWait(waitMs);
                pendingCopies.pop_front();
            }
        }

        void SetStatus(std::string text)
        {
            std::scoped_lock lock(statusMutex);
            status = std::move(text);
        }

        // Drains both queues using dedicated fences so neither worker signals the other's.
        HRESULT IdleQueue()
        {
            std::scoped_lock lock(idleMutex);
            HRESULT hr = S_OK;
            if (evalQueue && idleEval.fence) {
                hr = idleEval.Signal(evalQueue.Get());
                if (SUCCEEDED(hr)) { hr = idleEval.WaitAll(); }
            }
            if (SUCCEEDED(hr) && queue && idlePresent.fence) {
                hr = idlePresent.Signal(queue.Get());
                if (SUCCEEDED(hr)) { hr = idlePresent.WaitAll(); }
            }
            return hr;
        }

        ID3D12Resource* Buffer(UINT index)
        {
            if (index >= buffers.size() || !chain) { return nullptr; }
            if (!buffers[index] && FAILED(chain->GetBuffer(index, IID_PPV_ARGS(&buffers[index])))) { return nullptr; }
            return buffers[index].Get();
        }

        struct PresentFlipRequest
        {
            bool configure{};
            bool disable{};
            unsigned outputs{};
            double batchMs{};
            bool metered{};
            double effectiveBatchMs{};
            Clock::time_point anchor{};
        };

        HRESULT PresentImage(ID3D12Resource* source, const Packet& packet, DisplayWindow::Kind kind,
            Reflex2::OutputTag output, PresentFlipRequest* flipReq = nullptr, UINT64* outCopyFence = nullptr)
        {
            PollCopyCompletions();
            auto* target = Buffer(chain->GetCurrentBackBufferIndex());
            if (!target) { return E_UNEXPECTED; }
            ID3D12GraphicsCommandList* list{};
            auto hr = presentLists.Begin(presented, &list);
            if (FAILED(hr)) { return hr; }
            CopyTexture(list, source, target);
            hr = presentLists.Submit(queue.Get(), presented);
            if (FAILED(hr)) { return hr; }
            // Record the copy retirement fence as soon as submission succeeds, even if Present1 fails.
            if (outCopyFence) { *outCopyFence = presented.value; }
            if (pendingCopies.size() >= 16) { pendingCopies.pop_front(); }
            pendingCopies.push_back({ presented.value, Clock::now() });
            // Match Streamline/XeFG: invoke NvAPI_D3D12_SetFlipConfig right before Present1,
            // after the backbuffer copy command list has been submitted to the presenting queue.
            if (flipReq) {
                if (flipReq->configure) {
                    flipReq->metered = flipMetering.ConfigureBatch(queue.Get(), flipReq->outputs, flipReq->batchMs);
                    const auto snap = flipMetering.Snapshot();
                    flipReq->effectiveBatchMs = snap.batchMs;
                    if (flipReq->metered && !flipMeterLogged) {
                        flipMeterLogged = true;
                        AsyncLog("[ANR async] NVIDIA flip metering active (outputs={} batch={:.2f} ms spacing={:.2f} ms)",
                            snap.outputs, snap.batchMs, snap.outputs ? snap.batchMs / static_cast<double>(snap.outputs) : 0.0);
                    }
                } else if (flipReq->disable && flipMetering.Configured()) {
                    if (!flipMetering.Disable(queue.Get())) {
                        AsyncLog("[ANR async] NVIDIA flip metering disable refused (status={})",
                            flipMetering.Snapshot().lastStatus);
                    }
                }
            }
            const auto start = Clock::now();
            DXGI_PRESENT_PARAMETERS params{};
            {
                std::scoped_lock lock(presentMutex);
                if (flipReq) { flipReq->anchor = Clock::now(); }
                const Reflex2::ScopedOutput tag(output);
                hr = chain->Present1(packet.sync, packet.flags, &params);
            }
            const auto end = Clock::now();
            PollCopyCompletions();
            if (FAILED(hr)) { return hr; }
            const bool isOccluded = hr == DXGI_STATUS_OCCLUDED;
            occluded.store(isOccluded, std::memory_order_relaxed);
            const double callMs = std::chrono::duration<double, std::milli>(end - start).count();
            lastPresent = end;
            stats.ObservePresent(chain.Get(), kind, callMs, isOccluded, end);
            return hr;
        }

        // Evaluator thread: inputs onto the presenting device, ANR, the bypass and
        // cut decision, and optional copy of approved phases into a held set.
        HRESULT Evaluate(const Packet& packet, Batch& batch)
        {
            auto& slot = slots[packet.slot];
            const bool staleTransition = packet.frame.transitionEpoch != transitionEpoch.load(std::memory_order_acquire);
            const bool generate = packet.frame.generate && !staleTransition && anrReady &&
                !occluded.load(std::memory_order_relaxed);
            auto& inputs = batch.inputs;
            HRESULT hr{};

            // Evaluate on the presenting queue below separateFrom, on evalQueue from it.
            // A change of queue waits for the previous queue's last evaluation.
            const auto from = separateFrom.load(std::memory_order_relaxed);
            auto* target = from && multiplier.load(std::memory_order_relaxed) >= from ? evalQueue.Get() : queue.Get();
            if (lastTarget && target != lastTarget &&
                FAILED(hr = target->Wait(evaluated.fence.Get(), evaluated.value))) {
                return hr;
            }
            lastTarget = target;

            if (companion.Active()) {
                if (!slot.companion.bufferLocal || slot.companion.stale ||
                    (generate && !slot.companion.transportGuides)) {
                    if (slot.companion.lastUse && (FAILED(hr = IdleQueue()) || FAILED(hr = companion.WaitCopiedAll()))) {
                        return hr;
                    }
                    slot.companion.stale = false;
                    if (FAILED(hr = companion.EnsureSlot(game.Get(), device.Get(), slot.companion,
                            slot.desc, generate || slot.companion.transportGuides))) {
                        return hr;
                    }
                }
                if (FAILED(hr = companion.SubmitFromGame(slot.companion, slot.local, generate,
                        packet.fence.Get(), packet.value, packet.sequence))) {
                    return hr;
                }
                if (FAILED(hr = companion.WaitReadyOn(target, packet.sequence))) { return hr; }
            } else {
                if (FAILED(hr = target->Wait(packet.fence.Get(), packet.value))) { return hr; }
            }

            // Retire and reserve before opening evalLists so no command list is left open on error.
            HeldReservationGuard heldGuard;
            if (generate) {
                const auto& realDesc = slot.desc[0];
                const auto& uiDesc = slot.desc[2];
                const auto& guideDesc = slot.desc[4];
                const auto requested = multiplier.load(std::memory_order_relaxed);
                if (!SameTextureDesc(realDesc, evaluatedReal) ||
                    !SameTextureDesc(uiDesc, evaluatedUI) ||
                    !SameTextureDesc(guideDesc, evaluatedGuide) ||
                    requested != activeMultiplier) {
                    if (FAILED(hr = IdleQueue())) { return hr; }
                    evaluatedReal = realDesc;
                    evaluatedUI = uiDesc;
                    evaluatedGuide = guideDesc;
                    if (requested != activeMultiplier && anr.SetMultiplierAfterRetirement(requested)) {
                        activeMultiplier = requested;
                        AsyncLog("[ANR async] multiplier x{}", requested);
                    }
                }
            }

            ID3D12GraphicsCommandList* list{};
            if (FAILED(hr = evalLists.Begin(evaluated, &list))) { return hr; }
            {
                ListDiscardGuard listGuard{ &evalLists };
                if (companion.Active()) {
                    companion.RecordReceive(list, slot.companion, generate, inputs);
                } else {
                    for (unsigned i = 0; i < kAsyncImages; ++i) { inputs[i] = slot.local[i].Get(); }
                }
                if (generate) {
                    anr.Record(list, { inputs[0], inputs[1], inputs[2], inputs[3], inputs[4], packet.frame.hdr10 },
                        packet.frame.camera, packet.frame.frameId);
                } else {
                    anr.Skip();
                }
                listGuard.Disarm();
                if (FAILED(hr = evalLists.Submit(target, evaluated))) { return hr; }
            }
            if (companion.Active()) { slot.companion.lastUse = packet.sequence; }

            Decision decision{};
            if (anr.Pending()) {
                const auto waitStart = Clock::now();
                if (FAILED(hr = evaluated.WaitAll())) { return hr; }
                batch.evalMs = std::chrono::duration<double, std::milli>(Clock::now() - waitStart).count();
                decision = anr.ResolveAfterRetirement();
                if (!anr.Ready()) {
                    anrReady = false;
                    SetStatus(std::format("ANR stopped: {}; presenting real frames", anr.Status()));
                    AsyncLog("[ANR async] ANR stopped: {}; presenting real frames", anr.Status());
                }
            }

            if (decision.phases) {
                unsigned setIndex{};
                UINT64 retire{};
                {
                    std::unique_lock lock(mutex);
                    heldWait = true;
                    wake.wait(lock, [&] {
                        return stop.load(std::memory_order_acquire) || FAILED(fault.load()) ||
                            !heldBusy[heldNext] || !heldBusy[heldNext ^ 1u];
                    });
                    heldWait = false;
                    if (const auto f = fault.load(); FAILED(f)) { return f; }
                    if (stop.load(std::memory_order_acquire)) { return E_ABORT; }
                    setIndex = !heldBusy[heldNext] ? heldNext : (heldNext ^ 1u);
                    heldBusy[setIndex] = true;
                    heldNext = setIndex ^ 1u;
                    retire = heldRetire[setIndex];
                }
                heldGuard.Arm(this, setIndex);
                batch.held = setIndex;
                if (retire && FAILED(hr = target->Wait(presented.fence.Get(), retire))) { return hr; }

                auto& set = held[batch.held];
                const auto phase = anr.Phase(0)->GetDesc();
                const bool descMismatch = !set[0] || !SameTextureDesc(set[0]->GetDesc(), phase);
                const bool needGrow = !set[decision.phases - 1];
                const bool hasExtra = decision.phases < MaxPhases && set[decision.phases] != nullptr;
                if (descMismatch || needGrow || hasExtra) {
                    if (FAILED(hr = IdleQueue())) { return hr; }
                    auto desc = phase;
                    desc.Flags = D3D12_RESOURCE_FLAG_NONE;
                    if (descMismatch) {
                        for (auto& tex : set) { tex.Reset(); }
                    }
                    for (unsigned i = 0; i < decision.phases; ++i) {
                        if (!set[i] && FAILED(hr = CreateTexture2D(device.Get(), desc, set[i]))) { return hr; }
                    }
                    for (unsigned i = decision.phases; i < MaxPhases; ++i) {
                        set[i].Reset();
                    }
                }
                if (FAILED(hr = evalLists.Begin(evaluated, &list))) { return hr; }
                ListDiscardGuard listGuard{ &evalLists };
                for (unsigned i = 0; i < decision.phases; ++i) {
                    CopyTexture(list, anr.Phase(i), set[i].Get());
                    batch.outputs[i] = set[i].Get();
                }
                listGuard.Disarm();
                if (FAILED(hr = evalLists.Submit(target, evaluated))) { return hr; }
            }

            batch.phases = decision.phases;
            batch.decision = decision;
            batch.packet = packet;
            batch.evaluatedValue = evaluated.value;
            generating.store(decision.phases != 0, std::memory_order_relaxed);
            // Ownership of heldBusy[batch.held] now passes to RunPresenter via ready queue.
            heldGuard.Disarm();
            return S_OK;
        }

        // Pacing thread: presents a batch over the measured real-frame interval.
        // Sets outHeldRetire to the presenting-queue fence value after the last
        // generated copy from batch.held (0 if no generated frame was copied).
        HRESULT PresentBatch(const Batch& batch, UINT64& outHeldRetire)
        {
            outHeldRetire = 0;
            const auto& packet = batch.packet;
            const bool staleEpoch = packet.frame.transitionEpoch != transitionEpoch.load(std::memory_order_acquire);
            const bool flushDrop = flushing.load(std::memory_order_acquire);
            const unsigned effectivePhases = (staleEpoch || flushDrop) ? 0u : batch.phases;
            const unsigned count = effectivePhases + 1u;
            if (effectivePhases != batch.phases) {
                generating.store(false, std::memory_order_relaxed);
            }

            auto resetEstimator = [&] {
                producedCount = 0;
                intervalMs = 0.0;
                tighten = 1.0;
                lastBatchCount = 0;
                lastMeteredFlipTarget = {};
            };

            // Pace over the median of the last nine hand-off intervals, scaled by a
            // factor that drops while the game is ahead of pacing and recovers otherwise.
            // Reject discontinuities (< 1 ms or > 250 ms) instead of clamping long stalls
            // to 100 ms and feeding fake cadence to driver flip metering.
            if (packet.intervalMs > 0.0) {
                if (packet.intervalMs >= 1.0 && packet.intervalMs <= 250.0) {
                    if (count >= 2 && lastBatchCount >= 2 && count != lastBatchCount) {
                        resetEstimator();
                    }
                    produced[producedCount++ % produced.size()] = packet.intervalMs;
                    const auto n = (std::min)(producedCount, static_cast<unsigned>(produced.size()));
                    auto window = produced;
                    std::nth_element(window.begin(), window.begin() + n / 2, window.begin() + n);
                    intervalMs = window[n / 2];
                } else {
                    resetEstimator();
                }
            }
            if (count >= 2) { lastBatchCount = count; }
            stats.ObserveEvalWait(batch.evalMs);
            const double limitStepMs = static_cast<double>(outputFrameLimitUs.load(std::memory_order_relaxed)) / 1000.0;
            const bool timed = !flushDrop && (packet.sync == 0 || paceVSync.load(std::memory_order_relaxed)) &&
                (intervalMs > 0.0 || limitStepMs > 0.0);
            bool backlog{};
            {
                std::scoped_lock lock(mutex);
                backlog = !ready.empty() || heldWait || renderBlocked.load(std::memory_order_relaxed);
            }
            const double pacedStepMs = intervalMs > 0.0 ? intervalMs * tighten / count : 0.0;
            const double nominalStepMs = (std::max)(pacedStepMs, limitStepMs);
            const double queuedMs = std::chrono::duration<double, std::milli>(Clock::now() - batch.readyAt).count();
            if (lagCatchUp.load(std::memory_order_relaxed) && batch.readyAt != Clock::time_point{} &&
                queuedMs > 0.5 * nominalStepMs) {
                backlog = true;
            }
            const bool limitDominates = limitStepMs > 0.0 && intervalMs > 0.0 &&
                limitStepMs >= intervalMs / static_cast<double>(count);
            if (limitDominates) {
                tighten = 1.0;
            } else {
                tighten = backlog ?
                    (std::max)(paceFloor.load(), tighten * paceDown.load()) :
                    (std::min)(1.0, tighten * paceUp.load());
            }
            const double stepMs = (std::max)(intervalMs > 0.0 ? intervalMs * tighten / count : 0.0, limitStepMs);
            const auto step = std::chrono::duration_cast<Clock::duration>(
                std::chrono::duration<double, std::milli>(stepMs));
            auto start = Clock::now();
            if (timed) {
                if (lastMeteredFlipTarget != Clock::time_point{}) {
                    start = (std::max)(start, lastMeteredFlipTarget + step);
                } else if (lastPresent != Clock::time_point{}) {
                    start = (std::max)(start, lastPresent + step);
                }
            }

            auto shouldCancelWait = [&] {
                return flushing.load(std::memory_order_acquire) ||
                    stop.load(std::memory_order_acquire) ||
                    FAILED(fault.load(std::memory_order_acquire));
            };
            auto pollCopies = [&] { PollCopyCompletions(); };

            HRESULT hr = queue->Wait(evaluated.fence.Get(), batch.evaluatedValue);
            if (FAILED(hr)) { return hr; }
            if (timed) { HighResWaitUntil(start, shouldCancelWait, pollCopies); }

            // Configure NVIDIA driver hardware flip metering inside output 0's PresentImage
            // right before Present1 (after the backbuffer copy is submitted to s.queue).
            // Feed the untightened real-frame interval (or frame-cap batch) so software
            // catch-up tightening does not compress the display-engine cadence.
            const double driverBatchMs = (std::max)(intervalMs, limitStepMs * static_cast<double>(count));
            const bool wantMetering = flipMeteringEnabled.load(std::memory_order_relaxed) &&
                flipMetering.CanEnable() &&
                !flushDrop && !staleEpoch &&
                count >= 2 && count <= kMaxFramesPerFlipBatch &&
                packet.sync == 0 && !occluded.load(std::memory_order_relaxed) &&
                producedCount >= kFlipMinimumSamples &&
                std::isfinite(driverBatchMs) && driverBatchMs >= 1.0 && driverBatchMs <= 250.0;
            const double leadMs = kFlipDefaultLeadMs;
            bool batchMetered = false;
            bool batchOccluded = false;
            unsigned presentedVisible = 0;
            double meteredSpacingMs = stepMs;
            Clock::time_point batchAnchor{};
            for (unsigned i = 0; i < count; ++i) {
                if (const auto f = fault.load(std::memory_order_acquire); FAILED(f)) { return f; }
                if (stop.load(std::memory_order_acquire)) { return E_ABORT; }
                PresentFlipRequest flipReq{};
                PresentFlipRequest* flipArg = nullptr;
                if (i == 0) {
                    flipReq.configure = wantMetering;
                    flipReq.disable = !wantMetering;
                    flipReq.outputs = count;
                    flipReq.batchMs = driverBatchMs;
                    flipArg = &flipReq;
                } else if (batchMetered) {
                    MeteredStepPlan plan{};
                    if (PlanMeteredStep(batchAnchor, meteredSpacingMs, i, leadMs, Clock::now(), plan)) {
                        HighResWaitUntil(plan.deadline, shouldCancelWait, pollCopies);
                    }
                } else if (timed) {
                    HighResWaitUntil(start + step * i, shouldCancelWait, pollCopies);
                }
                const bool real = i + 1 == count;
                hr = PresentImage(real ? batch.inputs[0] : batch.outputs[i], packet,
                    real ? DisplayWindow::Real : DisplayWindow::Generated,
                    { packet.frame.frameId, i, count, staleEpoch || flushDrop }, flipArg,
                    real ? nullptr : &outHeldRetire);
                if (FAILED(hr)) { return hr; }
                if (i == 0) {
                    batchAnchor = flipReq.anchor;
                    batchMetered = flipReq.metered;
                    if (batchMetered && flipReq.effectiveBatchMs > 0.0) {
                        meteredSpacingMs = flipReq.effectiveBatchMs / static_cast<double>(count);
                    }
                }
                if (hr == DXGI_STATUS_OCCLUDED) {
                    batchOccluded = true;
                    break;
                }
                ++presentedVisible;
                if (real) {
                    stats.ObserveHeldLatency(std::chrono::duration<double, std::milli>(
                        Clock::now() - packet.arrival).count());
                }
            }
            if (batchOccluded) {
                generating.store(false, std::memory_order_relaxed);
                resetEstimator();
                if (flipMetering.Configured() && !flipMetering.Disable(queue.Get())) {
                    AsyncLog("[ANR async] NVIDIA flip metering disable refused on occlusion (status={})",
                        flipMetering.Snapshot().lastStatus);
                }
            }
            if (!batchOccluded && batchMetered && count >= 2) {
                lastMeteredFlipTarget = batchAnchor + std::chrono::duration_cast<Clock::duration>(
                    std::chrono::duration<double, std::milli>(meteredSpacingMs * static_cast<double>(count - 1)));
            } else {
                lastMeteredFlipTarget = {};
            }
            // The slot (and its transport buffer) is free once the real frame's copy retires.
            hr = companion.Active() ?
                companion.SignalFreeOn(queue.Get(), packet.sequence) :
                queue->Signal(slotFree.fence.Get(), packet.sequence);
            {
                std::scoped_lock lock(mutex);
                presentedSequence.store(packet.sequence, std::memory_order_release);
            }
            wake.notify_all();
            lastBatch.store(batchOccluded ? (std::max)(presentedVisible, 1u) : count, std::memory_order_relaxed);
            if (presentedVisible > 0) {
                presentedOutputs.fetch_add(presentedVisible, std::memory_order_relaxed);
            }
            presentedBatches.fetch_add(1, std::memory_order_release);
            stats.ObserveBatchComplete(batch.decision, intervalMs, tighten, flipMetering.Snapshot(), Clock::now());
            return hr;
        }

        void Fail(HRESULT hr, const char* stage)
        {
            HRESULT expected = S_OK;
            if (fault.compare_exchange_strong(expected, hr)) {
                SetStatus(std::format("ANR presenter failed in {} (0x{:08X})", stage, static_cast<unsigned>(hr)));
                AsyncLog("[ANR async] {} failed 0x{:08X}", stage, static_cast<unsigned>(hr));
            }
        }

        // After a failure, release every slot once the GPU is idle so the render
        // thread sees the fault instead of waiting for a slot.
        void ReleaseAll()
        {
            if (SUCCEEDED(IdleQueue()) && SUCCEEDED(companion.WaitCopiedAll())) {
                if (companion.Active()) {
                    companion.SignalEmergencyFree();
                } else if (slotFree.fence) {
                    (void)slotFree.fence->Signal(UINT64_MAX - 1);
                }
            }
        }

        void RunEvaluator()
        {
            SetThreadDescription(GetCurrentThread(), L"TRP ANR evaluator");
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
            for (;;) {
                Packet packet;
                {
                    std::unique_lock lock(mutex);
                    wake.wait(lock, [&] { return stop || !pending.empty(); });
                    if (stop) { return; }
                    packet = std::move(pending.front());
                    pending.pop_front();
                    evaluating = true;
                }
                Batch batch;
                const auto hr = SUCCEEDED(fault.load()) ? Evaluate(packet, batch) : fault.load();
                {
                    std::scoped_lock lock(mutex);
                    if (SUCCEEDED(hr)) {
                        batch.readyAt = Clock::now();
                        ready.push_back(std::move(batch));
                    }
                    evaluating = false;
                }
                if (FAILED(hr)) {
                    Fail(hr, "evaluation");
                    ReleaseAll();
                }
                wake.notify_all();
            }
        }

        void RunPresenter()
        {
            SetThreadDescription(GetCurrentThread(), L"TRP ANR presenter");
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
            for (;;) {
                Batch batch;
                {
                    std::unique_lock lock(mutex);
                    wake.wait(lock, [&] { return stop || !ready.empty(); });
                    if (stop) { return; }
                    batch = std::move(ready.front());
                    ready.pop_front();
                    presenting = true;
                }
                UINT64 heldRetireValue{};
                const auto hr = SUCCEEDED(fault.load()) ? PresentBatch(batch, heldRetireValue) : fault.load();
                // Publish any presentation fault before releasing heldBusy so the evaluator
                // observes the fault rather than reusing a set from a failed batch.
                if (FAILED(hr)) { Fail(hr, "presentation"); }
                {
                    std::scoped_lock lock(mutex);
                    if (batch.phases) {
                        heldBusy[batch.held] = false;
                        if (heldRetireValue) { heldRetire[batch.held] = heldRetireValue; }
                    }
                    presenting = false;
                }
                if (FAILED(hr)) { ReleaseAll(); }
                wake.notify_all();
            }
        }
    };

    AsyncPresenter::AsyncPresenter() : state_(std::make_unique<State>()) {}

    AsyncPresenter::~AsyncPresenter()
    {
        if (!state_) { return; }
        {
            std::scoped_lock lock(state_->mutex);
            state_->stop.store(true, std::memory_order_release);
        }
        state_->wake.notify_all();
        if (state_->evaluator.joinable()) { state_->evaluator.join(); }
        if (state_->pacer.joinable()) { state_->pacer.join(); }
        if (state_->flipMetering.Configured() && state_->queue) {
            (void)state_->flipMetering.Disable(state_->queue.Get());
        }
        const bool idle = SUCCEEDED(state_->IdleQueue()) && SUCCEEDED(state_->companion.WaitCopiedAll());
        if (!idle || state_->flipMetering.IsUnsafe() || !state_->anr.ReleaseAfterRetirement()) {
            (void)state_.release();
            return;
        }
        if (state_->releaseEvent) {
            CloseHandle(state_->releaseEvent);
            state_->releaseEvent = nullptr;
        }
    }

    HRESULT AsyncPresenter::Open(ID3D12Device* game, const std::filesystem::path& runtime, unsigned multiplier,
        const std::wstring& companionName)
    {
        auto& s = *state_;
        if (!game || s.queue || !ValidMultiplier(multiplier)) { return E_INVALIDARG; }
        s.game = game;
        s.device = game;
        HRESULT hr = S_OK;
        if (!companionName.empty()) {
            hr = s.companion.Open(game, companionName, s.device, s.description);
            if (FAILED(hr)) {
                s.SetStatus(std::format("companion {} unavailable (0x{:08X})",
                    PluginPaths::ToUtf8(companionName), static_cast<unsigned>(hr)));
                return hr;
            }
        }
        D3D12_COMMAND_QUEUE_DESC queueDesc{};
        queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        // Dedicated presenting queue only runs tiny backbuffer copies + Present;
        // HIGH priority lets present copies preempt game/ANR compute so hardware
        // flip-metering deadlines are never missed.
        queueDesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH;
        hr = s.device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&s.queue));
        if (FAILED(hr)) {
            queueDesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
            hr = s.device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&s.queue));
        }
        D3D12_COMMAND_QUEUE_DESC evalDesc{};
        evalDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (SUCCEEDED(hr)) {
            // Heavy ANR evaluation stays at NORMAL priority so it does not starve
            // Skyrim's own rendering.
            evalDesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
            hr = s.device->CreateCommandQueue(&evalDesc, IID_PPV_ARGS(&s.evalQueue));
        }
        if (SUCCEEDED(hr)) { hr = s.presented.Create(s.device.Get()); }
        if (SUCCEEDED(hr)) { hr = s.idleEval.Create(s.device.Get()); }
        if (SUCCEEDED(hr)) { hr = s.idlePresent.Create(s.device.Get()); }
        if (SUCCEEDED(hr)) { hr = s.evaluated.Create(s.device.Get()); }
        if (SUCCEEDED(hr)) { hr = s.slotFree.Create(game); }
        if (FAILED(hr)) { return hr; }
        s.presentLists.device = s.device;
        s.evalLists.device = s.device;
        s.releaseEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!s.releaseEvent) { return HRESULT_FROM_WIN32(GetLastError()); }
        s.multiplier.store(multiplier, std::memory_order_relaxed);
        s.activeMultiplier = multiplier;
        s.stats.SetRuntimeDirectory(runtime.parent_path());
        s.stats.SetDescription(s.description);
        s.anrReady = s.anr.Open(s.device.Get(), runtime, multiplier);
        s.SetStatus(s.anrReady ?
            std::format("ANR on {}, own presenting thread, present={} eval={} priority queues", s.description,
                queueDesc.Priority == D3D12_COMMAND_QUEUE_PRIORITY_HIGH ? "high" : "normal",
                evalDesc.Priority == D3D12_COMMAND_QUEUE_PRIORITY_HIGH ? "high" : "normal") :
            std::format("ANR unavailable: {}; presenting real frames", s.anr.Status()));
        AsyncLog("[ANR async] {}", s.status);
        return S_OK;
    }

    ID3D12CommandQueue* AsyncPresenter::Queue() const { return state_->queue.Get(); }

    HRESULT AsyncPresenter::Attach(IDXGISwapChain3* chain)
    {
        auto& s = *state_;
        if (!chain || !s.queue) { return E_INVALIDARG; }
        {
            std::scoped_lock lock(s.presentMutex);
            s.chain = chain;
            BOOL fs = FALSE;
            if (SUCCEEDED(chain->GetFullscreenState(&fs, nullptr))) {
                s.cachedFullscreen.store(fs != FALSE, std::memory_order_relaxed);
                s.fullscreenCheckedNs.store(Clock::now().time_since_epoch().count(), std::memory_order_relaxed);
            } else {
                s.fullscreenCheckedNs.store(0, std::memory_order_relaxed);
            }
        }
        if (!s.flipMetering.Snapshot().probed) {
            const bool admitted = s.flipMetering.Probe(s.queue.Get());
            const auto snap = s.flipMetering.Snapshot();
            AsyncLog("[ANR async] NVIDIA flip metering probe: {} (resolved={}, status={})",
                admitted ? "admitted" : "unavailable", snap.resolved ? "yes" : "no", snap.lastStatus);
        }
        if (!s.evaluator.joinable()) {
            s.evaluator = std::thread([&s] { s.RunEvaluator(); });
            s.pacer = std::thread([&s] { s.RunPresenter(); });
        }
        return S_OK;
    }

    bool AsyncPresenter::Attached() const
    {
        std::scoped_lock lock(state_->presentMutex);
        return state_->chain != nullptr;
    }

    ID3D12Resource* AsyncPresenter::AcquireReal(const D3D12_RESOURCE_DESC& native)
    {
        auto& s = *state_;
        if (FAILED(s.fault.load()) || !Attached()) { return nullptr; }
        const unsigned index = static_cast<unsigned>(s.sequence % kSlots);
        auto& slot = s.slots[index];
        const auto waitStart = Clock::now();
        // First wait for pacing to present the slot's last frame, then for the GPU to retire it.
        if (slot.lastUse && s.presentedSequence.load(std::memory_order_acquire) < slot.lastUse) {
            s.renderBlocked.store(true, std::memory_order_relaxed);
            std::unique_lock lock(s.mutex);
            s.wake.wait_for(lock, std::chrono::milliseconds(kWaitLimitMs), [&] {
                return s.presentedSequence.load(std::memory_order_acquire) >= slot.lastUse ||
                    FAILED(s.fault.load()) || s.stop;
            });
            lock.unlock();
            s.renderBlocked.store(false, std::memory_order_relaxed);
        }
        if (FAILED(s.fault.load())) { return nullptr; }

        auto* released = s.companion.Active() ? s.companion.FreeFenceLocal() : s.slotFree.fence.Get();
        const auto waitFence = [&]() -> HRESULT {
            if (!released) { return E_UNEXPECTED; }
            const UINT64 completed = released->GetCompletedValue();
            if (completed == UINT64_MAX) { return DXGI_ERROR_DEVICE_REMOVED; }
            if (completed >= slot.lastUse) { return S_OK; }
            const auto hr = released->SetEventOnCompletion(slot.lastUse, s.releaseEvent);
            if (FAILED(hr)) { return hr; }
            (void)WaitForSingleObject(s.releaseEvent, kWaitLimitMs);
            const UINT64 after = released->GetCompletedValue();
            if (after == UINT64_MAX) { return DXGI_ERROR_DEVICE_REMOVED; }
            return after >= slot.lastUse ? S_OK : DXGI_ERROR_WAIT_TIMEOUT;
        };
        if (slot.lastUse) {
            if (const auto waitHr = waitFence(); FAILED(waitHr)) {
                s.Fail(waitHr, "slot release");
                s.wake.notify_all();
                return nullptr;
            }
        }
        // Re-check fault after fence wait so ReleaseAll()'s emergency signal cannot hand out a slot.
        if (FAILED(s.fault.load())) { return nullptr; }

        const double waited = std::chrono::duration<double, std::milli>(Clock::now() - waitStart).count();
        s.stats.RecordAcquireWait(waited);

        // Preserve native.Flags (e.g. ALLOW_RENDER_TARGET) because HDR passes bind local[0] as an RTV.
        if (!slot.local[0] || !SameTextureDesc(slot.desc[0], native)) {
            if (FAILED(CreateTexture2D(s.game.Get(), native, slot.local[0]))) { return nullptr; }
            slot.desc[0] = native;
            slot.companion.stale = true;
        }
        slot.guides = false;
        s.acquired = index;
        return slot.local[0].Get();
    }

    HRESULT AsyncPresenter::RecordInputs(ID3D12GraphicsCommandList* list, const Inputs& guides)
    {
        auto& s = *state_;
        if (!s.acquired || !list) { return E_UNEXPECTED; }
        auto& slot = s.slots[*s.acquired];
        const std::array sources{ guides.hudless, guides.ui, guides.depth, guides.motion };
        for (unsigned i = 0; i < sources.size(); ++i) {
            if (!sources[i]) { return E_INVALIDARG; }
            const auto desc = sources[i]->GetDesc();
            if (!slot.local[i + 1] || !SameTextureDesc(slot.desc[i + 1], desc)) {
                auto copy = desc;
                copy.Flags = D3D12_RESOURCE_FLAG_NONE;
                if (const auto hr = CreateTexture2D(s.game.Get(), copy, slot.local[i + 1]); FAILED(hr)) { return hr; }
                slot.desc[i + 1] = desc;
                slot.companion.stale = true;
            }
        }
        for (unsigned i = 0; i < sources.size(); ++i) { CopyTexture(list, sources[i], slot.local[i + 1].Get()); }
        slot.guides = true;
        return S_OK;
    }

    void AsyncPresenter::Stage(ID3D12Fence* fence, UINT64 value, const AsyncFrame& frame)
    {
        auto& s = *state_;
        if (!s.acquired) { return; }
        State::Packet packet;
        packet.slot = *s.acquired;
        packet.fence = fence;
        packet.value = value;
        packet.frame = frame;
        packet.frame.generate = frame.generate && s.slots[packet.slot].guides;
        s.staged = std::move(packet);
    }

    HRESULT AsyncPresenter::Present(UINT sync, UINT flags)
    {
        auto& s = *state_;
        if (FAILED(s.fault.load())) { return s.fault.load(); }
        if (!s.staged) { return E_UNEXPECTED; }
        auto packet = std::move(*s.staged);
        s.staged.reset();
        s.acquired.reset();
        packet.sync = sync;
        packet.flags = flags;
        packet.arrival = Clock::now();
        if (s.lastHandoff != Clock::time_point{}) {
            packet.intervalMs = std::chrono::duration<double, std::milli>(packet.arrival - s.lastHandoff).count();
        }
        s.lastHandoff = packet.arrival;
        packet.sequence = ++s.sequence;
        s.slots[packet.slot].lastUse = packet.sequence;
        {
            std::scoped_lock lock(s.mutex);
            s.pending.push_back(std::move(packet));
        }
        s.wake.notify_all();
        return s.occluded.load(std::memory_order_relaxed) ? DXGI_STATUS_OCCLUDED : S_OK;
    }

    HRESULT AsyncPresenter::TestPresent()
    {
        auto& s = *state_;
        if (FAILED(s.fault.load())) { return s.fault.load(); }
        std::scoped_lock lock(s.presentMutex);
        if (!s.chain) { return E_UNEXPECTED; }
        const auto hr = s.chain->Present(0, DXGI_PRESENT_TEST);
        s.occluded.store(hr == DXGI_STATUS_OCCLUDED, std::memory_order_relaxed);
        return hr;
    }

    HRESULT AsyncPresenter::SetColorSpace1(DXGI_COLOR_SPACE_TYPE colorSpace)
    {
        auto& s = *state_;
        std::scoped_lock lock(s.presentMutex);
        if (!s.chain) { return E_UNEXPECTED; }
        return s.chain->SetColorSpace1(colorSpace);
    }

    HRESULT AsyncPresenter::GetFullscreenState(BOOL* fullscreen, IDXGIOutput** target)
    {
        auto& s = *state_;
        if (!target && fullscreen) {
            const auto nowNs = Clock::now().time_since_epoch().count();
            const auto lastNs = s.fullscreenCheckedNs.load(std::memory_order_relaxed);
            if (lastNs != 0 && (nowNs - lastNs) < 250'000'000LL) {
                *fullscreen = s.cachedFullscreen.load(std::memory_order_relaxed) ? TRUE : FALSE;
                return S_OK;
            }
            std::unique_lock lock(s.presentMutex, std::try_to_lock);
            if (!lock.owns_lock()) {
                if (lastNs != 0) {
                    *fullscreen = s.cachedFullscreen.load(std::memory_order_relaxed) ? TRUE : FALSE;
                    return S_OK;
                }
                lock.lock();
            }
            if (!s.chain) { return E_UNEXPECTED; }
            BOOL fs = FALSE;
            const auto hr = s.chain->GetFullscreenState(&fs, nullptr);
            if (SUCCEEDED(hr)) {
                s.cachedFullscreen.store(fs != FALSE, std::memory_order_relaxed);
                s.fullscreenCheckedNs.store(nowNs, std::memory_order_relaxed);
            }
            *fullscreen = fs;
            return hr;
        }
        std::scoped_lock lock(s.presentMutex);
        if (!s.chain) { return E_UNEXPECTED; }
        return s.chain->GetFullscreenState(fullscreen, target);
    }

    HRESULT AsyncPresenter::Flush()
    {
        auto& s = *state_;
        struct FlushGuard
        {
            std::atomic<bool>& flag;
            ~FlushGuard() { flag.store(false, std::memory_order_release); }
        };
        s.flushing.store(true, std::memory_order_release);
        FlushGuard flushGuard{ s.flushing };
        s.wake.notify_all();

        bool drained = false;
        {
            std::unique_lock lock(s.mutex);
            drained = s.wake.wait_for(lock, std::chrono::milliseconds(kWaitLimitMs * 2), [&] {
                return !s.evaluating && !s.presenting &&
                    ((s.pending.empty() && s.ready.empty()) ||
                        s.stop.load(std::memory_order_acquire) ||
                        FAILED(s.fault.load(std::memory_order_acquire)));
            });
            if (drained) {
                s.pending.clear();
                s.ready.clear();
                s.heldBusy = {};
            }
        }
        s.staged.reset();
        s.acquired.reset();
        if (!drained) {
            s.Fail(DXGI_ERROR_WAIT_TIMEOUT, "flush");
            return DXGI_ERROR_WAIT_TIMEOUT;
        }
        if (s.flipMetering.Configured() && !s.flipMetering.Disable(s.queue.Get())) {
            AsyncLog("[ANR async] NVIDIA flip metering disable refused during flush (status={})",
                s.flipMetering.Snapshot().lastStatus);
            s.Fail(E_UNEXPECTED, "flip metering retirement");
            return E_UNEXPECTED;
        }
        if (s.flipMetering.IsUnsafe()) {
            s.Fail(E_UNEXPECTED, "flip metering unsafe state");
            return E_UNEXPECTED;
        }
        s.producedCount = 0;
        s.intervalMs = 0.0;
        s.tighten = 1.0;
        s.lastBatchCount = 0;
        s.lastMeteredFlipTarget = {};
        s.pendingCopies.clear();
        s.fullscreenCheckedNs.store(0, std::memory_order_relaxed);
        auto hr = s.IdleQueue();
        if (SUCCEEDED(hr)) { hr = s.companion.WaitCopiedAll(); }
        if (FAILED(hr)) {
            s.Fail(hr, "flush queue idle");
            return hr;
        }
        // Worker threads are idle: release swapchain buffer references.
        s.buffers = {};
        return s.fault.load();
    }

    HRESULT AsyncPresenter::Detach()
    {
        const auto hr = Flush();
        if (FAILED(hr)) { return hr; }
        if (!state_->anr.ReleaseAfterRetirement()) {
            state_->Fail(E_UNEXPECTED, "ANR feature release");
            return E_UNEXPECTED;
        }
        state_->anrReady = false;
        {
            std::scoped_lock lock(state_->presentMutex);
            state_->chain.Reset();
        }
        return S_OK;
    }

    void AsyncPresenter::SetPacing(double down, double up, double floor)
    {
        state_->paceDown.store(std::clamp(down, 0.5, 1.0));
        state_->paceUp.store(std::clamp(up, 1.0, 1.5));
        state_->paceFloor.store(std::clamp(floor, 0.1, 1.0));
    }

    void AsyncPresenter::SetPaceVSync(bool enabled) { state_->paceVSync.store(enabled); }
    void AsyncPresenter::SetFlipMetering(bool enabled) { state_->flipMeteringEnabled.store(enabled, std::memory_order_relaxed); }
    void AsyncPresenter::SetTransitionEpoch(std::uint64_t epoch)
    {
        state_->transitionEpoch.store(epoch, std::memory_order_release);
    }
    bool AsyncPresenter::FlipMeteringEnabled() const { return state_->flipMeteringEnabled.load(std::memory_order_relaxed); }
    bool AsyncPresenter::CanAutoMeter() const
    {
        return state_->flipMeteringEnabled.load(std::memory_order_relaxed) && state_->flipMetering.CanAutoMeter();
    }
    void AsyncPresenter::SetLagCatchUp(bool enabled) { state_->lagCatchUp.store(enabled); }
    void AsyncPresenter::SetSeparateEvaluationFrom(unsigned multiplier)
    {
        state_->separateFrom.store((std::min)(multiplier, MaxPhases + 2));
    }
    void AsyncPresenter::MarkWindow(double afterSeconds) { state_->stats.MarkWindow(afterSeconds); }

    void AsyncPresenter::RequestMultiplier(unsigned multiplier)
    {
        if (ValidMultiplier(multiplier)) { state_->multiplier.store(multiplier, std::memory_order_relaxed); }
    }

    void AsyncPresenter::SetOutputFrameLimitUs(std::uint32_t microseconds)
    {
        state_->outputFrameLimitUs.store(microseconds, std::memory_order_relaxed);
    }

    AsyncSnapshot AsyncPresenter::Snapshot() const
    {
        const auto& s = *state_;
        const auto batches = s.presentedBatches.load(std::memory_order_acquire);
        const auto outputs = s.presentedOutputs.load(std::memory_order_relaxed);
        return { s.lastBatch.load(), s.generating.load(), s.companion.Active(), s.fault.load(),
            s.flipMetering.Snapshot(), batches, outputs };
    }

    std::string AsyncPresenter::Status() const
    {
        std::scoped_lock lock(state_->statusMutex);
        return state_->status;
    }
}
