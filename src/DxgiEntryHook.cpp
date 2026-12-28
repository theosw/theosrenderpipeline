#include "DxgiEntryHook.h"
#include "HookSafety.h"
#include <dxgi1_2.h>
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

        using CreateForHwndFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, HWND,
            const DXGI_SWAP_CHAIN_DESC1*, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);
        std::array<Slot<CreateSwapChainFn>, Capacity> createSwapChainSlots;
        std::array<Slot<CreateForHwndFn>, Capacity> createForHwndSlots;
        std::array<Slot<PresentFn>, Capacity> presentSlots;

        thread_local NativeSwapChainCaptureScope* capture{};

        void ObserveNativeChain(HWND window, IUnknown* device, IDXGISwapChain* chain)
        {
            if (window != capture->window || !device || !chain) { return; }
            Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
            if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&queue))) && queue) {
                capture->chain = chain;
                capture->queue = std::move(queue);
            }
        }

        template<std::size_t Index>
        HRESULT STDMETHODCALLTYPE DispatchCreateSwapChain(IDXGIFactory* factory, IUnknown* device,
            DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** out)
        {
            const auto fn = createSwapChainSlots[Index].head.load(std::memory_order_acquire);
            const auto hr = fn ? fn(factory, device, desc, out) : E_UNEXPECTED;
            if (capture && SUCCEEDED(hr) && desc && out) {
                ObserveNativeChain(desc->OutputWindow, device, *out);
            }
            return hr;
        }

        template<std::size_t Index>
        HRESULT STDMETHODCALLTYPE DispatchCreateForHwnd(IDXGIFactory2* factory, IUnknown* device, HWND window,
            const DXGI_SWAP_CHAIN_DESC1* desc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen,
            IDXGIOutput* restrictToOutput, IDXGISwapChain1** out)
        {
            const auto fn = createForHwndSlots[Index].head.load(std::memory_order_acquire);
            const auto hr = fn ? fn(factory, device, window, desc, fullscreen, restrictToOutput, out) : E_UNEXPECTED;
            if (capture && SUCCEEDED(hr) && out) {
                ObserveNativeChain(window, device, *out);
            }
            return hr;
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
        auto CreateForHwndDispatchers(std::index_sequence<Indices...>)
        {
            return std::array<CreateForHwndFn, Capacity>{&DispatchCreateForHwnd<Indices>...};
        }

        template<std::size_t... Indices>
        auto PresentDispatchers(std::index_sequence<Indices...>)
        {
            return std::array<PresentFn, Capacity>{&DispatchPresent<Indices>...};
        }

        // Omitting the registrant ensures a forwarding dispatcher exists without
        // consuming a chain position or replacing an existing hook's head.
        template<class Fn>
        bool InstallOnSlot(void* instance, std::size_t vtableIndex, std::array<Slot<Fn>, Capacity>& slots,
            const std::array<Fn, Capacity>& dispatchers, Fn hook = nullptr,
            std::atomic<Fn>* outOriginal = nullptr, bool onlyIfPriorJump = false)
        {
            if (outOriginal && (!hook || !HookSafety::Executable(reinterpret_cast<std::uintptr_t>(hook)) ||
                outOriginal->load(std::memory_order_acquire) != nullptr)) { return false; }
            void* target{};
            if (!ReadVTableSlot(instance, vtableIndex, target)) { return false; }
            if (target == reinterpret_cast<void*>(hook)) { return false; }
            if (onlyIfPriorJump && !HasPriorEntryJump(target)) { return false; }

            std::lock_guard lock(installMutex);
            if (outOriginal && outOriginal->load(std::memory_order_acquire) != nullptr) { return false; }

            // Check if another internal TRP hook already owns a MinHook on this exact target.
            std::size_t freeIndex = Capacity;
            for (std::size_t i = 0; i < Capacity; ++i) {
                auto& slot = slots[i];
                if (slot.target == target) {
                    if (!outOriginal) { return true; }
                    for (std::size_t j = 0; j < slot.hookCount; ++j) {
                        if (slot.hooks[j] == hook) { return false; } // Reject duplicate/self re-hook.
                    }
                    if (slot.hookCount >= MaxChain) { return false; }
                    const Fn previous = slot.head.load(std::memory_order_relaxed);
                    // Publish previous head before exposing the new hook to concurrent callers.
                    outOriginal->store(previous, std::memory_order_release);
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
            if (outOriginal) { outOriginal->store(trampoline, std::memory_order_release); }
            slot.head.store(hook ? hook : trampoline, std::memory_order_release);
            if (MH_EnableHook(target) != MH_OK) {
                // Never destroy a trampoline after MH_EnableHook attempted Freeze/
                // ProcessThreadIPs: a resumed thread may still execute in it.
                slot.head.store(nullptr, std::memory_order_release);
                if (outOriginal) { outOriginal->store(nullptr, std::memory_order_release); }
                return false;
            }
            slot.target = target;
            slot.hooks[0] = hook;
            slot.hookCount = hook ? 1 : 0;
            return true;
        }

        const auto createDispatchers = CreateSwapChainDispatchers(std::make_index_sequence<Capacity>{});
    }

    NativeSwapChainCaptureScope::NativeSwapChainCaptureScope(IDXGIFactory* factory, HWND hwnd) :
        window(hwnd), previous_(std::exchange(capture, nullptr))
    {
        if (!factory || !window) { return; }
        // Capture is optional. Never fall back to changing vtable slots if a
        // target cannot be safely detoured. Creation must still go through.
        observingCreate = InstallOnSlot(factory, 10, createSwapChainSlots, createDispatchers);
        Microsoft::WRL::ComPtr<IDXGIFactory2> factory2;
        if (SUCCEEDED(factory->QueryInterface(IID_PPV_ARGS(&factory2))) && factory2) {
            static const auto dispatchers = CreateForHwndDispatchers(std::make_index_sequence<Capacity>{});
            observingCreateForHwnd = InstallOnSlot(factory2.Get(), 15, createForHwndSlots, dispatchers);
        }
        capture = this;
    }

    NativeSwapChainCaptureScope::~NativeSwapChainCaptureScope()
    {
        capture = previous_;
    }

    bool InstallCreateSwapChain(IDXGIFactory* factory, CreateSwapChainFn hook,
        std::atomic<CreateSwapChainFn>& outOriginal, bool onlyIfPriorJump)
    {
        return InstallOnSlot(factory, 10, createSwapChainSlots, createDispatchers, hook, &outOriginal, onlyIfPriorJump);
    }

    bool InstallPresent(IDXGISwapChain* swapChain, PresentFn hook,
        std::atomic<PresentFn>& outOriginal, bool onlyIfPriorJump)
    {
        static const auto dispatchers = PresentDispatchers(std::make_index_sequence<Capacity>{});
        return InstallOnSlot(swapChain, 8, presentSlots, dispatchers, hook, &outOriginal, onlyIfPriorJump);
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
