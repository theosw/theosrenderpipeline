#include "FrameGen/SourceFrameGeneration.h"
#include "FrameGen/SourceDLSSGMFG.h"
#include "UserSettings.h"
#include <SimpleIni.h>
#include "OverlayHotkeys.h"
#include "NvidiaBaselinePolicy.h"
#include "FrameGen/NRRenderSize.h"
#include <cmath>
#include <iostream>
#include <process.h>
#include <stdexcept>

namespace {
void Require(bool value, const char* message)
{
    if (!value) { throw std::runtime_error(message); }
}
void CheckRoute(bool requested, midpoint_fix::AdapterKind adapter,
    TheosRenderPipeline::SourceDLSSG::MFGRoute expected)
{
    TheosRenderPipeline::SourceDLSSG::MFGSnapshot route;
    route.requested = requested;
    Require(route.SelectRoute(adapter) && route.route == expected, "wrong physical-adapter route");
    Require(route.adapter == adapter, "diagnostics lost the observed adapter");
    Require(!route.Ready(), "route selection alone must not establish patch readiness");
}
}

int main(int argc, char** argv)
{
    try {
        {
            using namespace TheosRenderPipeline;
            using namespace NeuralRendering;
            CSimpleIniA ini;
            Require(ini.LoadFile(argv[1]) >= 0, "load packaged startup defaults for NR-off allocation");
            auto preferences = SourceDLSSG::LoadPreferences(ini);
            Require(!preferences.neuralEnabled, "packaged NR starts off");
            struct Placement { bool enabled, beforeUpscaling; } nr{preferences.neuralEnabled, preferences.neuralBeforeUpscaling};
            const FrameExtent nominal{753,424}, output{1280,720};
            const UpscalerInputResolution range{nominal,{640,360},output};
            const auto allocated = SelectNRFriendlyRenderSize(nominal,output,range,StartupRenderSizePolicy(true,true,nr,2));
            Require(allocated.width == 768 && allocated.height == 432, "NR-off startup reserves qualified extent");
            const auto bias = std::log2(float(allocated.width) / output.width);
            for (const bool enabled : {false,true,false}) {
                preferences.neuralEnabled = enabled;
                SourceDLSSG::StorePreferences(ini,preferences);
                std::string bytes; ini.Save(bytes);
                CSimpleIniA reload; Require(reload.LoadData(bytes.c_str()) >= 0,"reload startup preferences");
                preferences = SourceDLSSG::LoadPreferences(reload);
                const auto restored = ReloadNRRenderSizeMipBias(0.0f,true,true,true,bias);
                Require(preferences.neuralEnabled == enabled && std::abs(restored - std::log2(0.6f)) < 0.00001f &&
                    allocated.width == 768 && allocated.height == 432, "NR off/on/reload preserves allocation and XeSS bias");
                Require(ReloadNRRenderSizeMipBias(-0.25f,false,true,true,bias) == -0.25f, "manual mip bias survives reload");
                Require(ReloadNRRenderSizeMipBias(0.0f,true,true,false,bias) == 0.0f, "pending upscaler cannot publish computed bias");
            }
        }
        CSimpleIniA intel;
        intel.SetLongValue("Settings", "UpscaleType", XeSS);
        using TheosRenderPipeline::IgnoredLegacySettings;
        using TheosRenderPipeline::SupportedUpscaleType;
        Require(IgnoredLegacySettings(intel).empty(), "XeSS is admitted without selecting a legacy renderer");
        intel.SetLongValue("Settings", "UpscaleType", FSR);
        Require(IgnoredLegacySettings(intel).empty(), "FSR survives the actual SKSE startup admission check");
        Require(!UsesNvidiaUpscaler(FSR) && !UsesNvidiaUpscaler(XeSS) && UsesNvidiaUpscaler(DLSS) && UsesNvidiaUpscaler(DLAA),
            "FSR/XeSS startup skips the DLSS runtime preload without changing NVIDIA startup");
        // Old selectors no longer close Skyrim: they are named and ignored for the session.
        intel.SetBoolValue("Settings", "EnableUpscaler", false);
        Require(IgnoredLegacySettings(intel) == "Settings/EnableUpscaler", "a disabled world upscaler is ignored and named");
        intel.SetBoolValue("Settings", "EnableUpscaler", true);
        for (int legacy : {1, 2, -1, 7}) {
            intel.SetLongValue("Settings", "UpscaleType", legacy);
            Require(IgnoredLegacySettings(intel) == "Settings/UpscaleType" && SupportedUpscaleType(legacy) == DLSS,
                "legacy FSR/XeSS probe modes and unknown modes are named and start as DLSS");
        }
        for (int mode : {DLSS, DLAA, XeSS, FSR, FSR4}) { Require(SupportedUpscaleType(mode) == mode, "supported modes are kept"); }
        {
            CSimpleIniA legacy;
            Require(IgnoredLegacySettings(legacy).empty(), "missing legacy selectors are not reported");
            legacy.SetBoolValue("Experimental", "PureDarkFullDelegation", true);
            legacy.SetLongValue("Experimental", "FrameGenerationBackend", 2);
            legacy.SetBoolValue("Experimental", "SourceDLSSGBackend", false);
            legacy.SetLongValue("Experimental", "X3PresentationMode", 1);
            legacy.SetBoolValue("Experimental", "EnableX3Presentation", true);
            legacy.SetLongValue("Experimental", "NeuralRenderingStartupMode", 2);
            legacy.SetBoolValue("Experimental", "EnableXessCapabilityProbe", true);
            legacy.SetBoolValue("Experimental", "EnableNeuralRenderingCapabilityProbe", true);
            legacy.SetBoolValue("Debug", "AutoABTest", true);
            Require(IgnoredLegacySettings(legacy) == "Experimental/PureDarkFullDelegation, Experimental/FrameGenerationBackend, "
                "Experimental/SourceDLSSGBackend, Experimental/X3PresentationMode, Experimental/EnableX3Presentation, "
                "Experimental/NeuralRenderingStartupMode, Experimental/EnableXessCapabilityProbe, "
                "Experimental/EnableNeuralRenderingCapabilityProbe, Debug/AutoABTest", "every retired selector is named, in file order");
            std::string before, after;
            legacy.Save(before);
            (void)IgnoredLegacySettings(legacy);
            legacy.Save(after);
            Require(before == after, "reporting the old keys leaves the settings untouched");
        }
        Require(argc == 2, "expected packaged INI path");
        auto& owner = *SourceFrameGeneration::GetSingleton();
        CSimpleIniA packaged;
        Require(packaged.LoadFile(argv[1]) >= 0, "packaged INI must load");
        {
            using namespace TheosRenderPipeline;
            const UserSettings::Paths paths{argv[1], std::filesystem::temp_directory_path() /
                ("TRPStartupMotion-" + std::to_string(_getpid()) + ".User.ini")};
            owner.LoadStartupPreferences(packaged);
            Require(!owner.settings.sourceDLSSG.bottledMotionVectors, "packaged Bottled motion starts off");
            for (const bool enabled : {true, false}) {
                auto preferences = owner.settings.sourceDLSSG;
                preferences.bottledMotionVectors = enabled;
                CSimpleIniA edits;
                SourceDLSSG::StorePreferences(edits, preferences);
                Require(UserSettings::Save(edits, paths), "save Bottled motion to a user override");
                CSimpleIniA restart;
                Require(UserSettings::Load(restart, paths) >= 0, "reload packaged and user settings");
                owner.LoadStartupPreferences(restart);
                Require(owner.settings.sourceDLSSG.bottledMotionVectors == enabled, "Bottled motion survives restart");
            }
            std::filesystem::remove(paths.user);
        }
        using TheosRenderPipeline::Overlay::LoadNRHotkeysEnabled;
        Require(!LoadNRHotkeysEnabled(packaged), "packaged NR shortcuts default off");
        CSimpleIniA hotkeys;
        Require(!LoadNRHotkeysEnabled(hotkeys), "old INIs without the key disable NR shortcuts");
        hotkeys.SetBoolValue("Hotkeys", "EnableNRHotkeys", true);
        Require(LoadNRHotkeysEnabled(hotkeys), "explicit NR shortcut opt-in respected");
        hotkeys.SetBoolValue("Hotkeys", "EnableNRHotkeys", false);
        Require(!LoadNRHotkeysEnabled(hotkeys), "explicit NR shortcut opt-out respected");
        using namespace TheosRenderPipeline::NeuralRendering;
        Require(!LoadReconstruction(packaged,"SourceDLSSG").peripheralCompression,
            "peripheral experiment must remain off in packages");
        CSimpleIniA spatial;
        Require(!LoadReconstruction(spatial,"SourceDLSSG").peripheralCompression,"old INIs must retain uniform NR");
        auto reconstruction=LoadReconstruction(spatial,"SourceDLSSG");
        Require(!reconstruction.fusedPreparation,"missing preparation key defaults off");
        Require(!LoadReconstruction(packaged,"SourceDLSSG").fusedPreparation,"combined preparation remains off in packages");
        reconstruction.fusedPreparation=true;
        reconstruction.peripheralCompression=true; reconstruction.inputScale=.5f;
        StoreReconstruction(spatial,"SourceDLSSG",reconstruction);
        Require(LoadReconstruction(spatial,"SourceDLSSG")==reconstruction,"peripheral layout survives save/load");
        auto separate=reconstruction; separate.fusedPreparation=false;
        Require(!SameReconstructionResources(reconstruction,separate),"preparation toggle requires retired recreation");
        spatial.SetBoolValue("SourceDLSSG","NRFusedPreparation",false);
        Require(!LoadReconstruction(spatial,"SourceDLSSG").fusedPreparation,"explicit preparation opt-out wins");
        spatial.SetBoolValue("SourceDLSSG","NRPeripheralCompression",false);
        Require(!LoadReconstruction(spatial,"SourceDLSSG").peripheralCompression,"explicit spatial opt-out wins");
        // The package requests hardware defaults; saved explicit values resolve only once.
        owner.LoadStartupPreferences(packaged);
        Require(owner.settings.neuralBackendAutomatic && owner.settings.neuralInputAutomatic,
            "fresh package requests adapter-specific NR defaults");
        TheosRenderPipeline::SourceDLSSG::ApplyNeuralHardwareDefaults(owner.settings.sourceDLSSG, true,
            owner.settings.neuralBackendAutomatic, owner.settings.neuralInputAutomatic);
        Require(owner.settings.sourceDLSSG.neuralBackend == Backend::HIP &&
            owner.settings.sourceDLSSG.neuralReconstruction.inputScale == .5f &&
            owner.settings.sourceDLSSG.amdNRWaitForNetwork, "Radeon starts with HIP, half input and Regular");
        CSimpleIniA chosenNR;
        owner.settings.sourceDLSSG.neuralBackend = Backend::Vulkan;
        owner.settings.sourceDLSSG.neuralReconstruction.inputScale = .75f;
        owner.settings.sourceDLSSG.amdNRWaitForNetwork = false;
        TheosRenderPipeline::SourceDLSSG::StorePreferences(chosenNR, owner.settings.sourceDLSSG);
        owner.LoadStartupPreferences(chosenNR);
        Require(!owner.settings.neuralBackendAutomatic && !owner.settings.neuralInputAutomatic,
            "saved choices are explicit startup preferences");
        TheosRenderPipeline::SourceDLSSG::ApplyNeuralHardwareDefaults(owner.settings.sourceDLSSG, true,
            owner.settings.neuralBackendAutomatic, owner.settings.neuralInputAutomatic);
        Require(owner.settings.sourceDLSSG.neuralBackend == Backend::Vulkan &&
            owner.settings.sourceDLSSG.neuralReconstruction.inputScale == .75f &&
            !owner.settings.sourceDLSSG.amdNRWaitForNetwork, "restart preserves backend, input and execution choices");
        owner.LoadStartupPreferences(packaged);
        const std::string configuredStreamline = packaged.GetValue("Experimental", "SourceDLSSGStreamlineDirectory", "");
        const std::string configuredNeural = packaged.GetValue("Experimental", "NeuralRenderingRuntimePath", "");
        const std::filesystem::path firstRoot = "C:/First Game/Data/SKSE/Plugins";
        const std::filesystem::path movedRoot = "D:/Moved Game/Data/SKSE/Plugins";
        Require(!configuredStreamline.empty() && !configuredNeural.empty(), "packaged runtime paths present");
        Require(TheosRenderPipeline::SourceDLSSG::IsAutomaticNeuralRuntime(configuredNeural), "packaged NR runtime is Automatic");
        owner.ResolveRuntimePaths(firstRoot);
        Require(std::filesystem::path(owner.settings.sourceDLSSGStreamlineDirectory).is_absolute() &&
            std::filesystem::path(owner.settings.neuralRenderingRuntimePath).is_absolute(), "runtime uses resolved paths");
        // Exercise the same load -> resolve -> save -> reload sequence as startup
        // followed by Save as default, including a new settings file.
        for (const bool seed : {false, true}) {
            CSimpleIniA savedPaths;
            if (!seed) { Require(savedPaths.LoadFile(argv[1]) >= 0, "reload packaged settings"); }
            owner.StoreRuntimePaths(savedPaths);
            std::string serialized;
            Require(savedPaths.Save(serialized) >= 0, "save runtime paths");
            CSimpleIniA pathsReloaded;
            Require(pathsReloaded.LoadData(serialized.c_str()) >= 0, "reload saved paths");
            Require(std::string(pathsReloaded.GetValue("Experimental", "SourceDLSSGStreamlineDirectory")) == configuredStreamline &&
                std::string(pathsReloaded.GetValue("Experimental", "NeuralRenderingRuntimePath")) == configuredNeural,
                "saving must preserve packaged relative spellings");
            owner.LoadStartupPreferences(pathsReloaded);
            owner.ResolveRuntimePaths(movedRoot);
            Require(owner.settings.sourceDLSSGStreamlineDirectory == (movedRoot / configuredStreamline).lexically_normal().string() &&
                owner.settings.neuralRenderingRuntimePath ==
                    (movedRoot / TheosRenderPipeline::SourceDLSSG::kDefaultNeuralRuntime).lexically_normal().string(),
                "saved relative paths follow a moved installation");
        }
        CSimpleIniA absolutePaths;
        absolutePaths.SetValue("Experimental", "SourceDLSSGStreamlineDirectory", "E:/Custom/Streamline");
        absolutePaths.SetValue("Experimental", "NeuralRenderingRuntimePath", "E:/Custom/nvngx_dlssnr.dll");
        owner.LoadStartupPreferences(absolutePaths);
        owner.ResolveRuntimePaths(firstRoot);
        CSimpleIniA absoluteSaved;
        owner.StoreRuntimePaths(absoluteSaved);
        Require(owner.settings.sourceDLSSGStreamlineDirectory == "E:/Custom/Streamline" &&
            std::string(absoluteSaved.GetValue("Experimental", "NeuralRenderingRuntimePath")) == "E:/Custom/nvngx_dlssnr.dll",
            "intentional absolute runtime paths preserved");
        absoluteSaved.SetValue("Experimental", "NeuralRenderingRuntimePath", "F:/Edited/nvngx_dlssnr.dll");
        owner.StoreRuntimePaths(absoluteSaved);
        Require(std::string(absoluteSaved.GetValue("Experimental", "NeuralRenderingRuntimePath")) == "F:/Edited/nvngx_dlssnr.dll",
            "menu save must not undo a startup path edited on disk");
        owner.LoadStartupPreferences(packaged);
        Require(owner.settings.sourceDLSSGMFGUnlock && owner.settings.sourceDLSSGMFGUnlockPresent,
            "package must explicitly enable compatibility");

        CSimpleIniA composition;
        composition.SetLongValue("Experimental", "NativeUICompositionMode", 1);
        owner.StoreUIComposition(composition);
        Require(composition.GetLongValue("Experimental", "NativeUICompositionMode", -1) == 1,
            "menu save preserves explicit composition edit made after startup");
        composition.Delete("Experimental", "NativeUICompositionMode");
        composition.SetLongValue("Experimental", "PureDarkHUDFixMethod", 1);
        owner.StoreUIComposition(composition);
        Require(composition.GetLongValue("Experimental", "NativeUICompositionMode", -1) == 1 &&
            !composition.GetValue("Experimental", "PureDarkHUDFixMethod", nullptr),
            "migrate legacy on-disk composition choice before removing old key");
        composition.Delete("Experimental", "NativeUICompositionMode");
        owner.StoreUIComposition(composition);
        Require(composition.GetLongValue("Experimental", "NativeUICompositionMode", -1) == owner.settings.nativeUICompositionMode,
            "seed missing composition choice from startup snapshot");

        CSimpleIniA older;
        older.SetBoolValue("FrameGeneration", "Enabled", false);
        older.SetLongValue("SourceDLSSG", "GeneratedFrames", 3);
        older.SetBoolValue("SourceDLSSG", "NeuralRenderingEnabled", true);
        owner.LoadStartupPreferences(older);
        Require(owner.settings.sourceDLSSGMFGUnlock && !owner.settings.sourceDLSSGMFGUnlockPresent,
            "missing key must use packaged true default");
        Require(!owner.RuntimeInterpolationRequested(), "compatibility must not enable interpolation");
        Require(owner.settings.sourceDLSSG.generation.generatedFrames == 3 && owner.settings.sourceDLSSG.neuralEnabled,
            "compatibility migration must retain MFG and NR preferences");
        owner.StoreCompatibilityPreference(older);
        std::string saved;
        Require(older.Save(saved) >= 0, "serialize migrated INI");
        CSimpleIniA reloaded;
        Require(reloaded.LoadData(saved.c_str()) >= 0, "reload migrated INI");
        owner.LoadStartupPreferences(reloaded);
        Require(owner.settings.sourceDLSSGMFGUnlock && owner.settings.sourceDLSSGMFGUnlockPresent,
            "saving must persist the missing startup preference");

        for (const char* value : {"false", "0", "off", "true", "1", "on"}) {
            CSimpleIniA explicitIni;
            explicitIni.SetValue("Experimental", "SourceDLSSGMFGUnlock", value);
            const bool expected = explicitIni.GetBoolValue("Experimental", "SourceDLSSGMFGUnlock", true);
            owner.LoadStartupPreferences(explicitIni);
            Require(owner.settings.sourceDLSSGMFGUnlock == expected && owner.settings.sourceDLSSGMFGUnlockPresent,
                "explicit startup preference must be respected");
            owner.StoreCompatibilityPreference(explicitIni);
            Require(std::string(explicitIni.GetValue("Experimental", "SourceDLSSGMFGUnlock")) == value,
                "save must retain explicit preference spelling/value");
        }
        reloaded.SetBoolValue("Experimental", "SourceDLSSGMFGUnlock", true);
        owner.LoadStartupPreferences(reloaded);
        reloaded.SetBoolValue("Experimental", "SourceDLSSGMFGUnlock", false);
        owner.StoreCompatibilityPreference(reloaded);
        Require(!reloaded.GetBoolValue("Experimental", "SourceDLSSGMFGUnlock", true),
            "save must not replace an on-disk opt-out edited during this session");

        using enum midpoint_fix::AdapterKind;
        using enum TheosRenderPipeline::SourceDLSSG::MFGRoute;
        CheckRoute(true, Ampere, AmpereUnlock);
        CheckRoute(true, Turing, TuringUnlock);
        CheckRoute(false, Turing, Native);
        CheckRoute(true, Ada, AdaUnlock);
        CheckRoute(true, Other, Native);
        for (const auto adapter : {Ampere, Ada, Other, Unavailable}) { CheckRoute(false, adapter, Native); }
        TheosRenderPipeline::SourceDLSSG::MFGSnapshot unresolved;
        unresolved.requested = true;
        Require(unresolved.SelectRoute(Unavailable) && unresolved.route == Native && !unresolved.adapterVerified &&
            !unresolved.UsesCompatibilityUnlock(), "unidentified GPU takes NVIDIA's own route without TRP's unlocks");
        std::cout << "PASS: startup defaults, persistence, explicit opt-out and adapter routing\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
