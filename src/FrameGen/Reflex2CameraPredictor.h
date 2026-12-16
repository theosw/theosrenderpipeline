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
            DirectX::FXMVECTOR right, DirectX::FXMVECTOR up, DirectX::FXMVECTOR fwd, float zDirection) noexcept
        {
            using namespace DirectX;
            XMFLOAT3 r{}, u{}, f{};
            XMStoreFloat3(&r, right);
            XMStoreFloat3(&u, up);
            XMStoreFloat3(&f, XMVectorScale(fwd, zDirection));
            DirectX::XMFLOAT4X4 m{};
            m._11 = r.x; m._12 = u.x; m._13 = f.x; m._14 = 0.0f;
            m._21 = r.y; m._22 = u.y; m._23 = f.y; m._24 = 0.0f;
            m._31 = r.z; m._32 = u.z; m._33 = f.z; m._34 = 0.0f;
            m._41 = 0.0f; m._42 = 0.0f; m._43 = 0.0f; m._44 = 1.0f;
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
    //   +deltaYawRad   turns the camera RIGHT (moves forward toward right; world points shift LEFT).
    //   +deltaPitchRad tilts the camera UP    (moves forward toward up;    world points shift DOWN).
    // Yaw rotates around Skyrim's world-Z axis (zero roll drift) aligned in sign with
    // cross(fwd, right) so handedness is invariant; pitch rotates around the new right axis.
    inline CameraMatrices BuildRotatedCamera(const sl::Constants& c, float deltaYawRad, float deltaPitchRad) noexcept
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
        XMVECTOR right = XMVector3Normalize(XMVectorSet(c.cameraRight.x, c.cameraRight.y, c.cameraRight.z, 0.0f));
        XMVECTOR up = XMVector3Normalize(XMVectorSet(c.cameraUp.x, c.cameraUp.y, c.cameraUp.z, 0.0f));
        XMVECTOR fwd = XMVector3Normalize(XMVectorSet(c.cameraFwd.x, c.cameraFwd.y, c.cameraFwd.z, 0.0f));

        // 1. Yaw around world-Z (or local yaw axis if looking straight up/down or strongly rolled).
        if (std::abs(deltaYawRad) >= 1e-7f) {
            const XMVECTOR localYawAxis = XMVector3Normalize(XMVector3Cross(fwd, right));
            const XMVECTOR worldZ = XMVectorSet(0.0f, 0.0f, 1.0f, 0.0f);
            const float alignZ = XMVectorGetX(XMVector3Dot(localYawAxis, worldZ));
            const XMVECTOR yawAxis = std::abs(alignZ) > 0.35f
                ? XMVectorScale(worldZ, alignZ >= 0.0f ? 1.0f : -1.0f)
                : localYawAxis;
            right = detail::RotateAroundAxis(right, yawAxis, deltaYawRad);
            up = detail::RotateAroundAxis(up, yawAxis, deltaYawRad);
            fwd = detail::RotateAroundAxis(fwd, yawAxis, deltaYawRad);
        }

        // 2. Pitch around local pitch axis = normalize(cross(fwd, up)), which always tilts fwd toward up.
        if (std::abs(deltaPitchRad) >= 1e-7f) {
            const XMVECTOR pitchAxis = XMVector3Normalize(XMVector3Cross(fwd, up));
            if (XMVectorGetX(XMVector3LengthSq(pitchAxis)) > 0.5f) {
                // Clamp against crossing the vertical pole to avoid flipping the horizon.
                const XMVECTOR newFwd = detail::RotateAroundAxis(fwd, pitchAxis, deltaPitchRad);
                const XMVECTOR newUp = detail::RotateAroundAxis(up, pitchAxis, deltaPitchRad);
                const XMVECTOR newRight = detail::RotateAroundAxis(right, pitchAxis, deltaPitchRad);
                fwd = newFwd;
                up = newUp;
                right = newRight;
            }
        }

        // Re-orthonormalize while preserving handedness of the original basis.
        fwd = XMVector3Normalize(fwd);
        right = XMVector3Normalize(XMVectorSubtract(right, XMVectorScale(fwd, XMVectorGetX(XMVector3Dot(right, fwd)))));
        up = XMVector3Normalize(XMVectorSubtract(
            XMVectorSubtract(up, XMVectorScale(fwd, XMVectorGetX(XMVector3Dot(up, fwd)))),
            XMVectorScale(right, XMVectorGetX(XMVector3Dot(up, right)))));

        out.worldToView = detail::PackCameraRelativeView(right, up, fwd, direction);
        out.valid = detail::IsFiniteMatrix(out.worldToView);
        return out;
    }

    // Builds the 128-byte Latewarp.MatrixBuffer payload:
    //   out32[0..15]  = M = inverse(targetWorldToView * targetViewToClip) * (renderedWorldToView * renderedViewToClip)
    //                   (maps target clip space -> rendered clip space)
    //   out32[16..31] = inverse(M) (maps rendered clip space -> target clip space)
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

    // Measures the inter-frame camera rotation (deltaYaw, deltaPitch) in radians
    // directly from two consecutive Streamline camera constant blocks.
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
        const float dotRight = XMVectorGetX(XMVector3Dot(cFwd, pRight));
        const float dotUp = XMVectorGetX(XMVector3Dot(cFwd, pUp));
        // Account for cos(pitch) foreshortening of world-Z yaw when pitched up or down,
        // matching BuildRotatedCamera's world-Z yaw rotation axis.
        const float cosPitch = (std::max)(std::sqrt((std::max)(0.0f, 1.0f - prev.cameraFwd.z * prev.cameraFwd.z)), 0.25f);
        const float yaw = std::atan2(dotRight, dotFwd) / cosPitch;
        const float pitch = std::atan2(dotUp, dotFwd);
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
        return out;
    }

    // Online sensitivity calibrator that learns radians-per-raw-mouse-count for X and Y
    // (including Y sign for inverted-mouse users) directly from observed camera turns.
    // Pre-seeded with Skyrim's typical mouse sensitivity so warping works on frame 1
    // and smoothly converges to the user's exact DPI/mod sensitivity as they turn.
    class SensitivityCalibrator
    {
    public:
        static constexpr float kDefaultRadPerCountX = 0.0018f;
        static constexpr float kDefaultRadPerCountY = -0.0018f;

        struct Snapshot
        {
            float radPerCountX{};
            float radPerCountY{};
            std::uint32_t samplesX{};
            std::uint32_t samplesY{};
            bool calibratedX{};
            bool calibratedY{};
        };

        SensitivityCalibrator() noexcept
        {
            axisX_.fallback = kDefaultRadPerCountX;
            axisY_.fallback = kDefaultRadPerCountY;
        }

        void SeedDefault(float radPerCountX, float radPerCountY) noexcept
        {
            if (std::isfinite(radPerCountX) && std::abs(radPerCountX) >= 1e-5f && std::abs(radPerCountX) <= 0.05f) {
                axisX_.fallback = radPerCountX;
            }
            if (std::isfinite(radPerCountY) && std::abs(radPerCountY) >= 1e-5f && std::abs(radPerCountY) <= 0.05f) {
                axisY_.fallback = radPerCountY;
            }
        }

        void Reset() noexcept
        {
            axisX_.Reset();
            axisY_.Reset();
        }

        void Observe(std::int64_t rawDeltaX, std::int64_t rawDeltaY, float measuredYawRad, float measuredPitchRad) noexcept
        {
            axisX_.Observe(rawDeltaX, measuredYawRad);
            axisY_.Observe(rawDeltaY, measuredPitchRad);
        }

        // Predicts (deltaYawRad, deltaPitchRad) from unconsumed late raw mouse counts,
        // applying user strength scale and clamping to maxWarpDegrees.
        // Uses calibrated estimates when locked, falling back to seeded defaults on frame 1.
        bool Predict(std::int64_t lateDeltaX, std::int64_t lateDeltaY,
            float strength, float maxWarpDegrees,
            float& outYawRad, float& outPitchRad) const noexcept
        {
            const float scale = std::clamp(strength, 0.0f, 3.0f);
            const float maxRad = std::clamp(maxWarpDegrees, 0.5f, 30.0f) * kDegToRad;
            const float rx = axisX_.Effective();
            const float ry = axisY_.Effective();
            outYawRad = std::clamp(static_cast<float>(lateDeltaX) * rx * scale, -maxRad, maxRad);
            outPitchRad = std::clamp(static_cast<float>(lateDeltaY) * ry * scale, -maxRad, maxRad);
            return std::abs(rx) > 1e-6f || std::abs(ry) > 1e-6f;
        }

        Snapshot State() const noexcept
        {
            return {
                axisX_.Effective(),
                axisY_.Effective(),
                axisX_.samples,
                axisY_.samples,
                axisX_.Calibrated(),
                axisY_.Calibrated(),
            };
        }

    private:
        struct Axis
        {
            static constexpr std::size_t kWindow = 5;
            static constexpr std::uint32_t kMinSamples = 3;
            std::array<float, kWindow> recent{};
            std::size_t recentCount{};
            std::size_t recentWrite{};
            float fallback{};
            float estimate{};
            std::uint32_t samples{};

            void Reset() noexcept
            {
                recent.fill(0.0f);
                recentCount = 0;
                recentWrite = 0;
                estimate = 0.0f;
                samples = 0;
            }

            bool Calibrated() const noexcept { return samples >= kMinSamples && std::abs(estimate) > 1e-6f; }
            float Effective() const noexcept { return Calibrated() ? estimate : fallback; }

            void Observe(std::int64_t rawDelta, float measuredRad) noexcept
            {
                if (std::abs(rawDelta) < 2 || !std::isfinite(measuredRad)) { return; }
                const float absAngle = std::abs(measuredRad);
                if (absAngle < 1e-4f || absAngle > 0.6f) { return; }
                const float ratio = measuredRad / static_cast<float>(rawDelta);
                if (!std::isfinite(ratio) || std::abs(ratio) < 1e-5f || std::abs(ratio) > 0.05f) { return; }

                // Reject wild single-frame outliers once calibrated (e.g. menu open/close or hitch).
                if (Calibrated()) {
                    const float relativeError = std::abs(ratio - estimate) / (std::max)(std::abs(estimate), 1e-5f);
                    if (relativeError > 0.65f) { return; }
                }

                recent[recentWrite] = ratio;
                recentWrite = (recentWrite + 1) % kWindow;
                if (recentCount < kWindow) { ++recentCount; }
                ++samples;

                std::array<float, kWindow> sorted = recent;
                std::sort(sorted.begin(), sorted.begin() + static_cast<std::ptrdiff_t>(recentCount));
                const float median = sorted[recentCount / 2];
                if (samples <= kMinSamples) {
                    estimate = median;
                } else {
                    estimate = estimate * 0.85f + median * 0.15f;
                }
            }
        };

        Axis axisX_;
        Axis axisY_;
    };

    // High-frequency Raw Input listener running on a lightweight dedicated message-only
    // window thread (RIDEV_INPUTSINK). Does not hook Skyrim's WndProc or interfere with
    // DirectInput; accumulates monotonic raw mouse deltas while the game window is focused.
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
        };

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

        // Feeds a relative raw mouse delta observed from GetRawInputData / GetRawInputBuffer
        // (or our fallback sink) without interfering with DirectInput8's own registration.
        // Deduplicates by HRAWINPUT handle so repeated reads of the same packet never double-count.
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
            totalX_.fetch_add(dx, std::memory_order_release);
            totalY_.fetch_add(dy, std::memory_order_release);
            rawPackets_.fetch_add(1, std::memory_order_relaxed);
            active_.store(true, std::memory_order_release);
        }

        void MarkObserverActive() noexcept
        {
            active_.store(true, std::memory_order_release);
        }

        // Called from Skyrim's BSInputDeviceManager event sink whenever Skyrim polls input.
        void OnGameInputPoll() noexcept
        {
            const auto x = totalX_.load(std::memory_order_acquire);
            const auto y = totalY_.load(std::memory_order_acquire);
            polledX_.store(x, std::memory_order_release);
            polledY_.store(y, std::memory_order_release);
            gamePolls_.fetch_add(1, std::memory_order_relaxed);
        }

        Counts Snapshot() const noexcept
        {
            return {
                totalX_.load(std::memory_order_acquire),
                totalY_.load(std::memory_order_acquire),
                polledX_.load(std::memory_order_acquire),
                polledY_.load(std::memory_order_acquire),
                rawPackets_.load(std::memory_order_relaxed),
                gamePolls_.load(std::memory_order_relaxed),
            };
        }

        bool Active() const noexcept { return active_.load(std::memory_order_acquire); }

    private:
        RawMouseInput() = default;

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
            if (::GetRawInputData(handle, RID_INPUT, &raw, &size, sizeof(RAWINPUTHEADER)) == static_cast<UINT>(-1)) {
                return;
            }
            if (raw.header.dwType != RIM_TYPEMOUSE) { return; }
            // Ignore absolute pointing devices (tablets / remote desktop).
            if ((raw.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE) != 0) { return; }
            ObserveRawMouseHandle(handle,
                static_cast<std::int64_t>(raw.data.mouse.lLastX),
                static_cast<std::int64_t>(raw.data.mouse.lLastY));
        }

        static bool ProcessAlreadyRegisteredMouseRawInput() noexcept
        {
            UINT count = 0;
            if (::GetRegisteredRawInputDevices(nullptr, &count, sizeof(RAWINPUTDEVICE)) != 0 || count == 0) {
                return false;
            }
            std::array<RAWINPUTDEVICE, 32> devices{};
            UINT cap = static_cast<UINT>(devices.size());
            const UINT got = ::GetRegisteredRawInputDevices(devices.data(), &cap, sizeof(RAWINPUTDEVICE));
            if (got == static_cast<UINT>(-1)) { return false; }
            for (UINT i = 0; i < got && i < devices.size(); ++i) {
                if (devices[i].usUsagePage == 0x01 && devices[i].usUsage == 0x02) {
                    return true;
                }
            }
            return false;
        }

        void ThreadMain()
        {
            threadId_.store(::GetCurrentThreadId(), std::memory_order_release);
            // If DirectInput8 or the game already registered raw mouse input, never call
            // RegisterRawInputDevices (which would evict their window); our GetRawInputData
            // observer hook captures their packets passively at full USB polling rate.
            if (ProcessAlreadyRegisteredMouseRawInput()) {
                active_.store(true, std::memory_order_release);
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
            if (!hwnd) {
                active_.store(false, std::memory_order_release);
                return;
            }
            ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));

            RAWINPUTDEVICE rid{};
            rid.usUsagePage = 0x01; // HID_USAGE_PAGE_GENERIC
            rid.usUsage = 0x02;     // HID_USAGE_GENERIC_MOUSE
            rid.dwFlags = RIDEV_INPUTSINK;
            rid.hwndTarget = hwnd;
            if (!::RegisterRawInputDevices(&rid, 1, sizeof(rid))) {
                ::DestroyWindow(hwnd);
                active_.store(false, std::memory_order_release);
                return;
            }
            active_.store(true, std::memory_order_release);

            MSG msg{};
            while (running_.load(std::memory_order_acquire) && ::GetMessageW(&msg, nullptr, 0, 0) > 0) {
                ::TranslateMessage(&msg);
                ::DispatchMessageW(&msg);
            }

            rid.dwFlags = RIDEV_REMOVE;
            rid.hwndTarget = nullptr;
            ::RegisterRawInputDevices(&rid, 1, sizeof(rid));
            ::DestroyWindow(hwnd);
            active_.store(false, std::memory_order_release);
        }

        std::thread thread_;
        std::atomic<DWORD> threadId_{};
        std::atomic<HWND> targetWindow_{};
        std::atomic<bool> running_{ false };
        std::atomic<bool> active_{ false };
        std::atomic<bool> armed_{ false };
        std::atomic<std::int64_t> totalX_{};
        std::atomic<std::int64_t> totalY_{};
        std::atomic<std::int64_t> polledX_{};
        std::atomic<std::int64_t> polledY_{};
        std::atomic<std::uint64_t> rawPackets_{};
        std::atomic<std::uint64_t> gamePolls_{};
        std::atomic<HRAWINPUT> lastHandle_{ nullptr };
    };
}
