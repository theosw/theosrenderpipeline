#pragma once
#include <cstdint>

namespace TheosRenderPipeline
{
    enum class FrameGenerationProvider : int { NVIDIA = 0, XeFG = 1, ANR = 2, Pascal = 3 };
    constexpr bool ValidProvider(int value)
    {
        return value >= 0 && value <= static_cast<int>(FrameGenerationProvider::Pascal);
    }
    constexpr const char* ProviderName(FrameGenerationProvider provider)
    {
        if (provider == FrameGenerationProvider::Pascal) { return "DLSS-G (GTX 10, experimental)"; }
        if (provider == FrameGenerationProvider::ANR) { return "ANR"; }
        return provider == FrameGenerationProvider::XeFG ? "XeFG" : "DLSS-G";
    }
    constexpr bool PascalDisplayAdapter(bool nvidia, int architecture, unsigned deviceId)
    {
        // PCI IDs only identify the menu row when CUDA cannot query the SM.
        // Runtime admission always requires the actual rendering LUID and SM.
        return nvidia && (architecture == 61 || (architecture == 0 &&
            deviceId >= 0x1B00 && deviceId <= 0x1D16));
    }
    // The packaged NVIDIA default (0), including old user INIs, must continue
    // to select XeFG on GTX 10. Only the new saved choice opts into direct NGX.
    constexpr FrameGenerationProvider ConfiguredPresenter(FrameGenerationProvider preference, bool pascalAvailable)
    {
        using P = FrameGenerationProvider;
        // A GTX 10 choice carried to another card is NVIDIA DLSS-G there, as in
        // releases that reset the unknown value. Startup and live requests still
        // select XeFG wherever NVIDIA frame generation is unavailable.
        if (preference == P::Pascal) { return P::NVIDIA; }
        if (pascalAvailable && preference == P::NVIDIA) { return P::XeFG; }
        return preference;
    }
    struct ProviderStartup {
        FrameGenerationProvider requested;
        FrameGenerationProvider presenter;
    };
    constexpr FrameGenerationProvider NormalizeProviderRequest(FrameGenerationProvider requested, bool nvidiaAvailable)
    {
        if (requested == FrameGenerationProvider::ANR) { return FrameGenerationProvider::ANR; }
        if (!nvidiaAvailable) { return FrameGenerationProvider::XeFG; }
        return ValidProvider(static_cast<int>(requested)) ? requested : FrameGenerationProvider::NVIDIA;
    }
    // Skyrim's native projection is forward Z. An external upscaler may replace
    // it; keep the existing CS startup convention until its first valid camera.
    constexpr bool XeFGStartupInvertedDepth(bool externalUpscaler) { return externalUpscaler; }
    // xeSS: TRP runs the XeSS upscaler. It is false on the Community Shaders
    // route, where CS upscales whatever TRP's UpscaleType says.
    constexpr ProviderStartup SelectProviderStartup(bool xeSS, bool nvidiaAvailable, FrameGenerationProvider requested)
    {
        requested = NormalizeProviderRequest(requested, nvidiaAvailable);
        if (requested == FrameGenerationProvider::ANR) { return {requested, requested}; }
        // Unsupported NVIDIA devices (including research Pascal) also use XeFG.
        if (!nvidiaAvailable) { return {requested, requested}; }
        // XeSS can start either provider directly on NVIDIA. The existing
        // DLSS startup bridge stays NVIDIA until world inputs admit a switch.
        return {requested, xeSS ? requested : FrameGenerationProvider::NVIDIA};
    }
    // A live switch to NVIDIA initializes Streamline. In an XeSS-started session
    // NR or Frame Warp may have initialized NGX through the driver loader; Streamline's
    // DLSS-G plugin then never loads nvngx_dlssg.dll, and the MFG verification
    // that follows is fatal. Refuse that switch until restart.
    constexpr bool NvidiaSwitchNeedsRestart(bool streamlineInitialized, bool ngxInitializedByNR,
        bool ngxInitializedByWarp = false)
    {
        return !streamlineInitialized && (ngxInitializedByNR || ngxInitializedByWarp);
    }
}
