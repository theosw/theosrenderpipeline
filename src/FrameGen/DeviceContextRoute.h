#pragma once

#include <d3d11.h>
#include <cstddef>
#include <cstdint>

// Overlays that take their device from IDXGISwapChain::GetDevice draw on the
// device beneath any wrapper around the game's device, so the hooks on its own
// context never see them. This second, narrower layer watches the same four
// state setters on that context and handles only what did not already pass
// through the first layer: each call is routed once, at the interface it entered.
namespace TheosRenderPipeline::DeviceContextRoute
{
    struct ModuleRange
    {
        std::uintptr_t begin{}, end{};
        bool Contains(const void* address) const
        {
            const auto value = reinterpret_cast<std::uintptr_t>(address);
            return value >= begin && value < end;
        }
        // The image holding `address`; empty for memory outside any image.
        static ModuleRange Of(const void* address);
    };

    // Alive while a hook on the game's context runs. Wrappers forward a setter to
    // the device context inside the same call, which must not be routed again.
    // Also used by a callback that needs an original entry point.
    class Forwarding
    {
    public:
        Forwarding() { ++depth_; }
        ~Forwarding() { --depth_; }
        Forwarding(const Forwarding&) = delete;
        Forwarding& operator=(const Forwarding&) = delete;
        static bool Active() { return depth_ != 0; }
    private:
        static thread_local unsigned depth_;
    };

    // Each returns true when it made the call itself (through a Forwarding
    // scope); false lets the original run with the caller's arguments. `caller`
    // is the code that called D3D11.
    struct Callbacks
    {
        bool (*targets)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*, const void* caller){};
        bool (*blend)(ID3D11DeviceContext*, ID3D11BlendState*, const FLOAT*, UINT, const void* caller){};
        bool (*viewports)(ID3D11DeviceContext*, UINT, const D3D11_VIEWPORT*, const void* caller){};
        bool (*scissors)(ID3D11DeviceContext*, UINT, const D3D11_RECT*, const void* caller){};
    };

    // Before the first Ensure. `wrapper` is the module implementing the game's
    // context, whose own passes are never overlays; `host` is this plugin.
    void Configure(const Callbacks& callbacks, ModuleRange wrapper, ModuleRange host);

    // Patches the callable entries in the context's current table. D3D11 can move
    // a context to another table during Flush, queries or state swaps, so repeat
    // this once a frame; unchanged tables cost four pointer comparisons. Entries
    // stay resident for the process lifetime. Render thread only.
    bool Ensure(ID3D11DeviceContext* context);
    std::size_t Entries();
}
