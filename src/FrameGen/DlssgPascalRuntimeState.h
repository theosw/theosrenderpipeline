#pragma once
#include <cstdint>
#include <limits>

namespace TheosRenderPipeline::DlssgPascal
{
    constexpr bool SelectNativePresenter(bool compiled, bool enabled, bool requested, bool physicalPascal)
    { return compiled && enabled && requested && physicalPascal; }

    struct ImageShape
    {
        std::uint64_t width{};
        unsigned height{}, format{}, mips{1}, layers{1}, samples{1};
        bool texture2D{true}, readable{true};
        bool Plain() const { return width && height && mips==1 && layers==1 && samples==1 && texture2D && readable; }
    };
    constexpr unsigned RGBA8 = 28, BGRA8 = 87, FloatDepth = 41, FloatMotion = 34;
    inline bool CompatibleScene(ImageShape scene,ImageShape depth,ImageShape motion,ImageShape ui)
    {
        return scene.Plain() && depth.Plain() && motion.Plain() && ui.Plain() &&
            (scene.format==RGBA8 || scene.format==BGRA8) && scene.width<=2560 && scene.height<=1440 &&
            depth.format==FloatDepth && motion.format==FloatMotion &&
            depth.width==motion.width && depth.height==motion.height &&
            ui.width==scene.width && ui.height==scene.height && ui.format==scene.format;
    }

    // One monotonically increasing fence, signalled ONLY by its owning queue.
    // A failed signal may follow ExecuteCommandLists: it never retires.
    class OwnerTimeline
    {
    public:
        static constexpr auto Removed = (std::numeric_limits<std::uint64_t>::max)();
        std::uint64_t Reserve()
        {
            if (failed_ || reserved_ != published_ || reserved_ >= Removed - 1) { failed_ = true; return 0; }
            return ++reserved_;
        }
        bool Publish(std::uint64_t value, bool signalled)
        {
            if (failed_ || !signalled || !value || value != reserved_ || value <= published_) { failed_ = true; return false; }
            published_ = value; return true;
        }
        void Fail() { failed_ = true; }
        bool Failed() const { return failed_; }
        bool Retired(std::uint64_t value, std::uint64_t completed) const
        { return !failed_ && value && value <= published_ && completed != Removed && completed >= value; }
        std::uint64_t Last() const { return published_; }
    private:
        std::uint64_t reserved_{}, published_{};
        bool failed_{};
    };

    // Acquire before referencing any producer resource; keep the lease after
    // every failure. Release requires a complete output and its last reader.
    struct SlotLease
    {
        bool held{}, closed{}, failed{};
        std::uint64_t whole{}, last{}, reader{};
        bool Acquire() { if (held || failed) return false; held = true; closed = false; whole = last = reader = 0; return true; }
        bool Submitted(std::uint64_t value)
        {
            if (!held || failed || closed || !value || value <= last) return false;
            if (!whole) whole = value;
            last = value; return true;
        }
        void Close() { closed = true; }
        // A separate presentation-queue fence. Publishing its completion back
        // onto the producer queue would retain this slot behind unrelated NR.
        bool ReaderSubmitted(std::uint64_t value)
        {
            if (!held || failed || closed || !whole || !value || value == OwnerTimeline::Removed || value <= reader) return false;
            reader = value; return true;
        }
        // An allocation refusal before recording owns no producer references
        // and has submitted no GPU work. Never use this after a failed submit.
        bool RefuseUnsubmitted()
        { if (!held || failed || whole || last || reader) return false; held = false; closed = true; return true; }
        void Fail() { held = failed = true; }
        bool Releasable(const OwnerTimeline& timeline, std::uint64_t completed, std::uint64_t readersCompleted = 0) const
        { return held && closed && !failed && whole && timeline.Retired(last, completed) &&
            (!reader || (readersCompleted != OwnerTimeline::Removed && readersCompleted >= reader)); }
        bool Release(const OwnerTimeline& timeline, std::uint64_t completed, std::uint64_t readersCompleted = 0)
        { if (!Releasable(timeline, completed, readersCompleted)) return false; held = false; return true; }
    };
}
