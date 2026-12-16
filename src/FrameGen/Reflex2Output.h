#pragma once

#include <cstdint>

namespace TheosRenderPipeline::Reflex2
{
    // Authoritative output tag supplied by providers that own Present (e.g. ANR).
    // The real endpoint is index == count - 1, including real-only bypasses.
    struct OutputTag
    {
        unsigned source{};
        unsigned index{};
        unsigned count{};
        bool discard{};
        constexpr bool Valid() const noexcept { return !discard && count > 0 && index < count; }
    };

    class ScopedOutput final
    {
    public:
        explicit ScopedOutput(OutputTag tag) noexcept : previous_(current_), tag_(tag) { current_ = &tag_; }
        ~ScopedOutput() { current_ = previous_; }
        ScopedOutput(const ScopedOutput&) = delete;
        ScopedOutput& operator=(const ScopedOutput&) = delete;
        static const OutputTag* Current() noexcept { return current_; }

    private:
        inline static thread_local const OutputTag* current_{ nullptr };
        const OutputTag* previous_{ nullptr };
        OutputTag tag_{};
    };

    // Bound guide reuse even when a provider stops reporting or stalls.
    constexpr bool FreshGuides(double ageMs) noexcept { return ageMs >= 0.0 && ageMs <= 120.0; }
}
