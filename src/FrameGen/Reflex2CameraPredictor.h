#pragma once

#include <Windows.h>
#include <DirectXMath.h>
#include <sl_consts.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <thread>

namespace TheosRenderPipeline::Reflex2
{
    inline constexpr float kPi = 3.14159265358979323846f;
    inline constexpr float kDegToRad = kPi / 180.0f;
    inline constexpr float kRadToDeg = 180.0f / kPi;

    struct CameraMatrices
    {
        DirectX::XMFLOAT4X4 worldToView{};
        DirectX::XMFLOAT4X4 viewToClip{};
        bool depthInverted{};
        bool valid{};
    };

    // Camera-basis boom arm (pivot -> camera eye) for 3rd-person orbit warping.
    // When valid, turning the camera orbits its eye position around the player pivot
    // so the player character stays anchored on screen instead of snapping back.
    struct OrbitArm
    {
        float right{};
        float fwd{};
        float up{};
        bool valid{};
    };

    inline OrbitArm ComputeOrbitArmLocal(const sl::Constants& c, const sl::float3& pivotWorld,
        float minDist = 15.0f, float maxDist = 1500.0f) noexcept
    {
        using namespace DirectX;
        OrbitArm out{};
        if (!std::isfinite(pivotWorld.x) || !std::isfinite(pivotWorld.y) || !std::isfinite(pivotWorld.z) ||
            !std::isfinite(c.cameraPos.x) || !std::isfinite(c.cameraPos.y) || !std::isfinite(c.cameraPos.z) ||
            !std::isfinite(c.cameraRight.x) || !std::isfinite(c.cameraUp.x) || !std::isfinite(c.cameraFwd.x)) {
            return out;
        }
        const XMVECTOR arm = XMVectorSet(
            c.cameraPos.x - pivotWorld.x,
            c.cameraPos.y - pivotWorld.y,
            c.cameraPos.z - pivotWorld.z,
            0.0f);
        const float dist = XMVectorGetX(XMVector3Length(arm));
        if (!std::isfinite(dist) || dist < minDist || dist > maxDist) {
            return out;
        }
        const XMVECTOR r = XMVector3Normalize(XMVectorSet(c.cameraRight.x, c.cameraRight.y, c.cameraRight.z, 0.0f));
        const XMVECTOR f = XMVector3Normalize(XMVectorSet(c.cameraFwd.x, c.cameraFwd.y, c.cameraFwd.z, 0.0f));
        const XMVECTOR u = XMVector3Normalize(XMVectorSet(c.cameraUp.x, c.cameraUp.y, c.cameraUp.z, 0.0f));
        out.right = XMVectorGetX(XMVector3Dot(arm, r));
        out.fwd = XMVectorGetX(XMVector3Dot(arm, f));
        out.up = XMVectorGetX(XMVector3Dot(arm, u));
        out.valid = std::isfinite(out.right) && std::isfinite(out.fwd) && std::isfinite(out.up);
        return out;
    }

    inline OrbitArm InterpolateOrbitArm(const OrbitArm& prev, const OrbitArm& cur, float phase) noexcept
    {
        if (!prev.valid || !cur.valid) { return cur; }
        const float t = std::clamp(std::isfinite(phase) ? phase : 1.0f, 0.0f, 1.0f);
        return OrbitArm{
            prev.right + (cur.right - prev.right) * t,
            prev.fwd + (cur.fwd - prev.fwd) * t,
            prev.up + (cur.up - prev.up) * t,
            true
        };
    }

    namespace detail
    {
        inline bool IsFiniteMatrix(const DirectX::XMFLOAT4X4& m) noexcept
        {
            for (const auto& row : m.m) {
                for (float v : row) {
                    if (!std::isfinite(v)) { return false; }
                }
            }
            return true;
        }

        inline bool IsFiniteVec3(const sl::float3& v) noexcept
        {
            return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
        }

        inline DirectX::XMVECTOR RotateAroundAxis(DirectX::FXMVECTOR v, DirectX::FXMVECTOR unitAxis, float angleRad) noexcept
        {
            using namespace DirectX;
            const float c = std::cos(angleRad);
            const float s = std::sin(angleRad);
            const XMVECTOR cross = XMVector3Cross(unitAxis, v);
            const XMVECTOR dot = XMVector3Dot(unitAxis, v);
            return XMVectorAdd(
                XMVectorAdd(XMVectorScale(v, c), XMVectorScale(cross, s)),
                XMVectorScale(unitAxis, XMVectorGetX(dot) * (1.0f - c)));
        }

        inline DirectX::XMFLOAT4X4 PackCameraRelativeView(
            DirectX::FXMVECTOR right, DirectX::FXMVECTOR up, DirectX::FXMVECTOR fwd, float zDirection,
            DirectX::FXMVECTOR eyeDelta = DirectX::XMVectorZero()) noexcept
        {
            using namespace DirectX;
            const XMVECTOR zAxis = XMVectorScale(fwd, zDirection);
            XMFLOAT3 r{}, u{}, f{};
            XMStoreFloat3(&r, right);
            XMStoreFloat3(&u, up);
            XMStoreFloat3(&f, zAxis);
            DirectX::XMFLOAT4X4 m{};
            m._11 = r.x; m._12 = u.x; m._13 = f.x; m._14 = 0.0f;
            m._21 = r.y; m._22 = u.y; m._23 = f.y; m._24 = 0.0f;
            m._31 = r.z; m._32 = u.z; m._33 = f.z; m._34 = 0.0f;
            m._41 = -XMVectorGetX(XMVector3Dot(eyeDelta, right));
            m._42 = -XMVectorGetX(XMVector3Dot(eyeDelta, up));
            m._43 = -XMVectorGetX(XMVector3Dot(eyeDelta, zAxis));
            m._44 = 1.0f;
            return m;
        }
    }

