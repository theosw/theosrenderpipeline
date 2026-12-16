#include "DeviceContextRoute.h"
#include "../D3D11ContextSlots.h"
#include <MinHook.h>
#include <intrin.h>
#include <array>
#include <atomic>
#include <mutex>
#include <utility>

namespace TheosRenderPipeline::DeviceContextRoute
{
    thread_local unsigned Forwarding::depth_{};

    ModuleRange ModuleRange::Of(const void* address)
    {
        HMODULE module{};
        if (!address || !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                static_cast<LPCWSTR>(address), &module) || !module) { return {}; }
        const auto base = reinterpret_cast<std::uintptr_t>(module);
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE) { return {}; }
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE) { return {}; }
        return {base, base + nt->OptionalHeader.SizeOfImage};
    }

    namespace
    {
        constexpr std::size_t Capacity = 8;
        std::mutex installMutex;
        Callbacks callbacks;
        ModuleRange wrapperModule, hostModule, runtimeModule;
        std::atomic_size_t entryCount{};
        // Off unless the whole set is live: a redirected target without its
        // viewport and scissor scaling would draw the overlay at the wrong size.
        std::atomic_bool routing{};

        // D3D11 itself also enters these, for example from ClearState.
        bool Overlay(const void* caller)
        {
            return !Forwarding::Active() && routing.load(std::memory_order_acquire) && !runtimeModule.Contains(caller) &&
                !wrapperModule.Contains(caller) && !hostModule.Contains(caller);
        }

        using Targets = void (STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*);
        using Blend = void (STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11BlendState*, const FLOAT*, UINT);
        using Viewports = void (STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, const D3D11_VIEWPORT*);
        using Scissors = void (STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, const D3D11_RECT*);
        template<class Function> struct Entry { void* target{}; std::atomic<Function> original{}; bool enabled{}; };
        template<class Function> using Table = std::array<Entry<Function>, Capacity>;
        Table<Targets> targetEntries;
        Table<Blend> blendEntries;
        Table<Viewports> viewportEntries;
        Table<Scissors> scissorEntries;

        template<std::size_t Index>
        void STDMETHODCALLTYPE TargetsHook(ID3D11DeviceContext* context, UINT count, ID3D11RenderTargetView* const* views, ID3D11DepthStencilView* depth)
        {
            const auto* caller = _ReturnAddress();
            if (Overlay(caller) && callbacks.targets(context, count, views, depth, caller)) { return; }
            targetEntries[Index].original.load(std::memory_order_acquire)(context, count, views, depth);
        }
        template<std::size_t Index>
        void STDMETHODCALLTYPE BlendHook(ID3D11DeviceContext* context, ID3D11BlendState* state, const FLOAT* factors, UINT mask)
        {
            const auto* caller = _ReturnAddress();
            if (Overlay(caller) && callbacks.blend(context, state, factors, mask, caller)) { return; }
            blendEntries[Index].original.load(std::memory_order_acquire)(context, state, factors, mask);
        }
        template<std::size_t Index>
        void STDMETHODCALLTYPE ViewportsHook(ID3D11DeviceContext* context, UINT count, const D3D11_VIEWPORT* viewports)
        {
            const auto* caller = _ReturnAddress();
            if (Overlay(caller) && callbacks.viewports(context, count, viewports, caller)) { return; }
            viewportEntries[Index].original.load(std::memory_order_acquire)(context, count, viewports);
        }
        template<std::size_t Index>
        void STDMETHODCALLTYPE ScissorsHook(ID3D11DeviceContext* context, UINT count, const D3D11_RECT* rects)
        {
            const auto* caller = _ReturnAddress();
            if (Overlay(caller) && callbacks.scissors(context, count, rects, caller)) { return; }
            scissorEntries[Index].original.load(std::memory_order_acquire)(context, count, rects);
        }

        template<std::size_t... I> auto TargetsHooks(std::index_sequence<I...>) { return std::array<Targets, Capacity>{&TargetsHook<I>...}; }
        template<std::size_t... I> auto BlendHooks(std::index_sequence<I...>) { return std::array<Blend, Capacity>{&BlendHook<I>...}; }
        template<std::size_t... I> auto ViewportsHooks(std::index_sequence<I...>) { return std::array<Viewports, Capacity>{&ViewportsHook<I>...}; }
        template<std::size_t... I> auto ScissorsHooks(std::index_sequence<I...>) { return std::array<Scissors, Capacity>{&ScissorsHook<I>...}; }

        template<class Function>
        bool Install(void* target, Table<Function>& entries, const std::array<Function, Capacity>& hooks)
        {
            if (!target) { return false; }
            for (std::size_t i = 0; i < Capacity; ++i) {
                auto& entry = entries[i];
                if (entry.target && entry.target != target) { continue; }
                if (!entry.target) {
                    void* original{};
                    if (MH_CreateHook(target, reinterpret_cast<void*>(hooks[i]), &original) != MH_OK) { return false; }
                    entry.target = target;
                    // Publish before enabling: another thread can enter the hook
                    // at once. Never destroy live trampolines.
                    entry.original.store(reinterpret_cast<Function>(original), std::memory_order_release);
                }
                if (!entry.enabled) {
                    if (MH_EnableHook(target) != MH_OK) { return false; }
                    entry.enabled = true;
                    entryCount.fetch_add(1, std::memory_order_relaxed);
                }
                return true;
            }
            return false;
        }
    }

    void Configure(const Callbacks& value, ModuleRange wrapper, ModuleRange host)
    {
        std::lock_guard lock(installMutex);
        callbacks = value; wrapperModule = wrapper; hostModule = host;
    }

    bool Ensure(ID3D11DeviceContext* context)
    {
        if (!context || !callbacks.targets || !callbacks.blend || !callbacks.viewports || !callbacks.scissors || Forwarding::Active()) { return false; }
        // D3D11 settles on its current table on the next call after a change.
        D3D11_PRIMITIVE_TOPOLOGY topology{};
        context->IAGetPrimitiveTopology(&topology);
        auto* const* table = *reinterpret_cast<void* const* const*>(context);
        const std::array<void*, 4> current{table[D3D11ContextSlots::kOMSetRenderTargets], table[D3D11ContextSlots::kOMSetBlendState],
            table[D3D11ContextSlots::kRSSetViewports], table[D3D11ContextSlots::kRSSetScissorRects]};
        static std::array<void*, 4> seen{};
        // A failed table is not retried until D3D11 moves to another one.
        if (current == seen) { return routing.load(std::memory_order_relaxed); }
        std::lock_guard lock(installMutex);
        if (!runtimeModule.begin) { runtimeModule = ModuleRange::Of(table[D3D11ContextSlots::kGetDevice]); }
        static const auto initialized = MH_Initialize();
        if (initialized != MH_OK && initialized != MH_ERROR_ALREADY_INITIALIZED) { return false; }
        static const auto targets = TargetsHooks(std::make_index_sequence<Capacity>{});
        static const auto blends = BlendHooks(std::make_index_sequence<Capacity>{});
        static const auto viewports = ViewportsHooks(std::make_index_sequence<Capacity>{});
        static const auto scissors = ScissorsHooks(std::make_index_sequence<Capacity>{});
        const bool targetsOK = Install(current[0], targetEntries, targets);
        const bool blendOK = Install(current[1], blendEntries, blends);
        const bool viewportsOK = Install(current[2], viewportEntries, viewports);
        const bool scissorsOK = Install(current[3], scissorEntries, scissors);
        seen = current;
        const bool installed = targetsOK && blendOK && viewportsOK && scissorsOK;
        routing.store(installed, std::memory_order_release);
        return installed;
    }
    std::size_t Entries() { return entryCount.load(std::memory_order_relaxed); }
}
