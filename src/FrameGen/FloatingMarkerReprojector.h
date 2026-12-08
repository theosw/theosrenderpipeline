#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace TheosRenderPipeline::WorldAttachedUI
{
    struct Vec3
    {
        float x{};
        float y{};
        float z{};
    };

    struct ScreenProjection
    {
        Vec3 worldPos{};
        float sx{}; // NiCamera::WorldPtToScreenPt3 xOut [0..1] left->right
        float sy{}; // NiCamera::WorldPtToScreenPt3 yOut [0..1] bottom->top
        float sz{}; // NiCamera::WorldPtToScreenPt3 zOut (0..1 in front of camera)
        bool valid{};
    };

    struct StageTransform
    {
        double rectLeft{};
        double rectTop{};
        double stageW{};
        double stageH{};
        double originX{};
        double originY{};
        double scaleX{1.0};
        double scaleY{1.0};

        bool Valid() const
        {
            return std::isfinite(rectLeft) && std::isfinite(rectTop) &&
                std::isfinite(stageW) && std::isfinite(stageH) &&
                std::isfinite(originX) && std::isfinite(originY) &&
                std::isfinite(scaleX) && std::isfinite(scaleY) &&
                stageW > 1.0 && stageH > 1.0 &&
                std::abs(scaleX) > 1e-4 && std::abs(scaleY) > 1e-4;
        }
    };

    struct CapturedTarget
    {
        std::string name;
        Vec3 worldPos{};
        float sxAdv{};
        float syAdv{};
        float szAdv{};
        double localXAdv{};
        double localYAdv{};
    };

    inline bool StageLocalToUV(double localX, double localY, const StageTransform& xform,
        double& outU, double& outV)
    {
        if (!xform.Valid() || !std::isfinite(localX) || !std::isfinite(localY)) { return false; }
        const double stageX = xform.originX + localX * xform.scaleX;
        const double stageY = xform.originY + localY * xform.scaleY;
        outU = (stageX - xform.rectLeft) / xform.stageW;
        outV = (stageY - xform.rectTop) / xform.stageH;
        return std::isfinite(outU) && std::isfinite(outV);
    }

    inline bool IsInteriorProjection(const ScreenProjection& p)
    {
        // Only reproject markers that were genuinely in front of the camera and
        // strictly inside the viewport (not clamped to the safe-rect border).
        return p.valid &&
            std::isfinite(p.worldPos.x) && std::isfinite(p.worldPos.y) && std::isfinite(p.worldPos.z) &&
            std::isfinite(p.sx) && std::isfinite(p.sy) && std::isfinite(p.sz) &&
            p.sz > 0.0f && p.sz < 1.0f &&
            p.sx >= 0.02f && p.sx <= 0.98f &&
            p.sy >= 0.02f && p.sy <= 0.98f;
    }

    inline int MatchProjectionForTarget(double targetU, double targetV,
        std::span<const ScreenProjection> projections, std::vector<bool>& used,
        double maxDistUV = 0.12)
    {
        if (!std::isfinite(targetU) || !std::isfinite(targetV) ||
            projections.empty() || used.size() != projections.size()) {
            return -1;
        }
        int bestIdx = -1;
        double bestDistSq = maxDistUV * maxDistUV;
        for (std::size_t i = 0; i < projections.size(); ++i) {
            if (used[i] || !IsInteriorProjection(projections[i])) { continue; }
            const double projU = static_cast<double>(projections[i].sx);
            const double projV = 1.0 - static_cast<double>(projections[i].sy);
            const double du = targetU - projU;
            const double dv = targetV - projV;
            const double distSq = du * du + dv * dv;
            if (distSq <= bestDistSq) {
                bestDistSq = distSq;
                bestIdx = static_cast<int>(i);
            }
        }
        if (bestIdx >= 0) {
            used[static_cast<std::size_t>(bestIdx)] = true;
        }
        return bestIdx;
    }

    enum class ReprojectResult : std::uint8_t
    {
        Unchanged = 0,
        Repositioned,
        BehindCamera,
    };

    inline ReprojectResult EvaluateReprojectedLocalPosition(const CapturedTarget& target,
        const StageTransform& xform, bool projectOk, float sxCur, float syCur, float szCur,
        double& outLocalX, double& outLocalY)
    {
        if (!xform.Valid()) { return ReprojectResult::Unchanged; }
        if ((!projectOk && (!std::isfinite(szCur) || szCur <= 0.0f)) ||
            (std::isfinite(szCur) && szCur <= 0.0f)) {
            return ReprojectResult::BehindCamera;
        }
        if (!std::isfinite(sxCur) || !std::isfinite(syCur) || !std::isfinite(szCur) || szCur >= 1.0f) {
            return ReprojectResult::Unchanged;
        }
        const double deltaU = static_cast<double>(sxCur) - static_cast<double>(target.sxAdv);
        const double deltaV = -(static_cast<double>(syCur) - static_cast<double>(target.syAdv));
        // Reject discontinuous teleports (e.g. cell transition or camera cut).
        if (!std::isfinite(deltaU) || !std::isfinite(deltaV) ||
            std::abs(deltaU) > 0.45 || std::abs(deltaV) > 0.45) {
            return ReprojectResult::Unchanged;
        }
        const double curStageX = xform.originX + target.localXAdv * xform.scaleX;
        const double curStageY = xform.originY + target.localYAdv * xform.scaleY;
        const double marginX = (std::min)(35.0, xform.stageW * 0.03);
        const double marginY = (std::min)(35.0, xform.stageH * 0.05);
        const double newStageX = std::clamp(curStageX + deltaU * xform.stageW,
            xform.rectLeft + marginX, xform.rectLeft + xform.stageW - marginX);
        const double newStageY = std::clamp(curStageY + deltaV * xform.stageH,
            xform.rectTop + marginY, xform.rectTop + xform.stageH - marginY);
        const double localX = (newStageX - xform.originX) / xform.scaleX;
        const double localY = (newStageY - xform.originY) / xform.scaleY;
        if (!std::isfinite(localX) || !std::isfinite(localY)) { return ReprojectResult::Unchanged; }
        outLocalX = localX;
        outLocalY = localY;
        return ReprojectResult::Repositioned;
    }

    inline bool ComputeReprojectedLocalPosition(const CapturedTarget& target,
        const StageTransform& xform, float sxCur, float syCur, float szCur,
        double& outLocalX, double& outLocalY)
    {
        return EvaluateReprojectedLocalPosition(target, xform, true, sxCur, syCur, szCur,
            outLocalX, outLocalY) == ReprojectResult::Repositioned;
    }
}
