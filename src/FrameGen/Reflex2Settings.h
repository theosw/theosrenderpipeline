#pragma once

#include <algorithm>
#include <cmath>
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
        bool allowThirdPerson{ false };
        bool useMatrixBuffer{ false };
        float strength{ 1.0f };
        float maxWarpDegrees{ 12.0f };
        // Session-only Lab verification offsets (degrees); never persisted to INI.
        float testYawDegrees{ 0.0f };
        float testPitchDegrees{ 0.0f };

        bool operator==(const Settings&) const = default;
    };

    inline Settings SanitizeSettings(Settings s) noexcept
    {
        if (!ValidBackendMode(static_cast<int>(s.backend))) { s.backend = BackendMode::Auto; }
        s.strength = std::clamp(std::isfinite(s.strength) ? s.strength : 1.0f, 0.0f, 2.5f);
        s.maxWarpDegrees = std::clamp(std::isfinite(s.maxWarpDegrees) ? s.maxWarpDegrees : 12.0f, 0.5f, 25.0f);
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
        s.allowThirdPerson = ini.GetBoolValue(section, "AllowThirdPerson", false);
        s.useMatrixBuffer = ini.GetBoolValue(section, "UseMatrixBuffer", false);
        s.strength = static_cast<float>(ini.GetDoubleValue(section, "Strength", 1.0));
        s.maxWarpDegrees = static_cast<float>(ini.GetDoubleValue(section, "MaxWarpDegrees", 12.0));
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
        ini.SetBoolValue(section, "AllowThirdPerson", value.allowThirdPerson);
        ini.SetBoolValue(section, "UseMatrixBuffer", value.useMatrixBuffer);
        ini.SetDoubleValue(section, "Strength", value.strength);
        ini.SetDoubleValue(section, "MaxWarpDegrees", value.maxWarpDegrees);
    }
}