    // Reconstructs camera-relative WorldToView (origin at camera center for full
    // float32 precision) and ViewToClip directly from Streamline's camera constants.
    inline CameraMatrices ReconstructCameraRelativeMatrices(const sl::Constants& c) noexcept
    {
        using namespace DirectX;
        CameraMatrices out{};
        if (!detail::IsFiniteVec3(c.cameraRight) || !detail::IsFiniteVec3(c.cameraUp) || !detail::IsFiniteVec3(c.cameraFwd)) {
            return out;
        }
        static_assert(sizeof(out.viewToClip) == sizeof(c.cameraViewToClip));
        std::memcpy(&out.viewToClip, &c.cameraViewToClip, sizeof(out.viewToClip));
        if (!detail::IsFiniteMatrix(out.viewToClip) || std::abs(out.viewToClip._34) < 0.5f) {
            return out;
        }
        const float direction = out.viewToClip._34 > 0.0f ? 1.0f : -1.0f;
        const XMVECTOR right = XMVector3Normalize(XMVectorSet(c.cameraRight.x, c.cameraRight.y, c.cameraRight.z, 0.0f));
        const XMVECTOR up = XMVector3Normalize(XMVectorSet(c.cameraUp.x, c.cameraUp.y, c.cameraUp.z, 0.0f));
        const XMVECTOR fwd = XMVector3Normalize(XMVectorSet(c.cameraFwd.x, c.cameraFwd.y, c.cameraFwd.z, 0.0f));
        if (XMVectorGetX(XMVector3LengthSq(right)) < 0.5f ||
            XMVectorGetX(XMVector3LengthSq(up)) < 0.5f ||
            XMVectorGetX(XMVector3LengthSq(fwd)) < 0.5f) {
            return out;
        }
        out.worldToView = detail::PackCameraRelativeView(right, up, fwd, direction);
        out.depthInverted = c.depthInverted == sl::eTrue;
        out.valid = detail::IsFiniteMatrix(out.worldToView);
        return out;
    }

    // Builds a camera-relative target view matrix rotated by (deltaYawRad, deltaPitchRad):
    //   +deltaYawRad   turns the camera RIGHT around world-Z (zero roll drift, consistent at all pitch angles).
    //   +deltaPitchRad tilts the camera UP around the new local right axis.
    // When `orbitArm.valid` is true (3rd person), orbits the eye position around the pivot
    // so the player character remains anchored on screen instead of snapping back on real frames.
    inline CameraMatrices BuildRotatedCamera(const sl::Constants& c, float deltaYawRad, float deltaPitchRad,
        const OrbitArm& orbitArm = {}) noexcept
    {
        using namespace DirectX;
        CameraMatrices out = ReconstructCameraRelativeMatrices(c);
        if (!out.valid || !std::isfinite(deltaYawRad) || !std::isfinite(deltaPitchRad)) {
            out.valid = false;
            return out;
        }
        if (std::abs(deltaYawRad) < 1e-7f && std::abs(deltaPitchRad) < 1e-7f) {
            return out;
        }
        const float direction = out.viewToClip._34 > 0.0f ? 1.0f : -1.0f;
        const XMVECTOR origRight = XMVector3Normalize(XMVectorSet(c.cameraRight.x, c.cameraRight.y, c.cameraRight.z, 0.0f));
        const XMVECTOR origUp = XMVector3Normalize(XMVectorSet(c.cameraUp.x, c.cameraUp.y, c.cameraUp.z, 0.0f));
        const XMVECTOR origFwd = XMVector3Normalize(XMVectorSet(c.cameraFwd.x, c.cameraFwd.y, c.cameraFwd.z, 0.0f));
        XMVECTOR right = origRight;
        XMVECTOR up = origUp;
        XMVECTOR fwd = origFwd;

        // 1. Yaw consistently around world-Z (aligned in sign with cross(fwd, right) so handedness
        //    is invariant, matching MeasureCameraRotation's world-Z heading decomposition).
        if (std::abs(deltaYawRad) >= 1e-7f) {
            const XMVECTOR localYawAxis = XMVector3Normalize(XMVector3Cross(fwd, right));
            const XMVECTOR worldZ = XMVectorSet(0.0f, 0.0f, 1.0f, 0.0f);
            const float alignZ = XMVectorGetX(XMVector3Dot(localYawAxis, worldZ));
            const XMVECTOR yawAxis = std::abs(alignZ) > 0.05f
                ? XMVectorScale(worldZ, alignZ >= 0.0f ? 1.0f : -1.0f)
                : localYawAxis;
            right = detail::RotateAroundAxis(right, yawAxis, deltaYawRad);
            up = detail::RotateAroundAxis(up, yawAxis, deltaYawRad);
            fwd = detail::RotateAroundAxis(fwd, yawAxis, deltaYawRad);
        }

        // 2. Pitch around local pitch axis = normalize(cross(fwd, up)), tilting fwd toward up.
        if (std::abs(deltaPitchRad) >= 1e-7f) {
            const XMVECTOR pitchAxis = XMVector3Normalize(XMVector3Cross(fwd, up));
            if (XMVectorGetX(XMVector3LengthSq(pitchAxis)) > 0.5f) {
                fwd = detail::RotateAroundAxis(fwd, pitchAxis, deltaPitchRad);
                up = detail::RotateAroundAxis(up, pitchAxis, deltaPitchRad);
                right = detail::RotateAroundAxis(right, pitchAxis, deltaPitchRad);
            }
        }

        // Re-orthonormalize while preserving handedness of the original basis.
        fwd = XMVector3Normalize(fwd);
        right = XMVector3Normalize(XMVectorSubtract(right, XMVectorScale(fwd, XMVectorGetX(XMVector3Dot(right, fwd)))));
        up = XMVector3Normalize(XMVectorSubtract(
            XMVectorSubtract(up, XMVectorScale(fwd, XMVectorGetX(XMVector3Dot(up, fwd)))),
            XMVectorScale(right, XMVectorGetX(XMVector3Dot(up, right)))));

        XMVECTOR eyeDelta = XMVectorZero();
        if (orbitArm.valid) {
            const XMVECTOR armOld = XMVectorAdd(
                XMVectorAdd(XMVectorScale(origRight, orbitArm.right), XMVectorScale(origFwd, orbitArm.fwd)),
                XMVectorScale(origUp, orbitArm.up));
            const XMVECTOR armNew = XMVectorAdd(
                XMVectorAdd(XMVectorScale(right, orbitArm.right), XMVectorScale(fwd, orbitArm.fwd)),
                XMVectorScale(up, orbitArm.up));
            eyeDelta = XMVectorSubtract(armNew, armOld);
        }

        out.worldToView = detail::PackCameraRelativeView(right, up, fwd, direction, eyeDelta);
        out.valid = detail::IsFiniteMatrix(out.worldToView);
        return out;
    }

