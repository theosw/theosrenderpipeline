#include "FrameGen/Reflex2CameraPredictor.h"
#include "FrameGen/Reflex2LatewarpPass.h"
#include "FrameGen/Reflex2PresentHook.h"
#include "FrameGen/Reflex2RuntimeProbe.h"
#include "FrameGen/Reflex2Settings.h"
#include "FrameGen/ResearchNgxParameters.h"

#include <SimpleIni.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>

using namespace TheosRenderPipeline::Reflex2;
using Microsoft::WRL::ComPtr;

namespace TheosRenderPipeline::Reflex2
{
    // Exercise the production cleanup and finish shaders without a vendor runtime or a live presenter.
    struct WarpHudTest
    {
        PostFgPresentHook hook;

        HRESULT CleanGenerated(ID3D12Device* device, ID3D12GraphicsCommandList* list,
            ID3D12Resource* generated, WarpInputs& inputs)
        {
            const auto desc = generated->GetDesc();
            const auto width = static_cast<UINT>(desc.Width);
            HRESULT hr = hook.EnsureBackbufferTargets(device, width, desc.Height, desc.Format);
            if (FAILED(hr)) { return hr; }
            hr = hook.RecordCleanHudless(device, list, 0, generated, inputs.ui, inputs.uiReference, true, width, desc.Height);
            if (SUCCEEDED(hr)) { inputs.hudless = hook.cleanHudless_.Get(); }
            return hr;
        }

        static HRESULT Finish(LatewarpPass& pass, ID3D12Device* device, ID3D12GraphicsCommandList* list,
            const WarpInputs& inputs, ID3D12Resource* warped)
        {
            return pass.RecordFinishNgx(device, list, 0, inputs, nullptr, warped);
        }
    };
}

namespace
{
    int gFailures = 0;

    void Check(bool cond, const char* expr, int line)
    {
        if (!cond) {
            std::fprintf(stderr, "FAIL line %d: %s\n", line, expr);
            ++gFailures;
        }
    }
#define CHECK(expr) Check(static_cast<bool>(expr), #expr, __LINE__)

    sl::Constants MakeTestCamera(bool reversedZ = false, bool rightHandedProj = false)
    {
        using namespace DirectX;
        sl::Constants c{};
        // Skyrim Z-up world: East = +X (right), North = +Y (fwd), Up = +Z (up).
        c.cameraRight = { 1.0f, 0.0f, 0.0f };
        c.cameraFwd = { 0.0f, 1.0f, 0.0f };
        c.cameraUp = { 0.0f, 0.0f, 1.0f };
        c.cameraPos = { 100.0f, -250.0f, 42.0f };
        c.cameraNear = 0.1f;
        c.cameraFar = 1000.0f;
        c.cameraFOV = 60.0f * kDegToRad;
        c.cameraAspectRatio = 1.0f;
        c.depthInverted = reversedZ ? sl::eTrue : sl::eFalse;

        const float nearZ = reversedZ ? c.cameraFar : c.cameraNear;
        const float farZ = reversedZ ? c.cameraNear : c.cameraFar;
        const XMMATRIX proj = rightHandedProj
            ? XMMatrixPerspectiveFovRH(c.cameraFOV, c.cameraAspectRatio, nearZ, farZ)
            : XMMatrixPerspectiveFovLH(c.cameraFOV, c.cameraAspectRatio, nearZ, farZ);
        XMFLOAT4X4 p{};
        XMStoreFloat4x4(&p, proj);
        std::memcpy(&c.cameraViewToClip, &p, sizeof(p));
        return c;
    }

