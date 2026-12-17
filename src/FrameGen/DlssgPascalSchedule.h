#pragma once
#include <cstdint>
#include <limits>
#include <optional>

namespace TheosRenderPipeline::DlssgPascal
{
    // Lifecycle policy for each retained native frame group.
    // Whole-output and composition fences belong to separate queue timelines.
    // Their numeric values must never be compared. The caller retains the complete
    // colour/depth/motion/UI/output set while Retained() is true, including faults.
    // A successful Present does not retire a copy or prove physical scanout.
    class NativeSchedule
    {
    public:
        struct Ticket { std::uint64_t epoch{}, frame{}; unsigned generatedCount{1}; bool operator==(const Ticket&) const = default; };
        enum class Image { Generated, Real };
        struct Output { Ticket ticket; Image image; unsigned nativeIndex, ordinal; };

        std::optional<Ticket> Begin(std::uint64_t frame, bool world, bool reset, bool uiReady, unsigned generatedCount = 1, std::uint64_t sceneEpoch = 0)
        {
            if (reset || !world || !uiReady) { Invalidate(); return {}; }
            if (!generatedCount || generatedCount > 3 || failed_ || retained_ || frame <= lastFrame_) { return {}; }
            if (sceneEpoch) epoch_ = sceneEpoch;
            ticket_ = {epoch_, frame, generatedCount}; lastFrame_ = frame; retained_ = true;
            valid_ = true; finished_ = false; cursor_ = 0; return ticket_;
        }
        bool Submitted(Ticket ticket, std::uint64_t wholeOutputFence)
        {
            if (failed_ || !Matches(ticket) || wholeOutputFence == Removed || readyFence_ || !wholeOutputFence || wholeOutputFence <= lastWholeFence_) { return false; }
            readyFence_ = lastWholeFence_ = wholeOutputFence; return true;
        }
        // Re-query the native index for EACH output. Never derive the real
        // index from the generated one, or advance the game-facing index twice.
        std::optional<Output> Next(Ticket ticket, std::uint64_t completed, unsigned nativeIndex, unsigned bufferCount)
        {
            if (!Matches(ticket) || failed_ || !valid_ || ticket.epoch != epoch_ || pending_ || finished_ ||
                !readyFence_ || completed == Removed || completed < readyFence_ || !bufferCount || nativeIndex >= bufferCount) { return {}; }
            pending_ = true; return Output{ticket, NextImage(), nativeIndex, cursor_};
        }
        // The runtime has successfully queued a GPU wait on the OWNER fence,
        // after whole Evaluate submission. This authorizes dependent GPU work,
        // not CPU readback/reuse. Never pass an Interop Work counter here.
        std::optional<Output> NextQueued(Ticket ticket, std::uint64_t orderedFence, unsigned index, unsigned count)
        {
            if (!readyFence_ || orderedFence != readyFence_) { return {}; }
            return Next(ticket, readyFence_, index, count);
        }
        // Called after the copy/composition has been submitted and Present has
        // returned. Non-S_OK status (including occlusion) invalidates this pair.
        // Unknown retirement after a failed queue signal must call Fail().
        bool Presented(const Output& output, std::uint64_t copyFence, bool presented)
        {
            if (failed_ || copyFence == Removed || !Matches(output.ticket) || !pending_ || output.ordinal != cursor_ || output.image != NextImage() || !copyFence || copyFence <= lastFence_) { return false; }
            lastFence_ = copyFence; pending_ = false;
            if (!presented || !valid_) { valid_ = false; finished_ = true; }
            else if (cursor_ < ticket_.generatedCount) { ++cursor_; }
            else { finished_ = true; }
            return true;
        }
        void Invalidate()
        {
            ++epoch_; valid_ = false;
            // An issued output must still report its submission before release.
            if (!pending_) { finished_ = true; }
        }
        void Fail() { failed_ = true; valid_ = false; }
        bool Retire(std::uint64_t wholeCompleted, std::uint64_t readersCompleted)
        {
            if (!retained_ || failed_ || pending_ || !finished_ || !readyFence_ ||
                wholeCompleted == Removed || wholeCompleted < readyFence_ ||
                readersCompleted == Removed || readersCompleted < lastFence_) { return false; }
            retained_ = valid_ = finished_ = false; readyFence_ = 0; return true;
        }
        // Same-queue fixtures may supply one completion for both domains.
        bool Retire(std::uint64_t completed) { return Retire(completed,completed); }
        bool Retained() const { return retained_; }
        bool Failed() const { return failed_; }
        static constexpr auto Removed = (std::numeric_limits<std::uint64_t>::max)();
    private:
        bool Matches(Ticket ticket) const { return retained_ && ticket == ticket_; }
        Ticket ticket_{};
        std::uint64_t epoch_{1}, lastFrame_{}, readyFence_{}, lastWholeFence_{}, lastFence_{};
        Image NextImage() const { return cursor_ < ticket_.generatedCount ? Image::Generated : Image::Real; }
        unsigned cursor_{};
        bool retained_{}, valid_{}, pending_{}, finished_{}, failed_{};
    };
}
