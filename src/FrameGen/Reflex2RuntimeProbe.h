#pragma once

#include "../PluginPaths.h"
#include "Reflex2Settings.h"

#include <Windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

namespace TheosRenderPipeline::Reflex2
{
    // Known NVIDIA Latewarp runtime (NGX feature 15, rel_310_7 / v310.7.0).
    inline constexpr auto kKnownRuntime31070Hash =
        "4CD075C1602458F731480DB39C8C84965FB15C36E77C5ECC3304A6C199A893D2";

    enum class RuntimeBuild
    {
        None,
        Launch31070,
        Custom,
    };

    struct RuntimeProbeResult
    {
        RuntimeBuild build{ RuntimeBuild::None };
        std::filesystem::path path;
        std::uint64_t size{};
        std::string sha256;
        std::string summary;
        std::string rejectionReason;
        bool restartRequired{};

        bool Available() const { return build != RuntimeBuild::None; }
        bool CanInitialize() const { return Available() && !restartRequired; }
    };

    namespace detail
    {
        inline bool ComputeFileSha256(const std::filesystem::path& path, std::uint64_t& outSize, std::string& outHex)
        {
            outSize = 0;
            outHex.clear();
            std::ifstream stream(path, std::ios::binary);
            if (!stream) { return false; }

            BCRYPT_ALG_HANDLE alg{};
            BCRYPT_HASH_HANDLE hash{};
            if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) { return false; }
            struct Guard {
                BCRYPT_ALG_HANDLE& a;
                BCRYPT_HASH_HANDLE& h;
                ~Guard() {
                    if (h) { BCryptDestroyHash(h); }
                    if (a) { BCryptCloseAlgorithmProvider(a, 0); }
                }
            } guard{ alg, hash };

            DWORD hashObjectSize = 0;
            DWORD digestSize = 0;
            DWORD written = 0;
            if (BCryptGetProperty(alg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&hashObjectSize), sizeof(hashObjectSize), &written, 0) < 0 ||
                BCryptGetProperty(alg, BCRYPT_HASH_LENGTH, reinterpret_cast<PUCHAR>(&digestSize), sizeof(digestSize), &written, 0) < 0 ||
                digestSize != 32) {
                return false;
            }
            std::vector<UCHAR> hashObject(hashObjectSize);
            if (BCryptCreateHash(alg, &hash, hashObject.data(), hashObjectSize, nullptr, 0, 0) < 0) { return false; }

            std::array<char, 65536> buffer{};
            while (stream) {
                stream.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
                const auto got = stream.gcount();
                if (got > 0) {
                    outSize += static_cast<std::uint64_t>(got);
                    if (BCryptHashData(hash, reinterpret_cast<PUCHAR>(buffer.data()), static_cast<ULONG>(got), 0) < 0) {
                        return false;
                    }
                }
            }
            if (!stream.eof()) { return false; }

            std::array<UCHAR, 32> digest{};
            if (BCryptFinishHash(hash, digest.data(), static_cast<ULONG>(digest.size()), 0) < 0) { return false; }

