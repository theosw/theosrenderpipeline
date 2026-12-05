#include <PCH.h>
#include "WorldAttachedUIHooks.h"
#include "FrameGen/WorldAttachedUIPolicy.h"
#include "FrameGen/NvidiaHost.h"
#include "FrameGen/SourceDLSSGBackend.h"
#include "OverlayUI.h"

#include <cmath>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace TheosRenderPipeline::WorldAttachedUI
{
    namespace
    {
        using PostDisplayFn = void (*)(RE::IMenu*);
        constexpr std::size_t kPostDisplayVtableSlot = 6;

        std::mutex g_vtableMutex;
        std::unordered_map<std::uintptr_t*, PostDisplayFn> g_originalPostDisplay;

        struct RoutedEntry
        {
            MenuRoute route{MenuRoute::None};
            std::string name;
        };

        struct PrevClipPos
        {
            float u{};
            float v{};
            std::uint64_t frame{};
        };

        std::unordered_map<std::string, PrevClipPos> g_prevClipPositions;

        struct FrameContext
        {
            std::unordered_map<RE::IMenu*, RoutedEntry> routedMenus;
            std::uint64_t presentFrame{};
            bool hudMarkers{};
            bool syncHudMarkers{};
            bool btps{};
            bool btpsOpen{};
            bool stampMotion{};
            bool captured{};
            bool hudSplit{};
            bool hudSynced{};
            bool menuRedirected{};
            std::uint32_t hudWorldClips{};
            std::uint32_t hudStaticClips{};
            std::vector<MotionEntry> motionEntries;
            std::vector<std::string> routedNames;
        };

        void TrackClipScreenMotion(const std::string& key, float u, float v, float radius, FrameContext& frame)
        {
            if (!std::isfinite(u) || !std::isfinite(v) || u < -0.25f || u > 1.25f || v < -0.25f || v > 1.25f) {
                return;
            }
            const auto it = g_prevClipPositions.find(key);
            if (it != g_prevClipPositions.end() && frame.presentFrame == it->second.frame + 1) {
                const float mvU = it->second.u - u;
                const float mvV = it->second.v - v;
                // Reject large one-frame teleports (newly pooled or swapped icons).
                if (std::isfinite(mvU) && std::isfinite(mvV) &&
                    std::abs(mvU) <= 0.25f && std::abs(mvV) <= 0.25f &&
                    frame.motionEntries.size() < kMaxWorldUIMotionEntries) {
                    MotionEntry entry{};
                    entry.centerU = u;
                    entry.centerV = v;
                    entry.mvU = mvU;
                    entry.mvV = mvV;
                    entry.radiusSq = radius * radius;
                    frame.motionEntries.push_back(entry);
                    static bool loggedFirstMotion = false;
                    if (!loggedFirstMotion && (std::abs(mvU) > 1e-4f || std::abs(mvV) > 1e-4f)) {
                        loggedFirstMotion = true;
                        logger::info("[WorldUI] tracked motion key='{}' uv=({:.3f},{:.3f}) mv=({:.5f},{:.5f})",
                            key, u, v, mvU, mvV);
                    }
                }
            }
            g_prevClipPositions[key] = PrevClipPos{u, v, frame.presentFrame};
        }

        double SafeScale(double scalePercent)
        {
            return (std::isfinite(scalePercent) && std::abs(scalePercent) > 1e-3) ? (scalePercent / 100.0) : 1.0;
        }

        bool CollectClipSubtreeMotion(const std::string& keyPrefix, const RE::GFxValue& clipVal,
            double originX, double originY, double scaleX, double scaleY,
            double rectLeft, double rectTop, double stageW, double stageH,
            float radius, int maxDepth, FrameContext& frame)
        {
            RE::GFxValue::DisplayInfo info;
            if (!clipVal.GetDisplayInfo(&info) || !info.GetVisible() || info.GetAlpha() <= 1.0) {
                return false;
            }
            const double curX = originX + info.GetX() * scaleX;
            const double curY = originY + info.GetY() * scaleY;
            const double curSX = scaleX * SafeScale(info.GetXScale());
            const double curSY = scaleY * SafeScale(info.GetYScale());

            bool trackedChild = false;
            if (maxDepth > 0) {
                clipVal.VisitMembers([&](const char* childName, const RE::GFxValue& childVal) {
                    if (!childName || !childVal.IsDisplayObject()) { return; }
                    if (CollectClipSubtreeMotion(keyPrefix + "/" + childName, childVal,
                            curX, curY, curSX, curSY, rectLeft, rectTop, stageW, stageH,
                            radius, maxDepth - 1, frame)) {
                        trackedChild = true;
                    }
                });
            }
            if (!trackedChild) {
                const float u = static_cast<float>((curX - rectLeft) / stageW);
                const float v = static_cast<float>((curY - rectTop) / stageH);
                TrackClipScreenMotion(keyPrefix, u, v, radius, frame);
            }
            return true;
        }

        void CollectHudClipMotion(RE::GFxMovieView* movie, const RE::GFxValue& hudBase,
            const std::vector<std::pair<std::string, RE::GFxValue>>& namedWorldClips,
            const std::vector<std::pair<std::string, RE::GFxValue>>& namedWorldRootClips,
            FrameContext& frame)
        {
            if (!movie || !frame.stampMotion) { return; }
            const auto rect = movie->GetVisibleFrameRect();
            const double stageW = static_cast<double>(rect.right) - static_cast<double>(rect.left);
            const double stageH = static_cast<double>(rect.bottom) - static_cast<double>(rect.top);
            if (!(stageW > 1.0 && stageH > 1.0)) { return; }

            RE::GFxValue::DisplayInfo baseInfo;
            double baseX = 0.0, baseY = 0.0, baseSX = 1.0, baseSY = 1.0;
            if (hudBase.GetDisplayInfo(&baseInfo)) {
                baseX = baseInfo.GetX();
                baseY = baseInfo.GetY();
                baseSX = SafeScale(baseInfo.GetXScale());
                baseSY = SafeScale(baseInfo.GetYScale());
            }

            for (const auto& [clipName, clipVal] : namedWorldClips) {
                CollectClipSubtreeMotion("HUD/" + clipName, clipVal,
                    baseX, baseY, baseSX, baseSY, rect.left, rect.top, stageW, stageH,
                    0.14f, 1, frame);
            }
            for (const auto& [clipName, clipVal] : namedWorldRootClips) {
                const float radius = IsBtpsCompanionHudClipName(clipName) ? 0.25f : 0.14f;
                CollectClipSubtreeMotion("HUDRoot/" + clipName, clipVal,
                    0.0, 0.0, 1.0, 1.0, rect.left, rect.top, stageW, stageH,
                    radius, 2, frame);
            }
        }

        void CollectWholeMenuMotion(RE::IMenu* self, const std::string& menuName, FrameContext& frame)
        {
            if (!self || !self->uiMovie || !frame.stampMotion) { return; }
            auto* movie = self->uiMovie.get();
            const auto rect = movie->GetVisibleFrameRect();
            const double stageW = static_cast<double>(rect.right) - static_cast<double>(rect.left);
            const double stageH = static_cast<double>(rect.bottom) - static_cast<double>(rect.top);
            if (!(stageW > 1.0 && stageH > 1.0)) { return; }

            RE::GFxValue level0;
            if (!movie->GetVariable(&level0, "_level0") || !level0.IsDisplayObject()) { return; }
            level0.VisitMembers([&](const char* childName, const RE::GFxValue& childVal) {
                if (!childName || !childVal.IsDisplayObject()) { return; }
                RE::GFxValue::DisplayInfo info;
                if (!childVal.GetDisplayInfo(&info) || !info.GetVisible() || info.GetAlpha() <= 1.0) { return; }
                const float u = static_cast<float>((info.GetX() - rect.left) / stageW);
                const float v = static_cast<float>((info.GetY() - rect.top) / stageH);
                TrackClipScreenMotion(menuName + "/" + childName, u, v, 0.35f, frame);
            });
        }

        thread_local FrameContext t_frameStorage;
        thread_local FrameContext* t_frame = nullptr;

        PostDisplayFn FindOriginalPostDisplay(std::uintptr_t* vtable)
        {
            std::scoped_lock lock(g_vtableMutex);
            const auto it = g_originalPostDisplay.find(vtable);
            return it != g_originalPostDisplay.end() ? it->second : nullptr;
        }

        void SetClipsVisible(std::vector<RE::GFxValue>& clips, bool visible)
        {
            // CommonLibSSE-NG's DisplayInfo(bool) constructor sets _visible without
            // setting Flag::kVisible, making SetDisplayInfo() a no-op. Use SetVisible().
            RE::GFxValue::DisplayInfo info;
            info.SetVisible(visible);
            for (auto& clip : clips) {
                clip.SetDisplayInfo(info);
            }
        }

        bool RefreshFloatingQuestMarkers(RE::IMenu* self)
        {
            auto* hudMenu = static_cast<RE::HUDMenu*>(self);
            auto& objects = hudMenu->GetRuntimeData().objects;
            if (objects.empty()) { return false; }

            static const std::uintptr_t kFloatingVtable = RE::VTABLE_FloatingQuestMarker[0].address();
            static const std::uintptr_t kFloatingUpdateAddr = REL::RelocationID(50781, 51676).address();

            bool refreshed = false;
            for (auto* obj : objects) {
                if (!obj) { continue; }
                auto* vtable = *reinterpret_cast<std::uintptr_t**>(obj);
                if (!vtable) { continue; }
                const auto vtableAddr = reinterpret_cast<std::uintptr_t>(vtable);
                if (vtableAddr == kFloatingVtable || vtable[1] == kFloatingUpdateAddr) {
                    obj->Update();
                    refreshed = true;
                    static bool loggedRefresh = false;
                    if (!loggedRefresh) {
                        loggedRefresh = true;
                        logger::info("[WorldUI] syncing FloatingQuestMarker every frame in HUDMenu::PostDisplay (obj=0x{:X} vtable=0x{:X})",
                            reinterpret_cast<std::uintptr_t>(obj), vtableAddr);
                    }
                }
            }
            if (!refreshed) {
                static bool loggedMissing = false;
                if (!loggedMissing) {
                    loggedMissing = true;
                    logger::warn("[WorldUI] FloatingQuestMarker HUDObject not found among {} HUDMenu objects", objects.size());
                }
            }
            return refreshed;
        }

        void DrawSplitHudMenu(RE::IMenu* self, PostDisplayFn original, FrameContext& frame)
        {
            auto* movie = self ? self->uiMovie.get() : nullptr;
            auto* host = NvidiaHost::GetSingleton();
            if (!movie || !host || !host->NativeUIPassActive() || !host->WorldUIAvailable() || host->WorldUIPassActive()) {
                original(self);
                return;
            }

            const bool wantHudMarkers = frame.hudMarkers;
            const bool wantBtpsCompanion = frame.btps && frame.btpsOpen;

            // Re-run FloatingQuestMarker::Update() (and hooks like Status Indicator
            // Framework) here after Main::Draw updated g_worldToCamMatrix, bypassing
            // hudmenu.swf's 24 FPS advance cadence and eliminating 1-frame camera lag.
            if (wantHudMarkers && frame.syncHudMarkers) {
                frame.hudSynced = RefreshFloatingQuestMarkers(self);
            }

            RE::GFxValue hudBase;
            if (!movie->GetVariable(&hudBase, "_level0.HUDMovieBaseInstance") || !hudBase.IsDisplayObject()) {
                original(self);
                return;
            }
            RE::GFxValue::DisplayInfo hudBaseInfo;
            if (hudBase.GetDisplayInfo(&hudBaseInfo) && !hudBaseInfo.GetVisible()) {
                original(self);
                return;
            }

            const auto matchesWorldClip = [&](std::string_view name) {
                return (wantHudMarkers && IsWorldAttachedHudClipName(name)) ||
                    (wantBtpsCompanion && IsBtpsCompanionHudClipName(name));
            };

            std::vector<RE::GFxValue> worldClips;
            std::vector<RE::GFxValue> staticClips;
            std::vector<std::pair<std::string, RE::GFxValue>> namedWorldClips;
            std::vector<std::string> worldClipNames;
            hudBase.VisitMembers([&](const char* name, const RE::GFxValue& val) {
                if (!name || !val.IsDisplayObject()) { return; }
                RE::GFxValue::DisplayInfo info;
                if (!val.GetDisplayInfo(&info) || !info.GetVisible()) { return; }
                if (matchesWorldClip(name)) {
                    worldClips.push_back(val);
                    namedWorldClips.emplace_back(name, val);
                    worldClipNames.emplace_back(name);
                } else {
                    staticClips.push_back(val);
                }
            });

            std::vector<RE::GFxValue> worldRootClips;
            std::vector<RE::GFxValue> staticRootClips;
            std::vector<std::pair<std::string, RE::GFxValue>> namedWorldRootClips;
            RE::GFxValue level0;
            if (movie->GetVariable(&level0, "_level0") && level0.IsDisplayObject()) {
                level0.VisitMembers([&](const char* name, const RE::GFxValue& val) {
                    if (!name || !val.IsDisplayObject() || EqualsIgnoreCase(name, "HUDMovieBaseInstance")) { return; }
                    RE::GFxValue::DisplayInfo info;
                    if (!val.GetDisplayInfo(&info) || !info.GetVisible()) { return; }
                    if (matchesWorldClip(name)) {
                        worldRootClips.push_back(val);
                        namedWorldRootClips.emplace_back(name, val);
                        worldClipNames.emplace_back(name);
                    } else {
                        staticRootClips.push_back(val);
                    }
                });
            }

            const auto totalWorldClips = static_cast<std::uint32_t>(worldClips.size() + worldRootClips.size());
            const auto totalStaticClips = static_cast<std::uint32_t>(staticClips.size() + staticRootClips.size());
            frame.hudWorldClips = totalWorldClips;
            frame.hudStaticClips = totalStaticClips;

            if (totalWorldClips == 0) {
                static bool loggedNoWorldClips = false;
                if (!loggedNoWorldClips) {
                    loggedNoWorldClips = true;
                    std::vector<std::string> seenNames;
                    hudBase.VisitMembers([&](const char* name, const RE::GFxValue& val) {
                        if (!name || !val.IsDisplayObject()) { return; }
                        RE::GFxValue::DisplayInfo info;
                        if (!val.GetDisplayInfo(&info) || !info.GetVisible()) { return; }
                        seenNames.emplace_back(name);
                    });
                    std::string joined;
                    for (std::size_t i = 0; i < seenNames.size() && i < 32; ++i) {
                        if (i) { joined += ", "; }
                        joined += seenNames[i];
                    }
                    logger::info("[WorldUI] HUD Menu had 0 matching world clips (visible HUDMovieBaseInstance clips={}: [{}])",
                        seenNames.size(), joined);
                }
                original(self);
                return;
            }

            CollectHudClipMotion(movie, hudBase, namedWorldClips, namedWorldRootClips, frame);

            static bool loggedSplit = false;
            if (!loggedSplit) {
                loggedSplit = true;
                std::string joined;
                for (std::size_t i = 0; i < worldClipNames.size(); ++i) {
                    if (i) { joined += ", "; }
                    joined += worldClipNames[i];
                }
                logger::info("[WorldUI] HUD Menu split active: worldClips={} [{}] staticClips={}",
                    totalWorldClips, joined, totalStaticClips);
            }

            const bool hideHudBaseInWorldPass = worldClips.empty();
            // Ensure every modified clip's visibility is restored even if Display throws or returns early.
            struct VisibilityGuard
            {
                std::vector<RE::GFxValue>& world;
                std::vector<RE::GFxValue>& static_;
                std::vector<RE::GFxValue>& worldRoot;
                std::vector<RE::GFxValue>& staticRoot;
                RE::GFxValue& hudBase;
                bool restoreHudBase;
                ~VisibilityGuard()
                {
                    SetClipsVisible(world, true);
                    SetClipsVisible(static_, true);
                    SetClipsVisible(worldRoot, true);
                    SetClipsVisible(staticRoot, true);
                    if (restoreHudBase) {
                        RE::GFxValue::DisplayInfo info;
                        info.SetVisible(true);
                        hudBase.SetDisplayInfo(info);
                    }
                }
            } restore{worldClips, staticClips, worldRootClips, staticRootClips, hudBase, hideHudBaseInWorldPass};

            // Pass 1: draw static HUD into nativeUIRenderTexture_ with world markers hidden.
            SetClipsVisible(worldClips, false);
            SetClipsVisible(worldRootClips, false);
            static bool loggedVisibilityVerify = false;
            if (!loggedVisibilityVerify) {
                loggedVisibilityVerify = true;
                auto& probe = !worldClips.empty() ? worldClips.front() : worldRootClips.front();
                RE::GFxValue::DisplayInfo verifyInfo;
                const bool ok = probe.GetDisplayInfo(&verifyInfo);
                logger::info("[WorldUI] HUD split visibility check after hide: ok={} visible={}",
                    ok, ok ? verifyInfo.GetVisible() : true);
            }
            original(self);

            // Pass 2: draw only world-attached clips into worldUIRenderTexture_.
            if (hideHudBaseInWorldPass) {
                RE::GFxValue::DisplayInfo info;
                info.SetVisible(false);
                hudBase.SetDisplayInfo(info);
            } else {
                SetClipsVisible(staticClips, false);
            }
            SetClipsVisible(staticRootClips, false);
            SetClipsVisible(worldClips, true);
            SetClipsVisible(worldRootClips, true);
            if (host->BeginWorldUIPass()) {
                struct PassGuard
                {
                    NvidiaHost* host;
                    ~PassGuard() { host->EndWorldUIPass(); }
                } passGuard{host};
                original(self);
                frame.captured = true;
                frame.hudSplit = true;
                frame.routedNames.push_back(std::format("HUD Menu ({} clip{})", totalWorldClips, totalWorldClips == 1 ? "" : "s"));
            } else {
                // Pass 1 already hid the world clips; draw only those clips onto the
                // active native UI target so they are never dropped for this frame.
                original(self);
            }
        }

        void PostDisplayThunk(RE::IMenu* self)
        {
            if (!self) { return; }
            auto* vtable = *reinterpret_cast<std::uintptr_t**>(self);
            const auto original = FindOriginalPostDisplay(vtable);
            if (!original) { return; }

            auto* frame = t_frame;
            if (!frame) {
                original(self);
                return;
            }
            const auto it = frame->routedMenus.find(self);
            if (it == frame->routedMenus.end()) {
                original(self);
                return;
            }

            if (it->second.route == MenuRoute::SplitHudMarkers) {
                DrawSplitHudMenu(self, original, *frame);
                return;
            }

            if (it->second.route == MenuRoute::WholeMenu) {
                CollectWholeMenuMotion(self, it->second.name, *frame);
                auto* host = NvidiaHost::GetSingleton();
                if (host && host->BeginWorldUIPass()) {
                    struct PassGuard
                    {
                        NvidiaHost* host;
                        ~PassGuard() { host->EndWorldUIPass(); }
                    } passGuard{host};
                    original(self);
                    frame->captured = true;
                    frame->menuRedirected = true;
                    frame->routedNames.push_back(it->second.name);
                    return;
                }
            }

            original(self);
        }

        void EnsurePostDisplayHook(RE::IMenu* menu, const std::string& menuName)
        {
            if (!menu) { return; }
            auto* vtable = *reinterpret_cast<std::uintptr_t**>(menu);
            if (!vtable) { return; }
            std::scoped_lock lock(g_vtableMutex);
            if (g_originalPostDisplay.contains(vtable)) { return; }
            const auto current = reinterpret_cast<PostDisplayFn>(vtable[kPostDisplayVtableSlot]);
            if (!current || current == &PostDisplayThunk) { return; }
            g_originalPostDisplay.emplace(vtable, current);
            REL::safe_write(reinterpret_cast<std::uintptr_t>(vtable + kPostDisplayVtableSlot),
                reinterpret_cast<std::uintptr_t>(&PostDisplayThunk));
            logger::info("[WorldUI] hooked IMenu::PostDisplay for '{}' vtable=0x{:X} original=0x{:X}",
                menuName, reinterpret_cast<std::uintptr_t>(vtable), reinterpret_cast<std::uintptr_t>(current));
        }

        bool MainOrLoadingOpen(RE::UI* ui)
        {
            return !ui || ui->IsMenuOpen(RE::MainMenu::MENU_NAME) || ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME);
        }
    }

    ScopedInterfaceDraw::ScopedInterfaceDraw()
    {
        auto& controller = Controller::Get();
        const auto settings = controller.GetSettings();
        auto* overlay = OverlayUI::GetSingleton();
        const bool inspectOpenMenus = overlay && overlay->IsVisible();
        if (!settings.enabled && !inspectOpenMenus) { return; }

        auto* ui = RE::UI::GetSingleton();
        auto* host = NvidiaHost::GetSingleton();
        if (!ui || !host || host->SteppedAside() || !host->StartupConfigured()) { return; }

        // Build IMenu* -> name map from UI::menuMap for currently open menus.
        std::unordered_map<RE::IMenu*, std::string> namesByMenu;
        for (const auto& [name, entry] : ui->menuMap) {
            if (entry.menu && !name.empty()) {
                namesByMenu.emplace(entry.menu.get(), name.c_str());
            }
        }

        std::vector<std::string> openGameplayMenus;
        // Note: MainDrawWorldCompletion runs *inside* MenuManagerDrawInterfaceStart
        // before menu PostDisplay calls, so host->NativeUIPassActive() is still
        // false here. BeginWorldUIPass() checks NativeUIPassActive() during PostDisplay.
        const bool canRoute = settings.enabled &&
            host->DedicatedUITextureMode() &&
            host->WorldUIAvailable() &&
            !ui->GameIsPaused() &&
            !MainOrLoadingOpen(ui);

        t_frameStorage.routedMenus.clear();
        t_frameStorage.presentFrame = host->PresentCount();
        t_frameStorage.hudMarkers = settings.hudMarkers;
        t_frameStorage.syncHudMarkers = settings.syncHudMarkersEveryFrame;
        t_frameStorage.btps = settings.btps;
        t_frameStorage.btpsOpen = false;
        t_frameStorage.stampMotion = settings.stampMotionAndDepth;
        t_frameStorage.captured = false;
        t_frameStorage.hudSplit = false;
        t_frameStorage.hudSynced = false;
        t_frameStorage.menuRedirected = false;
        t_frameStorage.hudWorldClips = 0;
        t_frameStorage.hudStaticClips = 0;
        t_frameStorage.motionEntries.clear();
        t_frameStorage.routedNames.clear();

        for (const auto& menuPtr : ui->menuStack) {
            auto* menu = menuPtr.get();
            if (!menu) { continue; }
            const auto nameIt = namesByMenu.find(menu);
            if (nameIt == namesByMenu.end()) { continue; }
            const auto& name = nameIt->second;
            if (IsBtpsMenu(name)) {
                t_frameStorage.btpsOpen = true;
            }
            if (!IsProtectedSystemMenu(name)) {
                openGameplayMenus.push_back(name);
            }
            if (!canRoute) { continue; }
            const auto route = ClassifyMenu(name, settings);
            if (route == MenuRoute::None) { continue; }
            EnsurePostDisplayHook(menu, name);
            t_frameStorage.routedMenus.emplace(menu, RoutedEntry{route, name});
        }

        controller.RecordOpenGameplayMenus(std::move(openGameplayMenus));
        if (!canRoute || t_frameStorage.routedMenus.empty()) {
            if (settings.enabled) {
                SourceDLSSG::Backend::Get().SetFrameWorldUIMotion({});
                controller.RecordFrameResult(false, false, false, false, 0, 0, 0, {});
            }
            return;
        }

        t_frame = &t_frameStorage;
        active_ = true;
    }

    ScopedInterfaceDraw::~ScopedInterfaceDraw()
    {
        if (!active_) { return; }
        auto* frame = std::exchange(t_frame, nullptr);
        if (frame) {
            const auto motionCount = static_cast<std::uint32_t>(frame->motionEntries.size());
            SourceDLSSG::Backend::Get().SetFrameWorldUIMotion(
                frame->captured && frame->stampMotion ? std::move(frame->motionEntries) : std::vector<MotionEntry>{});
            Controller::Get().RecordFrameResult(frame->captured, frame->hudSplit, frame->hudSynced, frame->menuRedirected,
                frame->hudWorldClips, frame->hudStaticClips, motionCount, std::move(frame->routedNames));
            frame->routedMenus.clear();
            frame->motionEntries.clear();
        }
    }
}