    // Builds the 128-byte Latewarp.MatrixBuffer payload:
    //   out32[0..15]  = M = inverse(targetWorldToView * targetViewToClip) * (renderedWorldToView * renderedViewToClip)
    //   out32[16..31] = inverse(M)
    inline bool BuildLatewarpMatrixBuffer(
        float out32[32],
        const DirectX::XMFLOAT4X4& targetWorldToView,
        const DirectX::XMFLOAT4X4& targetViewToClip,
        const DirectX::XMFLOAT4X4& renderedWorldToView,
        const DirectX::XMFLOAT4X4& renderedViewToClip) noexcept
    {
        using namespace DirectX;
        const auto writeIdentity = [&] {
            XMFLOAT4X4 id{};
            XMStoreFloat4x4(&id, XMMatrixIdentity());
            std::memcpy(out32, &id, sizeof(id));
            std::memcpy(out32 + 16, &id, sizeof(id));
        };
        if (!detail::IsFiniteMatrix(targetWorldToView) || !detail::IsFiniteMatrix(targetViewToClip) ||
            !detail::IsFiniteMatrix(renderedWorldToView) || !detail::IsFiniteMatrix(renderedViewToClip)) {
            writeIdentity();
            return false;
        }
        const XMMATRIX vpTarget = XMLoadFloat4x4(&targetWorldToView) * XMLoadFloat4x4(&targetViewToClip);
        const XMMATRIX vpRendered = XMLoadFloat4x4(&renderedWorldToView) * XMLoadFloat4x4(&renderedViewToClip);
        XMVECTOR detTarget{};
        const XMMATRIX invTarget = XMMatrixInverse(&detTarget, vpTarget);
        if (!std::isfinite(XMVectorGetX(detTarget)) || std::abs(XMVectorGetX(detTarget)) < 1e-12f) {
            writeIdentity();
            return false;
        }
        const XMMATRIX m = invTarget * vpRendered;
        XMVECTOR detM{};
        const XMMATRIX invM = XMMatrixInverse(&detM, m);
        if (!std::isfinite(XMVectorGetX(detM)) || std::abs(XMVectorGetX(detM)) < 1e-12f) {
            writeIdentity();
            return false;
        }
        XMFLOAT4X4 mPacked{}, invMPacked{};
        XMStoreFloat4x4(&mPacked, m);
        XMStoreFloat4x4(&invMPacked, invM);
        if (!detail::IsFiniteMatrix(mPacked) || !detail::IsFiniteMatrix(invMPacked)) {
            writeIdentity();
            return false;
        }
        std::memcpy(out32, &mPacked, sizeof(mPacked));
        std::memcpy(out32 + 16, &invMPacked, sizeof(invMPacked));
        return true;
    }

    // Builds a row-major clip-to-clip matrix mapping Target NDC (anchored at renderedConst.cameraPos)
    // into Donor clip space (anchored at donorConst.cameraPos), accounting for both rotation and
    // world translation (walking / 3rd-person orbit) between the rendered frame and a real donor frame.
    inline bool BuildClipToDonorMatrix(
        const sl::Constants& renderedConst,
        const CameraMatrices& targetCam,
        const sl::Constants& donorConst,
        float out16[16]) noexcept
    {
        using namespace DirectX;
        const auto writeIdentity = [&] {
            XMFLOAT4X4 id{};
            XMStoreFloat4x4(&id, XMMatrixIdentity());
            std::memcpy(out16, &id, sizeof(id));
        };
        if (!targetCam.valid || !detail::IsFiniteMatrix(targetCam.worldToView) ||
            !detail::IsFiniteMatrix(targetCam.viewToClip) ||
            !detail::IsFiniteVec3(renderedConst.cameraPos) || !detail::IsFiniteVec3(donorConst.cameraPos)) {
            writeIdentity();
            return false;
        }
        const auto donorBase = ReconstructCameraRelativeMatrices(donorConst);
        if (!donorBase.valid) {
            writeIdentity();
            return false;
        }
        const float direction = donorConst.cameraViewToClip[2].w > 0.0f ? 1.0f : -1.0f;
        const XMVECTOR dRight = XMVector3Normalize(XMVectorSet(donorConst.cameraRight.x, donorConst.cameraRight.y, donorConst.cameraRight.z, 0.0f));
        const XMVECTOR dUp = XMVector3Normalize(XMVectorSet(donorConst.cameraUp.x, donorConst.cameraUp.y, donorConst.cameraUp.z, 0.0f));
        const XMVECTOR dFwd = XMVector3Normalize(XMVectorSet(donorConst.cameraFwd.x, donorConst.cameraFwd.y, donorConst.cameraFwd.z, 0.0f));
        const XMVECTOR eyeRelRendered = XMVectorSet(
            donorConst.cameraPos.x - renderedConst.cameraPos.x,
            donorConst.cameraPos.y - renderedConst.cameraPos.y,
            donorConst.cameraPos.z - renderedConst.cameraPos.z,
            0.0f);
        const XMFLOAT4X4 donorViewRel = detail::PackCameraRelativeView(dRight, dUp, dFwd, direction, eyeRelRendered);
        if (!detail::IsFiniteMatrix(donorViewRel)) {
            writeIdentity();
            return false;
        }
        const XMMATRIX vpTarget = XMLoadFloat4x4(&targetCam.worldToView) * XMLoadFloat4x4(&targetCam.viewToClip);
        const XMMATRIX vpDonor = XMLoadFloat4x4(&donorViewRel) * XMLoadFloat4x4(&donorBase.viewToClip);
        XMVECTOR detTarget{};
        const XMMATRIX invTarget = XMMatrixInverse(&detTarget, vpTarget);
        if (!std::isfinite(XMVectorGetX(detTarget)) || std::abs(XMVectorGetX(detTarget)) < 1e-12f) {
            writeIdentity();
            return false;
        }
        const XMMATRIX m = invTarget * vpDonor;
        XMFLOAT4X4 packed{};
        XMStoreFloat4x4(&packed, m);
        if (!detail::IsFiniteMatrix(packed)) {
            writeIdentity();
            return false;
        }
        std::memcpy(out16, &packed, sizeof(packed));
        return true;
    }

    // Clamps a target mouse-sample QPC so the warp never leads the frame's camera by
    // more than maxLeadMs (0 = unlimited), while never dropping below floorQpc.
    inline std::int64_t ClampLeadQpc(std::int64_t targetQpc, std::int64_t floorQpc,
        int maxLeadMs, std::int64_t qpcFreq) noexcept
    {
        if (maxLeadMs <= 0 || qpcFreq <= 0 || floorQpc <= 0) { return targetQpc; }
        const std::int64_t leadQpc = (qpcFreq * static_cast<std::int64_t>(maxLeadMs)) / 1000;
        const std::int64_t capQpc = floorQpc + leadQpc;
        return targetQpc > capQpc ? capQpc : targetQpc;
    }

