#pragma once
#include "DlssgPascalInventory.h"
#include <array>
#include <cstring>
#include <span>
#include <string_view>
#include <vector>

namespace TheosRenderPipeline::DlssgPascal
{
    inline constexpr std::string_view kProviderSha = "FF6E90EB78B827927DFF5B4ECC6B1C870C2E9BCA29ED9F48C7D348CC9E170B82";
    inline constexpr std::string_view kPackSha = "467CA5B86F7ADEB53211D9C0AEEFDF9675AD607459BE4DB03C2783E350A0C535";
    inline constexpr std::size_t kProviderBytes = 7460976, kPackBytes = 753304;
    inline constexpr std::size_t kC15PackBytes = 819260;
    inline constexpr std::string_view kC15PackSha =
        "621DA600DE2421BA6A23C7F5365346768599A8D37992105E78A2CDD8741506F3";
    constexpr bool AdmitsCount(unsigned count, bool temporalReady)
    {
        return count >= 1 && count <= (temporalReady ? 3u : 1u);
    }
    constexpr bool PrimeGroup(bool discontinuity, unsigned previousCount, unsigned count)
    {
        return discontinuity || previousCount != count;
    }
    struct Replacement { std::size_t offset{}, bytes{}; };
    using Replacements = std::array<Replacement, std::size(kPrograms)>;
    inline unsigned long long Fingerprint(std::span<const unsigned char> bytes)
    {
        auto hash = 14695981039346656037ull;
        for (auto b : bytes) { hash = (hash ^ b) * 1099511628211ull; }
        return hash;
    }
    // Validated independently of the external full-file SHA. No offsets are used
    // by CreateCuModule until the complete inventory has passed this parser.
    inline bool ReadPack(std::span<const unsigned char> pack, Replacements& output)
    {
        output = {};
        if (pack.size() != kPackBytes || std::memcmp(pack.data(), "TRPNRK1\0", 8)) { return false; }
        const auto value = [&]<class T>(std::size_t at) { T v{}; std::memcpy(&v, pack.data()+at, sizeof(v)); return v; };
        if (value.operator()<unsigned>(8) != 1 || value.operator()<unsigned>(12) != std::size(kPrograms)) { return false; }
        constexpr char hex[] = "0123456789ABCDEF";
        for (unsigned i=0; i<32; ++i) {
            if (hex[pack[16+i]>>4] != kProviderSha[2*i] || hex[pack[16+i]&15] != kProviderSha[2*i+1]) { return false; }
        }
        Replacements result{};
        std::size_t end=48+std::size(kPrograms)*24;
        for (unsigned i=0; i<std::size(kPrograms); ++i) {
            const auto at=48+i*24;
            const auto offset=value.operator()<unsigned long long>(at+8), bytes=value.operator()<unsigned long long>(at+16);
            if (value.operator()<unsigned>(at)!=kPrograms[i].rva || value.operator()<unsigned>(at+4)!=kPrograms[i].bytes ||
                offset!=((end+255)&~std::size_t(255)) || offset>pack.size() || bytes<80 || bytes>pack.size()-offset) { return false; }
            if (value.operator()<unsigned>(offset)!=0xBA55ED50 || value.operator()<unsigned>(offset+4)!=0x00100001 ||
                value.operator()<unsigned long long>(offset+8)!=bytes-16) { return false; }
            // c0 is cubin-only, exactly SM61. Reject PTX, mixed targets and partial
            // entries rather than letting the driver pick another architecture.
            auto cursor=offset+16; unsigned entries{};
            while (cursor<offset+bytes) {
                if (offset+bytes-cursor<64) { return false; }
                const auto header=value.operator()<unsigned>(cursor+4);
                const auto payload=value.operator()<unsigned long long>(cursor+8);
                if (value.operator()<unsigned short>(cursor)!=2 || header<64 || header>offset+bytes-cursor ||
                    payload>offset+bytes-cursor-header || value.operator()<unsigned>(cursor+28)!=61) { return false; }
                cursor+=header+payload; ++entries;
            }
            if (!entries || cursor!=offset+bytes) { return false; }
            result[i]={static_cast<std::size_t>(offset),static_cast<std::size_t>(bytes)};
            end=static_cast<std::size_t>(offset+bytes);
        }
        if (end!=pack.size()) { return false; }
        output=result; return true;
    }
    inline bool EnabledValue(std::wstring_view value) { return value==L"1"; }
}
