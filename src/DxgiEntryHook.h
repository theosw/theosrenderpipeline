#pragma once
#include <d3d12.h>
#include <dxgi.h>
#include <wrl/client.h>
#include <atomic>

namespace TheosRenderPipeline::DxgiEntryHook
{
    using CreateSwapChainFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
    using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);

    // Observe Streamline's native creation on this thread and HWND only. The
    // entry detours stay installed, so even during capture a predecessor can
    // look up its own trampoline by the original factory vtable entry.
    struct NativeSwapChainCaptureScope final
    {
        NativeSwapChainCaptureScope(IDXGIFactory* factory, HWND window);
        ~NativeSwapChainCaptureScope();
        NativeSwapChainCaptureScope(const NativeSwapChainCaptureScope&) = delete;
        NativeSwapChainCaptureScope& operator=(const NativeSwapChainCaptureScope&) = delete;

        const HWND window;
        bool observingCreate{};
        bool observingCreateForHwnd{};
        IDXGISwapChain* chain{}; // Borrowed. An extra reference breaks presenter retirement probes.
        Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;

    private:
        NativeSwapChainCaptureScope* previous_;
    };

    // Install a thread-safe MinHook inline entry detour on factory->vtable[10]
    // (IDXGIFactory::CreateSwapChain) without modifying the vtable slot.
    // Chains multiple internal registrants that target the same implementation
    // (e.g. UpscalerDeviceHooks and ReShadeGameDevice) and publishes outOriginal
    // with release semantics before enabling the hook. Returns false without
    // leaving modified target bytes on failure.
    bool InstallCreateSwapChain(IDXGIFactory* factory, CreateSwapChainFn hook,
        std::atomic<CreateSwapChainFn>& outOriginal, bool onlyIfPriorJump = false);

    // Install a thread-safe MinHook inline entry detour on swapChain->vtable[8]
    // (IDXGISwapChain::Present) without modifying the vtable slot. When
    // onlyIfPriorJump is true, declines entries without a prior E9/FF25 or
    // MinHook hotpatch (EB F9 + E9 at entry-5) jump so stepped-aside mode keeps
    // minimal vtable hooking unless an inline hook (such as CS Video Fix) is
    // already installed there.
    bool InstallPresent(IDXGISwapChain* swapChain, PresentFn hook,
        std::atomic<PresentFn>& outOriginal, bool onlyIfPriorJump = false);

    // True when factory->vtable[10] already has an inline entry jump (E9,
    // optional-REX FF 25, or MinHook's EB F9 hotpatch), meaning vtable-slot
    // patching would break a predecessor that resolves its trampoline via vtable[10].
    bool CreateSwapChainHasPriorJump(IDXGIFactory* factory);

    // True when swapChain->vtable[8] already has an inline entry jump (E9,
    // optional-REX FF 25, or MinHook's EB F9 hotpatch), meaning vtable-slot
    // patching would break a predecessor that resolves its trampoline via vtable[8].
    bool PresentHasPriorJump(IDXGISwapChain* swapChain);
}