    // Measures inter-frame (deltaYawRad, deltaPitchRad) via exact world-Z heading and
    // elevation decomposition (matching BuildRotatedCamera's yaw-around-world-Z then pitch
    // with zero cos(pitch) distortion and zero yaw-induced pitch coupling).
    inline bool MeasureCameraRotation(const sl::Constants& prev, const sl::Constants& cur,
        float& outDeltaYawRad, float& outDeltaPitchRad) noexcept
    {
        using namespace DirectX;
        outDeltaYawRad = 0.0f;
        outDeltaPitchRad = 0.0f;
        if (!detail::IsFiniteVec3(prev.cameraRight) || !detail::IsFiniteVec3(prev.cameraUp) ||
            !detail::IsFiniteVec3(prev.cameraFwd) || !detail::IsFiniteVec3(cur.cameraFwd)) {
            return false;
        }
        const XMVECTOR pRight = XMVector3Normalize(XMVectorSet(prev.cameraRight.x, prev.cameraRight.y, prev.cameraRight.z, 0.0f));
        const XMVECTOR pUp = XMVector3Normalize(XMVectorSet(prev.cameraUp.x, prev.cameraUp.y, prev.cameraUp.z, 0.0f));
        const XMVECTOR pFwd = XMVector3Normalize(XMVectorSet(prev.cameraFwd.x, prev.cameraFwd.y, prev.cameraFwd.z, 0.0f));
        const XMVECTOR cFwd = XMVector3Normalize(XMVectorSet(cur.cameraFwd.x, cur.cameraFwd.y, cur.cameraFwd.z, 0.0f));

        const float dotFwd = XMVectorGetX(XMVector3Dot(cFwd, pFwd));
        if (!std::isfinite(dotFwd) || dotFwd <= 0.25f) {
            return false;
        }

        XMFLOAT3 pf{}, cf{}, pu{};
        XMStoreFloat3(&pf, pFwd);
        XMStoreFloat3(&cf, cFwd);
        XMStoreFloat3(&pu, pUp);

        const float pHoriz = std::hypot(pf.x, pf.y);
        const float cHoriz = std::hypot(cf.x, cf.y);
        if (pHoriz < 0.15f || cHoriz < 0.15f) {
            // Near the vertical pole: heading is ill-conditioned; reject for calibration.
            return false;
        }

        const float alignZ = XMVectorGetZ(XMVector3Cross(pFwd, pRight));
        const float signZ = alignZ >= 0.0f ? 1.0f : -1.0f;
        const float crossXY = pf.x * cf.y - pf.y * cf.x;
        const float dotXY = pf.x * cf.x + pf.y * cf.y;
        const float yaw = std::atan2(signZ * crossXY, dotXY);

        const float upSign = pu.z >= 0.0f ? 1.0f : -1.0f;
        const float pitchPrev = std::asin(std::clamp(pf.z, -1.0f, 1.0f));
        const float pitchCur = std::asin(std::clamp(cf.z, -1.0f, 1.0f));
        const float pitch = upSign * (pitchCur - pitchPrev);

        if (!std::isfinite(yaw) || !std::isfinite(pitch)) {
            return false;
        }
        outDeltaYawRad = yaw;
        outDeltaPitchRad = pitch;
        return true;
    }

    // Interpolates camera orientation between `prev` and `cur` by `phase` in [0, 1]
    // for intermediate generated frames (e.g. phase = (k + 1) / N).
    inline sl::Constants InterpolateCameraConstants(const sl::Constants& prev, const sl::Constants& cur, float phase) noexcept
    {
        using namespace DirectX;
        const float t = std::clamp(std::isfinite(phase) ? phase : 1.0f, 0.0f, 1.0f);
        if (t >= 0.9999f) { return cur; }
        if (t <= 0.0001f) { return prev; }
        auto slerpDir = [&](const sl::float3& a, const sl::float3& b) {
            const XMVECTOR va = XMVector3Normalize(XMVectorSet(a.x, a.y, a.z, 0.0f));
            const XMVECTOR vb = XMVector3Normalize(XMVectorSet(b.x, b.y, b.z, 0.0f));
            const float dot = std::clamp(XMVectorGetX(XMVector3Dot(va, vb)), -1.0f, 1.0f);
            if (dot > 0.9999f || dot < -0.9999f) {
                return XMVector3Normalize(XMVectorLerp(va, vb, t));
            }
            const float theta = std::acos(dot);
            const float sinTheta = std::sin(theta);
            const float wa = std::sin((1.0f - t) * theta) / sinTheta;
            const float wb = std::sin(t * theta) / sinTheta;
            return XMVector3Normalize(XMVectorAdd(XMVectorScale(va, wa), XMVectorScale(vb, wb)));
        };
        XMVECTOR fwd = slerpDir(prev.cameraFwd, cur.cameraFwd);
        XMVECTOR right = slerpDir(prev.cameraRight, cur.cameraRight);
        XMVECTOR up = slerpDir(prev.cameraUp, cur.cameraUp);
        right = XMVector3Normalize(XMVectorSubtract(right, XMVectorScale(fwd, XMVectorGetX(XMVector3Dot(right, fwd)))));
        up = XMVector3Normalize(XMVectorSubtract(
            XMVectorSubtract(up, XMVectorScale(fwd, XMVectorGetX(XMVector3Dot(up, fwd)))),
            XMVectorScale(right, XMVectorGetX(XMVector3Dot(up, right)))));

        sl::Constants out = cur;
        XMFLOAT3 f{}, r{}, u{};
        XMStoreFloat3(&f, fwd);
        XMStoreFloat3(&r, right);
        XMStoreFloat3(&u, up);
        out.cameraFwd = { f.x, f.y, f.z };
        out.cameraRight = { r.x, r.y, r.z };
        out.cameraUp = { u.x, u.y, u.z };
        if (detail::IsFiniteVec3(prev.cameraPos) && detail::IsFiniteVec3(cur.cameraPos)) {
            out.cameraPos = {
                prev.cameraPos.x + (cur.cameraPos.x - prev.cameraPos.x) * t,
                prev.cameraPos.y + (cur.cameraPos.y - prev.cameraPos.y) * t,
                prev.cameraPos.z + (cur.cameraPos.z - prev.cameraPos.z) * t,
            };
        }
        return out;
    }