    // Writes a tiny valid PE32+ DLL image containing the four required NGX Latewarp export names.
    bool WriteSyntheticPeDll(const std::filesystem::path& path, const std::vector<const char*>& exports)
    {
        std::vector<std::uint8_t> image(0x2000, 0);
        auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(image.data());
        dos->e_magic = IMAGE_DOS_SIGNATURE;
        dos->e_lfanew = 0x80;

        auto* peSig = reinterpret_cast<DWORD*>(image.data() + 0x80);
        *peSig = IMAGE_NT_SIGNATURE;

        auto* coff = reinterpret_cast<IMAGE_FILE_HEADER*>(image.data() + 0x84);
        coff->Machine = IMAGE_FILE_MACHINE_AMD64;
        coff->NumberOfSections = 1;
        coff->SizeOfOptionalHeader = sizeof(IMAGE_OPTIONAL_HEADER64);
        coff->Characteristics = IMAGE_FILE_DLL;

        auto* opt = reinterpret_cast<IMAGE_OPTIONAL_HEADER64*>(image.data() + 0x84 + sizeof(IMAGE_FILE_HEADER));
        opt->Magic = IMAGE_NT_OPTIONAL_HDR64_MAGIC;
        opt->NumberOfRvaAndSizes = IMAGE_NUMBEROF_DIRECTORY_ENTRIES;
        opt->DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT].VirtualAddress = 0x1000;
        opt->DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT].Size = 0x400;

        auto* sec = reinterpret_cast<IMAGE_SECTION_HEADER*>(
            image.data() + 0x84 + sizeof(IMAGE_FILE_HEADER) + sizeof(IMAGE_OPTIONAL_HEADER64));
        std::memcpy(sec->Name, ".edata", 6);
        sec->Misc.VirtualSize = 0x1000;
        sec->VirtualAddress = 0x1000;
        sec->SizeOfRawData = 0x1000;
        sec->PointerToRawData = 0x1000;

        auto* expDir = reinterpret_cast<IMAGE_EXPORT_DIRECTORY*>(image.data() + 0x1000);
        expDir->NumberOfNames = static_cast<DWORD>(exports.size());
        expDir->AddressOfNames = 0x1040;

        auto* nameRvas = reinterpret_cast<DWORD*>(image.data() + 0x1040);
        std::size_t strCursor = 0x1100;
        for (std::size_t i = 0; i < exports.size(); ++i) {
            const std::size_t len = std::strlen(exports[i]) + 1;
            nameRvas[i] = static_cast<DWORD>(strCursor);
            std::memcpy(image.data() + strCursor, exports[i], len);
            strCursor += len;
        }

        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        if (!out) { return false; }
        out.write(reinterpret_cast<const char*>(image.data()), static_cast<std::streamsize>(image.size()));
        return static_cast<bool>(out);
    }

    void TestSettingsRoundTrip()
    {
        CSimpleIniA ini;
        ini.SetUnicode();
        const Settings defaults = LoadSettings(ini);
        CHECK(!defaults.enabled);
        CHECK(defaults.backend == BackendMode::BuiltinShader);
        CHECK(defaults.runtimePath.empty());
        CHECK(defaults.allowWithFrameGen);
        ini.SetBoolValue("Reflex2", "Enabled", true);
        CHECK(LoadSettings(ini).backend == BackendMode::BuiltinShader);
        ini.SetLongValue("Reflex2", "Backend", 0); // Preserve explicit legacy Auto.
        CHECK(LoadSettings(ini).backend == BackendMode::Auto);
        Settings builtin{};
        builtin.enabled = true;
        StoreSettings(ini, builtin);
        CHECK(LoadSettings(ini) == builtin);
        CHECK(defaults.maxLeadMs == 20);
        CHECK(defaults.thirdPersonLeadMs == 10);
        CHECK(std::abs(defaults.noWarpDistance - 85.0f) < 1e-4f);

        Settings orig{};
        orig.enabled = true;
        orig.backend = BackendMode::NvidiaLatewarp;
        orig.runtimePath = "TheosRenderPipeline/Reflex2/nvngx_latewarp.dll";
        orig.allowWithFrameGen = false;
        orig.allowThirdPerson = true;
        orig.useMatrixBuffer = true;
        orig.edgeBlend = true;
        orig.fillEdgesAndHoles = false;
        orig.inputDelayMs = 12;
        orig.maxLeadMs = 28;
        orig.thirdPersonLeadMs = 11;
        orig.strength = 1.25f;
        orig.maxWarpDegrees = 15.0f;
        orig.fgMaxWarpDegrees = 9.5f;
        orig.noWarpDistance = 72.5f;
        orig.maskMarginPx = 5;
        orig.debugView = true;        // Session-only; must not persist.
        orig.testYawDegrees = 4.5f;   // Session-only; must not persist.
        orig.testPitchDegrees = -2.0f;

        StoreSettings(ini, orig);
        const Settings loaded = LoadSettings(ini);
        CHECK(loaded.enabled == true);
        CHECK(loaded.backend == BackendMode::NvidiaLatewarp);
        CHECK(loaded.runtimePath == orig.runtimePath);
        CHECK(loaded.allowWithFrameGen == false);
        CHECK(loaded.allowThirdPerson == true);
        CHECK(loaded.useMatrixBuffer == true);
        CHECK(loaded.edgeBlend == true);
        CHECK(loaded.fillEdgesAndHoles == false);
        CHECK(loaded.inputDelayMs == 12);
        CHECK(loaded.maxLeadMs == 28);
        CHECK(loaded.thirdPersonLeadMs == 11);
        CHECK(std::abs(loaded.strength - 1.25f) < 1e-4f);
        CHECK(std::abs(loaded.maxWarpDegrees - 15.0f) < 1e-4f);
        CHECK(std::abs(loaded.fgMaxWarpDegrees - 9.5f) < 1e-4f);
        CHECK(std::abs(loaded.noWarpDistance - 72.5f) < 1e-4f);
        CHECK(loaded.maskMarginPx == 5);
        CHECK(loaded.debugView == false);
        CHECK(loaded.testYawDegrees == 0.0f);
        CHECK(loaded.testPitchDegrees == 0.0f);

        Settings bad{};
        bad.backend = static_cast<BackendMode>(99);
        bad.inputDelayMs = 999;
        bad.maxLeadMs = 999;
        bad.thirdPersonLeadMs = -5;
        bad.strength = -5.0f;
        bad.maxWarpDegrees = 100.0f;
        bad.fgMaxWarpDegrees = 50.0f;
        bad.noWarpDistance = -10.0f;
        bad.maskMarginPx = 99;
        const Settings clean = SanitizeSettings(bad);
        CHECK(clean.backend == BackendMode::BuiltinShader);
        CHECK(clean.inputDelayMs == 40);
        CHECK(clean.maxLeadMs == 200);
        CHECK(clean.thirdPersonLeadMs == 0);
        CHECK(clean.strength == 0.0f);
        CHECK(clean.maxWarpDegrees == 25.0f);
        CHECK(clean.fgMaxWarpDegrees == 25.0f);
        CHECK(clean.noWarpDistance == 0.0f);
        CHECK(clean.maskMarginPx == 8);
    }

    void TestRuntimeProbe()
    {
        const auto tmp = std::filesystem::temp_directory_path() / ("trp_reflex2_probe_test_" + std::to_string(::GetCurrentProcessId()));
        std::error_code ec;
        std::filesystem::remove_all(tmp, ec);
        std::filesystem::create_directories(tmp / "TheosRenderPipeline" / "Reflex2", ec);

        // A DLL outside the plugin directories must only be considered by explicit opt-in.
        const auto external = tmp / "other-game";
        std::filesystem::create_directories(external, ec);
        const auto externalDll = external / "nvngx_latewarp.dll";
        std::ofstream(externalDll) << "not a PE image";
        CHECK(FindCandidateRuntime(external, tmp) == externalDll);
        CHECK(FindCandidateRuntime(externalDll, tmp) == externalDll);
        CHECK(FindCandidateRuntime("other-game", tmp) == externalDll);
        CHECK(FindCandidateRuntime({}, tmp).empty());
        const auto missing = ProbeRuntime({}, tmp);
        CHECK(!missing.Available());

        // Non-PE junk file.
        const auto dllPath = tmp / "TheosRenderPipeline" / "Reflex2" / "nvngx_latewarp.dll";
        {
            std::ofstream f(dllPath, std::ios::binary);
            f << "not a PE image";
        }
        const auto invalid = ProbeRuntime({}, tmp);
        CHECK(!invalid.Available());

        // PE missing one export.
        CHECK(WriteSyntheticPeDll(dllPath, {
            "NVSDK_NGX_D3D12_Init_Ext",
            "NVSDK_NGX_D3D12_CreateFeature",
            "NVSDK_NGX_D3D12_EvaluateFeature",
        }));
        const auto incomplete = ProbeRuntime({}, tmp);
        CHECK(!incomplete.Available());

        // Valid PE with all four required NGX Latewarp exports.
        CHECK(WriteSyntheticPeDll(dllPath, {
            "NVSDK_NGX_D3D12_Init_Ext",
            "NVSDK_NGX_D3D12_CreateFeature",
            "NVSDK_NGX_D3D12_EvaluateFeature",
            "NVSDK_NGX_D3D12_GetFeatureRequirements",
        }));
        const auto valid = ProbeRuntime({}, tmp);
        CHECK(valid.Available());
        CHECK(valid.build == RuntimeBuild::Custom);
        CHECK(valid.sha256.size() == 64);
        CHECK(valid.path == dllPath);
        CHECK(!ProbeRuntime(external, tmp).Available()); // An explicit path overrides local defaults.
        const auto trpRoot = tmp / "TheosRenderPipeline";
        const auto streamline = trpRoot / "NVIDIA" / "Streamline";
        std::filesystem::create_directories(streamline, ec);
        // A later NGX init cannot add a search directory. Off and TRP must
        // leave Streamline untouched, but the UI can offer NVIDIA on restart.
        Settings settings;
        settings.backend = BackendMode::NvidiaLatewarp;
        const auto off = StreamlineDiscovery::Prepare(settings, tmp, streamline);
        CHECK(off.extraDirectory.empty());
        auto pending = valid;
        off.Check(pending, streamline);
        CHECK(pending.Available() && pending.restartRequired && !pending.CanInitialize());
        settings.enabled = true;
        settings.backend = BackendMode::BuiltinShader;
        CHECK(StreamlineDiscovery::Prepare(settings, tmp, streamline).extraDirectory.empty());
        settings.backend = BackendMode::Auto;
        CHECK(StreamlineDiscovery::Prepare(settings, tmp, streamline).extraDirectory == dllPath.parent_path());
        settings.backend = BackendMode::NvidiaLatewarp;
        const auto nvidia = StreamlineDiscovery::Prepare(settings, tmp, streamline);
        CHECK(nvidia.extraDirectory == dllPath.parent_path());
        nvidia.Check(pending, streamline);
        CHECK(pending.CanInitialize() && !pending.restartRequired);
        auto standalone = valid;
        StreamlineDiscovery{}.Check(standalone, streamline);
        CHECK(standalone.CanInitialize());

        for (const auto* name : { "sl.common.DLL", "nvngx_dlssg.dll", "other.dll" }) {
            const auto sibling = dllPath.parent_path() / name;
            std::ofstream(sibling) << "foreign plugin";
            CHECK(StreamlineDiscovery::Prepare(settings, tmp, streamline).extraDirectory.empty());
            auto unsafe = valid;
            nvidia.Check(unsafe, streamline);
            CHECK(!unsafe.Available() && !unsafe.restartRequired);
            std::filesystem::remove(sibling, ec);
        }
        settings.runtimePath = "other-game";
        CHECK(StreamlineDiscovery::Prepare(settings, tmp, streamline).extraDirectory.empty());
        std::filesystem::copy_file(dllPath, externalDll, std::filesystem::copy_options::overwrite_existing, ec);
        CHECK(StreamlineDiscovery::Prepare(settings, tmp, streamline).extraDirectory == external);
        auto changed = ProbeRuntime(external, tmp, streamline);
        nvidia.Check(changed, streamline);
        CHECK(changed.restartRequired);
        settings.runtimePath.clear();
        const auto rootDll = trpRoot / "nvngx_latewarp.dll";
        const auto streamlineDll = streamline / "nvngx_latewarp.dll";
        std::filesystem::copy_file(dllPath, rootDll, ec);
        std::filesystem::copy_file(dllPath, streamlineDll, ec);
        CHECK(ProbeRuntime({}, tmp, streamline).path == dllPath);
        std::filesystem::remove(dllPath, ec);
        CHECK(ProbeRuntime({}, tmp, streamline).path == rootDll);
        std::filesystem::remove(rootDll, ec);
        CHECK(ProbeRuntime({}, tmp, streamline).path == streamlineDll);
        std::ofstream(streamline / "sl.common.dll") << "admitted presenter";
        const auto shared = StreamlineDiscovery::Prepare(settings, tmp, streamline);
        CHECK(shared.extraDirectory.empty());
        auto colocated = ProbeRuntime({}, tmp, streamline);
        shared.Check(colocated, streamline);
        CHECK(colocated.CanInitialize());
        CHECK(ProbeRuntime({}, tmp).path.empty());

        std::filesystem::remove_all(tmp, ec);
    }

    void TestCameraMath()
    {
        using namespace DirectX;
        for (bool reversedZ : { false, true }) {
            for (bool rh : { false, true }) {
                const auto cam = MakeTestCamera(reversedZ, rh);
                const auto rendered = ReconstructCameraRelativeMatrices(cam);
                CHECK(rendered.valid);
                CHECK(rendered.depthInverted == reversedZ);

                // Identity check at 0 deg.
                const auto zeroTarget = BuildRotatedCamera(cam, 0.0f, 0.0f);
                CHECK(zeroTarget.valid);
                float mats[32]{};
                CHECK(BuildLatewarpMatrixBuffer(mats, zeroTarget.worldToView, zeroTarget.viewToClip,
                    rendered.worldToView, rendered.viewToClip));
                for (int r = 0; r < 4; ++r) {
                    for (int col = 0; col < 4; ++col) {
                        const float expected = (r == col) ? 1.0f : 0.0f;
                        CHECK(std::abs(mats[r * 4 + col] - expected) < 1e-4f);
                        CHECK(std::abs(mats[16 + r * 4 + col] - expected) < 1e-4f);
                    }
                }

                // Turning RIGHT (+5 deg): a world point that was at rendered center (ndc 0,0)
                // must project to target NDC x < 0 (shifted LEFT on screen), and inverse(M) maps
                // target center (0,0) back to rendered NDC x > 0 (looking slightly right in old frame).
                const float yaw = 5.0f * kDegToRad;
                const auto rightTarget = BuildRotatedCamera(cam, yaw, 0.0f);
                CHECK(rightTarget.valid);
                CHECK(BuildLatewarpMatrixBuffer(mats, rightTarget.worldToView, rightTarget.viewToClip,
                    rendered.worldToView, rendered.viewToClip));

                const XMMATRIX m = XMLoadFloat4x4(reinterpret_cast<const XMFLOAT4X4*>(mats));
                const XMMATRIX invM = XMLoadFloat4x4(reinterpret_cast<const XMFLOAT4X4*>(mats + 16));
                XMFLOAT4X4 prod{};
                XMStoreFloat4x4(&prod, m * invM);
                for (int r = 0; r < 4; ++r) {
                    for (int col = 0; col < 4; ++col) {
                        CHECK(std::abs(prod.m[r][col] - (r == col ? 1.0f : 0.0f)) < 1e-4f);
                    }
                }

                // Target center (0, 0, 0.5, 1) * M -> rendered NDC should have x > 0!
                XMFLOAT4 srcClip{};
                XMStoreFloat4(&srcClip, XMVector4Transform(XMVectorSet(0.0f, 0.0f, 0.5f, 1.0f), m));
                const float srcNdcX = srcClip.x / srcClip.w;
                const float expectedNdcX = std::tan(yaw) * rendered.viewToClip._11;
                CHECK(std::abs(srcNdcX - expectedNdcX) < 1e-3f);

                // Pitching UP (+4 deg): target center (0, 0, 0.5, 1) * M -> rendered NDC y > 0!
                const float pitch = 4.0f * kDegToRad;
                const auto upTarget = BuildRotatedCamera(cam, 0.0f, pitch);
                CHECK(upTarget.valid);
                CHECK(BuildLatewarpMatrixBuffer(mats, upTarget.worldToView, upTarget.viewToClip,
                    rendered.worldToView, rendered.viewToClip));
                const XMMATRIX mUp = XMLoadFloat4x4(reinterpret_cast<const XMFLOAT4X4*>(mats));
                XMStoreFloat4(&srcClip, XMVector4Transform(XMVectorSet(0.0f, 0.0f, 0.5f, 1.0f), mUp));
                const float srcNdcY = srcClip.y / srcClip.w;
                const float expectedNdcY = std::tan(pitch) * rendered.viewToClip._22;
                CHECK(std::abs(srcNdcY - expectedNdcY) < 1e-3f);

                // MeasureCameraRotation recovers yaw & pitch from rotated camera constants.
                sl::Constants rotatedC = cam;
                const float dir = rendered.viewToClip._34 > 0.0f ? 1.0f : -1.0f;
                const auto combo = BuildRotatedCamera(cam, 3.0f * kDegToRad, -2.0f * kDegToRad);
                rotatedC.cameraRight = { combo.worldToView._11, combo.worldToView._21, combo.worldToView._31 };
                rotatedC.cameraUp = { combo.worldToView._12, combo.worldToView._22, combo.worldToView._32 };
                rotatedC.cameraFwd = { dir * combo.worldToView._13, dir * combo.worldToView._23, dir * combo.worldToView._33 };
                float measYaw{}, measPitch{};
                CHECK(MeasureCameraRotation(cam, rotatedC, measYaw, measPitch));
                CHECK(std::abs(measYaw - 3.0f * kDegToRad) < 1e-3f);
                CHECK(std::abs(measPitch - (-2.0f * kDegToRad)) < 1e-3f);

                // InterpolateCameraConstants halfway between cam and rotatedC recovers half the angle.
                const auto midC = InterpolateCameraConstants(cam, rotatedC, 0.5f);
                float midYaw{}, midPitch{};
                CHECK(MeasureCameraRotation(cam, midC, midYaw, midPitch));
                CHECK(std::abs(midYaw - 1.5f * kDegToRad) < 1e-3f);
                CHECK(std::abs(midPitch - (-1.0f * kDegToRad)) < 1e-3f);

                // Pitched camera (looking up 35 deg and steep 75 deg): BuildRotatedCamera and
                // MeasureCameraRotation must agree on exact world-Z yaw with zero cos(pitch) distortion.
                for (float pitchDeg : { 35.0f, 75.0f }) {
                    const auto pitchedMat = BuildRotatedCamera(cam, 0.0f, pitchDeg * kDegToRad);
                    sl::Constants pitchedC = cam;
                    pitchedC.cameraRight = { pitchedMat.worldToView._11, pitchedMat.worldToView._21, pitchedMat.worldToView._31 };
                    pitchedC.cameraUp = { pitchedMat.worldToView._12, pitchedMat.worldToView._22, pitchedMat.worldToView._32 };
                    pitchedC.cameraFwd = { dir * pitchedMat.worldToView._13, dir * pitchedMat.worldToView._23, dir * pitchedMat.worldToView._33 };
                    const auto pitchedYawMat = BuildRotatedCamera(pitchedC, 4.0f * kDegToRad, 0.0f);
                    sl::Constants pitchedYawC = pitchedC;
                    pitchedYawC.cameraRight = { pitchedYawMat.worldToView._11, pitchedYawMat.worldToView._21, pitchedYawMat.worldToView._31 };
                    pitchedYawC.cameraUp = { pitchedYawMat.worldToView._12, pitchedYawMat.worldToView._22, pitchedYawMat.worldToView._32 };
                    pitchedYawC.cameraFwd = { dir * pitchedYawMat.worldToView._13, dir * pitchedYawMat.worldToView._23, dir * pitchedYawMat.worldToView._33 };
                    float pitchedMeasYaw{}, pitchedMeasPitch{};
                    CHECK(MeasureCameraRotation(pitchedC, pitchedYawC, pitchedMeasYaw, pitchedMeasPitch));
                    CHECK(std::abs(pitchedMeasYaw - 4.0f * kDegToRad) < 2e-3f);
                    CHECK(std::abs(pitchedMeasPitch) < 2e-3f);
                }
            }
        }
    }

    void TestSensitivityCalibration()
    {
        SensitivityCalibrator cal;
        // Must NOT predict before OLS confidence gate (R^2 >= 0.70, >= 12 pairs) locks.
        float yaw{}, pitch{};
        CHECK(!cal.Predict(10.0, -10.0, 1.0f, 12.0f, yaw, pitch));
        CHECK(yaw == 0.0f && pitch == 0.0f);

        // Uncorrelated noise must fail the R^2 gate and stay uncalibrated.
        for (int i = 0; i < 30; ++i) {
            const std::int64_t dx = (i % 2 == 0 ? 15 : -15);
            const std::int64_t dy = (i % 3 == 0 ? 12 : -12);
            const float randYaw = ((i * 7) % 5 - 2) * 0.01f;
            const float randPitch = ((i * 11) % 5 - 2) * 0.01f;
            cal.Observe(dx, dy, randYaw, randPitch);
        }
        CHECK(!cal.State().calibratedX);
        CHECK(!cal.State().calibratedY);
        CHECK(!cal.Predict(25.0, -25.0, 1.0f, 12.0f, yaw, pitch));

        // Lag-0 clean linear sequence locks cleanly with exact slope and R^2 > 0.99.
        cal.Reset();
        const float trueRadX = 0.0022f;
        const float trueRadY = -0.0019f; // Normal (non-inverted) mouse: +dy looks down (-pitch).
        for (int i = 0; i < 20; ++i) {
            const std::int64_t dx = (i % 2 == 0 ? 1 : -1) * (12 + i * 2);
            const std::int64_t dy = (i % 3 == 0 ? 1 : -1) * (10 + i);
            cal.Observe(dx, dy, static_cast<float>(dx) * trueRadX, static_cast<float>(dy) * trueRadY);
        }
        const auto s0 = cal.State();
        CHECK(s0.calibratedX && s0.calibratedY);
        CHECK(s0.lagX == 0 && s0.lagY == 0);
        CHECK(s0.r2X > 0.99f && s0.r2Y > 0.99f);
        CHECK(std::abs(s0.radPerCountX - trueRadX) < 1e-4f);
        CHECK(std::abs(s0.radPerCountY - trueRadY) < 1e-4f);

        CHECK(cal.Predict(50.0, -40.0, 1.0f, 12.0f, yaw, pitch));
        CHECK(std::abs(yaw - 50.0f * trueRadX) < 5e-3f);
        CHECK(std::abs(pitch - (-40.0f * trueRadY)) < 5e-3f);

        // Verify radial vector angle clamping (hypot(yaw, pitch) <= maxWarpDegrees).
        CHECK(cal.Predict(50000.0, -50000.0, 1.0f, 10.0f, yaw, pitch));
        CHECK(std::abs(std::hypot(yaw, pitch) - 10.0f * kDegToRad) < 1e-4f);

        // Lag-1 delayed sequence (camera rotation reflects previous frame's mouse delta):
        // calibrator must automatically detect lag == 1 with R^2 > 0.99 and exact slope!
        cal.Reset();
        std::int64_t prevDx = 0;
        std::int64_t prevDy = 0;
        for (int i = 0; i < 25; ++i) {
            const std::int64_t dx = static_cast<std::int64_t>(std::lround(30.0 * std::sin(i * 0.7)));
            const std::int64_t dy = static_cast<std::int64_t>(std::lround(24.0 * std::cos(i * 0.5)));
            cal.Observe(dx, dy, static_cast<float>(prevDx) * trueRadX, static_cast<float>(prevDy) * trueRadY);
            prevDx = dx;
            prevDy = dy;
        }
        const auto s1 = cal.State();
        CHECK(s1.calibratedX && s1.calibratedY);
        CHECK(s1.lagX == 1 && s1.lagY == 1);
        CHECK(s1.r2X > 0.99f && s1.r2Y > 0.99f);
        CHECK(std::abs(s1.radPerCountX - trueRadX) < 1e-4f);
        CHECK(std::abs(s1.radPerCountY - trueRadY) < 1e-4f);

        // Sensitivity change across rolling window (e.g. DPI button toggle) must reacquire cleanly.
        const float newRadX = 0.0044f;
        const float newRadY = 0.0038f; // Inverted Y too.
        cal.BreakContinuity();
        for (std::size_t i = 0; i < SensitivityCalibrator::kHistory; ++i) {
            const std::int64_t dx = (i % 2 == 0 ? 1 : -1) * (15 + static_cast<std::int64_t>(i % 13) * 2);
            const std::int64_t dy = (i % 3 == 0 ? 1 : -1) * (12 + static_cast<std::int64_t>(i % 11) * 2);
            cal.Observe(dx, dy, static_cast<float>(dx) * newRadX, static_cast<float>(dy) * newRadY);
        }
        const auto sNew = cal.State();
        CHECK(sNew.calibratedX && sNew.calibratedY);
        CHECK(sNew.lagX == 0 && sNew.lagY == 0);
        CHECK(std::abs(sNew.radPerCountX - newRadX) < 1e-4f);
        CHECK(std::abs(sNew.radPerCountY - newRadY) < 1e-4f);

        // Heavy noise (R^2 < 0.80) must fall back to the locked high-confidence slope,
        // while ClearLock() (e.g. on 1P <-> 3P camera switch) clears the lock cleanly.
        cal.BreakContinuity();
        for (std::size_t i = 0; i < SensitivityCalibrator::kHistory; ++i) {
            const std::int64_t dx = (i % 2 == 0 ? 1 : -1) * 20;
            const std::int64_t dy = (i % 3 == 0 ? 1 : -1) * 18;
            const float noisyYaw = static_cast<float>(dx) * (newRadX * 0.5f) + ((i % 5) - 2) * 0.14f;
            const float noisyPitch = static_cast<float>(dy) * (newRadY * 0.5f) + ((i % 7) - 3) * 0.14f;
            cal.Observe(dx, dy, noisyYaw, noisyPitch);
        }
        const auto sLocked = cal.State();
        CHECK(sLocked.calibratedX && sLocked.calibratedY);
        CHECK(std::abs(sLocked.radPerCountX - newRadX) < 1e-4f);
        CHECK(std::abs(sLocked.radPerCountY - newRadY) < 1e-4f);
        cal.ClearLock();
        cal.Observe(20, 18, 0.0f, 0.0f);
        CHECK(!cal.State().calibratedX);
    }

    void TestMouseOnlyFgFormula()
    {
        // Constant turn rate: 40 counts/frame between prevPolled=100 and curPolled=140.
        // At 4x FG with uniform display spacing and 1-frame render latency:
        //   phase=0.25 -> totalX=150 -> base=110 -> lateX=40
        //   phase=0.50 -> totalX=160 -> base=120 -> lateX=40
        //   phase=0.75 -> totalX=170 -> base=130 -> lateX=40
        //   phase=1.00 -> totalX=180 -> base=140 -> lateX=40
        // Next batch (prevPolled=140, curPolled=180):
        //   phase=0.25 -> totalX=190 -> base=150 -> lateX=40  (ZERO sawtooth jump across batch!)
        double lateX{}, lateY{};
        for (int k = 1; k <= 4; ++k) {
            const float phase = static_cast<float>(k) / 4.0f;
            const std::int64_t totalX = 140 + k * 10;
            ComputeMouseOnlyFgDelta(totalX, 0, 100, 0, true, 140, 0, phase, lateX, lateY);
            CHECK(std::abs(lateX - 40.0) < 1e-6);
            CHECK(std::abs(lateY) < 1e-6);
        }
        ComputeMouseOnlyFgDelta(190, 0, 140, 0, true, 180, 0, 0.25f, lateX, lateY);
        CHECK(std::abs(lateX - 40.0) < 1e-6);

        // Zero mouse movement (controller / scripted / head-bob): delta is identically 0.
        ComputeMouseOnlyFgDelta(140, -25, 140, -25, true, 140, -25, 0.5f, lateX, lateY);
        CHECK(std::abs(lateX) < 1e-6 && std::abs(lateY) < 1e-6);
    }

    void TestThirdPersonOrbitMath()
    {
        using namespace DirectX;
        // Camera sits 200 units behind and 30 units right of the player shoulder pivot.
        // After orbiting around the pivot by (+6 deg yaw, -4 deg pitch), the pivot point
        // MUST project to the EXACT SAME screen NDC (x, y) in target as in rendered!
        for (bool reversedZ : { false, true }) {
            for (bool rh : { false, true }) {
                auto cam = MakeTestCamera(reversedZ, rh);
                const sl::float3 pivot{
                    cam.cameraPos.x - 30.0f,
                    cam.cameraPos.y + 200.0f,
                    cam.cameraPos.z - 15.0f
                };
                const OrbitArm arm = ComputeOrbitArmLocal(cam, pivot);
                CHECK(arm.valid);
                CHECK(std::abs(arm.right - 30.0f) < 1e-3f);
                CHECK(std::abs(arm.fwd - (-200.0f)) < 1e-3f);
                CHECK(std::abs(arm.up - 15.0f) < 1e-3f);

                const auto rendered = ReconstructCameraRelativeMatrices(cam);
                const auto orbited = BuildRotatedCamera(cam, 6.0f * kDegToRad, -4.0f * kDegToRad, arm);
                CHECK(rendered.valid && orbited.valid);

                // Pivot in camera-relative world coordinates = pivot - cameraPos.
                const XMVECTOR pRel = XMVectorSet(
                    pivot.x - cam.cameraPos.x,
                    pivot.y - cam.cameraPos.y,
                    pivot.z - cam.cameraPos.z,
                    1.0f);
                const XMMATRIX vpR = XMLoadFloat4x4(&rendered.worldToView) * XMLoadFloat4x4(&rendered.viewToClip);
                const XMMATRIX vpT = XMLoadFloat4x4(&orbited.worldToView) * XMLoadFloat4x4(&orbited.viewToClip);
                XMFLOAT4 clipR{}, clipT{};
                XMStoreFloat4(&clipR, XMVector4Transform(pRel, vpR));
                XMStoreFloat4(&clipT, XMVector4Transform(pRel, vpT));
                CHECK(std::abs(clipR.x / clipR.w - clipT.x / clipT.w) < 1e-3f);
                CHECK(std::abs(clipR.y / clipR.w - clipT.y / clipT.w) < 1e-3f);
            }
        }
    }

    void TestTimestampedMouseRing()
    {
        std::array<RawMouseInput::TimedSample, RawMouseInput::kMouseHistory> ring{};
        std::uint64_t write = 0;
        // Record 50 ms of 1 ms mouse reports (10 counts/ms on X, -4 counts/ms on Y).
        for (int ms = 0; ms <= 50; ++ms) {
            RawMouseInput::RecordTestSample(ring, write, ms * 1000, ms * 10, -ms * 4);
        }
        std::int64_t sx{}, sy{};
        // Burst at t=50ms, 4x FG, frame period=24ms:
        // k=0 -> earlier=18ms -> aim=32ms -> totalX=320, totalY=-128.
        CHECK(RawMouseInput::QueryRingAtQpc(ring, write, 32000, 10000, sx, sy));
        CHECK(sx == 320 && sy == -128);
        // k=1 -> earlier=12ms -> aim=38ms -> totalX=380, totalY=-152.
        CHECK(RawMouseInput::QueryRingAtQpc(ring, write, 38000, 16000, sx, sy));
        CHECK(sx == 380 && sy == -152);
        // Floor clamping: if aim < minQpc (25ms), must return sample at minQpc (25ms -> 250, -100).
        CHECK(RawMouseInput::QueryRingAtQpc(ring, write, 15000, 25000, sx, sy));
        CHECK(sx == 250 && sy == -100);
        // Sub-packet linear interpolation between discrete 1000 Hz samples eliminates stair-stepping.
        double ix = 0.0, iy = 0.0;
        CHECK(RawMouseInput::QueryRingAtQpcInterp(ring, write, 1500, 1000, ix, iy));
        CHECK(std::abs(ix - 15.0) < 1e-6 && std::abs(iy - (-6.0)) < 1e-6);
        CHECK(RawMouseInput::QueryRingAtQpcInterp(ring, write, 2250, 1000, ix, iy));
        CHECK(std::abs(ix - 22.5) < 1e-6 && std::abs(iy - (-9.0)) < 1e-6);
    }

    void TestNgxParameterContract()
    {
        TheosRenderPipeline::ResearchParameters params;
        auto* fakeHudless = reinterpret_cast<ID3D12Resource*>(static_cast<std::uintptr_t>(0x1000));
        auto* fakeDepth = reinterpret_cast<ID3D12Resource*>(static_cast<std::uintptr_t>(0x2000));
        auto* fakeUI = reinterpret_cast<ID3D12Resource*>(static_cast<std::uintptr_t>(0x3000));
        auto* fakeOut = reinterpret_cast<ID3D12Resource*>(static_cast<std::uintptr_t>(0x4000));
        float m0[16]{}, m1[16]{}, m2[16]{}, m3[16]{};

        NgxEvalBinding b{};
        b.hudless = fakeHudless;
        b.depth = fakeDepth;
        b.ui = fakeUI;
        b.output = fakeOut;
        b.outputWidth = 2560;
        b.outputHeight = 1440;
        b.depthWidth = 1707;
        b.depthHeight = 960;
        b.depthInverted = false;
        b.premultipliedUI = true;
        b.frameId = 42;
        b.targetWorldToView = m0;
        b.targetViewToClip = m1;
        b.renderedWorldToView = m2;
        b.renderedViewToClip = m3;

        PopulateNgxParameters(&params, b);

        ID3D12Resource* gotRes = nullptr;
        CHECK(NVSDK_NGX_SUCCEED(params.Get("Latewarp.HudlessColor", &gotRes)) && gotRes == fakeHudless);
        CHECK(NVSDK_NGX_SUCCEED(params.Get("Depth", &gotRes)) && gotRes == fakeDepth);
        CHECK(NVSDK_NGX_SUCCEED(params.Get("Latewarp.UIColorAlpha", &gotRes)) && gotRes == fakeUI);
        CHECK(NVSDK_NGX_SUCCEED(params.Get("Output", &gotRes)) && gotRes == fakeOut);
        CHECK(NVSDK_NGX_SUCCEED(params.Get("Latewarp.Backbuffer", &gotRes)) && gotRes == nullptr);

        unsigned int u = 0;
        CHECK(NVSDK_NGX_SUCCEED(params.Get("Latewarp.Depth.Subrect.Width", &u)) && u == 1707u);
        CHECK(NVSDK_NGX_SUCCEED(params.Get("Latewarp.Depth.Subrect.Height", &u)) && u == 960u);
        CHECK(NVSDK_NGX_SUCCEED(params.Get("Latewarp.Output.Subrect.Width", &u)) && u == 2560u);
        CHECK(NVSDK_NGX_SUCCEED(params.Get("Latewarp.DepthInverted", &u)) && u == 0u);
        CHECK(NVSDK_NGX_SUCCEED(params.Get("Latewarp.UsePremultiplyUIAlpha", &u)) && u == 1u);
        CHECK(NVSDK_NGX_SUCCEED(params.Get("Latewarp.IsRenderedFrame", &u)) && u == 0u);
        CHECK(NVSDK_NGX_SUCCEED(params.Get("Latewarp.FrameID", &u)) && u == 42u);

        void* ptr = nullptr;
        CHECK(NVSDK_NGX_SUCCEED(params.Get("Latewarp.WorldToViewMatrix", &ptr)) && ptr == m0);
        CHECK(NVSDK_NGX_SUCCEED(params.Get("Latewarp.PrevRenderedViewToClipMatrix", &ptr)) && ptr == m3);

        // Verify post-FG Backbuffer delta-blend binding.
        auto* fakeBack = reinterpret_cast<ID3D12Resource*>(static_cast<std::uintptr_t>(0x5000));
        b.backbuffer = fakeBack;
        PopulateNgxParameters(&params, b);
        CHECK(NVSDK_NGX_SUCCEED(params.Get("Latewarp.Backbuffer", &gotRes)) && gotRes == fakeBack);
        CHECK(NVSDK_NGX_SUCCEED(params.Get("Latewarp.Backbuffer.Subrect.Width", &u)) && u == 2560u);
        CHECK(NVSDK_NGX_SUCCEED(params.Get("Latewarp.Backbuffer.Subrect.Height", &u)) && u == 1440u);
    }

    enum class HudCase { Layer, Composited, Generated, NvidiaFinish };

    void TestD3D12WarpExecution(HudCase hud)
    {
        ComPtr<IDXGIFactory4> factory;
        if (FAILED(::CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
            std::fprintf(stderr, "Skipping D3D12 test: no DXGI factory\n");
            return;
        }
        ComPtr<IDXGIAdapter> adapter;
        ComPtr<ID3D12Device> device;
        if (FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter))) ||
            FAILED(::D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)))) {
            if (FAILED(::D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)))) {
                std::fprintf(stderr, "Skipping D3D12 test: no D3D12 device\n");
                return;
            }
        }

        D3D12_COMMAND_QUEUE_DESC qDesc{};
        qDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        ComPtr<ID3D12CommandQueue> queue;
        CHECK(SUCCEEDED(device->CreateCommandQueue(&qDesc, IID_PPV_ARGS(&queue))));
        ComPtr<ID3D12CommandAllocator> alloc;
        CHECK(SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))));
        ComPtr<ID3D12GraphicsCommandList> list;
        CHECK(SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&list))));
        ComPtr<ID3D12Fence> fence;
        CHECK(SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))));
        HANDLE fenceEvent = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);

        constexpr UINT kW = 128;
        constexpr UINT kH = 128;
        auto createTex = [&](DXGI_FORMAT fmt, ComPtr<ID3D12Resource>& out) {
            D3D12_HEAP_PROPERTIES heap{ D3D12_HEAP_TYPE_DEFAULT };
            D3D12_RESOURCE_DESC desc{};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            desc.Width = kW;
            desc.Height = kH;
            desc.DepthOrArraySize = 1;
            desc.MipLevels = 1;
            desc.Format = fmt;
            desc.SampleDesc.Count = 1;
            return SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&out)));
        };

        const bool composed = hud != HudCase::Layer;
        const auto format = composed ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
        ComPtr<ID3D12Resource> hudless, ui, depth, dest;
        CHECK(createTex(format, hudless));
        CHECK(createTex(format, ui));
        CHECK(createTex(DXGI_FORMAT_R32_FLOAT, depth));
        CHECK(createTex(format, dest));

        auto uploadTex = [&](ID3D12Resource* target, const void* pixels, UINT bpp, ComPtr<ID3D12Resource>& staging) {
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
            UINT rows{};
            UINT64 rowBytes{}, totalBytes{};
            const auto desc = target->GetDesc();
            device->GetCopyableFootprints(&desc, 0, 1, 0, &fp, &rows, &rowBytes, &totalBytes);

            D3D12_HEAP_PROPERTIES upHeap{ D3D12_HEAP_TYPE_UPLOAD };
            D3D12_RESOURCE_DESC bufDesc{};
            bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            bufDesc.Width = totalBytes;
            bufDesc.Height = 1;
            bufDesc.DepthOrArraySize = 1;
            bufDesc.MipLevels = 1;
            bufDesc.SampleDesc.Count = 1;
            bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            CHECK(SUCCEEDED(device->CreateCommittedResource(&upHeap, D3D12_HEAP_FLAG_NONE, &bufDesc,
                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&staging))));

            std::uint8_t* dst = nullptr;
            D3D12_RANGE none{ 0, 0 };
            CHECK(SUCCEEDED(staging->Map(0, &none, reinterpret_cast<void**>(&dst))));
            const auto* src = static_cast<const std::uint8_t*>(pixels);
            for (UINT y = 0; y < kH; ++y) {
                std::memcpy(dst + fp.Offset + static_cast<std::size_t>(y) * fp.Footprint.RowPitch,
                    src + static_cast<std::size_t>(y) * kW * bpp, static_cast<std::size_t>(kW) * bpp);
            }
            staging->Unmap(0, nullptr);

            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition = { target, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST };
            list->ResourceBarrier(1, &b);

            D3D12_TEXTURE_COPY_LOCATION srcLoc{ staging.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, fp };
            D3D12_TEXTURE_COPY_LOCATION dstLoc{ target, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {} };
            list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);

            b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
            list->ResourceBarrier(1, &b);
        };

        // World: black background with a bright RED vertical band at x in [62..66].
        std::vector<std::uint8_t> hudPixels(kW * kH * 4, 0);
        for (UINT y = 0; y < kH; ++y) {
            for (UINT x = 0; x < kW; ++x) {
                const std::size_t idx = (static_cast<std::size_t>(y) * kW + x) * 4;
                hudPixels[idx + 3] = 255;
                if (x >= 62 && x <= 66) { hudPixels[idx + 0] = 255; }
            }
        }
        // UI: transparent except a bright GREEN 3x3 crosshair at (64, 64), premultiplied alpha.
        std::vector<std::uint8_t> uiPixels(kW * kH * 4, 0);
        for (UINT y = 63; y <= 65; ++y) {
            for (UINT x = 63; x <= 65; ++x) {
                const std::size_t idx = (static_cast<std::size_t>(y) * kW + x) * 4;
                uiPixels[idx + 1] = 255;
                uiPixels[idx + 3] = 255;
            }
        }
        // Depth: bottom half (y >= 96) is near foreground (d = 0.25 -> viewZ < 0.5), rest is far (d = 0.99).
        std::vector<float> depthPixels(kW * kH, 0.99f);
        for (UINT y = 96; y < kH; ++y) {
            for (UINT x = 0; x < kW; ++x) {
                depthPixels[static_cast<std::size_t>(y) * kW + x] = 0.25f;
            }
        }

        // CS supplies a full, opaque display image, including a green crosshair at (64,64).
        ComPtr<ID3D12Resource> backbuf;
        CHECK(createTex(format, backbuf));
        std::vector<std::uint8_t> backPixels = hudPixels;
        for (UINT y = 63; y <= 65; ++y) {
            for (UINT x = 63; x <= 65; ++x) {
                const std::size_t idx = (static_cast<std::size_t>(y) * kW + x) * 4;
                backPixels[idx + 0] = 0;
                backPixels[idx + 1] = 255;
                backPixels[idx + 2] = 0;
                backPixels[idx + 3] = 255;
            }
        }

        // Supply a bright BLUE NextReal donor frame aligned to the target camera so the newly
        // uncovered right border strip (where srcUV.x > 1.0 in the rendered frame) fills with BLUE.
        ComPtr<ID3D12Resource> donorColor;
        CHECK(createTex(format, donorColor));
        std::vector<std::uint8_t> donorPixels(kW * kH * 4, 0);
        for (UINT i = 0; i < kW * kH; ++i) {
            donorPixels[i * 4 + 0] = 0;
            donorPixels[i * 4 + 1] = 0;
            donorPixels[i * 4 + 2] = 255;
            donorPixels[i * 4 + 3] = 255;
        }
        const auto uploadColor = [&](ID3D12Resource* target, const std::vector<std::uint8_t>& pixels,
                                     ComPtr<ID3D12Resource>& staging) {
            if (!composed) { uploadTex(target, pixels.data(), 4, staging); return; }
            std::vector<UINT> packed(kW * kH);
            for (UINT i = 0; i < packed.size(); ++i) {
                const auto* c = pixels.data() + i * 4;
                packed[i] = (c[0] * 1023u / 255) | ((c[1] * 1023u / 255) << 10) |
                    ((c[2] * 1023u / 255) << 20) | ((c[3] * 3u / 255) << 30);
            }
            uploadTex(target, packed.data(), 4, staging);
        };
        ComPtr<ID3D12Resource> s1, s2, s3, s4, s5;
        uploadColor(hudless.Get(), hudPixels, s1);
        if (hud == HudCase::Generated) {
            // This blue patch exists only in the generated world. It should move with the red stripe.
            uiPixels = backPixels;
            for (UINT y = 37; y <= 43; ++y) {
                for (UINT x = 62; x <= 66; ++x) { uiPixels[(y * kW + x) * 4 + 2] = 255; }
            }
        }
        uploadColor(ui.Get(), uiPixels, s2);
        uploadTex(depth.Get(), depthPixels.data(), 4, s3);
        uploadColor(backbuf.Get(), backPixels, s4);
        uploadColor(donorColor.Get(), donorPixels, s5);

        const auto cam = MakeTestCamera(false, false);
        const float yawDeg = 5.0f;
        const auto rendered = ReconstructCameraRelativeMatrices(cam);
        const auto target = BuildRotatedCamera(cam, yawDeg * kDegToRad, 0.0f);
        // Donor camera matching target rotation (like cur real frame further along the turn).
        sl::Constants donorCam = cam;
        const float cY = std::cos(-yawDeg * kDegToRad);
        const float sY = std::sin(-yawDeg * kDegToRad);
        donorCam.cameraFwd = { -sY, cY, 0.0f };
        donorCam.cameraRight = { cY, sY, 0.0f };

        WarpInputs in{};
        in.hudless = hudless.Get();
        in.depth = depth.Get();
        in.ui = composed ? backbuf.Get() : ui.Get();
        in.uiReference = composed ? hudless.Get() : nullptr;
        in.destination = dest.Get();
        in.depthInverted = false;
        in.premultipliedUI = true;
        in.fillEdgesAndHoles = true;
        in.noWarpDistance = 0.5f; // Masks y >= 96 (near foreground), warps y < 96 (far world).
        in.maskMarginPx = 0;
        in.renderedWorldToView = rendered.worldToView;
        in.renderedViewToClip = rendered.viewToClip;
        in.targetWorldToView = target.worldToView;
        in.targetViewToClip = target.viewToClip;
        in.nextRealColor = donorColor.Get();
        in.nextRealDepth = depth.Get(); // Intentionally aliases inputs.depth to test barrier dedup!
        in.hasNextReal = BuildClipToDonorMatrix(cam, target, donorCam, in.targetToNext);
        CHECK(in.hasNextReal);

        LatewarpPass pass;
        WarpHudTest fixture;
        if (hud == HudCase::Generated) {
            CHECK(fixture.CleanGenerated(device.Get(), list.Get(), ui.Get(), in) == S_OK);
        }
        if (composed) {
            auto bad = in;
            bad.uiReference = depth.Get();
            CHECK(pass.Record(device.Get(), list.Get(), 0, BackendMode::BuiltinShader, bad) == DXGI_ERROR_UNSUPPORTED);
        }
        BackendMode used{};
        std::string status;
        const HRESULT hr = hud == HudCase::NvidiaFinish
            ? WarpHudTest::Finish(pass, device.Get(), list.Get(), in, donorColor.Get())
            : pass.Record(device.Get(), list.Get(), 0, BackendMode::BuiltinShader, in, &used, &status);
        CHECK(hr == S_OK);
        if (hud != HudCase::NvidiaFinish) { CHECK(used == BackendMode::BuiltinShader); }

        // Readback dest.
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        UINT rows{};
        UINT64 rowBytes{}, totalBytes{};
        const auto dstDesc = dest->GetDesc();
        device->GetCopyableFootprints(&dstDesc, 0, 1, 0, &fp, &rows, &rowBytes, &totalBytes);

        D3D12_HEAP_PROPERTIES rbHeap{ D3D12_HEAP_TYPE_READBACK };
        D3D12_RESOURCE_DESC rbDesc{};
        rbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rbDesc.Width = totalBytes;
        rbDesc.Height = 1;
        rbDesc.DepthOrArraySize = 1;
        rbDesc.MipLevels = 1;
        rbDesc.SampleDesc.Count = 1;
        rbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> readback;
        CHECK(SUCCEEDED(device->CreateCommittedResource(&rbHeap, D3D12_HEAP_FLAG_NONE, &rbDesc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback))));

        D3D12_RESOURCE_BARRIER toSrc{};
        toSrc.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toSrc.Transition = { dest.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE };
        list->ResourceBarrier(1, &toSrc);
        D3D12_TEXTURE_COPY_LOCATION srcLoc{ dest.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {} };
        D3D12_TEXTURE_COPY_LOCATION dstLoc{ readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, fp };
        list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);

        CHECK(SUCCEEDED(list->Close()));
        ID3D12CommandList* lists[] = { list.Get() };
        queue->ExecuteCommandLists(1, lists);
        CHECK(SUCCEEDED(queue->Signal(fence.Get(), 1)));
        if (fence->GetCompletedValue() < 1) {
            CHECK(SUCCEEDED(fence->SetEventOnCompletion(1, fenceEvent)));
            ::WaitForSingleObject(fenceEvent, 10000);
        }
        ::CloseHandle(fenceEvent);

        const std::uint8_t* mapped = nullptr;
        D3D12_RANGE readRange{ 0, static_cast<SIZE_T>(totalBytes) };
        CHECK(SUCCEEDED(readback->Map(0, &readRange, reinterpret_cast<void**>(const_cast<std::uint8_t**>(&mapped)))));

        const auto pixelAt = [&](UINT x, UINT y) -> std::array<UINT, 3> {
            const auto* p = mapped + fp.Offset + static_cast<std::size_t>(y) * fp.Footprint.RowPitch + static_cast<std::size_t>(x) * 4;
            if (!composed) { return {p[0], p[1], p[2]}; }
            UINT v{};
            std::memcpy(&v, p, sizeof(v));
            return {(v >> 2) & 255u, (v >> 12) & 255u, (v >> 22) & 255u};
        };

        // 1. UI crosshair at (64, 64) must remain stationary and pure GREEN!
        const auto uiCenter = pixelAt(64, 64);
        CHECK(uiCenter[0] < 10 && uiCenter[1] > 240 && uiCenter[2] < 10);
        for (UINT x = 0; x < kW; ++x) {
            if (x < 63 || x > 65) { CHECK(pixelAt(x, 64)[1] < 10); } // No displaced duplicate.
        }
        const D3D12_RANGE noWrite{ 0, 0 };
        if (hud == HudCase::NvidiaFinish) {
            // Stand-in for a warped NGX image: blue throughout, except where UI is restored.
            CHECK(pixelAt(64, 20)[2] > 240 && pixelAt(32, 64)[2] > 240);
            readback->Unmap(0, &noWrite);
            return;
        }

        // 2. Red world stripe on row y=20 (away from UI) must have shifted LEFT to ~64 - 0.5*128*tan(5 deg)*fx.
        double redCentroidX = 0.0;
        double redWeight = 0.0;
        for (UINT x = 0; x < kW; ++x) {
            const double r = pixelAt(x, 20)[0];
            redCentroidX += static_cast<double>(x) * r;
            redWeight += r;
        }
        CHECK(redWeight > 200.0);
        const double actualX = redCentroidX / redWeight;
        const double expectedShiftPx = 0.5 * kW * std::tan(yawDeg * kDegToRad) * rendered.viewToClip._11;
        const double expectedX = 64.0 - expectedShiftPx;
        CHECK(std::abs(actualX - expectedX) < 1.5);
        if (hud == HudCase::Generated) {
            CHECK(pixelAt(static_cast<UINT>(std::round(expectedX)), 40)[2] > 240);
            CHECK(pixelAt(64, 40)[2] < 10);
        }

        // 3. Foreground row y=110 (depth 0.25 < threshold for dist=0.5) must be masked and stay UNWARPED at x ~ 64!
        double fgCentroidX = 0.0;
        double fgWeight = 0.0;
        for (UINT x = 0; x < kW; ++x) {
            const double r = pixelAt(x, 110)[0];
            fgCentroidX += static_cast<double>(x) * r;
            fgWeight += r;
        }
        CHECK(fgWeight > 200.0);
        CHECK(std::abs((fgCentroidX / fgWeight) - 64.0) < 0.5);

        // 4. Newly uncovered right border pixel (x=125, y=20) must be filled with BLUE from NextReal donor!
        const auto rightEdge = pixelAt(125, 20);
        CHECK(rightEdge[0] < 10 && rightEdge[1] < 10 && rightEdge[2] > 240);

        readback->Unmap(0, &noWrite);
        pass.ResetAfterRetirement();
    }

    // Verifies rolling unoccluded BgCache carries real background behind a masked weapon
    // across frames and fills the disocclusion hole cleanly with ZERO weapon ghosting.
    enum class Drop { None, InvalidMatrix, MissingNgx };

    void TestRollingBgCacheHoleFill(Drop drop = Drop::None)
    {
        ComPtr<IDXGIFactory4> factory;
        if (FAILED(::CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) { return; }
        ComPtr<IDXGIAdapter> warpAdapter;
        if (FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warpAdapter)))) { return; }
        ComPtr<ID3D12Device> device;
        if (FAILED(::D3D12CreateDevice(warpAdapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)))) { return; }

        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        ComPtr<ID3D12CommandQueue> queue;
        CHECK(SUCCEEDED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))));
        ComPtr<ID3D12CommandAllocator> alloc;
        CHECK(SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))));
        ComPtr<ID3D12GraphicsCommandList> list;
        CHECK(SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&list))));
        ComPtr<ID3D12Fence> fence;
        CHECK(SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))));
        HANDLE fenceEvent = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);

        constexpr UINT kW = 128;
        constexpr UINT kH = 128;
        auto createTex = [&](DXGI_FORMAT fmt, ComPtr<ID3D12Resource>& out) {
            D3D12_HEAP_PROPERTIES heap{ D3D12_HEAP_TYPE_DEFAULT };
            D3D12_RESOURCE_DESC desc{};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            desc.Width = kW;
            desc.Height = kH;
            desc.DepthOrArraySize = 1;
            desc.MipLevels = 1;
            desc.Format = fmt;
            desc.SampleDesc.Count = 1;
            return SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&out)));
        };

        ComPtr<ID3D12Resource> frame1Color, frame1Depth, frame2Color, frame2Depth, dest;
        CHECK(createTex(DXGI_FORMAT_R8G8B8A8_UNORM, frame1Color));
        CHECK(createTex(DXGI_FORMAT_R32_FLOAT, frame1Depth));
        CHECK(createTex(DXGI_FORMAT_R8G8B8A8_UNORM, frame2Color));
        CHECK(createTex(DXGI_FORMAT_R32_FLOAT, frame2Depth));
        CHECK(createTex(DXGI_FORMAT_R8G8B8A8_UNORM, dest));

        auto uploadTex = [&](ID3D12Resource* target, const void* pixels, UINT bpp, ComPtr<ID3D12Resource>& staging) {
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
            UINT rows{};
            UINT64 rowBytes{}, totalBytes{};
            const auto desc = target->GetDesc();
            device->GetCopyableFootprints(&desc, 0, 1, 0, &fp, &rows, &rowBytes, &totalBytes);

            D3D12_HEAP_PROPERTIES upHeap{ D3D12_HEAP_TYPE_UPLOAD };
            D3D12_RESOURCE_DESC bufDesc{};
            bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            bufDesc.Width = totalBytes;
            bufDesc.Height = 1;
            bufDesc.DepthOrArraySize = 1;
            bufDesc.MipLevels = 1;
            bufDesc.SampleDesc.Count = 1;
            bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            CHECK(SUCCEEDED(device->CreateCommittedResource(&upHeap, D3D12_HEAP_FLAG_NONE, &bufDesc,
                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&staging))));

            std::uint8_t* dst = nullptr;
            D3D12_RANGE none{ 0, 0 };
            CHECK(SUCCEEDED(staging->Map(0, &none, reinterpret_cast<void**>(&dst))));
            const auto* src = static_cast<const std::uint8_t*>(pixels);
            for (UINT y = 0; y < kH; ++y) {
                std::memcpy(dst + fp.Offset + static_cast<std::size_t>(y) * fp.Footprint.RowPitch,
                    src + static_cast<std::size_t>(y) * kW * bpp, static_cast<std::size_t>(kW) * bpp);
            }
            staging->Unmap(0, nullptr);

            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition = { target, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST };
            list->ResourceBarrier(1, &b);
            D3D12_TEXTURE_COPY_LOCATION srcLoc{ staging.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, fp };
            D3D12_TEXTURE_COPY_LOCATION dstLoc{ target, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {} };
            list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
            list->ResourceBarrier(1, &b);
        };

        // Frame 1: pure unoccluded CYAN world (z=0.95 everywhere).
        std::vector<std::uint8_t> f1Color(kW * kH * 4, 0);
        std::vector<float> f1Depth(kW * kH, 0.95f);
        for (UINT i = 0; i < kW * kH; ++i) {
            f1Color[i * 4 + 0] = 0;
            f1Color[i * 4 + 1] = 220;
            f1Color[i * 4 + 2] = 220;
            f1Color[i * 4 + 3] = 255;
        }
        // Frame 2: dark background (20,20,20) with a wide YELLOW foreground weapon (z=0.25) at x in [52..84].
        std::vector<std::uint8_t> f2Color(kW * kH * 4, 0);
        std::vector<float> f2Depth(kW * kH, 0.95f);
        for (UINT y = 0; y < kH; ++y) {
            for (UINT x = 0; x < kW; ++x) {
                const std::size_t idx = (static_cast<std::size_t>(y) * kW + x) * 4;
                if (x >= 52 && x <= 84) {
                    f2Color[idx + 0] = 255;
                    f2Color[idx + 1] = 255;
                    f2Color[idx + 2] = 0;
                    f2Color[idx + 3] = 255;
                    f2Depth[static_cast<std::size_t>(y) * kW + x] = 0.25f;
                } else {
                    f2Color[idx + 0] = 20;
                    f2Color[idx + 1] = 20;
                    f2Color[idx + 2] = 20;
                    f2Color[idx + 3] = 255;
                }
            }
        }

        ComPtr<ID3D12Resource> s1, s2, s3, s4;
        uploadTex(frame1Color.Get(), f1Color.data(), 4, s1);
        uploadTex(frame1Depth.Get(), f1Depth.data(), 4, s2);
        uploadTex(frame2Color.Get(), f2Color.data(), 4, s3);
        uploadTex(frame2Depth.Get(), f2Depth.data(), 4, s4);

        const auto cam1 = MakeTestCamera(false, false);
        const auto m1 = ReconstructCameraRelativeMatrices(cam1);
        const auto t2 = BuildRotatedCamera(cam1, 5.0f * kDegToRad, 0.0f);

        LatewarpPass pass;
        // Pass 1 (seq=1): populates rolling BgCache with unoccluded CYAN world.
        WarpInputs in1{};
        in1.hudless = frame1Color.Get();
        in1.depth = frame1Depth.Get();
        in1.destination = dest.Get();
        in1.depthInverted = false;
        in1.fillEdgesAndHoles = true;
        in1.noWarpDistance = 0.5f;
        in1.maskMarginPx = 0;
        in1.renderedCamera = cam1;
        in1.renderedWorldToView = m1.worldToView;
        in1.renderedViewToClip = m1.viewToClip;
        in1.targetWorldToView = m1.worldToView;
        in1.targetViewToClip = m1.viewToClip;
        in1.bgSourceColor = frame1Color.Get();
        in1.bgSourceDepth = frame1Depth.Get();
        in1.bgSourceCamera = cam1;
        in1.bgSourceSeq = 1;
        in1.hasBgSource = true;
        in1.snapshotSeq = 1;
        auto badHud = in1;
        badHud.ui = frame2Depth.Get();
        CHECK(pass.Record(device.Get(), list.Get(), 0, BackendMode::BuiltinShader, badHud) == DXGI_ERROR_UNSUPPORTED);
        if (drop != Drop::None) {
            ComPtr<ID3D12CommandAllocator> unusedAlloc;
            ComPtr<ID3D12GraphicsCommandList> abandoned;
            CHECK(SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&unusedAlloc))));
            CHECK(SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, unusedAlloc.Get(),
                nullptr, IID_PPV_ARGS(&abandoned))));
            auto input = in1;
            if (drop == Drop::InvalidMatrix) { input.targetWorldToView = {}; }
            const auto mode = drop == Drop::InvalidMatrix ? BackendMode::BuiltinShader : BackendMode::NvidiaLatewarp;
            CHECK(pass.Record(device.Get(), abandoned.Get(), 2, mode, input) != S_OK);
            pass.DiscardRecording();
            CHECK(SUCCEEDED(abandoned->Close()));
        }
        CHECK(pass.Record(device.Get(), list.Get(), 0, BackendMode::BuiltinShader, in1) == S_OK);

        // Pass 2 (seq=2): weapon now occludes [52..84], warp +5 deg right uncovers x=46..51 from behind weapon.
        WarpInputs in2{};
        in2.hudless = frame2Color.Get();
        in2.depth = frame2Depth.Get();
        in2.destination = dest.Get();
        in2.depthInverted = false;
        in2.fillEdgesAndHoles = true;
        in2.noWarpDistance = 0.5f;
        in2.maskMarginPx = 0;
        in2.renderedCamera = cam1;
        in2.renderedWorldToView = m1.worldToView;
        in2.renderedViewToClip = m1.viewToClip;
        in2.targetWorldToView = t2.worldToView;
        in2.targetViewToClip = t2.viewToClip;
        in2.bgSourceColor = frame2Color.Get();
        in2.bgSourceDepth = frame2Depth.Get();
        in2.bgSourceCamera = cam1;
        in2.bgSourceSeq = 2;
        in2.hasBgSource = true;
        CHECK(pass.Record(device.Get(), list.Get(), 1, BackendMode::BuiltinShader, in2) == S_OK);

        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        UINT rows{};
        UINT64 rowBytes{}, totalBytes{};
        const auto dstDesc = dest->GetDesc();
        device->GetCopyableFootprints(&dstDesc, 0, 1, 0, &fp, &rows, &rowBytes, &totalBytes);

        D3D12_HEAP_PROPERTIES rbHeap{ D3D12_HEAP_TYPE_READBACK };
        D3D12_RESOURCE_DESC rbDesc{};
        rbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rbDesc.Width = totalBytes;
        rbDesc.Height = 1;
        rbDesc.DepthOrArraySize = 1;
        rbDesc.MipLevels = 1;
        rbDesc.SampleDesc.Count = 1;
        rbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> readback;
        CHECK(SUCCEEDED(device->CreateCommittedResource(&rbHeap, D3D12_HEAP_FLAG_NONE, &rbDesc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback))));

        D3D12_RESOURCE_BARRIER toSrc{};
        toSrc.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toSrc.Transition = { dest.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE };
        list->ResourceBarrier(1, &toSrc);
        D3D12_TEXTURE_COPY_LOCATION srcLoc{ dest.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {} };
        D3D12_TEXTURE_COPY_LOCATION dstLoc{ readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, fp };
        list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);

        CHECK(SUCCEEDED(list->Close()));
        ID3D12CommandList* lists[] = { list.Get() };
        queue->ExecuteCommandLists(1, lists);
        CHECK(SUCCEEDED(queue->Signal(fence.Get(), 1)));
        if (fence->GetCompletedValue() < 1) {
            CHECK(SUCCEEDED(fence->SetEventOnCompletion(1, fenceEvent)));
            ::WaitForSingleObject(fenceEvent, 10000);
        }
        ::CloseHandle(fenceEvent);

        const std::uint8_t* mapped = nullptr;
        D3D12_RANGE readRange{ 0, static_cast<SIZE_T>(totalBytes) };
        CHECK(SUCCEEDED(readback->Map(0, &readRange, reinterpret_cast<void**>(const_cast<std::uint8_t**>(&mapped)))));
        const auto pixelAt = [&](UINT x, UINT y) {
            return mapped + fp.Offset + static_cast<std::size_t>(y) * fp.Footprint.RowPitch + static_cast<std::size_t>(x) * 4;
        };

        // 1. Held weapon interior (x=68, y=64) must remain YELLOW (never overwritten by BgCache).
        const auto* weaponPx = pixelAt(68, 64);
        CHECK(weaponPx[0] > 240 && weaponPx[1] > 240 && weaponPx[2] < 10);

        // 2. Disocclusion hole just LEFT of the weapon (x=48, y=64) must be filled with
        //    Frame 1's CYAN background from rolling BgCache — ZERO yellow weapon ghosting!
        const auto* holePx = pixelAt(48, 64);
        CHECK(holePx[0] < 20 && holePx[1] > 200 && holePx[2] > 200);

        const D3D12_RANGE noWrite{ 0, 0 };
        readback->Unmap(0, &noWrite);
        pass.ResetAfterRetirement();
    }

    void TestDonorMatrixAndLeadCap()
    {
        using namespace DirectX;
        // 1. BuildClipToDonorMatrix with BOTH yaw rotation and world translation.
        const auto renderedConst = MakeTestCamera(false, false);
        const auto targetCam = BuildRotatedCamera(renderedConst, 4.0f * kDegToRad, 0.0f);
        sl::Constants donorConst = renderedConst;
        donorConst.cameraPos.x += 12.0f; // Camera walked 12 units right (+X)
        donorConst.cameraPos.y += 5.0f;  // and 5 units forward (+Y)

        float t2d[16]{};
        CHECK(BuildClipToDonorMatrix(renderedConst, targetCam, donorConst, t2d));

        // Pick a world point 100 units ahead of renderedConst: p_rel = (0, 100, 0).
        const XMMATRIX vpTarget = XMLoadFloat4x4(&targetCam.worldToView) * XMLoadFloat4x4(&targetCam.viewToClip);
        const XMVECTOR clipT = XMVector4Transform(XMVectorSet(0.0f, 100.0f, 0.0f, 1.0f), vpTarget);
        const XMVECTOR ndcT = XMVectorScale(clipT, 1.0f / XMVectorGetW(clipT));

        XMFLOAT4X4 mT2D{};
        std::memcpy(&mT2D, t2d, sizeof(mT2D));
        const XMVECTOR clipD = XMVector4Transform(XMVectorSet(XMVectorGetX(ndcT), XMVectorGetY(ndcT), XMVectorGetZ(ndcT), 1.0f), XMLoadFloat4x4(&mT2D));
        const XMVECTOR ndcD = XMVectorScale(clipD, 1.0f / XMVectorGetW(clipD));

        // Expected NDC in donorConst directly: p_donor_rel = (-12, 95, 0).
        const auto donorBase = ReconstructCameraRelativeMatrices(donorConst);
        const XMMATRIX vpDonor = XMLoadFloat4x4(&donorBase.worldToView) * XMLoadFloat4x4(&donorBase.viewToClip);
        const XMVECTOR clipExp = XMVector4Transform(XMVectorSet(-12.0f, 95.0f, 0.0f, 1.0f), vpDonor);
        const XMVECTOR ndcExp = XMVectorScale(clipExp, 1.0f / XMVectorGetW(clipExp));

        CHECK(std::abs(XMVectorGetX(ndcD) - XMVectorGetX(ndcExp)) < 1e-3f);
        CHECK(std::abs(XMVectorGetY(ndcD) - XMVectorGetY(ndcExp)) < 1e-3f);
        CHECK(std::abs(XMVectorGetZ(ndcD) - XMVectorGetZ(ndcExp)) < 1e-3f);

        // 2. ClampLeadQpc: 10 MHz clock, floor=1000000, now=1400000 (40 ms lead).
        constexpr std::int64_t kFreq = 10'000'000;
        CHECK(ClampLeadQpc(1'400'000, 1'000'000, 20, kFreq) == 1'200'000); // clamped to 20 ms
        CHECK(ClampLeadQpc(1'400'000, 1'000'000, 8, kFreq) == 1'080'000);  // clamped to 8 ms (3P)
        CHECK(ClampLeadQpc(1'050'000, 1'000'000, 20, kFreq) == 1'050'000); // under cap -> unchanged
        CHECK(ClampLeadQpc(1'400'000, 1'000'000, 0, kFreq) == 1'400'000);  // 0 = unlimited
    }

    // Reproduces the live provider-switch stack overflow (0xC00000FD) when a third-party
    // overlay such as Steam's gameoverlayrenderer64.dll re-hooks CDXGISwapChain::Present1
    // on each CreateSwapChainForHwnd (e.g. DLSS-G -> XeFG switch).
    void TestConcurrentMouseHistory()
    {
        auto& mouse = RawMouseInput::Get();
        mouse.SetArmed(true);
        const auto start = mouse.Snapshot();
        std::atomic<bool> go{};
        std::atomic<unsigned> running{ 2 };
        constexpr int samples = 8192;
        auto writer = [&](bool poll) {
            while (!go.load()) { std::this_thread::yield(); }
            for (int i = 0; i < samples; ++i) {
                if (poll) { mouse.OnGameInputPoll(); }
                else { mouse.ObserveRawMouseDelta(1, -1); }
            }
            --running;
        };
        std::thread raw(writer, false), polls(writer, true);
        go = true;
        do {
            const auto state = mouse.Snapshot();
            CHECK(state.totalX == -state.totalY && state.polledX == -state.polledY);
            CHECK(state.polledX <= state.totalX);
            double x{}, y{};
            mouse.SampleAtQpcInterp(state.lastPacketQpc, 0, x, y);
            CHECK(x == -y);
            std::int64_t ix{}, iy{};
            mouse.SampleAtQpc(state.polledQpc, 0, ix, iy);
            CHECK(ix == -iy);
        } while (running.load());
        raw.join();
        polls.join();
        mouse.SetArmed(false);
        const auto end = mouse.Snapshot();
        CHECK(end.rawPackets - start.rawPackets == samples);
        CHECK(end.gamePolls - start.gamePolls == samples);
        CHECK(end.totalX - start.totalX == samples);
    }

    void TestDialogueMouseInput()
    {
        auto& mouse = RawMouseInput::Get();
        mouse.SetArmed(true);
        mouse.OnGameInputPoll();
        mouse.ObserveRawMouseDelta(17, -8);
        const auto before = mouse.Snapshot();
        CHECK(before.totalX - before.polledX == 17);

        PostFgPresentHook::Get().PauseForDialogue();
        mouse.ObserveRawMouseDelta(200, 300);
        mouse.OnGameInputPoll();
        mouse.ObserveRawMouseDelta(-300, 400);
        CHECK(mouse.Snapshot().rawPackets == before.rawPackets);
        PostFgPresentHook::Get().PauseForDialogue();
        CHECK(mouse.Snapshot().awaitingPoll);
        // Even if looking controls are already back, wait for Skyrim to
        // sample the baseline before accepting another turn.
        mouse.SetArmed(true);
        mouse.ObserveRawMouseDelta(100, 100);
        mouse.OnGameInputPoll();
        const auto resumed = mouse.Snapshot();
        CHECK(!resumed.awaitingPoll && resumed.rawPackets == before.rawPackets);
        CHECK(resumed.polledX == before.totalX && resumed.polledY == before.totalY);
        mouse.ObserveRawMouseDelta(3, -2);
        const auto turn = mouse.Snapshot();
        CHECK(turn.totalX - turn.polledX == 3 && turn.totalY - turn.polledY == -2);
        mouse.SetArmed(false);
    }

    // Drive the actual hook on a composition chain without creating a game window.
    // Last test in this process because the final retirement fault is permanent.
    void TestPostFgLifecycle()
    {
        ComPtr<IDXGIFactory4> factory;
        ComPtr<IDXGIAdapter> adapter;
        ComPtr<ID3D12Device> device;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) ||
            FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter))) ||
            FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)))) {
            std::puts("Skipping PostFgLifecycle (no D3D12 WARP)");
            return;
        }
        ComPtr<ID3D12CommandQueue> queue;
        D3D12_COMMAND_QUEUE_DESC desc{};
        CHECK(SUCCEEDED(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue))));
        DXGI_SWAP_CHAIN_DESC1 sc{};
        sc.Width = sc.Height = 128;
        sc.BufferCount = 2;
        sc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sc.SampleDesc.Count = 1;
        sc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        sc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
        ComPtr<IDXGISwapChain1> chain;
        CHECK(SUCCEEDED(factory->CreateSwapChainForComposition(queue.Get(), &sc, nullptr, &chain)));
        if (!chain) { return; }
        auto** vt = *reinterpret_cast<void***>(chain.Get());
        auto* present = vt[8];
        auto* present1 = vt[22];
        auto& hook = PostFgPresentHook::Get();
        auto enable = [&](bool enabled) {
            return hook.SetEnabled(enabled, device.Get(), chain.Get(), queue.Get());
        };
        CHECK(enable(false));
        CHECK(!hook.Attached() && vt[8] == present && vt[22] == present1);
        CHECK(enable(true));
        CHECK(hook.Attached() && vt[8] != present && vt[22] != present1);
        CHECK(enable(false));
        CHECK(!hook.Attached() && vt[8] == present && vt[22] == present1);
        CHECK(enable(true));

        ComPtr<ID3D12Resource> depth;
        D3D12_HEAP_PROPERTIES heap{ D3D12_HEAP_TYPE_DEFAULT };
        D3D12_RESOURCE_DESC td{};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = td.Height = 128;
        td.MipLevels = td.DepthOrArraySize = 1;
        td.Format = DXGI_FORMAT_R32_FLOAT;
        td.SampleDesc.Count = 1;
        CHECK(SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &td,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&depth))));
        ComPtr<ID3D12Fence> ready;
        CHECK(SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&ready))));
        auto publish = [&](unsigned id, UINT64 target, ID3D12Resource* ui = nullptr, bool openDialogue = false,
                           ID3D12Resource* clean = nullptr, bool tagged = true) {
            ComPtr<ID3D12CommandAllocator> alloc;
            ComPtr<ID3D12GraphicsCommandList> list;
            CHECK(SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))));
            CHECK(SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(),
                nullptr, IID_PPV_ARGS(&list))));
            PostFgFrameParams params{};
            params.source = id;
            params.tagged = tagged;
            params.allowBurstMode = false;
            params.expectedMultiplier = clean ? 4 : 1;
            params.depth = depth.Get();
            params.ui = ui;
            params.clean = clean;
            params.compositedUI = clean != nullptr;
            params.curCamera = MakeTestCamera();
            params.settings.testYawDegrees = 1.0f;
            const int slot = hook.RecordFrameSnapshot(device.Get(), list.Get(), params);
            CHECK(slot >= 0);
            CHECK(SUCCEEDED(list->Close()));
            ID3D12CommandList* submit[]{ list.Get() };
            queue->ExecuteCommandLists(1, submit);
            ComPtr<ID3D12Fence> completed;
            CHECK(SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&completed))));
            CHECK(SUCCEEDED(queue->Signal(completed.Get(), 1)));
            CHECK(SUCCEEDED(completed->SetEventOnCompletion(1, nullptr)));
            if (openDialogue) { hook.PauseForDialogue(); }
            // Control availability independently of actual copy retirement.
            hook.PublishFrameSnapshot(slot, ready.Get(), target);
            return slot;
        };
        auto flip = [&](unsigned source) {
            ScopedOutput tag({ source, 0, 1, false });
            chain->Present(0, DXGI_PRESENT_DO_NOT_WAIT);
            return hook.Telemetry();
        };
        publish(10, 1);
        publish(11, 0);
        const auto before = hook.Telemetry();
        CHECK(flip(10).skipNoSnapshot == before.skipNoSnapshot + 1);
        CHECK(flip(9).skipNoSnapshot == before.skipNoSnapshot + 2);
        CHECK(SUCCEEDED(ready->Signal(1)));
        CHECK(flip(10).warpedPresents == before.warpedPresents + 1);
        hook.PauseForDialogue();
        CHECK(!flip(11).activeLastPresent);
        CHECK(hook.Telemetry().warpedPresents == before.warpedPresents + 1);
        RawMouseInput::Get().OnGameInputPoll();
        publish(12, 1);
        CHECK(flip(11).skipNoSnapshot == before.skipNoSnapshot + 3);
        CHECK(flip(12).warpedPresents == before.warpedPresents + 2);
        // R32_FLOAT cannot represent an RGBA HUD. Leave the composed frame untouched.
        ComPtr<ID3D12Resource> badUi;
        CHECK(SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &td,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&badUi))));
        publish(13, 1, badUi.Get());
        const auto skipped = flip(13);
        CHECK(!skipped.activeLastPresent && skipped.skipPassFailed == before.skipPassFailed + 1);
        CHECK(skipped.warpedPresents == before.warpedPresents + 2);
        CHECK(hook.Drain());
        CHECK(enable(false));
        CHECK(vt[8] == present && vt[22] == present1);

        // Feed untagged x4 batches through the actual swapchain hook. In steady
        // state only the current and previous real frames and a writer are needed.
        CHECK(enable(true));
        ComPtr<ID3D12Resource> composed, clean;
        td.Format = sc.Format;
        for (auto* target : { composed.GetAddressOf(), clean.GetAddressOf() }) {
            CHECK(SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &td,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(target))));
        }
        ComPtr<ID3D12Fence> retired;
        CHECK(SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&retired))));
        auto publishCS = [&](unsigned id, UINT64 target, bool tagged = false) {
            return publish(id, target, composed.Get(), false, clean.Get(), tagged);
        };
        const auto start = hook.Telemetry();
        for (unsigned frame = 1; frame <= 12; ++frame) {
            publishCS(frame, 1);
            for (int i = 0; i < 4; ++i) { chain->Present(0, DXGI_PRESENT_DO_NOT_WAIT); }
            CHECK(SUCCEEDED(queue->Signal(retired.Get(), frame)));
            CHECK(SUCCEEDED(retired->SetEventOnCompletion(frame, nullptr)));
        }
        CHECK(hook.Telemetry().warpedPresents == start.warpedPresents + 48);
        std::printf("CS untagged x4: %zu HUD copies after 12 retired batches\n", hook.AllocatedHudSnapshots());
        CHECK(hook.AllocatedHudSnapshots() == 3);
        CHECK(hook.Drain());

        // Simulate a backed-up producer. Even snapshots dropped from the FIFO
        // may still be in flight. The entire eight-slot capacity must remain.
        unsigned occupied = 0;
        for (unsigned i = 0; i < 8; ++i) {
            const int slot = publishCS(20 + i, i == 7 ? 3 : 2);
            if (slot >= 0 && slot < 8) { occupied |= 1u << slot; }
        }
        CHECK(occupied == 0xff && hook.AllocatedHudSnapshots() == 8);
        CHECK(SUCCEEDED(ready->Signal(2)));
        // A menu invalidates the FIFO. The last copy's outstanding producer
        // fence must still prevent both trimming and reuse until signalled.
        hook.Pause();
        for (unsigned i = 0; i < 320; ++i) { publishCS(30 + i, 2); }
        CHECK(hook.AllocatedHudSnapshots() == 4);
        CHECK(SUCCEEDED(ready->Signal(3)));
        for (unsigned i = 0; i < 8; ++i) { publishCS(350 + i, 3); }
        CHECK(hook.AllocatedHudSnapshots() == 3);
        std::printf("CS backlog: 8 slots available, %zu retained after retirement\n", hook.AllocatedHudSnapshots());
        CHECK(enable(false));
        CHECK(hook.AllocatedHudSnapshots() == 0);

        // Tagged providers can request a source that fell out of the FIFO.
        CHECK(enable(true));
        for (unsigned i = 0; i < 8; ++i) { publishCS(400 + i, 3, true); }
        const auto taggedStart = hook.Telemetry();
        CHECK(flip(400).warpedPresents == taggedStart.warpedPresents + 1);
        CHECK(enable(false));

        CHECK(enable(true));
        // Opening dialogue after recording must suppress the pending warp
        // but retain the producer fence even for a discarded snapshot.
        publish(14, 4, nullptr, true);
        CHECK(flip(14).skipNoSnapshot == skipped.skipNoSnapshot);
        CHECK(!hook.Drain());
        CHECK(!hook.Detach());
        CHECK(hook.Telemetry().retirementFault && hook.Attached());
        CHECK(SUCCEEDED(ready->Signal(4)));
        CHECK(!enable(true));
        CHECK(!enable(false));
        std::puts("Exercised native Present, tagged guides, disable and retirement failure");
    }

    void TestVtableRehookNoCycle()
    {
        using Fn = int(*)(int);
        static int gDepth = 0;
        static int gMaxDepth = 0;
        static int gRealCalls = 0;
        static int gSteamCalls = 0;
        static int gOurCalls = 0;
        static int gLateCalls = 0;
        static Fn gSteamOrig = nullptr;
        static Fn gLateOrig = nullptr;
        static VtableHookSlot gOurSlot{};

        auto realDxgi = +[](int v) -> int {
            ++gRealCalls;
            return v + 1;
        };
        auto steamHook = +[](int v) -> int {
            ++gSteamCalls;
            if (++gDepth > gMaxDepth) { gMaxDepth = gDepth; }
            if (gDepth > 8) { --gDepth; return -999; } // guard against infinite recursion
            const int r = gSteamOrig ? gSteamOrig(v) : -1;
            --gDepth;
            return r;
        };
        auto ourHook = +[](int v) -> int {
            ++gOurCalls;
            if (++gDepth > gMaxDepth) { gMaxDepth = gDepth; }
            if (gDepth > 8) { --gDepth; return -999; }
            auto orig = reinterpret_cast<Fn>(gOurSlot.original);
            const int r = orig ? orig(v) : -1;
            --gDepth;
            return r;
        };
        auto lateOverlayHook = +[](int v) -> int {
            ++gLateCalls;
            if (++gDepth > gMaxDepth) { gMaxDepth = gDepth; }
            if (gDepth > 8) { --gDepth; return -999; }
            const int r = gLateOrig ? gLateOrig(v) : -1;
            --gDepth;
            return r;
        };

        void* fakeVtable[24]{};
        constexpr std::size_t kSlot = 22;
        fakeVtable[kSlot] = reinterpret_cast<void*>(realDxgi);

        // Steam overlay hooks CreateSwapChain at boot.
        auto simulateSteamOnCreateSwapChain = [&] {
            if (fakeVtable[kSlot] != reinterpret_cast<void*>(steamHook)) {
                gSteamOrig = reinterpret_cast<Fn>(fakeVtable[kSlot]);
                fakeVtable[kSlot] = reinterpret_cast<void*>(steamHook);
            }
        };

        // 1. Boot with DLSS-G: Steam hooks first, then PostFgPresentHook attaches.
        simulateSteamOnCreateSwapChain();
        CHECK(gOurSlot.Attach(fakeVtable, kSlot, reinterpret_cast<void*>(ourHook)));
        CHECK(fakeVtable[kSlot] == reinterpret_cast<void*>(ourHook));
        CHECK(gOurSlot.live);
        CHECK(reinterpret_cast<Fn>(fakeVtable[kSlot])(10) == 11);
        CHECK(gOurCalls == 1 && gSteamCalls == 1 && gRealCalls == 1 && gMaxDepth <= 2);

        // 2. Provider switch (DLSS-G -> XeFG): Detach restores vtable to Steam before
        // XeFG calls CreateSwapChainForHwnd, so Steam does NOT record ourHook as its original.
        CHECK(gOurSlot.Detach(fakeVtable, kSlot, reinterpret_cast<void*>(ourHook)));
        CHECK(!gOurSlot.live);
        CHECK(fakeVtable[kSlot] == reinterpret_cast<void*>(steamHook));
        simulateSteamOnCreateSwapChain();
        CHECK(gSteamOrig == realDxgi);
        CHECK(gOurSlot.Attach(fakeVtable, kSlot, reinterpret_cast<void*>(ourHook)));
        CHECK(reinterpret_cast<Fn>(fakeVtable[kSlot])(20) == 21);
        CHECK(gOurCalls == 2 && gSteamCalls == 2 && gRealCalls == 2 && gMaxDepth <= 2);

        // 3. Late-loading overlay chains on top of ourHook: Detach must leave the chain
        // intact with live==true so a subsequent Attach does NOT re-patch and form a cycle.
        gLateOrig = reinterpret_cast<Fn>(fakeVtable[kSlot]);
        fakeVtable[kSlot] = reinterpret_cast<void*>(lateOverlayHook);
        CHECK(!gOurSlot.Detach(fakeVtable, kSlot, reinterpret_cast<void*>(ourHook)));
        CHECK(gOurSlot.live);
        CHECK(fakeVtable[kSlot] == reinterpret_cast<void*>(lateOverlayHook));
        CHECK(gOurSlot.Attach(fakeVtable, kSlot, reinterpret_cast<void*>(ourHook)));
        CHECK(fakeVtable[kSlot] == reinterpret_cast<void*>(lateOverlayHook));
        CHECK(reinterpret_cast<Fn>(fakeVtable[kSlot])(30) == 31);
        CHECK(gLateCalls == 1 && gOurCalls == 3 && gSteamCalls == 3 && gRealCalls == 3 && gMaxDepth <= 3);
    }

    // Verifies BurstCadenceTracker distinguishes XeFG Flip Metering ON (paced 4.7-9.6 ms flips)
    // from DLSS-G RTX 50 HFM bursts (0.3-1.0 ms intra-burst + 23 ms gap), and exits burst mode
    // cleanly if the provider switches back to paced flips.
    void TestBurstCadenceTracker()
    {
        constexpr std::int64_t kFreq = 10'000'000; // 10 MHz QPC
        const auto msToQpc = [](double ms) -> std::int64_t {
            return static_cast<std::int64_t>(std::llround(ms * 10'000.0));
        };

        // 1. XeFG x3 with Flip Metering ON (real LoreRim log spacings): must NEVER enter burst mode
        //    and must advance k = 0, 1, 2, 0, 1, 2, 0, 1, 2 cleanly without resetting k=0 on every flip.
        BurstCadenceTracker xefg;
        const double xefgDts[] = { 0.0, 5.01, 6.59, 9.61, 4.97, 6.49, 9.10, 4.78, 6.77, 9.47 };
        std::int64_t t = msToQpc(1000.0);
        unsigned flipInBatch = 0;
        bool hasActive = false;
        const unsigned expectedK[] = { 0, 1, 2, 0, 1, 2, 0, 1, 2, 0 };
        for (std::size_t i = 0; i < std::size(xefgDts); ++i) {
            t += msToQpc(xefgDts[i]);
            const auto r = xefg.Observe(t, kFreq);
            CHECK(!r.inBurstMode);
            if (i > 0) { CHECK(!r.burstStart); }
            if (r.burstStart || !hasActive) {
                hasActive = true;
                flipInBatch = 0;
            }
            const unsigned k = flipInBatch++;
            CHECK(k == expectedK[i]);
            if (!r.inBurstMode && k + 1u >= 3u) {
                hasActive = false;
                flipInBatch = 0;
            }
        }

        // 2. DLSS-G x4 RTX 50 HFM bursts: tight < 2.2 ms intra-burst flips + 23 ms gaps.
        BurstCadenceTracker dlssg;
        const double dlssDts[] = { 0.0, 0.70, 0.60, 0.30, 23.00, 0.70, 0.60, 0.30, 23.00 };
        t = msToQpc(5000.0);
        hasActive = false;
        flipInBatch = 0;
        const unsigned expectedDlssK[] = { 0, 1, 2, 3, 0, 1, 2, 3, 0 };
        for (std::size_t i = 0; i < std::size(dlssDts); ++i) {
            t += msToQpc(dlssDts[i]);
            const auto r = dlssg.Observe(t, kFreq);
            if (i == 0) {
                CHECK(r.burstStart);
            } else if (i == 4 || i == 8) {
                CHECK(r.burstStart);
                CHECK(r.inBurstMode);
            } else {
                CHECK(!r.burstStart);
                CHECK(r.inBurstMode);
            }
            if (r.burstStart || !hasActive) {
                hasActive = true;
                flipInBatch = 0;
            }
            const unsigned k = flipInBatch++;
            CHECK(k == expectedDlssK[i]);
        }
        const double smoothedMs = static_cast<double>(dlssg.smoothedBurstQpc) * 1000.0 / static_cast<double>(kFreq);
        CHECK(smoothedMs > 23.5 && smoothedMs < 25.5);

        // 3. Switching back to paced flips (e.g. Flip Metering OFF: 8 ms, 8 ms, 8 ms) exits burst mode.
        t += msToQpc(8.0);
        (void)dlssg.Observe(t, kFreq);
        t += msToQpc(8.0);
        const auto rExit = dlssg.Observe(t, kFreq);
        CHECK(!rExit.inBurstMode);
        CHECK(dlssg.smoothedBurstQpc == 0);

        // 4. XeFG with allowBurstMode=false NEVER enters burst mode even on a 2.17 ms flip.
        BurstCadenceTracker xefgFast;
        const double xefgFastDts[] = { 0.0, 7.13, 7.89, 9.34, 2.17, 6.99, 7.87, 8.30, 2.92 };
        t = msToQpc(9000.0);
        for (std::size_t i = 0; i < std::size(xefgFastDts); ++i) {
            t += msToQpc(xefgFastDts[i]);
            const auto r = xefgFast.Observe(t, kFreq, false);
            CHECK(!r.inBurstMode);
            if (i > 0) { CHECK(!r.burstStart); }
        }

        // 5. DLSS-G 1-flip burst slip (21.31 ms gap -> 21.97 ms gap -> 0.76 ms intra-burst)
        //    must still emit burstStart=true on the 21.97 ms gap so k resets to 0.
        BurstCadenceTracker dlssgSlip;
        t = msToQpc(12000.0);
        (void)dlssgSlip.Observe(t, kFreq, true);
        t += msToQpc(0.5); (void)dlssgSlip.Observe(t, kFreq, true);
        t += msToQpc(21.31);
        const auto rGap1 = dlssgSlip.Observe(t, kFreq, true);
        CHECK(rGap1.burstStart && rGap1.inBurstMode);
        t += msToQpc(21.97);
        const auto rGap2 = dlssgSlip.Observe(t, kFreq, true);
        CHECK(rGap2.burstStart);
        t += msToQpc(0.76);
        const auto rRecover = dlssgSlip.Observe(t, kFreq, true);
        CHECK(!rRecover.burstStart && rRecover.inBurstMode);
    }

    // Verifies PacedMouseClock smooths uneven XeFG Flip Metering CPU submit intervals
    // (2.17 - 9.34 ms) into uniform scanout-paced mouse timestamps strictly <= nowQpc.
    void TestPacedMouseClock()
    {
        constexpr std::int64_t kFreq = 10'000'000;
        const auto msToQpc = [](double ms) -> std::int64_t {
            return static_cast<std::int64_t>(std::llround(ms * 10'000.0));
        };
        PacedMouseClock clock;
        // Real logged XeFG x4 Flip Metering CPU submit spacings (ms).
        const double dts[] = {
            0.0, 7.13, 7.89, 9.34, 2.17, 6.99, 7.87, 8.30, 2.92,
            6.86, 6.62, 7.60, 3.51, 6.80, 7.65, 7.28, 3.59
        };
        std::int64_t t = msToQpc(2000.0);
        std::int64_t prevClk = 0;
        double minStepMs = 1e9;
        double maxStepMs = 0.0;
        for (std::size_t i = 0; i < std::size(dts); ++i) {
            t += msToQpc(dts[i]);
            const std::int64_t clk = clock.Advance(t, kFreq);
            CHECK(clk <= t); // Never extrapolate into the future.
            if (i >= 5) {
                const double stepMs = static_cast<double>(clk - prevClk) * 1000.0 / static_cast<double>(kFreq);
                minStepMs = (std::min)(minStepMs, stepMs);
                maxStepMs = (std::max)(maxStepMs, stepMs);
            }
            prevClk = clk;
        }
        // Raw submit jitter was 7.17 ms (2.17 - 9.34 ms); PLL step spread must be tiny (< 1.5 ms).
        CHECK(minStepMs > 4.5 && maxStepMs < 8.0);
        CHECK((maxStepMs - minStepMs) < 1.5);
    }

    // Verifies blended hair object group (TargetGroup + 4 = 6) masks visible outer hair
    // in front of background while ignoring occluded entries behind scene depth, and
    // verifies snapshotSeq mask caching reuses the mask cleanly on subsequent flips.
    void TestBlendedHairMaskAndCacheReuse()
    {
        ComPtr<IDXGIFactory4> factory;
        if (FAILED(::CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) { return; }
        ComPtr<IDXGIAdapter> warpAdapter;
        if (FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warpAdapter)))) { return; }
        ComPtr<ID3D12Device> device;
        if (FAILED(::D3D12CreateDevice(warpAdapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)))) { return; }

        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        ComPtr<ID3D12CommandQueue> queue;
        CHECK(SUCCEEDED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))));
        ComPtr<ID3D12CommandAllocator> alloc;
        CHECK(SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))));
        ComPtr<ID3D12GraphicsCommandList> list;
        CHECK(SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&list))));
        ComPtr<ID3D12Fence> fence;
        CHECK(SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))));
        HANDLE fenceEvent = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);

        constexpr UINT kW = 128, kH = 128;
        auto createTex = [&](DXGI_FORMAT fmt, ComPtr<ID3D12Resource>& out) {
            D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_DEFAULT };
            D3D12_RESOURCE_DESC rd{};
            rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            rd.Width = kW; rd.Height = kH; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
            rd.Format = fmt; rd.SampleDesc.Count = 1;
            return SUCCEEDED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&out)));
        };
        auto uploadTex = [&](ID3D12Resource* dst, const void* srcData, UINT bpp, ComPtr<ID3D12Resource>& staging) {
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
            UINT rows{}; UINT64 rowBytes{}, totalBytes{};
            const auto desc = dst->GetDesc();
            device->GetCopyableFootprints(&desc, 0, 1, 0, &fp, &rows, &rowBytes, &totalBytes);
            D3D12_HEAP_PROPERTIES up{ D3D12_HEAP_TYPE_UPLOAD };
            D3D12_RESOURCE_DESC bd{};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = totalBytes; bd.Height = 1;
            bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            CHECK(SUCCEEDED(device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd,
                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&staging))));
            void* mapped = nullptr; D3D12_RANGE r{ 0, 0 };
            CHECK(SUCCEEDED(staging->Map(0, &r, &mapped)));
            for (UINT y = 0; y < rows; ++y) {
                std::memcpy(static_cast<std::uint8_t*>(mapped) + fp.Offset + static_cast<std::size_t>(y) * fp.Footprint.RowPitch,
                    static_cast<const std::uint8_t*>(srcData) + static_cast<std::size_t>(y) * kW * bpp, kW * bpp);
            }
            staging->Unmap(0, nullptr);
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition = { dst, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST };
            list->ResourceBarrier(1, &b);
            D3D12_TEXTURE_COPY_LOCATION dloc{ dst, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {} };
            D3D12_TEXTURE_COPY_LOCATION sloc{ staging.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, fp };
            list->CopyTextureRegion(&dloc, 0, 0, 0, &sloc, nullptr);
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            list->ResourceBarrier(1, &b);
        };

        auto packObj = [](float z, std::uint32_t grp) -> float {
            std::uint32_t bits = 0;
            std::memcpy(&bits, &z, sizeof(bits));
            bits = (bits & ~7u) | (grp & 7u);
            float out = 0.0f;
            std::memcpy(&out, &bits, sizeof(out));
            return out;
        };

        ComPtr<ID3D12Resource> hudless, depth, objects, dest;
        CHECK(createTex(DXGI_FORMAT_R8G8B8A8_UNORM, hudless));
        CHECK(createTex(DXGI_FORMAT_R32_FLOAT, depth));
        CHECK(createTex(DXGI_FORMAT_R32_FLOAT, objects));
        CHECK(createTex(DXGI_FORMAT_R8G8B8A8_UNORM, dest));

        std::vector<std::uint8_t> hudPixels(kW * kH * 4, 0);
        for (UINT y = 0; y < kH; ++y) {
            for (UINT x = 0; x < kW; ++x) {
                const std::size_t idx = (static_cast<std::size_t>(y) * kW + x) * 4;
                hudPixels[idx + 3] = 255;
                if (x >= 62 && x <= 66) { hudPixels[idx + 0] = 255; }
            }
        }
        // Standard non-inverted depth: smaller Z is closer.
        std::vector<float> depthPixels(kW * kH, 0.99f);
        std::vector<float> objPixels(kW * kH, 0.0f);
        for (UINT y = 20; y <= 30; ++y) {
            for (UINT x = 58; x <= 70; ++x) {
                // Visible blended 3P hair (group 6 = Player+4) at z=0.50 in front of background 0.99.
                objPixels[static_cast<std::size_t>(y) * kW + x] = packObj(0.50f, 6u);
            }
        }
        for (UINT y = 70; y <= 80; ++y) {
            for (UINT x = 58; x <= 70; ++x) {
                // Occluded blended 3P entry at z=0.995 behind scene depth 0.90 -> must NOT mask!
                depthPixels[static_cast<std::size_t>(y) * kW + x] = 0.90f;
                objPixels[static_cast<std::size_t>(y) * kW + x] = packObj(0.995f, 6u);
            }
        }

        ComPtr<ID3D12Resource> s1, s2, s3;
        uploadTex(hudless.Get(), hudPixels.data(), 4, s1);
        uploadTex(depth.Get(), depthPixels.data(), 4, s2);
        uploadTex(objects.Get(), objPixels.data(), 4, s3);

        const auto cam = MakeTestCamera(false, false);
        const auto rendered = ReconstructCameraRelativeMatrices(cam);
        const auto target = BuildRotatedCamera(cam, 5.0f * kDegToRad, 0.0f);

        WarpInputs in{};
        in.hudless = hudless.Get();
        in.depth = depth.Get();
        in.objects = objects.Get();
        in.objectMaskGroup = 2u; // 3P player
        in.destination = dest.Get();
        in.depthInverted = false;
        in.fillEdgesAndHoles = false;
        in.snapshotSeq = 42;
        in.noWarpDistance = 0.0f;
        in.maskMarginPx = 0;
        in.renderedCamera = cam;
        in.renderedWorldToView = rendered.worldToView;
        in.renderedViewToClip = rendered.viewToClip;
        in.targetWorldToView = target.worldToView;
        in.targetViewToClip = target.viewToClip;

        LatewarpPass pass;
        BackendMode used{};
        CHECK(pass.Record(device.Get(), list.Get(), 0, BackendMode::BuiltinShader, in, &used) == S_OK);
        // Second call with identical snapshotSeq=42 reuses cached maskTex_ without re-running mask pass.
        CHECK(pass.Record(device.Get(), list.Get(), 1, BackendMode::BuiltinShader, in, &used) == S_OK);

        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        UINT rows{}; UINT64 rowBytes{}, totalBytes{};
        const auto dstDesc = dest->GetDesc();
        device->GetCopyableFootprints(&dstDesc, 0, 1, 0, &fp, &rows, &rowBytes, &totalBytes);
        D3D12_HEAP_PROPERTIES rbHeap{ D3D12_HEAP_TYPE_READBACK };
        D3D12_RESOURCE_DESC rbDesc{};
        rbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rbDesc.Width = totalBytes; rbDesc.Height = 1;
        rbDesc.DepthOrArraySize = 1; rbDesc.MipLevels = 1; rbDesc.SampleDesc.Count = 1; rbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> readback;
        CHECK(SUCCEEDED(device->CreateCommittedResource(&rbHeap, D3D12_HEAP_FLAG_NONE, &rbDesc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback))));
        D3D12_RESOURCE_BARRIER toSrc{};
        toSrc.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toSrc.Transition = { dest.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE };
        list->ResourceBarrier(1, &toSrc);
        D3D12_TEXTURE_COPY_LOCATION srcLoc{ dest.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {} };
        D3D12_TEXTURE_COPY_LOCATION dstLoc{ readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, fp };
        list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
        CHECK(SUCCEEDED(list->Close()));

        ID3D12CommandList* lists[] = { list.Get() };
        queue->ExecuteCommandLists(1, lists);
        CHECK(SUCCEEDED(queue->Signal(fence.Get(), 1)));
        if (fence->GetCompletedValue() < 1) {
            CHECK(SUCCEEDED(fence->SetEventOnCompletion(1, fenceEvent)));
            ::WaitForSingleObject(fenceEvent, 10000);
        }
        ::CloseHandle(fenceEvent);

        const std::uint8_t* mapped = nullptr;
        D3D12_RANGE readRange{ 0, static_cast<SIZE_T>(totalBytes) };
        CHECK(SUCCEEDED(readback->Map(0, &readRange, reinterpret_cast<void**>(const_cast<std::uint8_t**>(&mapped)))));
        const auto pixelAt = [&](UINT x, UINT y) {
            return mapped + fp.Offset + static_cast<std::size_t>(y) * fp.Footprint.RowPitch + static_cast<std::size_t>(x) * 4;
        };

        auto rowRedCentroid = [&](UINT y) {
            double cx = 0.0, w = 0.0;
            for (UINT x = 0; x < kW; ++x) {
                const double r = pixelAt(x, y)[0];
                cx += static_cast<double>(x) * r;
                w += r;
            }
            return w > 200.0 ? (cx / w) : -1.0;
        };

        // Visible blended hair (y=25) must stay UNWARPED at x=64.
        CHECK(std::abs(rowRedCentroid(25) - 64.0) < 0.5);
        // Occluded blended entry (y=75) must WARP left with the world.
        const double expectedShiftPx = 0.5 * kW * std::tan(5.0f * kDegToRad) * rendered.viewToClip._11;
        CHECK(std::abs(rowRedCentroid(75) - (64.0 - expectedShiftPx)) < 1.5);

        const D3D12_RANGE noWrite{ 0, 0 };
        readback->Unmap(0, &noWrite);
        pass.ResetAfterRetirement();
    }

    // Verifies BgCache carries and fills disocclusion holes behind alpha-blended hair
    // (where DepthTex holds background depth 0.99 rather than hair depth, which previously
    // failed IsStrictlyFurther(0.99, 0.99) and caused hair-shaped heat-distortion smear).
    void TestBlendedHairDisocclusionBgCacheFill()
    {
        ComPtr<IDXGIFactory4> factory;
        if (FAILED(::CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) { return; }
        ComPtr<IDXGIAdapter> warpAdapter;
        if (FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warpAdapter)))) { return; }
        ComPtr<ID3D12Device> device;
        if (FAILED(::D3D12CreateDevice(warpAdapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)))) { return; }

        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        ComPtr<ID3D12CommandQueue> queue;
        CHECK(SUCCEEDED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))));
        ComPtr<ID3D12CommandAllocator> alloc;
        CHECK(SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))));
        ComPtr<ID3D12GraphicsCommandList> list;
        CHECK(SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&list))));
        ComPtr<ID3D12Fence> fence;
        CHECK(SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))));
        HANDLE fenceEvent = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);

        constexpr UINT kW = 128, kH = 128;
        auto createTex = [&](DXGI_FORMAT fmt, ComPtr<ID3D12Resource>& out) {
            D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_DEFAULT };
            D3D12_RESOURCE_DESC rd{};
            rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            rd.Width = kW; rd.Height = kH; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
            rd.Format = fmt; rd.SampleDesc.Count = 1;
            return SUCCEEDED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&out)));
        };
        auto uploadTex = [&](ID3D12Resource* dst, const void* srcData, UINT bpp, ComPtr<ID3D12Resource>& staging) {
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
            UINT rows{}; UINT64 rowBytes{}, totalBytes{};
            const auto desc = dst->GetDesc();
            device->GetCopyableFootprints(&desc, 0, 1, 0, &fp, &rows, &rowBytes, &totalBytes);
            D3D12_HEAP_PROPERTIES up{ D3D12_HEAP_TYPE_UPLOAD };
            D3D12_RESOURCE_DESC bd{};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = totalBytes; bd.Height = 1;
            bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            CHECK(SUCCEEDED(device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd,
                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&staging))));
            void* mapped = nullptr; D3D12_RANGE r{ 0, 0 };
            CHECK(SUCCEEDED(staging->Map(0, &r, &mapped)));
            for (UINT y = 0; y < rows; ++y) {
                std::memcpy(static_cast<std::uint8_t*>(mapped) + fp.Offset + static_cast<std::size_t>(y) * fp.Footprint.RowPitch,
                    static_cast<const std::uint8_t*>(srcData) + static_cast<std::size_t>(y) * kW * bpp, kW * bpp);
            }
            staging->Unmap(0, nullptr);
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition = { dst, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST };
            list->ResourceBarrier(1, &b);
            D3D12_TEXTURE_COPY_LOCATION dloc{ dst, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {} };
            D3D12_TEXTURE_COPY_LOCATION sloc{ staging.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, fp };
            list->CopyTextureRegion(&dloc, 0, 0, 0, &sloc, nullptr);
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            list->ResourceBarrier(1, &b);
        };
        auto packObj = [](float z, std::uint32_t grp) -> float {
            std::uint32_t bits = 0;
            std::memcpy(&bits, &z, sizeof(bits));
            bits = (bits & ~7u) | (grp & 7u);
            float out = 0.0f;
            std::memcpy(&out, &bits, sizeof(out));
            return out;
        };

        ComPtr<ID3D12Resource> color1, color2, depthAllFar, obj1, obj2, dest;
        CHECK(createTex(DXGI_FORMAT_R8G8B8A8_UNORM, color1));
        CHECK(createTex(DXGI_FORMAT_R8G8B8A8_UNORM, color2));
        CHECK(createTex(DXGI_FORMAT_R32_FLOAT, depthAllFar));
        CHECK(createTex(DXGI_FORMAT_R32_FLOAT, obj1));
        CHECK(createTex(DXGI_FORMAT_R32_FLOAT, obj2));
        CHECK(createTex(DXGI_FORMAT_R8G8B8A8_UNORM, dest));

        // Depth is uniform 0.99 everywhere (alpha-blended hair does not write scene depth!).
        std::vector<float> farDepth(kW * kH, 0.99f);

        // Frame 1 (camera 0 deg): clean GREEN background everywhere; hair masked far right (x=96..112).
        std::vector<std::uint8_t> px1(kW * kH * 4, 0);
        std::vector<float> o1(kW * kH, 0.0f);
        for (UINT y = 0; y < kH; ++y) {
            for (UINT x = 0; x < kW; ++x) {
                const std::size_t i = (static_cast<std::size_t>(y) * kW + x) * 4;
                px1[i + 1] = 255; px1[i + 3] = 255;
                if (x >= 96 && x <= 112) {
                    px1[i + 0] = 255; px1[i + 1] = 0; // RED hair
                    o1[static_cast<std::size_t>(y) * kW + x] = packObj(0.50f, 6u);
                }
            }
        }

        // Frame 2 (camera +5 deg): blended hair sits over x=56..72 (where Frame 1 saw GREEN!).
        // Paint unmasked area BLUE so only BgCache (carrying Frame 1's GREEN) can fill the hole GREEN.
        std::vector<std::uint8_t> px2(kW * kH * 4, 0);
        std::vector<float> o2(kW * kH, 0.0f);
        for (UINT y = 0; y < kH; ++y) {
            for (UINT x = 0; x < kW; ++x) {
                const std::size_t i = (static_cast<std::size_t>(y) * kW + x) * 4;
                if (x >= 56 && x <= 72) {
                    px2[i + 0] = 255; px2[i + 3] = 255; // RED blended hair
                    o2[static_cast<std::size_t>(y) * kW + x] = packObj(0.50f, 6u);
                } else {
                    px2[i + 2] = 255; px2[i + 3] = 255; // BLUE world
                }
            }
        }

        ComPtr<ID3D12Resource> s1, s2, s3, s4, s5;
        uploadTex(color1.Get(), px1.data(), 4, s1);
        uploadTex(color2.Get(), px2.data(), 4, s2);
        uploadTex(depthAllFar.Get(), farDepth.data(), 4, s3);
        uploadTex(obj1.Get(), o1.data(), 4, s4);
        uploadTex(obj2.Get(), o2.data(), 4, s5);

        const auto cam1 = MakeTestCamera(false, false);
        const auto m1 = ReconstructCameraRelativeMatrices(cam1);
        sl::Constants cam2 = cam1;
        const float c5 = std::cos(-5.0f * kDegToRad);
        const float s5r = std::sin(-5.0f * kDegToRad);
        cam2.cameraFwd = { -s5r, c5, 0.0f };
        cam2.cameraRight = { c5, s5r, 0.0f };
        const auto m2 = ReconstructCameraRelativeMatrices(cam2);
        // Warp Frame 2 right by +5 deg (so pixels at x=50..55 look back into hair mask x=56..72!).
        const auto target2 = BuildRotatedCamera(cam2, 5.0f * kDegToRad, 0.0f);

        LatewarpPass pass;
        BackendMode used{};

        // Step 1: prime BgCache with Frame 1 (GREEN background everywhere except x=96..112).
        WarpInputs in1{};
        in1.hudless = color1.Get();
        in1.depth = depthAllFar.Get();
        in1.objects = obj1.Get();
        in1.objectMaskGroup = 2u;
        in1.destination = dest.Get();
        in1.fillEdgesAndHoles = true;
        in1.snapshotSeq = 1;
        in1.maskMarginPx = 0;
        in1.bgSourceColor = color1.Get();
        in1.bgSourceDepth = depthAllFar.Get();
        in1.bgSourceCamera = cam1;
        in1.bgSourceSeq = 1;
        in1.hasBgSource = true;
        in1.renderedCamera = cam1;
        in1.renderedWorldToView = m1.worldToView;
        in1.renderedViewToClip = m1.viewToClip;
        in1.targetWorldToView = m1.worldToView;
        in1.targetViewToClip = m1.viewToClip;
        CHECK(pass.Record(device.Get(), list.Get(), 0, BackendMode::BuiltinShader, in1, &used) == S_OK);

        // Step 2: Frame 2 updates BgCache (carrying Frame 1's GREEN behind x=56..72 hair!) and warps.
        WarpInputs in2 = in1;
        in2.hudless = color2.Get();
        in2.objects = obj2.Get();
        in2.snapshotSeq = 2;
        in2.bgSourceColor = color2.Get();
        in2.bgSourceCamera = cam2;
        in2.bgSourceSeq = 2;
        in2.renderedCamera = cam2;
        in2.renderedWorldToView = m2.worldToView;
        in2.renderedViewToClip = m2.viewToClip;
        in2.targetWorldToView = target2.worldToView;
        in2.targetViewToClip = target2.viewToClip;
        CHECK(pass.Record(device.Get(), list.Get(), 1, BackendMode::BuiltinShader, in2, &used) == S_OK);

        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        UINT rows{}; UINT64 rowBytes{}, totalBytes{};
        const auto dstDesc = dest->GetDesc();
        device->GetCopyableFootprints(&dstDesc, 0, 1, 0, &fp, &rows, &rowBytes, &totalBytes);
        D3D12_HEAP_PROPERTIES rbHeap{ D3D12_HEAP_TYPE_READBACK };
        D3D12_RESOURCE_DESC rbDesc{};
        rbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rbDesc.Width = totalBytes; rbDesc.Height = 1;
        rbDesc.DepthOrArraySize = 1; rbDesc.MipLevels = 1; rbDesc.SampleDesc.Count = 1; rbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> readback;
        CHECK(SUCCEEDED(device->CreateCommittedResource(&rbHeap, D3D12_HEAP_FLAG_NONE, &rbDesc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback))));
        D3D12_RESOURCE_BARRIER toSrc{};
        toSrc.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toSrc.Transition = { dest.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE };
        list->ResourceBarrier(1, &toSrc);
        D3D12_TEXTURE_COPY_LOCATION srcLoc{ dest.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {} };
        D3D12_TEXTURE_COPY_LOCATION dstLoc{ readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, fp };
        list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
        CHECK(SUCCEEDED(list->Close()));

        ID3D12CommandList* lists[] = { list.Get() };
        queue->ExecuteCommandLists(1, lists);
        CHECK(SUCCEEDED(queue->Signal(fence.Get(), 1)));
        if (fence->GetCompletedValue() < 1) {
            CHECK(SUCCEEDED(fence->SetEventOnCompletion(1, fenceEvent)));
            ::WaitForSingleObject(fenceEvent, 10000);
        }
        ::CloseHandle(fenceEvent);

        const std::uint8_t* mapped = nullptr;
        D3D12_RANGE readRange{ 0, static_cast<SIZE_T>(totalBytes) };
        CHECK(SUCCEEDED(readback->Map(0, &readRange, reinterpret_cast<void**>(const_cast<std::uint8_t**>(&mapped)))));
        const auto pixelAt = [&](UINT x, UINT y) {
            return mapped + fp.Offset + static_cast<std::size_t>(y) * fp.Footprint.RowPitch + static_cast<std::size_t>(x) * 4;
        };

        // Pixel at (52, 64) is unmasked right beside the blended hair (x=56..72), and its
        // source UV lands inside the hair mask! BgCache must fill it GREEN (NOT RED hair or BLUE fallback).
        const auto* holePx = pixelAt(52, 64);
        CHECK(holePx[0] < 15 && holePx[1] > 235 && holePx[2] < 15);

        const D3D12_RANGE noWrite{ 0, 0 };
        readback->Unmap(0, &noWrite);
        pass.ResetAfterRetirement();
    }
}

