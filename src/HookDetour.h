#pragma once
#include "HookSafety.h"
#include <detours/Detours.h>

namespace TheosRenderPipeline::HookSafety
{
    inline std::uintptr_t InstallEntryDetour(std::uintptr_t site, std::uintptr_t replacement)
    {
        std::array<std::uint8_t, 6> bytes{};
        if (!Executable(site) || !Executable(replacement) || site == replacement ||
            !Read(site, bytes.data(), bytes.size())) { return 0; }
        const bool priorJump = bytes[0] == 0xE9 || (bytes[0] == 0xFF && bytes[1] == 0x25);
        const auto previous = priorJump ? EntryJumpTarget(site) : 0;
        if (priorJump && (!previous || previous == replacement)) { return 0; }
        // Nukem Detours copies displaced instructions without relocating them.
        // Its copied E9/FF25 is not callable from the new trampoline. Forward
        // directly to the validated predecessor; ordinary prologues retain the
        // existing trampoline path. Callers preflight their engine contracts.
        const auto trampoline = Detours::X64::DetourFunction(site, replacement);
        return trampoline ? (previous ? previous : trampoline) : 0;
    }

    // Hook a COM method inline while keeping its vtable slot untouched.
    // Needed when an earlier inline hook (such as MinHook-based DXGI layers)
    // looks up its trampoline by reading this->vtable[index] at call time.
    // Admits a prior E9/FF25 entry jump or a SafePrologueLength-verified entry;
    // returns false without modifying code or original so callers can fall back.
    template<class Hook, class Original>
    inline bool TryInstallVTableEntryDetour(void* instance, std::size_t index, Hook hook, Original& original)
    {
        static_assert(sizeof(Original) == sizeof(std::uintptr_t));
        std::uintptr_t table{}, site{}, saved{};
        std::memcpy(&saved, &original, sizeof(saved));
        const auto replacement = reinterpret_cast<std::uintptr_t>(hook);
        if (saved || !instance || !Executable(replacement) ||
            !Read(reinterpret_cast<std::uintptr_t>(instance), &table, sizeof(table)) || !table ||
            !Read(table + index * sizeof(std::uintptr_t), &site, sizeof(site)) ||
            !Executable(site) || site == replacement) { return false; }
        std::array<std::uint8_t, 32> bytes{};
        if (!Read(site, bytes.data(), bytes.size())) { return false; }
        const bool priorJump = bytes[0] == 0xE9 || (bytes[0] == 0xFF && bytes[1] == 0x25);
        const auto previous = priorJump ? EntryJumpTarget(site) : 0;
        if (priorJump) {
            if (!previous || previous == replacement) { return false; }
            // Publish the predecessor before patching so concurrent callers never observe null.
            std::memcpy(&original, &previous, sizeof(previous));
        } else if (SafePrologueLength(bytes.data(), bytes.size()) == 0) {
            return false;
        }
        const auto result = InstallEntryDetour(site, replacement);
        if (!result) {
            if (priorJump) { std::memcpy(&original, &saved, sizeof(saved)); }
            return false;
        }
        std::memcpy(&original, &result, sizeof(result));
        return true;
    }
}
