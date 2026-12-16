#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>

namespace TheosRenderPipeline::Reflex2
{
    enum class BackendMode : int
    {
        Auto = 0,
        NvidiaLatewarp = 1,
        BuiltinShader = 2,
    };

    constexpr bool ValidBackendMode(int value) noexcept
    {
        return value >= 0 && value <= 2;
    }

    constexpr const char* BackendModeName(BackendMode mode) noexcept
    {
        switch (mode) {
        case BackendMode::Auto: return "Auto (NVIDIA if present, else Built-in)";
        case BackendMode::NvidiaLatewarp: return "NVIDIA nvngx_latewarp.dll";
        case BackendMode::BuiltinShader: return "Built-in D3D12 shader";
        default: return "Auto";
        }
    }

    struct Settings
    {
        bool enabled{ false };
        BackendMode backend{ BackendMode::Auto };
        std::string runtimePath;
        bool allowWithFrameGen{ true };
        bool allowThirdPerson{ false };
        bool useMatrixBuffer{ false };
        bool edgeBlend{ false };
        bool fillEdgesAndHoles{ true };
        // Holds burst-submitted RTX 50 HFM frames (k >= 1) behind a GPU fence until just
        // before their scheduled scanout, updating Latewarp.MatrixBuffer + finish shader
        // matrices with fresh 1000 Hz mouse input right before GPU execution.
        bool jitHfmWarp{ true };
        int inputDelayMs{ 0 };
        // Maximum mouse lead time taken back per frame (ms; 0 = unlimited).
        int maxLeadMs{ 0 };
        int thirdPersonLeadMs{ 20 };
        float strength{ 1.0f };
        float maxWarpDegrees{ 12.0f };
        // Per-flip warp cap under frame generation. 8 deg leaves room for normal
        // 30-60 FPS turns (~3-6 deg/frame) without plateauing while bounding extreme flicks.
        float fgMaxWarpDegrees{ 8.0f };
        // Depth-based 1st-person no-warp mask distance in Skyrim world units (~1.43 cm/unit;
        // 85 units ~ 1.2 m covers arms, swords, wands, and staves). 0 disables the mask.
        float noWarpDistance{ 85.0f };
        // Dilation margin around the held weapon / 3rd-person player mask in render pixels
        // (default 3 px covers DLSS upscale anti-aliasing edges and thin alpha hair/enchants).
        int maskMarginPx{ 3 };
        // Session-only verification controls; never persisted to INI.
        bool debugView{ false };
        float testYawDegrees{ 0.0f };
        float testPitchDegrees{ 0.0f };

        bool operator==(const Settings&) const = default;
    };

    inline Settings SanitizeSettings(Settings s) noexcept
    {
        if (!ValidBackendMode(static_cast<int>(s.backend))) { s.backend = BackendMode::Auto; }
        s.inputDelayMs = std::clamp(s.inputDelayMs, 0, 40);
        s.maxLeadMs = std::clamp(s.maxLeadMs, 0, 200);
        s.thirdPersonLeadMs = std::clamp(s.thirdPersonLeadMs, 0, 200);
        s.strength = std::clamp(std::isfinite(s.strength) ? s.strength : 1.0f, 0.0f, 2.5f);
        s.maxWarpDegrees = std::clamp(std::isfinite(s.maxWarpDegrees) ? s.maxWarpDegrees : 12.0f, 0.5f, 25.0f);
        s.fgMaxWarpDegrees = std::clamp(std::isfinite(s.fgMaxWarpDegrees) ? s.fgMaxWarpDegrees : 8.0f, 0.5f, 25.0f);
        s.noWarpDistance = std::clamp(std::isfinite(s.noWarpDistance) ? s.noWarpDistance : 85.0f, 0.0f, 250.0f);
        s.maskMarginPx = std::clamp(s.maskMarginPx, 0, 8);
        s.testYawDegrees = std::clamp(std::isfinite(s.testYawDegrees) ? s.testYawDegrees : 0.0f, -15.0f, 15.0f);
        s.testPitchDegrees = std::clamp(std::isfinite(s.testPitchDegrees) ? s.testPitchDegrees : 0.0f, -15.0f, 15.0f);
        return s;
    }