int main()
{
    TestSettingsRoundTrip();
    TestRuntimeProbe();
    TestCameraMath();
    TestSensitivityCalibration();
    TestMouseOnlyFgFormula();
    TestThirdPersonOrbitMath();
    TestTimestampedMouseRing();
    TestNgxParameterContract();
    for (auto hud : {HudCase::Layer, HudCase::Composited, HudCase::Generated, HudCase::NvidiaFinish}) {
        TestD3D12WarpExecution(hud);
    }
    TestRollingBgCacheHoleFill();
    TestRollingBgCacheHoleFill(Drop::InvalidMatrix);
    TestRollingBgCacheHoleFill(Drop::MissingNgx);
    TestDonorMatrixAndLeadCap();
    TestVtableRehookNoCycle();
    TestBurstCadenceTracker();
    TestPacedMouseClock();
    TestBlendedHairMaskAndCacheReuse();
    TestBlendedHairDisocclusionBgCacheFill();
    TestConcurrentMouseHistory();
    TestDialogueMouseInput();
    TestPostFgLifecycle();

    if (gFailures) {
        std::fprintf(stderr, "Reflex2LatewarpTests FAILED (%d failures)\n", gFailures);
        return 1;
    }
    std::printf("Reflex2LatewarpTests PASSED\n");
    return 0;
}
