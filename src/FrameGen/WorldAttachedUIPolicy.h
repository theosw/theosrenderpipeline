#pragma once

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace TheosRenderPipeline::WorldAttachedUI
{
    inline bool EqualsIgnoreCase(std::string_view a, std::string_view b)
    {
        if (a.size() != b.size()) { return false; }
        for (std::size_t i = 0; i < a.size(); ++i) {
            if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) {
                return false;
            }
        }
        return true;
    }

    inline bool StartsWithIgnoreCase(std::string_view value, std::string_view prefix)
    {
        return value.size() >= prefix.size() && EqualsIgnoreCase(value.substr(0, prefix.size()), prefix);
    }

    inline bool IsHudMenu(std::string_view menuName)
    {
        return EqualsIgnoreCase(menuName, "HUD Menu");
    }

    inline bool IsBtpsMenu(std::string_view menuName)
    {
        // Better Third Person Selection registers "BTPS Menu" and "BTPS Ovelay Menu"
        // (with the missing 'r'). Accept the corrected spelling too.
        return EqualsIgnoreCase(menuName, "BTPS Menu") ||
            EqualsIgnoreCase(menuName, "BTPS Ovelay Menu") ||
            EqualsIgnoreCase(menuName, "BTPS Overlay Menu");
    }

    inline bool IsFloatingDamageMenu(std::string_view menuName)
    {
        return EqualsIgnoreCase(menuName, "Floating Damage V2") ||
            EqualsIgnoreCase(menuName, "FloatingDamageV2") ||
            EqualsIgnoreCase(menuName, "Floating Damage");
    }

    // Never redirect system/modal menus even if accidentally selected.
    inline bool IsProtectedSystemMenu(std::string_view menuName)
    {
        return menuName.empty() ||
            EqualsIgnoreCase(menuName, "HUD Menu") ||
            EqualsIgnoreCase(menuName, "Main Menu") ||
            EqualsIgnoreCase(menuName, "Loading Menu") ||
            EqualsIgnoreCase(menuName, "Mist Menu") ||
            EqualsIgnoreCase(menuName, "Fader Menu") ||
            EqualsIgnoreCase(menuName, "Cursor Menu") ||
            EqualsIgnoreCase(menuName, "Console") ||
            EqualsIgnoreCase(menuName, "Journal Menu") ||
            EqualsIgnoreCase(menuName, "InventoryMenu") ||
            EqualsIgnoreCase(menuName, "MagicMenu") ||
            EqualsIgnoreCase(menuName, "MapMenu") ||
            EqualsIgnoreCase(menuName, "StatsMenu") ||
            EqualsIgnoreCase(menuName, "TweenMenu") ||
            EqualsIgnoreCase(menuName, "Dialogue Menu") ||
            EqualsIgnoreCase(menuName, "ContainerMenu") ||
            EqualsIgnoreCase(menuName, "BarterMenu") ||
            EqualsIgnoreCase(menuName, "FavoritesMenu") ||
            EqualsIgnoreCase(menuName, "MessageBoxMenu") ||
            EqualsIgnoreCase(menuName, "RaceSex Menu") ||
            EqualsIgnoreCase(menuName, "Sleep/Wait Menu");
    }

    // MovieClip names inside HUD Menu that hold world-attached icons:
    // - Vanilla FloatingQuestMarkerInstance / FloatingQuestMarkers
    // - Status Indicator Framework (SIF) clips named "sif_<formId>_<index>"
    //   (powers Encounter Zones Level Indicator, Unsearched Corpse Indicator,
    //   Witness Indicator, Complete Detection Indicator, etc.)
    inline bool IsWorldAttachedHudClipName(std::string_view clipName)
    {
        return EqualsIgnoreCase(clipName, "FloatingQuestMarkerInstance") ||
            EqualsIgnoreCase(clipName, "FloatingQuestMarkers") ||
            StartsWithIgnoreCase(clipName, "FloatingQuestMarker") ||
            StartsWithIgnoreCase(clipName, "sif_");
    }

    // Companion HUD Menu clips repositioned in 3D world space by Better Third Person Selection
    // (e.g. moreHUD's ingredient effects / item details widget container).
    inline bool IsBtpsCompanionHudClipName(std::string_view clipName)
    {
        return EqualsIgnoreCase(clipName, "AHZWidgetContainer") ||
            EqualsIgnoreCase(clipName, "AHZWidget");
    }

    enum class MenuRoute : std::uint8_t
    {
        None = 0,
        WholeMenu,
        SplitHudMarkers,
    };

    inline constexpr std::size_t kMaxWorldUIMotionEntries = 32;

    struct MotionEntry
    {
        float centerU{};
        float centerV{};
        float mvU{};
        float mvV{};
        float radiusSq{};
        float pad[3]{};
    };
    static_assert(sizeof(MotionEntry) == 32);

    struct Settings
    {
        bool enabled{true};
        bool hudMarkers{true};
        // Off by default: calling FloatingQuestMarker::Update() from HUDMenu::PostDisplay
        // can hide or misplace floating quest markers (reproduced on LoreRim 1.6.1170 + ENB).
        // Remains available as an opt-in Lab diagnostic toggle.
        bool syncHudMarkersEveryFrame{false};
        bool stampMotionAndDepth{true};
        bool btps{true};
        bool floatingDamage{true};
        bool debugHideWorldLayer{false};
        std::vector<std::string> extraMenus;
    };

    struct Snapshot
    {
        Settings settings;
        std::uint64_t capturedFrames{};
        std::uint64_t hudSplitFrames{};
        std::uint64_t hudSyncedFrames{};
        std::uint64_t motionStampedFrames{};
        std::uint64_t menuRedirectFrames{};
        std::uint32_t lastHudWorldClips{};
        std::uint32_t lastHudStaticClips{};
        std::uint32_t lastMotionEntries{};
        std::vector<std::string> lastRoutedMenus;
        std::vector<std::string> openGameplayMenus;
    };

    inline MenuRoute ClassifyMenu(std::string_view menuName, const Settings& settings)
    {
        if (!settings.enabled || menuName.empty()) { return MenuRoute::None; }
        if (IsHudMenu(menuName)) {
            return (settings.hudMarkers || settings.btps) ? MenuRoute::SplitHudMarkers : MenuRoute::None;
        }
        if (settings.btps && IsBtpsMenu(menuName)) { return MenuRoute::WholeMenu; }
        if (settings.floatingDamage && IsFloatingDamageMenu(menuName)) { return MenuRoute::WholeMenu; }
        if (IsProtectedSystemMenu(menuName)) { return MenuRoute::None; }
        for (const auto& extra : settings.extraMenus) {
            if (EqualsIgnoreCase(menuName, extra)) { return MenuRoute::WholeMenu; }
        }
        return MenuRoute::None;
    }

    class Controller
    {
    public:
        static Controller& Get()
        {
            static Controller instance;
            return instance;
        }

        Settings GetSettings() const
        {
            std::scoped_lock lock(mutex_);
            return settings_;
        }

        bool Enabled() const
        {
            std::scoped_lock lock(mutex_);
            return settings_.enabled;
        }

        void SetEnabled(bool enabled)
        {
            std::scoped_lock lock(mutex_);
            settings_.enabled = enabled;
        }

        void SetHudMarkers(bool enabled)
        {
            std::scoped_lock lock(mutex_);
            settings_.hudMarkers = enabled;
        }

        void SetSyncHudMarkersEveryFrame(bool enabled)
        {
            std::scoped_lock lock(mutex_);
            settings_.syncHudMarkersEveryFrame = enabled;
        }

        void SetStampMotionAndDepth(bool enabled)
        {
            std::scoped_lock lock(mutex_);
            settings_.stampMotionAndDepth = enabled;
        }

        void SetDebugHideWorldLayer(bool enabled)
        {
            std::scoped_lock lock(mutex_);
            settings_.debugHideWorldLayer = enabled;
        }

        bool DebugHideWorldLayer() const
        {
            std::scoped_lock lock(mutex_);
            return settings_.enabled && settings_.debugHideWorldLayer;
        }

        void SetBtps(bool enabled)
        {
            std::scoped_lock lock(mutex_);
            settings_.btps = enabled;
        }

        void SetFloatingDamage(bool enabled)
        {
            std::scoped_lock lock(mutex_);
            settings_.floatingDamage = enabled;
        }

        void SetExtraMenuEnabled(const std::string& menuName, bool enabled)
        {
            if (IsProtectedSystemMenu(menuName)) { return; }
            std::scoped_lock lock(mutex_);
            auto& list = settings_.extraMenus;
            auto it = std::find_if(list.begin(), list.end(), [&](const std::string& existing) {
                return EqualsIgnoreCase(existing, menuName);
            });
            if (enabled) {
                if (it == list.end()) { list.push_back(menuName); }
            } else if (it != list.end()) {
                list.erase(it);
            }
        }

        bool IsExtraMenuEnabled(std::string_view menuName) const
        {
            std::scoped_lock lock(mutex_);
            return std::any_of(settings_.extraMenus.begin(), settings_.extraMenus.end(), [&](const std::string& existing) {
                return EqualsIgnoreCase(existing, menuName);
            });
        }

        void RecordOpenGameplayMenus(std::vector<std::string> menus)
        {
            std::scoped_lock lock(mutex_);
            openGameplayMenus_ = std::move(menus);
        }

        void RecordFrameResult(bool captured, bool hudSplit, bool hudSynced, bool menuRedirected,
            std::uint32_t hudWorldClips, std::uint32_t hudStaticClips, std::uint32_t motionEntries,
            std::vector<std::string> routedMenus)
        {
            std::scoped_lock lock(mutex_);
            if (captured) { ++capturedFrames_; }
            if (hudSplit) { ++hudSplitFrames_; }
            if (hudSynced) { ++hudSyncedFrames_; }
            if (menuRedirected) { ++menuRedirectFrames_; }
            lastHudWorldClips_ = hudWorldClips;
            lastHudStaticClips_ = hudStaticClips;
            lastMotionEntries_ = motionEntries;
            lastRoutedMenus_ = std::move(routedMenus);
        }

        void RecordMotionStamped()
        {
            std::scoped_lock lock(mutex_);
            ++motionStampedFrames_;
        }

        Snapshot GetSnapshot() const
        {
            std::scoped_lock lock(mutex_);
            Snapshot s;
            s.settings = settings_;
            s.capturedFrames = capturedFrames_;
            s.hudSplitFrames = hudSplitFrames_;
            s.hudSyncedFrames = hudSyncedFrames_;
            s.motionStampedFrames = motionStampedFrames_;
            s.menuRedirectFrames = menuRedirectFrames_;
            s.lastHudWorldClips = lastHudWorldClips_;
            s.lastHudStaticClips = lastHudStaticClips_;
            s.lastMotionEntries = lastMotionEntries_;
            s.lastRoutedMenus = lastRoutedMenus_;
            s.openGameplayMenus = openGameplayMenus_;
            return s;
        }

        void ResetTelemetry()
        {
            std::scoped_lock lock(mutex_);
            capturedFrames_ = 0;
            hudSplitFrames_ = 0;
            hudSyncedFrames_ = 0;
            motionStampedFrames_ = 0;
            menuRedirectFrames_ = 0;
            lastHudWorldClips_ = 0;
            lastHudStaticClips_ = 0;
            lastMotionEntries_ = 0;
            lastRoutedMenus_.clear();
            openGameplayMenus_.clear();
        }

    private:
        mutable std::mutex mutex_;
        Settings settings_;
        std::uint64_t capturedFrames_{};
        std::uint64_t hudSplitFrames_{};
        std::uint64_t hudSyncedFrames_{};
        std::uint64_t motionStampedFrames_{};
        std::uint64_t menuRedirectFrames_{};
        std::uint32_t lastHudWorldClips_{};
        std::uint32_t lastHudStaticClips_{};
        std::uint32_t lastMotionEntries_{};
        std::vector<std::string> lastRoutedMenus_;
        std::vector<std::string> openGameplayMenus_;
    };
}