    // Pure mouse-only continuous FG warp delta:
    //   delta = M_now - lerp(M_polledPrev, M_polledCur, phase)
    // Preserves frame generation's own interpolation for non-mouse motion (controller,
    // scripted turns, head-bob) and turns calibration error into mild latency error
    // rather than sawtooth judder at batch boundaries.
    inline void ComputeMouseOnlyFgDelta(
        double totalX, double totalY,
        std::int64_t prevPolledX, std::int64_t prevPolledY, bool prevPolledValid,
        std::int64_t curPolledX, std::int64_t curPolledY,
        float phase, double& outLateX, double& outLateY) noexcept
    {
        const double t = std::clamp(static_cast<double>(std::isfinite(phase) ? phase : 1.0f), 0.0, 1.0);
        const double baseX = prevPolledValid
            ? (static_cast<double>(prevPolledX) + static_cast<double>(curPolledX - prevPolledX) * t)
            : static_cast<double>(curPolledX);
        const double baseY = prevPolledValid
            ? (static_cast<double>(prevPolledY) + static_cast<double>(curPolledY - prevPolledY) * t)
            : static_cast<double>(curPolledY);
        outLateX = totalX - baseX;
        outLateY = totalY - baseY;
    }

    // Rolling lag-aware least-squares mouse sensitivity calibrator with R^2 confidence gate.
    // Tests poll-to-camera lags of 0, 1, and 2 frames over the recent window, picks the lag
    // with the highest correlation, locks only when R^2 >= kMinR2, and automatically
    // reacquires if sensitivity or DPI changes (zero permanent outlier lock-in).
    class SensitivityCalibrator
    {
    public:
        static constexpr std::size_t kHistory = 160;
        static constexpr std::size_t kMaxLag = 2;
        static constexpr std::uint32_t kMinPairs = 12;
        static constexpr float kMinR2 = 0.70f;
        static constexpr float kLockR2 = 0.93f;
        static constexpr std::uint32_t kLockMinPairs = 24;
        static constexpr double kMinMouseEnergy = 150.0;

        struct Snapshot
        {
            float radPerCountX{};
            float radPerCountY{};
            float r2X{};
            float r2Y{};
            std::uint32_t lagX{};
            std::uint32_t lagY{};
            std::uint32_t samplesX{};
            std::uint32_t samplesY{};
            bool calibratedX{};
            bool calibratedY{};
        };

        SensitivityCalibrator() noexcept = default;

        void Reset() noexcept
        {
            count_ = 0;
            write_ = 0;
            epoch_ = 0;
            cached_ = {};
            lockedX_ = {};
            lockedY_ = {};
        }

        // Call on menus, loading screens, camera cuts, or pauses so lag regression never
        // pairs samples across a discontinuity.
        void BreakContinuity() noexcept
        {
            ++epoch_;
        }

        // Clears the high-confidence sensitivity lock (e.g. on 1st-person <-> 3rd-person
        // camera transitions where SmoothCam / 3P yaw gain can differ from 1st person).
        void ClearLock() noexcept
        {
            lockedX_ = {};
            lockedY_ = {};
            ++epoch_;
        }

        void Observe(std::int64_t rawDeltaX, std::int64_t rawDeltaY, float measuredYawRad, float measuredPitchRad) noexcept
        {
            if (!std::isfinite(measuredYawRad) || !std::isfinite(measuredPitchRad) ||
                std::abs(measuredYawRad) > 0.6f || std::abs(measuredPitchRad) > 0.6f) {
                BreakContinuity();
                return;
            }
            ring_[write_] = Sample{ rawDeltaX, rawDeltaY, measuredYawRad, measuredPitchRad, epoch_ };
            write_ = (write_ + 1) % kHistory;
            if (count_ < kHistory) { ++count_; }
            Recompute();
        }

        // Predicts (deltaYawRad, deltaPitchRad) from unconsumed late raw mouse counts.
        // Only warps axes whose regression confidence R^2 >= kMinR2.
        bool Predict(double lateDeltaX, double lateDeltaY,
            float strength, float maxWarpDegrees,
            float& outYawRad, float& outPitchRad) const noexcept
        {
            outYawRad = 0.0f;
            outPitchRad = 0.0f;
            if (!cached_.calibratedX && !cached_.calibratedY) { return false; }
            const float scale = std::clamp(strength, 0.0f, 3.0f);
            const float maxRad = std::clamp(maxWarpDegrees, 0.5f, 30.0f) * kDegToRad;
            if (cached_.calibratedX && std::isfinite(lateDeltaX)) {
                outYawRad = static_cast<float>(lateDeltaX * static_cast<double>(cached_.radPerCountX) * static_cast<double>(scale));
            }
            if (cached_.calibratedY && std::isfinite(lateDeltaY)) {
                outPitchRad = static_cast<float>(lateDeltaY * static_cast<double>(cached_.radPerCountY) * static_cast<double>(scale));
            }
            if (!std::isfinite(outYawRad)) { outYawRad = 0.0f; }
            if (!std::isfinite(outPitchRad)) { outPitchRad = 0.0f; }
            const float mag = std::hypot(outYawRad, outPitchRad);
            if (mag > maxRad && mag > 1e-6f) {
                const float k = maxRad / mag;
                outYawRad *= k;
                outPitchRad *= k;
            }
            return true;
        }

        Snapshot State() const noexcept { return cached_; }

    private:
        struct Sample
        {
            std::int64_t dx{};
            std::int64_t dy{};
            float yaw{};
            float pitch{};
            std::uint64_t epoch{};
        };

        const Sample& AtAge(std::size_t age) const noexcept
        {
            // age == 0 is the most recently written sample.
            const std::size_t idx = (write_ + kHistory - 1 - age) % kHistory;
            return ring_[idx];
        }

