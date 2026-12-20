// Model MinHook's shared queue without suspending or modifying any threads.
#include "FrameGen/XeFGExtension/HookBatch.h"
#include <array>
#include <cstdio>
#include <cstdlib>

namespace {
struct Hook { bool queued{}, active{}; };
std::array<Hook, 4> hooks;
Hook* refuseQueue{};
Hook* failApply{};
unsigned applies{};

void Check(bool ok, const char* message)
{
    if (!ok) { std::fprintf(stderr, "FAIL: %s\n", message); std::exit(1); }
}
}

extern "C" MH_STATUS WINAPI MH_QueueEnableHook(LPVOID target)
{
    Check(target != MH_ALL_HOOKS, "only queue owned targets");
    if (target == refuseQueue) return MH_ERROR_NOT_CREATED;
    static_cast<Hook*>(target)->queued = true;
    return MH_OK;
}

extern "C" MH_STATUS WINAPI MH_QueueDisableHook(LPVOID target)
{
    Check(target != MH_ALL_HOOKS, "only roll back owned targets");
    static_cast<Hook*>(target)->queued = false;
    return MH_OK;
}

extern "C" MH_STATUS WINAPI MH_ApplyQueued()
{
    ++applies;
    for (auto& hook : hooks) {
        if (hook.queued == hook.active) continue;
        if (&hook == failApply) return MH_ERROR_MEMORY_PROTECT;
        hook.active = hook.queued;
    }
    return MH_OK;
}

int main()
{
    using TheosRenderPipeline::XeFGTensor::EnableHookBatch;
    const std::array group{&hooks[0], &hooks[1], &hooks[2]};
    const std::array other{&hooks[3]};
    const auto address = [](Hook* hook) { return hook; };
    const auto ready = [&] {
        return std::all_of(group.begin(), group.end(), [](Hook* hook) { return hook->active; });
    };
    for (unsigned failure = 0; failure < 3; ++failure) {
        hooks = {};
        refuseQueue = failure == 0 ? group[1] : nullptr;
        failApply = failure == 1 ? group[1] : nullptr;
        bool checked{};
        Check(!EnableHookBatch(group, address, [&] {
            checked = true;
            Check(ready(), "verify after publishing the entire group");
            return false;
        }), "refuse failed batch");
        Check(checked == (failure == 2), "skip verification on queue or apply failure");
        refuseQueue = failApply = nullptr;
        Check(EnableHookBatch(other, address, [] { return true; }), "independent batch succeeds");
        for (auto* hook : group) Check(!hook->active && !hook->queued, "no stale activation");
        applies = 0;
        Check(EnableHookBatch(group, address, ready), "retry succeeds");
        Check(applies == 1 && hooks[3].active, "one apply preserves the other group");
    }
}
