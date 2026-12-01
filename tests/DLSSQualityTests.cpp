#include <d3d11.h>
#include "DLSSFeatureParameters.h"
#include "FrameGen/SourceDLSSGCamera.h"
#include "NvidiaUpscalerConfiguration.h"
#include <cstdio>
#include <cstdlib>

static void Require(bool value, const char* reason)
{
    if (!value) { std::fprintf(stderr, "FAIL: %s\n", reason); std::exit(1); }
}

int main()
{
    using namespace TheosRenderPipeline;
    {
        Upscaler::Configuration configuration;
        configuration.Initialize({0, 2, 11, true, true});
        configuration.Request({4, 0, 11, true, true});
        Require(configuration.NeedsRestart() && configuration.LiveCandidate().mode == 4,
            "XeSS switches at fixed extent while pending quality waits for restart");
        configuration.Saved(); configuration.Initialize(configuration.Persisted());
        Require(configuration.Startup().mode == 4 && configuration.Startup().quality == 0 && !configuration.NeedsRestart(),
            "XeSS mode and quality survive save/restart without being sanitized into DLSS");
    }
    for (int quality = 0; quality < 5; ++quality) {
        const Upscaler::Creation dlss{0, quality, 11, true, true};
        const auto other = Upscaler::ForAdapter(dlss, false);
        Require(other.mode == 4 && other.quality == quality, "DLSS on another GPU runs XeSS at the same quality index");
        Require(Upscaler::ForAdapter(dlss, true) == Upscaler::Sanitize(dlss), "NVIDIA keeps DLSS unchanged");
        const Upscaler::Creation xess{4, quality, 11, true, true};
        Require(Upscaler::ForAdapter(xess, false) == xess && Upscaler::ForAdapter(xess, true) == xess, "saved XeSS is unchanged on any GPU");
    }
    {
        const auto dlaa = Upscaler::ForAdapter({3, 2, 11, true, true}, false);
        Require(dlaa.mode == 4 && dlaa.quality == kNativeQuality, "DLAA on another GPU runs XeSS native AA");
        Require(Upscaler::ForAdapter({3, 2, 11, true, true}, true).mode == 3, "NVIDIA keeps DLAA");
        Require(Upscaler::ForAdapter({7, 9, 11, true, true}, false).mode == 4, "an invalid saved mode on another GPU still runs XeSS");
        Upscaler::Configuration configuration;
        configuration.Initialize(dlaa);
        Require(configuration.Startup().AllocationQuality() == kNativeQuality && !configuration.Unsaved(),
            "the substituted XeSS allocates native AA and is not reported as an unsaved edit");
    }
    for (const int mode : {4, 5, 6}) {
        // XeSS and FSR keep native AA (5) through sanitizing, save and restart.
        const Upscaler::Creation native{mode, kNativeQuality, 11, true, true};
        Require(Upscaler::Sanitize(native).quality == kNativeQuality && RendersNative(mode, kNativeQuality),
            "XeSS/FSR native AA survives sanitizing");
        Require(Upscaler::ForAdapter(native, false) == native && Upscaler::ForAdapter(native, true) == native,
            "XeSS/FSR native AA is unchanged on any GPU");
        Require(Upscaler::Sanitize({mode, 9, 11, true, true}).quality == kNativeQuality, "out-of-range quality clamps to native AA");
        Upscaler::Configuration configuration;
        configuration.Initialize({mode, 2, 11, true, true});
        configuration.Request(native);
        Require(configuration.NeedsRestart() && configuration.LiveCandidate().quality == 2,
            "native AA waits for restart; the live allocation keeps its size");
        configuration.Saved(); configuration.Initialize(configuration.Persisted());
        Require(configuration.Startup().AllocationQuality() == kNativeQuality && !configuration.NeedsRestart(),
            "native AA allocates after restart");
        configuration.Completed(true);
        configuration.SetNvidiaServicesReady(true);
        // Live switch from XeSS/FSR Native to DLSS must not allocate DLAA under a DLSS mode.
        configuration.Request({0, 4, 11, true, true});
        Require(configuration.NeedsRestart() && !configuration.NeedsLiveChange() &&
            configuration.LiveCandidate().mode == mode && configuration.LiveCandidate().quality == kNativeQuality,
            "switching from XeSS/FSR native AA to DLSS waits for restart instead of adopting quality 5");
        // Live switch between vendor-neutral native AA modes keeps the native allocation.
        const int peer = mode == 4 ? 5 : 4;
        configuration.Request({peer, kNativeQuality, 11, true, true});
        Require(!configuration.NeedsRestart() && configuration.NeedsLiveChange() &&
            configuration.LiveCandidate().mode == peer && configuration.LiveCandidate().quality == kNativeQuality,
            "XeSS and FSR switch live at native AA");
    }
    {
        // DLSS has no native scale: it reaches native through DLAA.
        Require(Upscaler::Sanitize({0, kNativeQuality, 11, true, true}).quality == 4, "DLSS clamps native to Ultra Quality");
        Require(Upscaler::Sanitize({3, 2, 11, true, true}).AllocationQuality() == kNativeQuality && RendersNative(3, 0),
            "DLAA allocates native");
        Require(!RendersNative(0, 4) && !RendersNative(4, 4) && !RendersNative(5, 4), "scaled presets are not native");
    }
    constexpr int outputs[][2]{{5120,1440}, {1920,1080}, {2560,1440}, {3840,2160}, {1919,1079}};
    constexpr int expected[][2]{{2560,720}, {2970,835}, {3413,960}, {1707,480}, {3982,1120}, {5120,1440}};
    constexpr NVSDK_NGX_PerfQuality_Value modes[]{
        NVSDK_NGX_PerfQuality_Value_MaxPerf, NVSDK_NGX_PerfQuality_Value_Balanced,
        NVSDK_NGX_PerfQuality_Value_MaxQuality, NVSDK_NGX_PerfQuality_Value_UltraPerformance,
        NVSDK_NGX_PerfQuality_Value_MaxQuality, NVSDK_NGX_PerfQuality_Value_DLAA};

    for (const auto& output : outputs) for (int quality = 0; quality < 6; ++quality) {
        Upscaler::Configuration configuration;
        configuration.Initialize({0,2,11,true,true});
        configuration.Request({quality == 5 ? 3 : 0, quality == 5 ? 2 : quality,11,true,true});
        Require(configuration.LiveCandidate().AllocationQuality() == 2, "scale edits retain the live allocation until restart");
        configuration.Saved();
        const auto saved = configuration.Persisted();
        configuration.Initialize(saved);
        const int allocation = configuration.Startup().AllocationQuality();
        Require(allocation == quality && !configuration.NeedsRestart(), "saved quality survives restart without downgrade");
        int w{}, h{};
        Require(SourceDLSSG::QueryRenderSize(output[0], output[1], allocation, &w, &h), "saved quality allocates successfully");
        Require(w > 0 && h > 0 && w <= output[0] && h <= output[1], "valid bounded render extent");
        if (output[0] == 5120) Require(w == expected[quality][0] && h == expected[quality][1], "original scale dimensions preserved");
        for (auto format : {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R16G16B16A16_FLOAT}) {
            const auto params = DLSS::CreationParameters(w, h, output[0], output[1], format, allocation, true, true);
            Require(params.Feature.InWidth == w && params.Feature.InHeight == h &&
                params.Feature.InTargetWidth == output[0] && params.Feature.InTargetHeight == output[1], "NGX receives the host's published extent");
            Require(params.Feature.InPerfQualityValue == modes[quality], "saved mode selects a supported NGX enum");
            Require(bool(params.InFeatureCreateFlags & NVSDK_NGX_DLSS_Feature_Flags_MVLowRes) == (quality != 5), "DLAA and scaled motion-vector flags preserved");
            Require(bool(params.InFeatureCreateFlags & NVSDK_NGX_DLSS_Feature_Flags_IsHDR) == (format == DXGI_FORMAT_R16G16B16A16_FLOAT), "input format contract preserved");
            Require(!params.InEnableOutputSubrects, "fixed output contract preserved");
        }
    }
    std::puts("PASS: 30 saved-allocation/restart cases and 60 SDR/FP16 creation contracts");
}
