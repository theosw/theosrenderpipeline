#include <PCH.h>
#include "WorldAttachedUIHooks.h"
#include "FrameGen/FloatingMarkerReprojector.h"
#include "FrameGen/WorldAttachedUIPolicy.h"
#include "FrameGen/NvidiaHost.h"
#include "FrameGen/SourceDLSSGBackend.h"
#include "HookDetour.h"
#include "OverlayUI.h"

#include <array>
#include <atomic>
#include <chrono>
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
        using FloatingUpdateFn = void (*)(RE::HUDObject*, std::uintptr_t, std::uintptr_t, std::uintptr_t);
        using WorldPtToScreenPt3Fn = bool (*)(const float[4][4], const RE::NiRect<float>&, const RE::NiPoint3&,
            float&, float&, float&, float);
        constexpr std::size_t kFloatingUpdateVtableSlot = 1;
        constexpr std::size_t kPostDisplayVtableSlot = 6;
        constexpr std::size_t kMaxCapturedProjections = 32;

        std::mutex g_vtableMutex;
        std::unordered_map<std::uintptr_t*, PostDisplayFn> g_originalPostDisplay;
        std::unordered_map<std::uintptr_t*, FloatingUpdateFn> g_originalFloatingUpdate;

        std::mutex g_worldPtHookMutex;
        std::atomic<WorldPtToScreenPt3Fn> g_originalWorldPtToScreenPt3{nullptr};
        bool g_worldPtHookAttempted = false;

        thread_local bool t_inFloatingUpdate = false;
        thread_local std::vector<ScreenProjection> t_capturedProjections;

        struct CapturedSnapshot
        {
            std::string containerPath;
            std::vector<CapturedTarget> targets;
            std::chrono::steady_clock::time_point capturedAt{};
        };

        std::mutex g_capturedMutex;
        CapturedSnapshot g_capturedSnapshot;

        bool MainOrLoadingOpen(RE::UI* ui);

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

        FloatingUpdateFn FindOriginalFloatingUpdate(std::uintptr_t* vtable)
        {
            std::scoped_lock lock(g_vtableMutex);
            const auto it = g_originalFloatingUpdate.find(vtable);
            return it != g_originalFloatingUpdate.end() ? it->second : nullptr;
        }

        bool WorldPtToScreenPt3Thunk(const float a_matrix[4][4], const RE::NiRect<float>& a_port,
            const RE::NiPoint3& a_point, float& a_xOut, float& a_yOut, float& a_zOut, float a_zeroTolerance)
        {
            const auto orig = g_originalWorldPtToScreenPt3.load(std::memory_order_acquire);
            if (!orig) { return false; }
            const bool ok = orig(a_matrix, a_port, a_point, a_xOut, a_yOut, a_zOut, a_zeroTolerance);
            if (t_inFloatingUpdate && t_capturedProjections.size() < kMaxCapturedProjections) {
                t_capturedProjections.push_back(ScreenProjection{
                    Vec3{a_point.x, a_point.y, a_point.z},
                    a_xOut, a_yOut, a_zOut, ok
                });
            }
            return ok;
        }

        bool EnsureWorldPtToScreenPt3Hook()
        {
            if (g_originalWorldPtToScreenPt3.load(std::memory_order_acquire)) { return true; }
            std::scoped_lock lock(g_worldPtHookMutex);
            if (g_originalWorldPtToScreenPt3.load(std::memory_order_acquire)) { return true; }
            if (g_worldPtHookAttempted) { return false; }
            g_worldPtHookAttempted = true;

            const auto site = REL::RelocationID(69270, 70640).address();
            std::array<std::uint8_t, 16> entry{};
            if (!site || !HookSafety::Read(site, entry.data(), entry.size())) {
                logger::warn("[WorldUI] NiCamera::WorldPtToScreenPt3 is unreadable; per-frame marker reprojection disabled");
                return false;
            }
            const bool chained = entry[0] == 0xE9 || (entry[0] == 0xFF && entry[1] == 0x25);
            if (!chained && !HookSafety::SafePrologueLength(entry.data(), entry.size())) {
                std::string bytes;
                for (const auto byte : entry) { bytes += std::format("{:02X} ", byte); }
                logger::warn("[WorldUI] NiCamera::WorldPtToScreenPt3 prologue is not safely hookable ({}); per-frame marker reprojection disabled", bytes);
                return false;
            }
            const auto origAddr = HookSafety::InstallEntryDetour(site, reinterpret_cast<std::uintptr_t>(&WorldPtToScreenPt3Thunk));
            if (!origAddr) {
                logger::warn("[WorldUI] could not hook NiCamera::WorldPtToScreenPt3 (0x{:X}); per-frame marker reprojection disabled", site);
                return false;
            }
            g_originalWorldPtToScreenPt3.store(reinterpret_cast<WorldPtToScreenPt3Fn>(origAddr), std::memory_order_release);
            logger::info("[WorldUI] hooked NiCamera::WorldPtToScreenPt3 at 0x{:X}{} for 0-lag floating marker reprojection",
                site, chained ? " behind another plugin" : "");
            return true;
        }

        bool BuildFloatingContainerTransform(RE::GFxMovieView* movie, const RE::GFxValue& hudBase,
            const RE::GFxValue& container, StageTransform& out)
        {
            if (!movie) { return false; }
            const auto rect = movie->GetVisibleFrameRect();
            out.rectLeft = static_cast<double>(rect.left);
            out.rectTop = static_cast<double>(rect.top);
            out.stageW = static_cast<double>(rect.right) - static_cast<double>(rect.left);
            out.stageH = static_cast<double>(rect.bottom) - static_cast<double>(rect.top);

            RE::GFxValue::DisplayInfo baseInfo;
            double baseX = 0.0, baseY = 0.0, baseSX = 1.0, baseSY = 1.0;
            if (hudBase.GetDisplayInfo(&baseInfo)) {
                baseX = baseInfo.GetX();
                baseY = baseInfo.GetY();
                baseSX = SafeScale(baseInfo.GetXScale());
                baseSY = SafeScale(baseInfo.GetYScale());
            }

            RE::GFxValue::DisplayInfo contInfo;
            double contX = 0.0, contY = 0.0, contSX = 1.0, contSY = 1.0;
            if (container.GetDisplayInfo(&contInfo)) {
                contX = contInfo.GetX();
                contY = contInfo.GetY();
                contSX = SafeScale(contInfo.GetXScale());
                contSY = SafeScale(contInfo.GetYScale());
            }

            out.originX = baseX + contX * baseSX;
            out.originY = baseY + contY * baseSY;
            out.scaleX = baseSX * contSX;
            out.scaleY = baseSY * contSY;
            return out.Valid();
        }

        bool FindFloatingContainer(RE::GFxMovieView* movie, RE::GFxValue& outHudBase,
            RE::GFxValue& outContainer, std::string& outPath)
        {
            if (!movie) { return false; }
            if (!movie->GetVariable(&outHudBase, "_level0.HUDMovieBaseInstance") || !outHudBase.IsDisplayObject()) {
                return false;
            }
            static constexpr const char* kCandidatePaths[] = {
                "_level0.HUDMovieBaseInstance.FloatingQuestMarkerInstance",
                "_level0.HUDMovieBaseInstance.FloatingQuestMarkers",
            };
            for (const char* path : kCandidatePaths) {
                if (movie->GetVariable(&outContainer, path) && outContainer.IsDisplayObject()) {
                    outPath = path;
                    return true;
                }
            }
            return false;
        }

        void FloatingUpdateThunk(RE::HUDObject* self, std::uintptr_t a2, std::uintptr_t a3, std::uintptr_t a4)
        {
            if (!self) { return; }
            auto* vtable = *reinterpret_cast<std::uintptr_t**>(self);
            const auto original = FindOriginalFloatingUpdate(vtable);
            if (!original) { return; }

            const auto settings = Controller::Get().GetSettings();
            const bool wantCapture = settings.enabled && settings.hudMarkers && settings.syncHudMarkersEveryFrame &&
                g_originalWorldPtToScreenPt3.load(std::memory_order_acquire) != nullptr;
            if (!wantCapture) {
                original(self, a2, a3, a4);
                return;
            }

            t_capturedProjections.clear();
            struct CaptureScope
            {
                CaptureScope() { t_inFloatingUpdate = true; }
                ~CaptureScope() { t_inFloatingUpdate = false; }
            } captureScope;

            original(self, a2, a3, a4);
            t_inFloatingUpdate = false;

            auto* movie = self->view.get();
            CapturedSnapshot snap;
            snap.capturedAt = std::chrono::steady_clock::now();

            RE::GFxValue hudBase, container;
            StageTransform xform;
            if (movie && !t_capturedProjections.empty() &&
                FindFloatingContainer(movie, hudBase, container, snap.containerPath) &&
                BuildFloatingContainerTransform(movie, hudBase, container, xform)) {
                std::vector<bool> used(t_capturedProjections.size(), false);
                container.VisitMembers([&](const char* childName, const RE::GFxValue& childVal) {
                    if (!childName || !childVal.IsDisplayObject()) { return; }
                    RE::GFxValue::DisplayInfo info;
                    if (!childVal.GetDisplayInfo(&info) || !info.GetVisible() || info.GetAlpha() <= 1.0) { return; }
                    const double lx = info.GetX();
                    const double ly = info.GetY();
                    double u = 0.0, v = 0.0;
                    if (!StageLocalToUV(lx, ly, xform, u, v)) { return; }
                    const int idx = MatchProjectionForTarget(u, v, t_capturedProjections, used);
                    if (idx < 0) { return; }
                    const auto& proj = t_capturedProjections[static_cast<std::size_t>(idx)];
                    snap.targets.push_back(CapturedTarget{
                        childName, proj.worldPos, proj.sx, proj.sy, proj.sz, lx, ly
                    });
                });
            }

            std::scoped_lock lock(g_capturedMutex);
            g_capturedSnapshot = std::move(snap);
        }

        bool EnsureFloatingUpdateHook(RE::HUDObject* obj)
        {
            if (!obj) { return false; }
            auto* vtable = *reinterpret_cast<std::uintptr_t**>(obj);
            if (!vtable) { return false; }
            std::scoped_lock lock(g_vtableMutex);
            if (g_originalFloatingUpdate.contains(vtable)) { return true; }
            const auto current = reinterpret_cast<FloatingUpdateFn>(vtable[kFloatingUpdateVtableSlot]);
            if (!current || current == &FloatingUpdateThunk) { return true; }
            g_originalFloatingUpdate.emplace(vtable, current);
            REL::safe_write(reinterpret_cast<std::uintptr_t>(vtable + kFloatingUpdateVtableSlot),
                reinterpret_cast<std::uintptr_t>(&FloatingUpdateThunk));
            logger::info("[WorldUI] hooked FloatingQuestMarker::Update vtable=0x{:X} original=0x{:X}",
                reinterpret_cast<std::uintptr_t>(vtable), reinterpret_cast<std::uintptr_t>(current));
            return true;
        }

        void EnsureFloatingMarkerHooks(RE::IMenu* self)
        {
            auto* hudMenu = static_cast<RE::HUDMenu*>(self);
            auto& objects = hudMenu->GetRuntimeData().objects;
            if (objects.empty()) { return; }

            static const std::uintptr_t kFloatingVtable = RE::VTABLE_FloatingQuestMarker[0].address();
            static const std::uintptr_t kFloatingUpdateAddr = REL::RelocationID(50781, 51676).address();

            for (auto* obj : objects) {
                if (!obj) { continue; }
                auto* vtable = *reinterpret_cast<std::uintptr_t**>(obj);
                if (!vtable) { continue; }
                const auto vtableAddr = reinterpret_cast<std::uintptr_t>(vtable);
                if (vtableAddr == kFloatingVtable || vtable[kFloatingUpdateVtableSlot] == kFloatingUpdateAddr ||
                    FindOriginalFloatingUpdate(vtable) != nullptr) {
                    EnsureFloatingUpdateHook(obj);
                    return;
                }
            }
        }

        struct ReprojectGuard
        {
            struct SavedClip
            {
                RE::GFxValue clip;
                double origX{};
                double origY{};
                double appliedX{};
                double appliedY{};
                bool moved{};
                bool hid{};
            };
            std::vector<SavedClip> saved;

            void ApplyMove(RE::GFxValue clip, double origX, double origY, double newX, double newY)
            {
                RE::GFxValue::DisplayInfo info;
                info.SetX(newX);
                info.SetY(newY);
                clip.SetDisplayInfo(info);
                saved.push_back(SavedClip{std::move(clip), origX, origY, newX, newY, true, false});
            }

            void ApplyHide(RE::GFxValue clip)
            {
                RE::GFxValue::DisplayInfo info;
                info.SetVisible(false);
                clip.SetDisplayInfo(info);
                saved.push_back(SavedClip{std::move(clip), 0.0, 0.0, 0.0, 0.0, false, true});
            }

            ~ReprojectGuard()
            {
                for (auto& entry : saved) {
                    RE::GFxValue::DisplayInfo current;
                    const bool haveCurrent = entry.clip.GetDisplayInfo(&current);
                    RE::GFxValue::DisplayInfo restore;
                    bool needRestore = false;
                    // Tolerance accounts for Scaleform's 0.05-unit twip quantization while
                    // avoiding clobbering if another update moved the clip concurrently.
                    if (entry.moved && (!haveCurrent ||
                        (std::abs(current.GetX() - entry.appliedX) <= 0.1 &&
                         std::abs(current.GetY() - entry.appliedY) <= 0.1))) {
                        restore.SetX(entry.origX);
                        restore.SetY(entry.origY);
                        needRestore = true;
                    }
                    if (entry.hid && (!haveCurrent || !current.GetVisible())) {
                        restore.SetVisible(true);
                        needRestore = true;
                    }
                    if (needRestore) {
                        entry.clip.SetDisplayInfo(restore);
                    }
                }
            }
        };

        bool ReprojectFloatingQuestMarkers(RE::GFxMovieView* movie, const RE::GFxValue& hudBase,
            ReprojectGuard& guard)
        {
            const auto projectFn = g_originalWorldPtToScreenPt3.load(std::memory_order_acquire);
            if (!movie || !projectFn) { return false; }

            CapturedSnapshot snap;
            {
                std::scoped_lock lock(g_capturedMutex);
                snap = g_capturedSnapshot;
            }
            if (snap.targets.empty() || snap.containerPath.empty()) { return false; }
            const auto ageMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - snap.capturedAt).count();
            if (ageMs < 0 || ageMs > 500) { return false; }

            RE::GFxValue container;
            if (!movie->GetVariable(&container, snap.containerPath.c_str()) || !container.IsDisplayObject()) {
                return false;
            }
            StageTransform xform;
            if (!BuildFloatingContainerTransform(movie, hudBase, container, xform)) {
                return false;
            }

            static REL::Relocation<float(*)[4][4]> g_w2c{ REL::RelocationID(519579, 406126) };
            static REL::Relocation<RE::NiRect<float>*> g_vp{ REL::RelocationID(519618, 406160) };

            bool updatedAny = false;
            for (const auto& target : snap.targets) {
                RE::GFxValue clip;
                if (!container.GetMember(target.name.c_str(), &clip) || !clip.IsDisplayObject()) { continue; }
                RE::GFxValue::DisplayInfo info;
                if (!clip.GetDisplayInfo(&info) || !info.GetVisible() || info.GetAlpha() <= 1.0) { continue; }
                const double curX = info.GetX();
                const double curY = info.GetY();
                // Skip if another system moved this clip since FloatingQuestMarker::Update() captured it.
                if (std::abs(curX - target.localXAdv) > 2.0 || std::abs(curY - target.localYAdv) > 2.0) {
                    continue;
                }
                const RE::NiPoint3 pt{target.worldPos.x, target.worldPos.y, target.worldPos.z};
                float sxCur = 0.0f, syCur = 0.0f, szCur = 0.0f;
                const bool projectOk = projectFn(*g_w2c, *g_vp, pt, sxCur, syCur, szCur, 1e-5f);
                double newX = curX, newY = curY;
                const auto result = EvaluateReprojectedLocalPosition(target, xform, projectOk,
                    sxCur, syCur, szCur, newX, newY);
                if (result == ReprojectResult::Repositioned) {
                    guard.ApplyMove(std::move(clip), curX, curY, newX, newY);
                    updatedAny = true;
                } else if (result == ReprojectResult::BehindCamera) {
                    guard.ApplyHide(std::move(clip));
                    updatedAny = true;
                }
            }
            if (updatedAny) {
                static bool loggedActive = false;
                if (!loggedActive) {
                    loggedActive = true;
                    logger::info("[WorldUI] 0-lag floating marker reprojection active ({} target{})",
                        guard.saved.size(), guard.saved.size() == 1 ? "" : "s");
                }
            }
            return updatedAny;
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

            if (wantHudMarkers && frame.syncHudMarkers) {
                EnsureFloatingMarkerHooks(self);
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

            // Reproject active floating quest markers from their captured 3D world positions
            // using this frame's fresh g_worldToCamMatrix so markers lock 1:1 with the 3D scene
            // (eliminating the 1-frame AdvanceMovie lag and BSTaskPool cadence beats).
            ReprojectGuard reprojectGuard;
            if (wantHudMarkers && frame.syncHudMarkers) {
                frame.hudSynced = ReprojectFloatingQuestMarkers(movie, hudBase, reprojectGuard);
            }

            const auto matchesWorldClip = [&](std::string_view name) {
                return (wantHudMarkers && IsWorldAttachedHudClipName(name)) ||
                    (wantBtpsCompanion && IsBtpsCompanionHudClipName(name));
            };

            std::vector<RE::GFxValue> worldClips;
            std::vector<RE::GFxValue> staticClips;
            std::vector<std::pair<std::string, RE::GFxValue>> namedWorldClips;
            std::vector<std::string> worldClipNames;
            bool sawFloatingInstance = false;
            hudBase.VisitMembers([&](const char* name, const RE::GFxValue& val) {
                if (!name || !val.IsDisplayObject()) { return; }
                RE::GFxValue::DisplayInfo info;
                if (!val.GetDisplayInfo(&info) || !info.GetVisible()) { return; }
                if (matchesWorldClip(name)) {
                    worldClips.push_back(val);
                    worldClipNames.emplace_back(name);
                    if (EqualsIgnoreCase(name, "FloatingQuestMarkerInstance")) {
                        sawFloatingInstance = true;
                    }
                    namedWorldClips.emplace_back(name, val);
                } else {
                    staticClips.push_back(val);
                }
            });
            if (sawFloatingInstance) {
                std::erase_if(namedWorldClips, [](const auto& entry) {
                    return EqualsIgnoreCase(entry.first, "FloatingQuestMarker_mc");
                });
            }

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

    void InstallStartupHooks()
    {
        EnsureWorldPtToScreenPt3Hook();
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
