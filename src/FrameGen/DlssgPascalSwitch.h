#pragma once
#include "FrameGenerationProvider.h"
#include <dxgi.h>

namespace TheosRenderPipeline::DlssgPascal
{
    constexpr bool SupportedOutput(unsigned width, unsigned height, unsigned format)
    {
        return ((width == 1920 && height == 1080) || (width == 2560 && height == 1440)) &&
            (format == 28 || format == 87); // RGBA8/BGRA8 SDR; pinned production pack geometries.
    }

    // Composition needs the scene and the interface as separate layers. Community
    // Shaders keeps the HUD in the scene, and neither HUD-less detection nor a UI
    // drawn at render resolution supplies a dedicated layer, so no frame would
    // ever be eligible there.
    constexpr const char* LayersUnavailable(bool communityShaders, bool nativeUI, int uiCompositionMode)
    {
        if (communityShaders) return "GTX 10 DLSS-G is unavailable with Community Shaders. Use XeFG.";
        return nativeUI && uiCompositionMode == 0 ? nullptr :
            "GTX 10 DLSS-G requires a separate UI layer. Set NativeUI=true and NativeUICompositionMode=0 in the INI and restart Skyrim.";
    }

    // ANR owns a three-buffer chain on its own queue. Only the Pascal/Intel
    // path rebinds after retirement, with compatible immutable DXGI flags.
    constexpr bool ReuseWithXeFG(FrameGenerationProvider from, FrameGenerationProvider to, bool allowsTearing)
    {
        using P = FrameGenerationProvider;
        return allowsTearing && ((from == P::NVIDIA && to == P::XeFG) || (from == P::XeFG && to == P::NVIDIA));
    }

    enum class SwitchAction { Keep, Wait, Refuse, Replace };
    constexpr SwitchAction PlanSwitch(FrameGenerationProvider current, FrameGenerationProvider requested,
        bool loading, bool camera, bool failed, bool targetAvailable, bool replacementPending)
    {
        if (replacementPending || current == requested) return SwitchAction::Keep;
        if (failed || !targetAvailable) return SwitchAction::Refuse;
        if (loading || !camera) return SwitchAction::Wait;
        return SwitchAction::Replace;
    }

    // No release/rebind follows an uncertain worker or GPU retirement. In-flight
    // pairs own their snapshots until BOTH producer and presentation timelines retire.
    template<class Collect, class Join, class Retire>
    HRESULT RetireForSwitch(Collect&& collect, Join&& join, Retire&& retire)
    {
        auto result = collect();
        if (FAILED(result)) return result;
        result = join();
        if (FAILED(result)) return result;
        return retire();
    }
}
