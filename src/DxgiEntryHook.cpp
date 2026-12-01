#include "DxgiEntryHook.h"
#include "HookSafety.h"
#include <MinHook.h>
#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <utility>

namespace TheosRenderPipeline::DxgiEntryHook
{
    namespace
    {
        constexpr std::size_t Capacity = 8;
        constexpr std::size_t MaxChain = 4;
        std::mutex installMutex;

        bool EnsureMinHook()
        {
            static const auto status = MH_Initialize();
            return status == MH_OK || status == MH_ERROR_ALREADY_INITIALIZED;
        }

        bool ReadVTableSlot(void* instance, std::size_t index, void*& outTarget)
        {
            outTarget = nullptr;
            std::uintptr_t table{}, site{};
            if (!instance ||
                !HookSafety::Read(reinterpret_cast<std::uintptr_t>(instance), &table, sizeof(table)) || !table ||
                !HookSafety::Read(table + index * sizeof(std::uintptr_t), &site, sizeof(site)) ||
                !HookSafety::Executable(site)) { return false; }
            outTarget = reinterpret_cast<void*>(site);
            return true;
        }

        bool ReadIndirectJumpCell(std::uintptr_t address, std::uintptr_t& outCell)
        {
            outCell = 0;
            std::array<std::uint8_t, 7> bytes{};
            if (!HookSafety::Read(address, bytes.data(), bytes.size())) { return false; }
            std::size_t offset = 0;
            if ((bytes[0] & 0xF0) == 0x40) { offset = 1; } // optional REX prefix (e.g. 48 FF 25)
            if (bytes[offset] != 0xFF || bytes[offset + 1] != 0x25) { return false; }
            outCell = HookSafety::RelativeTarget(address, offset + 6, bytes.data() + offset + 2);
            return true;
        }

        bool HasPriorEntryJump(void* target)
        {
            const auto site = reinterpret_cast<std::uintptr_t>(target);
            std::array<std::uint8_t, 7> bytes{};
            if (!HookSafety::Read(site, bytes.data(), bytes.size())) { return false; }
            std::uintptr_t ignored{};
            if (bytes[0] == 0xE9 || ReadIndirectJumpCell(site, ignored)) { return true; }
            // MinHook hotpatch form: 2-byte short jump back 5 bytes (EB F9) paired
            // with an E9 rel32 placed in the 5-byte padding immediately above entry.
            if (bytes[0] == 0xEB && bytes[1] == 0xF9 && site >= 5) {
                std::uint8_t above{};
                return HookSafety::Read(site - 5, &above, sizeof(above)) && above == 0xE9;
            }
            return false;
        }

        // MinHook's trampoline relocator narrows RIP-relative FF 25 displacements
        // to 32 bits without range checking. Verify the relocated operand still
        // resolves to the exact original indirect cell before enabling.
        bool VerifyRelocatedIndirectJump(void* target, void* trampoline)
        {
            const auto site = reinterpret_cast<std::uintptr_t>(target);
            const auto tramp = reinterpret_cast<std::uintptr_t>(trampoline);
            std::uintptr_t expectedCell{};
            if (!ReadIndirectJumpCell(site, expectedCell)) { return true; }
            std::uintptr_t relocatedCell{};
            return ReadIndirectJumpCell(tramp, relocatedCell) && relocatedCell == expectedCell;
        }

        template<class Fn>
        struct Slot
        {
            void* target{};
            std::atomic<Fn> head{};
            std::array<Fn, MaxChain> hooks{};
            std::size_t hookCount{};
        };

        std::array<Slot<CreateSwapChainFn>, Capacity> createSwapChainSlots;
        std::array<Slot<PresentFn>, Capacity> presentSlots;

        template<std::size_t Index>
        HRESULT STDMETHODCALLTYPE DispatchCreateSwapChain(IDXGIFactory* factory, IUnknown* device,
            DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** out)
        {
            const auto fn = createSwapChainSlots[Index].head.load(std::memory_order_acquire);
            return fn ? fn(factory, device, desc, out) : E_UNEXPECTED;
        }

        template<std::size_t Index>
        HRESULT STDMETHODCALLTYPE DispatchPresent(IDXGISwapChain* swapChain, UINT syncInterval, UINT flags)
        {
            const auto fn = presentSlots[Index].head.load(std::memory_order_acquire);
            return fn ? fn(swapChain, syncInterval, flags) : E_UNEXPECTED;
        }

        template<std::size_t... Indices>
        auto CreateSwapChainDispatchers(std::index_sequence<Indices...>)
        {
            return std::array<CreateSwapChainFn, Capacity>{&DispatchCreateSwapChain<Indices>...};
        }