            static constexpr char kHex[] = "0123456789ABCDEF";
            outHex.reserve(64);
            for (const UCHAR byte : digest) {
                outHex.push_back(kHex[byte >> 4]);
                outHex.push_back(kHex[byte & 0x0F]);
            }
            return true;
        }
    }

    // Only inspect explicit user paths and local TRP drop-ins. Never look in other games.
    // This lookup is also used before Streamline initializes its plugin search paths.
    inline std::filesystem::path FindCandidateRuntime(const std::filesystem::path& configuredPath,
        const std::filesystem::path& pluginDirectory,
        const std::filesystem::path& streamlineDirectory = {})
    {
        std::error_code ec;
        if (!configuredPath.empty()) {
            const auto candidate = configuredPath.is_absolute() ? configuredPath : (pluginDirectory / configuredPath);
            if (std::filesystem::is_directory(candidate, ec) && !ec) {
                return PluginPaths::Normalize(candidate / L"nvngx_latewarp.dll");
            }
            ec.clear();
            return PluginPaths::Normalize(candidate);
        }
        const auto trpDir = pluginDirectory / L"TheosRenderPipeline";
        std::vector<std::filesystem::path> defaults{
            trpDir / L"Reflex2" / L"nvngx_latewarp.dll",
            trpDir / L"nvngx_latewarp.dll",
        };
        if (!streamlineDirectory.empty()) {
            defaults.push_back(streamlineDirectory / L"nvngx_latewarp.dll");
        }
        for (const auto& candidate : defaults) {
            if (std::filesystem::is_regular_file(candidate, ec) && !ec) {
                return PluginPaths::Normalize(candidate);
            }
            ec.clear();
        }
        return {};
    }

    // Read-only x64 PE export check for the NGX D3D12 Latewarp entry points.
    // Never calls LoadLibrary, so menu/startup probes execute no foreign DLL code.
    inline bool HasRequiredLatewarpExports(const std::filesystem::path& path, std::string& outReason)
    {
        outReason.clear();
        std::ifstream file(path, std::ios::binary | std::ios::ate);
        if (!file) { outReason = "file could not be opened"; return false; }
        const auto fileEnd = file.tellg();
        if (fileEnd <= 0) { outReason = "file is empty"; return false; }
        const auto fileSize = static_cast<std::uint64_t>(fileEnd);

        const auto readAt = [&](std::uint64_t offset, void* dst, std::size_t bytes) -> bool {
            if (offset > fileSize || bytes > fileSize - offset) { return false; }
            file.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
            return static_cast<bool>(file.read(static_cast<char*>(dst), static_cast<std::streamsize>(bytes)));
        };

        IMAGE_DOS_HEADER dos{};
        if (!readAt(0, &dos, sizeof(dos)) || dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew < 0) {
            outReason = "not a valid PE file";
            return false;
        }
        const auto peOffset = static_cast<std::uint64_t>(dos.e_lfanew);
        DWORD peSig{};
        IMAGE_FILE_HEADER coff{};
        if (!readAt(peOffset, &peSig, sizeof(peSig)) || peSig != IMAGE_NT_SIGNATURE ||
            !readAt(peOffset + sizeof(peSig), &coff, sizeof(coff))) {
            outReason = "missing PE header";
            return false;
        }
        if (coff.Machine != IMAGE_FILE_MACHINE_AMD64 || (coff.Characteristics & IMAGE_FILE_DLL) == 0) {
            outReason = "not an x64 DLL";
            return false;
        }
        if (coff.SizeOfOptionalHeader < sizeof(IMAGE_OPTIONAL_HEADER64) || coff.NumberOfSections == 0 ||
            coff.NumberOfSections > 128) {
            outReason = "invalid PE optional header";
            return false;
        }

        IMAGE_OPTIONAL_HEADER64 opt{};
        if (!readAt(peOffset + sizeof(peSig) + sizeof(coff), &opt, sizeof(opt)) ||
            opt.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
            outReason = "not a PE32+ image";
            return false;
        }
        if (opt.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_EXPORT) {
            outReason = "no PE export directory";
            return false;
        }
        const auto& expDirEntry = opt.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
        if (expDirEntry.VirtualAddress == 0 || expDirEntry.Size < sizeof(IMAGE_EXPORT_DIRECTORY)) {
            outReason = "empty PE export directory";
            return false;
        }

        std::vector<IMAGE_SECTION_HEADER> sections(coff.NumberOfSections);
        const auto sectionsOffset = peOffset + sizeof(peSig) + sizeof(coff) + coff.SizeOfOptionalHeader;
        if (!readAt(sectionsOffset, sections.data(), sections.size() * sizeof(IMAGE_SECTION_HEADER))) {
            outReason = "unreadable PE section table";
            return false;
        }

        const auto rvaToOffset = [&](DWORD rva, std::uint64_t& outOffset) -> bool {
            for (const auto& s : sections) {
                const auto span = (std::max)(s.Misc.VirtualSize, s.SizeOfRawData);
                if (rva >= s.VirtualAddress && rva < s.VirtualAddress + span) {
                    const auto delta = rva - s.VirtualAddress;
                    if (delta >= s.SizeOfRawData) { return false; }
                    outOffset = static_cast<std::uint64_t>(s.PointerToRawData) + delta;
                    return outOffset < fileSize;
                }
            }
            return false;
        };

        std::uint64_t expOffset{};
        IMAGE_EXPORT_DIRECTORY expDir{};
        if (!rvaToOffset(expDirEntry.VirtualAddress, expOffset) || !readAt(expOffset, &expDir, sizeof(expDir))) {
            outReason = "unreadable PE export table";
            return false;
        }
        if (expDir.NumberOfNames == 0 || expDir.NumberOfNames > 65536) {
            outReason = "no named exports";
            return false;
        }

        std::uint64_t namesOffset{};
        if (!rvaToOffset(expDir.AddressOfNames, namesOffset)) {
            outReason = "unreadable export name table";
            return false;
        }
        std::vector<DWORD> nameRvas(expDir.NumberOfNames);
        if (!readAt(namesOffset, nameRvas.data(), nameRvas.size() * sizeof(DWORD))) {
            outReason = "truncated export name table";
            return false;
        }

        bool hasInitExt = false;
        bool hasCreate = false;
        bool hasEvaluate = false;
        bool hasRequirements = false;

        std::array<char, 128> nameBuf{};
        for (const DWORD nameRva : nameRvas) {
            std::uint64_t strOffset{};
            if (!rvaToOffset(nameRva, strOffset)) { continue; }
            const auto toRead = (std::min)(static_cast<std::uint64_t>(nameBuf.size() - 1), fileSize - strOffset);
            if (!readAt(strOffset, nameBuf.data(), static_cast<std::size_t>(toRead))) { continue; }
            nameBuf[static_cast<std::size_t>(toRead)] = '\0';
            const std::string_view name(nameBuf.data());
            if (name == "NVSDK_NGX_D3D12_Init_Ext") { hasInitExt = true; }
            else if (name == "NVSDK_NGX_D3D12_CreateFeature") { hasCreate = true; }
            else if (name == "NVSDK_NGX_D3D12_EvaluateFeature") { hasEvaluate = true; }
            else if (name == "NVSDK_NGX_D3D12_GetFeatureRequirements") { hasRequirements = true; }
            if (hasInitExt && hasCreate && hasEvaluate && hasRequirements) { return true; }
        }

        outReason = "missing required NGX D3D12 Latewarp exports";
        return false;
    }

    // Streamline also searches its NGX paths for plugins. Never give it a second
    // source of presenter or interposer DLLs, even via an explicit RuntimePath.
    inline bool IsIsolatedLatewarpDll(const std::filesystem::path& dll)
    {
        if (_wcsicmp(dll.filename().c_str(), L"nvngx_latewarp.dll") != 0) { return false; }
        std::error_code ec;
        bool found = false;
        for (std::filesystem::directory_iterator it(dll.parent_path(), ec), end;
             !ec && it != end; it.increment(ec)) {
            const auto& path = it->path();
            if (_wcsicmp(path.extension().c_str(), L".dll") != 0) { continue; }
            if (found || !PluginPaths::EqualNormalizedPath(path, dll)) { return false; }
            found = true;
        }
        return !ec && found;
    }

    inline RuntimeProbeResult ProbeRuntime(const std::filesystem::path& configuredPath,
        const std::filesystem::path& pluginDirectory,
        const std::filesystem::path& streamlineDirectory = {})
    {
        RuntimeProbeResult result;
        result.path = FindCandidateRuntime(configuredPath, pluginDirectory, streamlineDirectory);
        if (result.path.empty()) {
            result.rejectionReason = "nvngx_latewarp.dll not found";
            return result;
        }
        std::error_code ec;
        if (!std::filesystem::is_regular_file(result.path, ec) || ec) {
            result.rejectionReason = std::format("file not found: {}", PluginPaths::ToUtf8(result.path));
            return result;
        }
        std::string exportReason;
        if (!HasRequiredLatewarpExports(result.path, exportReason)) {
            result.rejectionReason = std::format("invalid nvngx_latewarp.dll ({})", exportReason);
            return result;
        }
        if (!detail::ComputeFileSha256(result.path, result.size, result.sha256)) {
            result.rejectionReason = "failed to hash nvngx_latewarp.dll";
            return result;
        }
        if (result.sha256 == kKnownRuntime31070Hash) {
            result.build = RuntimeBuild::Launch31070;
            result.summary = std::format("nvngx_latewarp.dll 310.7.0 ({} bytes)", result.size);
        } else {
            result.build = RuntimeBuild::Custom;
            result.summary = std::format("nvngx_latewarp.dll custom ({} bytes, {}...)",
                result.size, result.sha256.substr(0, 12));
        }
        return result;
    }

    // NGX fixes its search paths on first initialization. A later successful
    // D3D12_Init cannot add a directory that Streamline didn't supply.
    struct StreamlineDiscovery
    {
        std::filesystem::path extraDirectory;
        bool started{};

        static std::filesystem::path AdditionalDirectory(RuntimeProbeResult& probe, const std::filesystem::path& presenter)
        {
            if (!probe.Available()) { return {}; }
            const auto directory = probe.path.parent_path();
            if (PluginPaths::EqualNormalizedPath(directory, presenter) &&
                _wcsicmp(probe.path.filename().c_str(), L"nvngx_latewarp.dll") == 0) { return {}; }
            if (!IsIsolatedLatewarpDll(probe.path)) {
                probe.build = RuntimeBuild::None;
                probe.rejectionReason = "Place nvngx_latewarp.dll in its own folder";
                return {};
            }
            return directory;
        }

        void Check(RuntimeProbeResult& probe, const std::filesystem::path& presenter) const
        {
            if (!started) { return; }
            const auto directory = AdditionalDirectory(probe, presenter);
            probe.restartRequired = !directory.empty() && !PluginPaths::EqualNormalizedPath(directory, extraDirectory);
        }

        static StreamlineDiscovery Prepare(const Settings& settings, const std::filesystem::path& plugins,
            const std::filesystem::path& presenter)
        {
            StreamlineDiscovery discovery{ {}, true };
            if (!settings.enabled || settings.backend == BackendMode::BuiltinShader) { return discovery; }
            auto probe = ProbeRuntime(PluginPaths::FromUtf8(settings.runtimePath), plugins, presenter);
            discovery.extraDirectory = AdditionalDirectory(probe, presenter);
            return discovery;
        }
    };
}