        void FitAxis(bool isX, float& outSlope, float& outR2, std::uint32_t& outLag,
            std::uint32_t& outSamples, bool& outCalibrated) const noexcept
        {
            outSlope = 0.0f;
            outR2 = 0.0f;
            outLag = 0;
            outSamples = 0;
            outCalibrated = false;

            float bestR2 = -1.0f;
            float bestSlope = 0.0f;
            std::uint32_t bestLag = 0;
            std::uint32_t bestN = 0;

            for (std::size_t lag = 0; lag <= kMaxLag; ++lag) {
                if (count_ <= lag) { continue; }
                double sumMM = 0.0;
                double sumTT = 0.0;
                double sumMT = 0.0;
                std::uint32_t n = 0;

                const std::size_t maxAge = count_ - 1 - lag;
                for (std::size_t age = 0; age <= maxAge; ++age) {
                    const auto& camSample = AtAge(age);
                    const auto& mouseSample = AtAge(age + lag);
                    if (camSample.epoch != mouseSample.epoch) { continue; }
                    const double m = static_cast<double>(isX ? mouseSample.dx : mouseSample.dy);
                    const double t = static_cast<double>(isX ? camSample.yaw : camSample.pitch);
                    if (std::abs(m) < 1.0 && std::abs(t) < 1e-4) { continue; }
                    sumMM += m * m;
                    sumTT += t * t;
                    sumMT += m * t;
                    ++n;
                }

                if (n < kMinPairs || sumMM < kMinMouseEnergy || sumTT < 1e-8) { continue; }
                const double slope = sumMT / sumMM;
                if (!std::isfinite(slope) || std::abs(slope) < 1e-5 || std::abs(slope) > 0.05) { continue; }
                const double r2 = (sumMT * sumMT) / (sumMM * sumTT);
                if (!std::isfinite(r2)) { continue; }
                if (static_cast<float>(r2) > bestR2) {
                    bestR2 = static_cast<float>(r2);
                    bestSlope = static_cast<float>(slope);
                    bestLag = static_cast<std::uint32_t>(lag);
                    bestN = n;
                }
            }

            if (bestR2 >= 0.0f) {
                outSlope = bestSlope;
                outR2 = std::clamp(bestR2, 0.0f, 1.0f);
                outLag = bestLag;
                outSamples = bestN;
                outCalibrated = (outR2 >= kMinR2);
            }
        }

        struct LockedAxis
        {
            bool valid{};
            float slope{};
            std::uint32_t lag{};
            float r2{};
        };

        void Recompute() noexcept
        {
            Snapshot s{};
            FitAxis(true, s.radPerCountX, s.r2X, s.lagX, s.samplesX, s.calibratedX);
            FitAxis(false, s.radPerCountY, s.r2Y, s.lagY, s.samplesY, s.calibratedY);

            // Keep a high-confidence sensitivity lock only as a fallback when a noisy window
            // drops below R^2 = 0.80 (so normal 3P SmoothCam tracking at R^2 >= 0.80 stays
            // exact without over-warping, while brief noisy spikes never lose calibration).
            auto applyLock = [](LockedAxis& locked, float& slope, float& r2,
                                std::uint32_t& lag, std::uint32_t samples, bool& calibrated) {
                const bool initialLock = !locked.valid && calibrated && r2 >= kLockR2 && samples >= kLockMinPairs;
                const bool upgradeLock = locked.valid && calibrated && samples >= 40u && r2 >= 0.96f &&
                    (r2 >= locked.r2 - 0.005f || std::abs(slope - locked.slope) > std::abs(locked.slope) * 0.15f);
                if (initialLock || upgradeLock) {
                    locked.valid = true;
                    locked.slope = slope;
                    locked.lag = lag;
                    locked.r2 = r2;
                } else if (locked.valid && (!calibrated || r2 < 0.80f)) {
                    slope = locked.slope;
                    lag = locked.lag;
                    calibrated = true;
                }
            };
            applyLock(lockedX_, s.radPerCountX, s.r2X, s.lagX, s.samplesX, s.calibratedX);
            applyLock(lockedY_, s.radPerCountY, s.r2Y, s.lagY, s.samplesY, s.calibratedY);
            cached_ = s;
        }

        std::array<Sample, kHistory> ring_{};
        std::size_t count_{ 0 };
        std::size_t write_{ 0 };
        std::uint64_t epoch_{ 0 };
        Snapshot cached_{};
        LockedAxis lockedX_{};
        LockedAxis lockedY_{};
    };

    // High-frequency Raw Input accumulator fed by a passive GetRawInputData/Buffer observer
    // (or fallback message-only window when no mouse raw input is registered yet).
    // Uses a lock-free seqlock so Snapshot() always returns a mutually coherent tuple.
    class RawMouseInput
    {
    public:
        struct Counts
        {
            std::int64_t totalX{};
            std::int64_t totalY{};
            std::int64_t polledX{};
            std::int64_t polledY{};
            std::uint64_t rawPackets{};
            std::uint64_t gamePolls{};
            std::int64_t lastPacketQpc{};
            std::int64_t polledQpc{};
        };

        struct TimedSample
        {
            std::int64_t qpc{};
            std::int64_t totalX{};
            std::int64_t totalY{};
        };
        static constexpr std::size_t kMouseHistory = 512;

        static RawMouseInput& Get()
        {
            static RawMouseInput instance;
            return instance;
        }

        ~RawMouseInput() { Stop(); }

        bool Start(HWND gameWindow)
        {
            targetWindow_.store(gameWindow, std::memory_order_release);
            if (running_.exchange(true, std::memory_order_acq_rel)) {
                return active_.load(std::memory_order_acquire);
            }
            thread_ = std::thread([this] { ThreadMain(); });
            return true;
        }

        void Stop()
        {
            if (!running_.exchange(false, std::memory_order_acq_rel)) { return; }
            const auto tid = threadId_.load(std::memory_order_acquire);
            if (tid) {
                ::PostThreadMessageW(tid, WM_QUIT, 0, 0);
            }
            if (thread_.joinable()) {
                thread_.join();
            }
            threadId_.store(0, std::memory_order_release);
            active_.store(false, std::memory_order_release);
        }

        void SetTargetWindow(HWND gameWindow) noexcept
        {
            targetWindow_.store(gameWindow, std::memory_order_release);
        }

        // Only accumulate raw mouse movement while gameplay is active (game focused, overlay closed).
        void SetArmed(bool armed) noexcept
        {
            armed_.store(armed, std::memory_order_release);
        }

        void ObserveRawMouseHandle(HRAWINPUT handle, std::int64_t dx, std::int64_t dy) noexcept
        {
            if (handle) {
                const auto prev = lastHandle_.exchange(handle, std::memory_order_acq_rel);
                if (prev == handle) { return; }
            }
            ObserveRawMouseDelta(dx, dy);
        }