        template<std::size_t... Indices>
        auto PresentDispatchers(std::index_sequence<Indices...>)
        {
            return std::array<PresentFn, Capacity>{&DispatchPresent<Indices>...};
        }

        template<class Fn>
        bool InstallOnSlot(void* instance, std::size_t vtableIndex, Fn hook, std::atomic<Fn>& outOriginal,
            bool onlyIfPriorJump, std::array<Slot<Fn>, Capacity>& slots, const std::array<Fn, Capacity>& dispatchers)
        {
            if (!instance || !hook || !HookSafety::Executable(reinterpret_cast<std::uintptr_t>(hook))) { return false; }
            if (outOriginal.load(std::memory_order_acquire) != nullptr) { return false; }
            void* target{};
            if (!ReadVTableSlot(instance, vtableIndex, target)) { return false; }
            if (target == reinterpret_cast<void*>(hook)) { return false; }
            if (onlyIfPriorJump && !HasPriorEntryJump(target)) { return false; }

            std::lock_guard lock(installMutex);
            if (outOriginal.load(std::memory_order_acquire) != nullptr) { return false; }

            // Check if another internal TRP hook already owns a MinHook on this exact target.
            std::size_t freeIndex = Capacity;
            for (std::size_t i = 0; i < Capacity; ++i) {
                auto& slot = slots[i];
                if (slot.target == target) {
                    for (std::size_t j = 0; j < slot.hookCount; ++j) {
                        if (slot.hooks[j] == hook) { return false; } // Reject duplicate/self re-hook.
                    }
                    if (slot.hookCount >= MaxChain) { return false; }
                    const Fn previous = slot.head.load(std::memory_order_relaxed);
                    // Publish previous head before exposing the new hook to concurrent callers.
                    outOriginal.store(previous, std::memory_order_release);
                    slot.hooks[slot.hookCount++] = hook;
                    slot.head.store(hook, std::memory_order_release);
                    return true;
                }
                if (!slot.target && freeIndex == Capacity) { freeIndex = i; }
            }

            if (freeIndex == Capacity || !EnsureMinHook()) { return false; }
            void* rawOriginal{};
            if (MH_CreateHook(target, reinterpret_cast<void*>(dispatchers[freeIndex]), &rawOriginal) != MH_OK || !rawOriginal) {
                return false;
            }
            if (!VerifyRelocatedIndirectJump(target, rawOriginal)) {
                // Safe to remove before MH_EnableHook: no thread was ever redirected here.
                MH_RemoveHook(target);
                return false;
            }
            const auto trampoline = reinterpret_cast<Fn>(rawOriginal);
            auto& slot = slots[freeIndex];
            // Publish the trampoline and head BEFORE enabling so no thread can observe null.
            outOriginal.store(trampoline, std::memory_order_release);
            slot.head.store(hook, std::memory_order_release);
            if (MH_EnableHook(target) != MH_OK) {
                // Never destroy a trampoline after MH_EnableHook attempted Freeze/
                // ProcessThreadIPs: a resumed thread may still execute in it.
                slot.head.store(nullptr, std::memory_order_release);
                outOriginal.store(nullptr, std::memory_order_release);
                return false;
            }
            slot.target = target;
            slot.hooks[0] = hook;
            slot.hookCount = 1;
            return true;
        }
    }

    bool InstallCreateSwapChain(IDXGIFactory* factory, CreateSwapChainFn hook,
        std::atomic<CreateSwapChainFn>& outOriginal, bool onlyIfPriorJump)
    {
        static const auto dispatchers = CreateSwapChainDispatchers(std::make_index_sequence<Capacity>{});
        return InstallOnSlot(factory, 10, hook, outOriginal, onlyIfPriorJump, createSwapChainSlots, dispatchers);
    }

    bool InstallPresent(IDXGISwapChain* swapChain, PresentFn hook,
        std::atomic<PresentFn>& outOriginal, bool onlyIfPriorJump)
    {
        static const auto dispatchers = PresentDispatchers(std::make_index_sequence<Capacity>{});
        return InstallOnSlot(swapChain, 8, hook, outOriginal, onlyIfPriorJump, presentSlots, dispatchers);
    }

    bool CreateSwapChainHasPriorJump(IDXGIFactory* factory)
    {
        void* target{};
        return ReadVTableSlot(factory, 10, target) && HasPriorEntryJump(target);
    }

    bool PresentHasPriorJump(IDXGISwapChain* swapChain)
    {
        void* target{};
        return ReadVTableSlot(swapChain, 8, target) && HasPriorEntryJump(target);
    }
}