    template <class Ini>
    Settings LoadSettings(const Ini& ini)
    {
        constexpr auto section = "Reflex2";
        Settings s;
        s.enabled = ini.GetBoolValue(section, "Enabled", false);
        s.backend = static_cast<BackendMode>(ini.GetLongValue(section, "Backend", 0));
        if (const char* path = ini.GetValue(section, "RuntimePath", nullptr); path && *path) {
            s.runtimePath = path;
        }
        s.allowWithFrameGen = ini.GetBoolValue(section, "AllowWithFrameGen", true);
        s.allowThirdPerson = ini.GetBoolValue(section, "AllowThirdPerson", false);
        s.useMatrixBuffer = ini.GetBoolValue(section, "UseMatrixBuffer", false);
        s.edgeBlend = ini.GetBoolValue(section, "EdgeBlend", false);
        s.fillEdgesAndHoles = ini.GetBoolValue(section, "FillEdgesAndHoles", true);
        s.jitHfmWarp = ini.GetBoolValue(section, "JitHfmWarp", true);
        s.inputDelayMs = static_cast<int>(ini.GetLongValue(section, "InputDelayMs", 0));
        s.maxLeadMs = static_cast<int>(ini.GetLongValue(section, "MaxLeadMs", 0));
        s.thirdPersonLeadMs = static_cast<int>(ini.GetLongValue(section, "ThirdPersonLeadMs", 20));
        s.strength = static_cast<float>(ini.GetDoubleValue(section, "Strength", 1.0));
        s.maxWarpDegrees = static_cast<float>(ini.GetDoubleValue(section, "MaxWarpDegrees", 12.0));
        s.fgMaxWarpDegrees = static_cast<float>(ini.GetDoubleValue(section, "FGMaxWarpDegrees", 8.0));
        s.noWarpDistance = static_cast<float>(ini.GetDoubleValue(section, "NoWarpDistance", 85.0));
        s.maskMarginPx = static_cast<int>(ini.GetLongValue(section, "MaskMarginPx", 3));
        return SanitizeSettings(std::move(s));
    }

    template <class Ini>
    void StoreSettings(Ini& ini, Settings value)
    {
        value = SanitizeSettings(std::move(value));
        constexpr auto section = "Reflex2";
        ini.SetBoolValue(section, "Enabled", value.enabled);
        ini.SetLongValue(section, "Backend", static_cast<long>(value.backend));
        if (!value.runtimePath.empty()) {
            ini.SetValue(section, "RuntimePath", value.runtimePath.c_str());
        } else {
            ini.Delete(section, "RuntimePath");
        }
        ini.SetBoolValue(section, "AllowWithFrameGen", value.allowWithFrameGen);
        ini.SetBoolValue(section, "AllowThirdPerson", value.allowThirdPerson);
        ini.SetBoolValue(section, "UseMatrixBuffer", value.useMatrixBuffer);
        ini.SetBoolValue(section, "EdgeBlend", value.edgeBlend);
        ini.SetBoolValue(section, "FillEdgesAndHoles", value.fillEdgesAndHoles);
        ini.SetBoolValue(section, "JitHfmWarp", value.jitHfmWarp);
        ini.SetLongValue(section, "InputDelayMs", value.inputDelayMs);
        ini.SetLongValue(section, "MaxLeadMs", value.maxLeadMs);
        ini.SetLongValue(section, "ThirdPersonLeadMs", value.thirdPersonLeadMs);
        ini.SetDoubleValue(section, "Strength", value.strength);
        ini.SetDoubleValue(section, "MaxWarpDegrees", value.maxWarpDegrees);
        ini.SetDoubleValue(section, "FGMaxWarpDegrees", value.fgMaxWarpDegrees);
        ini.SetDoubleValue(section, "NoWarpDistance", value.noWarpDistance);
        ini.SetLongValue(section, "MaskMarginPx", value.maskMarginPx);
    }

    // UI-friendly telemetry snapshot (zero D3D12/NGX headers so OverlayPreview can include it).
    struct TelemetrySnapshot
    {
        bool enabled{};
        bool activeLastFrame{};
        bool nvidiaRuntimeFound{};
        bool nvidiaRuntimeReady{};
        bool rawInputActive{};
        bool calibratedX{};
        bool calibratedY{};
        BackendMode requestedBackend{ BackendMode::Auto };
        BackendMode activeBackend{ BackendMode::BuiltinShader };
        std::string runtimeSummary;
        std::string status{ "Off" };
        std::uint64_t warpedFrames{};
        std::uint64_t fgWarpedFrames{};
        std::uint64_t fgSkippedFrames{};
        std::uint64_t skippedFrames{};
        std::uint64_t rawPackets{};
        std::uint64_t gamePolls{};
        float lastYawDegrees{};
        float lastPitchDegrees{};
        std::int64_t lastLateRawX{};
        std::int64_t lastLateRawY{};
        float degPerCountX{};
        float degPerCountY{};
        float r2X{};
        float r2Y{};
        std::uint32_t lagX{};
        std::uint32_t lagY{};
        std::uint32_t samplesX{};
        std::uint32_t samplesY{};
    };
}