        void ObserveRawMouseDelta(std::int64_t dx, std::int64_t dy) noexcept
        {
            if (dx == 0 && dy == 0) { return; }
            if (!armed_.load(std::memory_order_acquire)) { return; }
            const HWND game = targetWindow_.load(std::memory_order_acquire);
            if (game) {
                const HWND fg = ::GetForegroundWindow();
                if (!fg || (fg != game && !::IsChild(game, fg))) { return; }
            }
            LARGE_INTEGER qpc{};
            ::QueryPerformanceCounter(&qpc);
            WriteSpin([&] {
                counts_.totalX += dx;
                counts_.totalY += dy;
                ++counts_.rawPackets;
                counts_.lastPacketQpc = qpc.QuadPart;
                history_[historyWrite_ % kMouseHistory] = TimedSample{ qpc.QuadPart, counts_.totalX, counts_.totalY };
                ++historyWrite_;
            });
            active_.store(true, std::memory_order_release);
        }

        void MarkObserverActive() noexcept
        {
            active_.store(true, std::memory_order_release);
        }

        // Called from Skyrim's BSInputDeviceManager event sink whenever Skyrim polls input.
        void OnGameInputPoll() noexcept
        {
            LARGE_INTEGER qpc{};
            ::QueryPerformanceCounter(&qpc);
            WriteSpin([&] {
                counts_.polledX = counts_.totalX;
                counts_.polledY = counts_.totalY;
                counts_.polledQpc = qpc.QuadPart;
                ++counts_.gamePolls;
                history_[historyWrite_ % kMouseHistory] = TimedSample{ qpc.QuadPart, counts_.totalX, counts_.totalY };
                ++historyWrite_;
            });
        }

        Counts Snapshot() const noexcept
        {
            Counts out{};
            for (;;) {
                const auto s1 = seq_.load(std::memory_order_acquire);
                if (s1 & 1u) { continue; }
                out = counts_;
                std::atomic_thread_fence(std::memory_order_acquire);
                if (seq_.load(std::memory_order_relaxed) == s1) { return out; }
            }
        }

        // Returns the cumulative (totalX, totalY) at `max(targetQpc, minQpc)` from the
        // lock-free timestamped mouse history (used to stagger burst-submitted HFM FG frames
        // along the true 1000 Hz mouse trajectory instead of collapsing them all to `now`).
        bool SampleAtQpc(std::int64_t targetQpc, std::int64_t minQpc,
            std::int64_t& outX, std::int64_t& outY) const noexcept
        {
            const std::int64_t aimQpc = (targetQpc > minQpc) ? targetQpc : minQpc;
            for (int tries = 0; tries < 8; ++tries) {
                const auto s1 = seq_.load(std::memory_order_acquire);
                if (s1 & 1u) { continue; }
                const std::uint64_t count = historyWrite_;
                const std::int64_t latestX = counts_.totalX;
                const std::int64_t latestY = counts_.totalY;
                if (count == 0) {
                    outX = latestX;
                    outY = latestY;
                    std::atomic_thread_fence(std::memory_order_acquire);
                    if (seq_.load(std::memory_order_relaxed) == s1) { return false; }
                    continue;
                }
                const std::size_t available = static_cast<std::size_t>((std::min<std::uint64_t>)(count, kMouseHistory));
                std::int64_t foundX = latestX;
                std::int64_t foundY = latestY;
                bool matched = false;
                for (std::size_t back = 0; back < available; ++back) {
                    const auto& s = history_[(count - 1 - back) % kMouseHistory];
                    foundX = s.totalX;
                    foundY = s.totalY;
                    if (s.qpc <= aimQpc) {
                        matched = true;
                        break;
                    }
                }
                std::atomic_thread_fence(std::memory_order_acquire);
                if (seq_.load(std::memory_order_relaxed) == s1) {
                    outX = foundX;
                    outY = foundY;
                    return matched;
                }
            }
            const auto snap = Snapshot();
            outX = snap.totalX;
            outY = snap.totalY;
            return false;
        }

        // Linearly interpolated cumulative (totalX, totalY) at `max(targetQpc, minQpc)` from
        // the lock-free 1000 Hz mouse history, preventing integer stair-stepping on high-res
        // displays when sampling between discrete USB mouse reports.
        bool SampleAtQpcInterp(std::int64_t targetQpc, std::int64_t minQpc,
            double& outX, double& outY) const noexcept
        {
            for (int tries = 0; tries < 8; ++tries) {
                const auto s1 = seq_.load(std::memory_order_acquire);
                if (s1 & 1u) { continue; }
                const std::uint64_t count = historyWrite_;
                const double latestX = static_cast<double>(counts_.totalX);
                const double latestY = static_cast<double>(counts_.totalY);
                if (count == 0) {
                    outX = latestX;
                    outY = latestY;
                    std::atomic_thread_fence(std::memory_order_acquire);
                    if (seq_.load(std::memory_order_relaxed) == s1) { return false; }
                    continue;
                }
                double foundX = latestX;
                double foundY = latestY;
                const bool matched = QueryRingAtQpcInterp(history_, count, targetQpc, minQpc, foundX, foundY);
                std::atomic_thread_fence(std::memory_order_acquire);
                if (seq_.load(std::memory_order_relaxed) == s1) {
                    outX = foundX;
                    outY = foundY;
                    return matched;
                }
            }
            const auto snap = Snapshot();
            outX = static_cast<double>(snap.totalX);
            outY = static_cast<double>(snap.totalY);
            return false;
        }

        // Pure helper for unit testing timestamped history lookup without hardware QPC.
        static void RecordTestSample(std::array<TimedSample, kMouseHistory>& ring, std::uint64_t& write,
            std::int64_t qpc, std::int64_t totalX, std::int64_t totalY) noexcept
        {
            ring[write % kMouseHistory] = TimedSample{ qpc, totalX, totalY };
            ++write;
        }

        static bool QueryRingAtQpcInterp(const std::array<TimedSample, kMouseHistory>& ring, std::uint64_t write,
            std::int64_t targetQpc, std::int64_t minQpc,
            double& outX, double& outY) noexcept
        {
            if (write == 0) { outX = 0.0; outY = 0.0; return false; }
            const std::int64_t aimQpc = (targetQpc > minQpc) ? targetQpc : minQpc;
            const std::size_t available = static_cast<std::size_t>((std::min<std::uint64_t>)(write, kMouseHistory));
            for (std::size_t back = 0; back < available; ++back) {
                const auto& s0 = ring[(write - 1 - back) % kMouseHistory];
                outX = static_cast<double>(s0.totalX);
                outY = static_cast<double>(s0.totalY);
                if (s0.qpc <= aimQpc) {
                    if (back > 0) {
                        const auto& s1 = ring[(write - back) % kMouseHistory];
                        if (s1.qpc > s0.qpc && aimQpc < s1.qpc) {
                            const double frac = static_cast<double>(aimQpc - s0.qpc) /
                                static_cast<double>(s1.qpc - s0.qpc);
                            outX = static_cast<double>(s0.totalX) +
                                static_cast<double>(s1.totalX - s0.totalX) * frac;
                            outY = static_cast<double>(s0.totalY) +
                                static_cast<double>(s1.totalY - s0.totalY) * frac;
                        }
                    }
                    return true;
                }
            }
            return false;
        }

