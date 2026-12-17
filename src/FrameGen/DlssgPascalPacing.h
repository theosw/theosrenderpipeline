#pragma once
#include "SteadyPacing.h"
#include <Windows.h>
#include <atomic>
#include <chrono>
#include <functional>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <deque>
#include <memory>

namespace TheosRenderPipeline::DlssgPascal
{
    template<std::size_t N>
    double RecentMedian(std::array<double, N> values, std::size_t count = N)
    {
        if (!count || count > N) return 0;
        std::sort(values.begin(), values.begin() + count);
        return (values[(count - 1) / 2] + values[count / 2]) / 2;
    }

    // A completion-clock predictor, not a second FPS limiter. Pair averaging
    // follows XeFGModelBeat: an alternating model/skip cost must not alternate
    // the prediction. The rolling median rejects isolated streaming hitches.
    class MidpointPacing
    {
    public:
        struct Plan { double deadlineUs{}, intervalUs{}, holdUs{}; };
        void Reset() { *this = {}; }
        Plan Observe(double readyUs, bool pair, double minimumOutputUs = 0, unsigned outputs = 2)
        {
            if (!pair || !std::isfinite(readyUs) || readyUs <= 0) { Reset(); return {}; }
            if (outputs != outputs_ || (lastUs_ && (readyUs <= lastUs_ || readyUs - lastUs_ > 250000))) Reset();
            outputs_ = outputs;
            const auto interval = lastUs_ ? readyUs - lastUs_ : 0;
            lastUs_ = readyUs;
            if (interval >= 1000) {
                if (previousInterval_) {
                    samples_[next_] = (previousInterval_ + interval) / 2;
                    next_ = (next_ + 1) % samples_.size();
                    count_ = (std::min)(count_ + 1, samples_.size());
                }
                previousInterval_ = interval;
            }
            const double predicted = count_ >= 3 ? RecentMedian(samples_, count_) : 0;
            const double hold = predicted ? (std::max)(double(SteadyOutputIntervalUs(predicted, outputs)), minimumOutputUs) : minimumOutputUs;
            return {readyUs + hold, predicted, hold};
        }
    private:
        unsigned outputs_{};
        std::array<double, 7> samples_{};
        std::size_t count_{}, next_{};
        double lastUs_{}, previousInterval_{};
    };

