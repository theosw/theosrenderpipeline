#pragma once
#include <MinHook.h>
#include <algorithm>
#include <iterator>

namespace TheosRenderPipeline::XeFGTensor
{
    // Start serializes both installers and this DLL has its own static MinHook.
    // Apply once per group so MinHook walks the game's threads only once.
    template<class Hooks, class Address, class Verify>
    bool EnableHookBatch(const Hooks& hooks, Address address, Verify verify) noexcept
    {
        const auto queue = [&](const auto& hook) {
            const auto target = address(hook);
            return target && MH_QueueEnableHook(target) == MH_OK;
        };
        if (std::all_of(std::begin(hooks), std::end(hooks), queue) &&
            MH_ApplyQueued() == MH_OK && verify())
            return true;

        // A partial apply can leave both active and pending hooks. Cancel every
        // enable before another group can apply the queue. Callbacks stay pinned
        // and forward while the owner is disabled, even if rollback fails.
        for (const auto& hook : hooks)
            if (const auto target = address(hook)) MH_QueueDisableHook(target);
        MH_ApplyQueued();
        return false;
    }
}