        static bool QueryRingAtQpc(const std::array<TimedSample, kMouseHistory>& ring, std::uint64_t write,
            std::int64_t targetQpc, std::int64_t minQpc,
            std::int64_t& outX, std::int64_t& outY) noexcept
        {
            double x = 0.0, y = 0.0;
            const bool ok = QueryRingAtQpcInterp(ring, write, targetQpc, minQpc, x, y);
            outX = static_cast<std::int64_t>(std::llround(x));
            outY = static_cast<std::int64_t>(std::llround(y));
            return ok;
        }

        bool Active() const noexcept { return active_.load(std::memory_order_acquire); }

    private:
        RawMouseInput() = default;

        template <class Fn>
        void WriteSpin(Fn&& fn) noexcept
        {
            while (writeLock_.exchange(true, std::memory_order_acquire)) {}
            const auto s = seq_.load(std::memory_order_relaxed);
            seq_.store(s + 1u, std::memory_order_release);
            fn();
            seq_.store(s + 2u, std::memory_order_release);
            writeLock_.store(false, std::memory_order_release);
        }

        static LRESULT CALLBACK MessageProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
        {
            if (msg == WM_INPUT) {
                auto* self = reinterpret_cast<RawMouseInput*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
                if (self) { self->HandleRawInput(reinterpret_cast<HRAWINPUT>(lParam)); }
                return 0;
            }
            return ::DefWindowProcW(hwnd, msg, wParam, lParam);
        }

        void HandleRawInput(HRAWINPUT handle) noexcept
        {
            RAWINPUT raw{};
            UINT size = sizeof(raw);
            const UINT got = ::GetRawInputData(handle, RID_INPUT, &raw, &size, sizeof(RAWINPUTHEADER));
            if (got == static_cast<UINT>(-1) || got < sizeof(RAWINPUTHEADER) + sizeof(RAWMOUSE)) {
                return;
            }
            if (raw.header.dwType != RIM_TYPEMOUSE) { return; }
            if ((raw.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE) != 0) { return; }
            ObserveRawMouseHandle(handle,
                static_cast<std::int64_t>(raw.data.mouse.lLastX),
                static_cast<std::int64_t>(raw.data.mouse.lLastY));
        }

        enum class RegistrationQuery { Registered, Absent, Failed };

        static RegistrationQuery QueryMouseRawInputRegistration(HWND* outTarget = nullptr) noexcept
        {
            UINT count = 0;
            if (::GetRegisteredRawInputDevices(nullptr, &count, sizeof(RAWINPUTDEVICE)) != 0) {
                return RegistrationQuery::Failed;
            }
            if (count == 0) { return RegistrationQuery::Absent; }
            std::array<RAWINPUTDEVICE, 32> devices{};
            UINT cap = static_cast<UINT>(devices.size());
            const UINT got = ::GetRegisteredRawInputDevices(devices.data(), &cap, sizeof(RAWINPUTDEVICE));
            if (got == static_cast<UINT>(-1)) { return RegistrationQuery::Failed; }
            for (UINT i = 0; i < got && i < devices.size(); ++i) {
                if (devices[i].usUsagePage == 0x01 && devices[i].usUsage == 0x02) {
                    if (outTarget) { *outTarget = devices[i].hwndTarget; }
                    return RegistrationQuery::Registered;
                }
            }
            return RegistrationQuery::Absent;
        }

        void ThreadMain()
        {
            threadId_.store(::GetCurrentThreadId(), std::memory_order_release);
            // Only register our fallback sink if enumeration proved mouse raw input is absent.
            // If DirectInput8 or the game already registered it (or enumeration failed), rely
            // on the passive GetRawInputData observer hook and never interfere with ownership.
            if (QueryMouseRawInputRegistration() != RegistrationQuery::Absent) {
                return;
            }
            static constexpr wchar_t kClassName[] = L"TRP_Reflex2RawMouseSink";
            WNDCLASSEXW wc{};
            wc.cbSize = sizeof(wc);
            wc.lpfnWndProc = MessageProc;
            wc.hInstance = ::GetModuleHandleW(nullptr);
            wc.lpszClassName = kClassName;
            ::RegisterClassExW(&wc);

            HWND hwnd = ::CreateWindowExW(0, kClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, nullptr);
            if (!hwnd) { return; }
            ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));

            RAWINPUTDEVICE rid{};
            rid.usUsagePage = 0x01;
            rid.usUsage = 0x02;
            rid.dwFlags = RIDEV_INPUTSINK;
            rid.hwndTarget = hwnd;
            if (!::RegisterRawInputDevices(&rid, 1, sizeof(rid))) {
                ::DestroyWindow(hwnd);
                return;
            }
            active_.store(true, std::memory_order_release);

            MSG msg{};
            while (running_.load(std::memory_order_acquire) && ::GetMessageW(&msg, nullptr, 0, 0) > 0) {
                ::TranslateMessage(&msg);
                ::DispatchMessageW(&msg);
            }

            // Only remove raw input registration if our window still owns it.
            HWND owner = nullptr;
            if (QueryMouseRawInputRegistration(&owner) == RegistrationQuery::Registered && owner == hwnd) {
                rid.dwFlags = RIDEV_REMOVE;
                rid.hwndTarget = nullptr;
                ::RegisterRawInputDevices(&rid, 1, sizeof(rid));
            }
            ::DestroyWindow(hwnd);
        }

        std::thread thread_;
        std::atomic<DWORD> threadId_{};
        std::atomic<HWND> targetWindow_{};
        std::atomic<bool> running_{ false };
        std::atomic<bool> active_{ false };
        std::atomic<bool> armed_{ false };
        std::atomic<bool> writeLock_{ false };
        std::atomic<std::uint64_t> seq_{ 0 };
        Counts counts_{};
        std::array<TimedSample, kMouseHistory> history_{};
        std::uint64_t historyWrite_{ 0 };
        std::atomic<HRAWINPUT> lastHandle_{ nullptr };
    };
}
