#pragma once

// Preserve the existing TheosRenderPipeline INI mode values.
enum UpscaleType
{
    DLSS = 0,
    DLAA = 3,
    XeSS = 4,
    FSR = 5,  // FSR 3.1
    FSR4 = 6
};

inline constexpr bool IsFSR(int mode) { return mode == FSR || mode == FSR4; }

inline constexpr bool UsesNvidiaUpscaler(int mode) { return mode == DLSS || mode == DLAA; }

// QualityLevel 0..4 are the scaled presets. 5 renders at the output size
// (native anti-aliasing) for XeSS and FSR; DLSS reaches native through DLAA.
inline constexpr int kNativeQuality = 5;
inline constexpr bool HasNativeQuality(int mode) { return mode == XeSS || IsFSR(mode); }
inline constexpr int MaxQuality(int mode) { return HasNativeQuality(mode) ? kNativeQuality : 4; }
inline constexpr bool RendersNative(int mode, int quality)
{
    return mode == DLAA || (HasNativeQuality(mode) && quality == kNativeQuality);
}