    // At most two outstanding pairs, with the next frame's Evaluate submitted before
    // collection. GPU timestamps measure production, rather than CPU timer
    // wakeups. Both native releases run here; the producer never waits BEFORE
    // submitting its next scene. Lifecycle cancellation stops stale output.
    class PacedPresent
    {
    public:
        using Clock = std::chrono::steady_clock;
        static double NowUs() { return std::chrono::duration<double, std::micro>(Clock::now().time_since_epoch()).count(); }
        struct Result {
            HRESULT hr{S_OK};
            double readyUs{}, targetUs{}, holdUs{}, generatedHoldUs{};
            unsigned queueDepth{};
            std::array<double,4> deadlines{};
        };
        struct Job {
            std::function<HRESULT()> ready; // S_FALSE while the whole evaluation is on the GPU.
            std::function<bool()> valid;   // Atomic scene epoch only.
            std::function<void(const Result&)> complete; // Called by Collect, NEVER by the worker.
            double minimumOutputUs{}, refreshSlotUs{};
            unsigned outputs{2};
            std::function<HRESULT(unsigned)> pairOutput;
            std::function<double()> sourceTime;
            std::function<double()> releaseTime; // Native Present entry on the worker clock.
        };
        PacedPresent() = default;
        PacedPresent(const PacedPresent&) = delete;
        PacedPresent& operator=(const PacedPresent&) = delete;
        ~PacedPresent()
        {
            Collect(true);
            { std::lock_guard lock(mutex_); stopping_ = true; }
            changed_.notify_one();
            if (thread_.joinable()) thread_.join();
            if (timer_) CloseHandle(timer_);
            if (wake_) CloseHandle(wake_);
        }
        HRESULT Submit(Job job)
        {
            std::lock_guard lock(mutex_);
            if (job.outputs < 2 || job.outputs > 4) return E_INVALIDARG;
            if (pending_.size() >= 2) return E_UNEXPECTED;
            if (!timer_) {
                timer_ = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
                if (!timer_) timer_ = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
                if (!timer_) return HRESULT_FROM_WIN32(GetLastError());
            }
            if (!wake_) wake_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (!wake_) return HRESULT_FROM_WIN32(GetLastError());
            if (!thread_.joinable()) {
                try { thread_ = std::thread([this] { Run(); }); }
                catch (...) { return E_FAIL; }
            }
            if (pending_.empty()) { ResetEvent(wake_); drop_.store(false); }
            pending_.push_back(std::make_shared<Entry>(Entry{std::move(job)}));
            pending_.back()->depth = static_cast<unsigned>(pending_.size());
            changed_.notify_one();
            return S_OK;
        }
        void Cancel()
        {
            std::lock_guard lock(mutex_);
            if (!pending_.empty()) { drop_.store(true); SetEvent(wake_); }
        }
        // Complete available receipts, waiting only when both queue entries
        // are occupied. Called AFTER the next Evaluate submission.
        HRESULT MakeRoom()
        {
            std::unique_lock lock(mutex_);
            HRESULT result = S_OK;
            while (!pending_.empty()) {
                auto entry = pending_.front();
                if (pending_.size() < 2 && !entry->done) break;
                changed_.wait(lock, [&] { return entry->done; });
                pending_.pop_front();
                if (SUCCEEDED(result) && (FAILED(entry->result.hr) || result == S_OK)) result = entry->result.hr;
                lock.unlock(); entry->job.complete(entry->result); lock.lock();
            }
            return result;
        }
        HRESULT Collect(bool cancel = false)
        {
            std::unique_lock lock(mutex_);
            if (cancel && !pending_.empty()) { drop_.store(true); SetEvent(wake_); }
            HRESULT result = S_OK;
            while (!pending_.empty()) {
                auto entry = pending_.front();
                changed_.wait(lock, [&] { return entry->done; });
                pending_.pop_front();
                if (SUCCEEDED(result) && (FAILED(entry->result.hr) || result == S_OK)) result = entry->result.hr;
                lock.unlock(); entry->job.complete(entry->result); lock.lock();
            }
            if (cancel) ResetHistory();
            return result;
        }
        void Reset() { Collect(true); }
    private:
        void ResetHistory() { pacing_.Reset(); lastOutputUs_ = 0; }
        HRESULT Wait(double us, bool interruptible)
        {
            if (us <= 0) return S_OK;
            LARGE_INTEGER due{}; due.QuadPart = -(std::max)(LONGLONG(1), static_cast<LONGLONG>(us * 10));
            if (!SetWaitableTimerEx(timer_, &due, 0, nullptr, nullptr, nullptr, 0)) return HRESULT_FROM_WIN32(GetLastError());
            HANDLE handles[]{timer_, wake_};
            // A valid 1 FPS cap can hold for a full second. The watchdog must
            // outlive the requested deadline, including timer wakeup latency.
            const auto timeoutMs = static_cast<DWORD>((std::min)(6000.0, std::ceil(us / 1000.0) + 1000.0));
            const auto waited = WaitForMultipleObjects(interruptible ? 2 : 1, handles, FALSE, timeoutMs);
            return waited == WAIT_OBJECT_0 || (interruptible && waited == WAIT_OBJECT_0 + 1) ? S_OK :
                waited == WAIT_TIMEOUT ? HRESULT_FROM_WIN32(WAIT_TIMEOUT) : HRESULT_FROM_WIN32(GetLastError());
        }
        Result Execute(const Job& job)
        {
            Result r;
            const auto start = NowUs();
            for (;;) {
                if (drop_.load() || !job.valid()) { r.hr = S_FALSE; return r; }
                r.hr = job.ready();
                if (r.hr != S_FALSE) break;
                if (NowUs() - start > 5000000) { r.hr = HRESULT_FROM_WIN32(WAIT_TIMEOUT); return r; }
                r.hr = Wait(500, false);
                if (FAILED(r.hr)) return r;
            }
            if (FAILED(r.hr)) return r;
            r.readyUs = NowUs();
            const auto plan = pacing_.Observe(job.sourceTime ? job.sourceTime() : 0, true, job.minimumOutputUs, job.outputs);
            r.targetUs = plan.intervalUs;
            // Each deadline is relative to the first release. A late wake
            // cannot bank refresh slots or spend the next group's explicit cap.
            const double minimumGap = (std::max)(job.minimumOutputUs, job.refreshSlotUs);
            double firstUs{};
            for (unsigned i = 0; i < job.outputs; ++i) {
                if (drop_.load() || !job.valid()) { r.hr = S_FALSE; return r; }
                const auto scheduled = i ? firstUs + i * plan.holdUs : 0;
                const auto deadline = (std::max)(scheduled, lastOutputUs_ + minimumGap);
                r.deadlines[i] = deadline;
                const auto startHold = NowUs();
                if (deadline > startHold) {
                    r.hr = Wait(deadline - startHold, true);
                    if (FAILED(r.hr)) return r;
                    (i ? r.holdUs : r.generatedHoldUs) += NowUs() - startHold;
                }
                if (drop_.load() || !job.valid()) { r.hr = S_FALSE; return r; }
                lastOutputUs_ = NowUs();
                r.hr = job.pairOutput(i);
                if (r.hr != S_OK) return r;
                if (job.releaseTime) lastOutputUs_ = job.releaseTime();
                if (!i) firstUs = lastOutputUs_;
            }
            return r;
        }
        struct Entry { Job job; Result result; bool done{}; unsigned depth{}; };
        void Run()
        {
            std::unique_lock lock(mutex_);
            for (;;) {
                changed_.wait(lock, [this] {
                    return stopping_ || std::any_of(pending_.begin(), pending_.end(), [](const auto& entry) { return !entry->done; });
                });
                if (stopping_) return;
                auto found = std::find_if(pending_.begin(), pending_.end(), [](const auto& entry) { return !entry->done; });
                auto entry = *found;
                lock.unlock();
                Result result;
                try { result = Execute(entry->job); } catch (...) { result.hr = E_FAIL; }
                if (result.hr != S_OK) {
                    // Do not release a queued successor after a failed/occluded
                    // pair while the render thread has yet to collect its fault.
                    drop_.store(true); SetEvent(wake_); ResetHistory();
                }
                result.queueDepth = entry->depth;
                lock.lock(); entry->result = result; entry->done = true; changed_.notify_all();
            }
        }
        std::mutex mutex_;
        std::condition_variable changed_;
        std::thread thread_;
        HANDLE timer_{}, wake_{};
        std::atomic_bool drop_{};
        bool stopping_{};
        std::deque<std::shared_ptr<Entry>> pending_;
        MidpointPacing pacing_;
        double lastOutputUs_{};
    };
}
