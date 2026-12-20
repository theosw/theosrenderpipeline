#include "Reflex2LatewarpPass.h"
#include "D3D12Helpers.h"

#include <d3dcompiler.h>
#if !defined(TRP_REFLEX2_NO_NGX)
#include <nvsdk_ngx.h>
#endif

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <format>

namespace TheosRenderPipeline::Reflex2
{
    namespace
    {
        using Microsoft::WRL::ComPtr;
        using D3D12Helpers::BarrierBatch;

        // Both native and post-FG passes use the same process-wide NGX loader.
        std::atomic_bool publicNgxInitialized{};

#if !defined(TRP_REFLEX2_NO_NGX)
        // NVIDIA's public sample application ID accepted by NGX core for local feature init.
        constexpr unsigned long long kLatewarpAppId = 231313132ull;
        constexpr NVSDK_NGX_Feature kLatewarpFeature = NVSDK_NGX_Feature_Reserved15; // 15
#endif

        void SetNgxSubrect(NVSDK_NGX_Parameter* params, const char* key, UINT width, UINT height)
        {
            char name[128]{};
            std::snprintf(name, sizeof(name), "%s.Subrect.Base.X", key);
            params->Set(name, 0u);
            std::snprintf(name, sizeof(name), "%s.Subrect.Base.Y", key);
            params->Set(name, 0u);
            std::snprintf(name, sizeof(name), "%s.Subrect.Width", key);
            params->Set(name, width);
            std::snprintf(name, sizeof(name), "%s.Subrect.Height", key);
            params->Set(name, height);
        }

        struct alignas(16) DepthMaskCB
        {
            std::uint32_t width{};
            std::uint32_t height{};
            std::uint32_t depthInverted{};
            float depthThreshold{};
            std::uint32_t useObjects{};
            std::uint32_t useDepthFallback{};
            std::uint32_t band{};
            std::uint32_t targetGroup{};
        };
        constexpr UINT kMaskCBAlignedSize = (sizeof(DepthMaskCB) + 255u) & ~255u;

        // Converts exact packed object classification (1 = 1P hands/weapons, 2 = 3P player)
        // unioned with optional 1P near-depth threshold into a dilated R8_UNORM NoWarpMask.
        constexpr char kDepthMaskShader[] = R"(
cbuffer MaskConstants : register(b0)
{
    uint Width;
    uint Height;
    uint DepthInverted;
    float DepthThreshold;
    uint UseObjects;
    uint UseDepthFallback;
    uint Band;
    uint TargetGroup;
};

Texture2D<float> DepthTex : register(t0);
Texture2D<float> ObjectsTex : register(t1);
RWTexture2D<float> MaskOut : register(u0);

bool IsTargetObject(int2 p)
{
    const uint packed = asuint(ObjectsTex.Load(int3(p, 0)));
    const uint grp = packed & 7u;
    const float z = asfloat(packed & ~7u);
    const float d = DepthTex.Load(int3(p, 0));
    if (!isfinite(z) || !isfinite(d)) { return false; }
    if (grp == TargetGroup) {
        return abs(z - d) <= max(0.00000024, abs(d) * 0.000002);
    }
    // Group TargetGroup+4 marks alpha-blended BSLighting hair/fur outer shells that already
    // passed the hardware depth test against the Z-prepass without writing scene depth.
    if (grp == TargetGroup + 4u) {
        return (DepthInverted != 0) ? (z >= d - 0.00001) : (z <= d + 0.00001);
    }
    return false;
}

bool IsFixedPixel(int2 p)
{
    if (UseObjects != 0 && IsTargetObject(p)) { return true; }
    if (UseDepthFallback != 0) {
        const float d = DepthTex.Load(int3(p, 0));
        if (isfinite(d)) {
            const bool isNear = (DepthInverted != 0) ? (d > DepthThreshold) : (d < DepthThreshold);
            if (isNear) { return true; }
        }
    }
    return false;
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= Width || id.y >= Height) return;
    const int2 p = int2(id.xy);
    bool fixedPixel = IsFixedPixel(p);
    if (!fixedPixel && Band > 0) {
        const int r = min(int(Band), 8);
        const int r2 = r * r + 1;
        const int2 maxC = int2(int(Width) - 1, int(Height) - 1);
        for (int dy = -r; dy <= r && !fixedPixel; ++dy) {
            for (int dx = -r; dx <= r; ++dx) {
                if ((dx == 0 && dy == 0) || (dx * dx + dy * dy > r2)) { continue; }
                if (IsFixedPixel(clamp(p + int2(dx, dy), int2(0, 0), maxC))) {
                    fixedPixel = true;
                    break;
                }
            }
        }
    }
    MaskOut[id.xy] = fixedPixel ? 1.0 : 0.0;
}
)";

        struct alignas(16) BgCacheCB
        {
            float curToPrev[16]{};
            std::uint32_t width{};
            std::uint32_t height{};
            std::uint32_t depthWidth{};
            std::uint32_t depthHeight{};
            std::uint32_t hasMask{};
            std::uint32_t hasPrevBg{};
            std::uint32_t depthInverted{};
            std::uint32_t padding{};
        };
        constexpr UINT kBgCacheCBAlignedSize = (sizeof(BgCacheCB) + 255u) & ~255u;

        // Maintains a rolling unoccluded background color + depth cache (updated once per real frame).
        // Unmasked pixels store fresh clean scene + depth; masked pixels (1P weapon / 3P player)
        // reproject strictly deeper unoccluded pixels from the previous background cache or write
        // sentinel depth (-1.0) so foreground weapon/character pixels are NEVER stored in the cache.
        constexpr char kBgCacheShader[] = R"(
cbuffer BgCacheConstants : register(b0)
{
    row_major float4x4 CurToPrev;
    uint Width;
    uint Height;
    uint DepthWidth;
    uint DepthHeight;
    uint HasMask;
    uint HasPrevBg;
    uint DepthInverted;
    uint Padding;
};

Texture2D<float4> SrcColor : register(t0);
Texture2D<float> SrcDepth : register(t1);
Texture2D<float> MaskTex : register(t2);
Texture2D<float4> PrevBgColor : register(t3);
Texture2D<float> PrevBgDepth : register(t4);
RWTexture2D<float4> DstBgColor : register(u0);
RWTexture2D<float> DstBgDepth : register(u1);
SamplerState LinearClamp : register(s0);

float InvDistProxy(float z)
{
    return (DepthInverted != 0) ? max(z, 0.0) : max(1.0 - z, 0.0);
}

bool IsStrictlyFurther(float candidateZ, float refZ)
{
    if (candidateZ < 0.0 || !isfinite(candidateZ) || !isfinite(refZ)) { return false; }
    const float cInv = InvDistProxy(candidateZ);
    const float rInv = InvDistProxy(refZ);
    return cInv < rInv * 0.85 && (rInv - cInv) > 0.0002;
}

float LoadSrcDepthPoint(float2 uv)
{
    const int2 dc = clamp(int2(uv * float2(DepthWidth, DepthHeight)), int2(0, 0), int2(int(DepthWidth) - 1, int(DepthHeight) - 1));
    return SrcDepth.Load(int3(dc, 0));
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= Width || id.y >= Height) return;
    const float2 size = float2(Width, Height);
    const float2 uv = (float2(id.xy) + 0.5) / size;
    const int2 dc = clamp(int2(uv * float2(DepthWidth, DepthHeight)), int2(0, 0), int2(int(DepthWidth) - 1, int(DepthHeight) - 1));
    const float curZ = SrcDepth.Load(int3(dc, 0));
    const bool masked = (HasMask != 0) && (MaskTex.Load(int3(dc, 0)) > 0.5);

    if (!masked) {
        DstBgColor[id.xy] = SrcColor.Load(int3(id.xy, 0));
        DstBgDepth[id.xy] = isfinite(curZ) ? curZ : -1.0;
        return;
    }

    if (HasPrevBg != 0) {
        const float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
        const float farZ = (DepthInverted != 0) ? 0.0001 : 0.9999;
        // Find closest foreground depth near this masked pixel (handles dilated mask borders).
        float fgZ = curZ;
        float fgInv = InvDistProxy(curZ);
        const int2 maxDc = int2(int(DepthWidth) - 1, int(DepthHeight) - 1);
        static const int2 kOff[4] = { int2(2, 0), int2(-2, 0), int2(0, 2), int2(0, -2) };
        [unroll]
        for (int i = 0; i < 4; ++i) {
            const float nz = SrcDepth.Load(int3(clamp(dc + kOff[i], int2(0, 0), maxDc), 0));
            const float nInv = InvDistProxy(nz);
            if (isfinite(nz) && nInv > fgInv) {
                fgInv = nInv;
                fgZ = nz;
            }
        }

        float z = farZ;
        float2 puv = float2(-1.0, -1.0);
        bool valid = true;
        const int2 maxOut = int2(int(Width) - 1, int(Height) - 1);
        [unroll]
        for (int step = 0; step < 2; ++step) {
            const float4 clip = mul(float4(ndc, z, 1.0), CurToPrev);
            if (clip.w <= 1e-5) { valid = false; break; }
            const float2 pndc = clip.xy / clip.w;
            puv = float2(pndc.x * 0.5 + 0.5, 0.5 - pndc.y * 0.5);
            if (puv.x < 0.002 || puv.x > 0.998 || puv.y < 0.002 || puv.y > 0.998) { valid = false; break; }
            const int2 pc = clamp(int2(puv * size), int2(0, 0), maxOut);
            const float pz = PrevBgDepth.Load(int3(pc, 0));
            if (pz < 0.0 || !isfinite(pz)) { valid = false; break; }
            z = pz;
        }
        // PrevBg ONLY stores unmasked (!masked) background pixels (or -1.0 empty), so any
        // valid reprojected PrevBg pixel is guaranteed unoccluded background even behind
        // alpha-blended hair where SrcDepth already holds background depth instead of hair depth.
        if (valid) {
            DstBgColor[id.xy] = PrevBgColor.SampleLevel(LinearClamp, puv, 0);
            DstBgDepth[id.xy] = z;
            return;
        }
    }

    DstBgColor[id.xy] = float4(0.0, 0.0, 0.0, 0.0);
    DstBgDepth[id.xy] = -1.0;
}
)";

        struct alignas(16) DepthReprojCB
        {
            float genToSource[16]{};
            std::uint32_t width{};
            std::uint32_t height{};
            std::uint32_t hasMask{};
            std::uint32_t depthInverted{};
        };
        constexpr UINT kDepthReprojCBAlignedSize = (sizeof(DepthReprojCB) + 255u) & ~255u;

        // Reprojects real-frame depth (phase=1.0) back to an interpolated generated-frame
        // camera (phase=(k+1)/N) via 2-step fixed-point inverse projection so depth
        // silhouettes line up with generated frame color before Latewarp runs.
        constexpr char kDepthReprojShader[] = R"(
cbuffer ReprojConstants : register(b0)
{
    row_major float4x4 GenToSource;
    uint Width;
    uint Height;
    uint HasMask;
    uint DepthInverted;
};

Texture2D<float> SourceDepth : register(t0);
Texture2D<float> NoWarpMaskTex : register(t1);
RWTexture2D<float> ReprojDepth : register(u0);

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= Width || id.y >= Height) return;
    const float d0 = SourceDepth.Load(int3(id.xy, 0));
    if (HasMask != 0 && NoWarpMaskTex.Load(int3(id.xy, 0)) > 0.0) {
        ReprojDepth[id.xy] = d0;
        return;
    }

    const float2 uv = (float2(id.xy) + 0.5) / float2(Width, Height);
    const float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    const int2 maxC = int2(int(Width) - 1, int(Height) - 1);

    float d = d0;
    [unroll]
    for (int iter = 0; iter < 2; ++iter) {
        const float4 clip = mul(float4(ndc, d, 1.0), GenToSource);
        if (clip.w <= 1e-5) { break; }
        const float2 srcNdc = clip.xy / clip.w;
        const float2 srcUV = float2(srcNdc.x * 0.5 + 0.5, 0.5 - srcNdc.y * 0.5);
        if (srcUV.x < 0.0 || srcUV.x > 1.0 || srcUV.y < 0.0 || srcUV.y > 1.0) { break; }
        const int2 sc = clamp(int2(srcUV * float2(Width, Height)), int2(0, 0), maxC);
        if (HasMask != 0 && NoWarpMaskTex.Load(int3(sc, 0)) > 0.0) {
            break;
        }
        d = SourceDepth.Load(int3(sc, 0));
    }
    ReprojDepth[id.xy] = d;
}
)";

        struct alignas(16) BuiltinWarpCB
        {
            float targetToRendered[16]{};
            float targetToNext[16]{};
            float targetToPrev[16]{};
            std::uint32_t outputWidth{};
            std::uint32_t outputHeight{};
            std::uint32_t depthWidth{};
            std::uint32_t depthHeight{};
            std::uint32_t hasUI{};
            std::uint32_t premultipliedUI{};
            std::uint32_t hasNoWarpMask{};
            std::uint32_t hasUIReference{};
            std::uint32_t edgeBlend{};
            std::uint32_t finishNgx{};
            std::uint32_t depthInverted{};
            std::uint32_t hasNextReal{};
            std::uint32_t hasPrevReal{};
            std::uint32_t fillEdgesAndHoles{};
            std::uint32_t debugView{};
            std::uint32_t nextIsBgCache{};
        };
        static_assert(offsetof(BuiltinWarpCB, targetToRendered) == 0);
        static_assert(offsetof(BuiltinWarpCB, targetToNext) == sizeof(float) * 16);
        static_assert(offsetof(BuiltinWarpCB, targetToPrev) == sizeof(float) * 32);
        constexpr UINT kBuiltinCBAlignedSize = (sizeof(BuiltinWarpCB) + 255u) & ~255u;

        // Depth-aware camera reprojection compute shader + post-NGX finish pass:
        //   - Real-frame donor edge & disocclusion-hole filling (NextReal then PrevReal)
        //   - Optional directional motion-edge blur fallback for edges outside both donors
        //   - Optional diagnostic debug tint overlay
        //   - Crisp HUD-laid-on-last composite
        constexpr char kBuiltinWarpShader[] = R"(
cbuffer WarpConstants : register(b0)
{
    row_major float4x4 TargetToRendered;
    row_major float4x4 TargetToNext;
    row_major float4x4 TargetToPrev;
    uint OutputWidth;
    uint OutputHeight;
    uint DepthWidth;
    uint DepthHeight;
    uint HasUI;
    uint PremultipliedUI;
    uint HasNoWarpMask;
    uint HasUIReference;
    uint EdgeBlend;
    uint FinishNgx;
    uint DepthInverted;
    uint HasNextReal;
    uint HasPrevReal;
    uint FillEdgesAndHoles;
    uint DebugView;
    uint NextIsBgCache;
};

Texture2D<float4> HudlessTex : register(t0);
Texture2D<float> DepthTex : register(t1);
Texture2D<float4> UITex : register(t2);
Texture2D<float> NoWarpMaskTex : register(t3);
Texture2D<float4> UIReferenceTex : register(t4);
Texture2D<float4> NextRealColorTex : register(t5);
Texture2D<float> NextRealDepthTex : register(t6);
Texture2D<float4> PrevRealColorTex : register(t7);
Texture2D<float> PrevRealDepthTex : register(t8);
RWTexture2D<float4> OutputTex : register(u0);
SamplerState LinearClamp : register(s0);

float4 CompositeUI(float4 world, int3 p)
{
    if (HasUI == 0) return world;
    const float4 ui = UITex.Load(p);
    float a = saturate(ui.a);
    if (HasUIReference != 0) {
        // CS has already applied brightness and display encoding. Preserve its
        // finished pixels only where they differ from the unwarped real scene.
        // Ignore alpha: the composed frame can be opaque everywhere.
        a = any(abs(ui.rgb - UIReferenceTex.Load(p).rgb) > 0.001) ? 1.0 : 0.0;
        world.rgb = lerp(world.rgb, ui.rgb, a);
    } else if (PremultipliedUI != 0) {
        world.rgb = world.rgb * (1.0 - a) + ui.rgb;
    } else {
        world.rgb = lerp(world.rgb, ui.rgb, a);
    }
    if (FinishNgx != 0 && DebugView != 0 && a > 0.08) {
        world.rgb = lerp(world.rgb, float3(1.0, 0.15, 0.85), 0.35 * a);
    }
    return float4(world.rgb, 1.0);
}

float InvDistProxy(float z)
{
    return (DepthInverted != 0) ? max(z, 0.0) : max(1.0 - z, 0.0);
}

bool IsStrictlyFurther(float candidateZ, float refZ)
{
    if (candidateZ < 0.0 || !isfinite(candidateZ) || !isfinite(refZ)) { return false; }
    const float cInv = InvDistProxy(candidateZ);
    const float rInv = InvDistProxy(refZ);
    // Donor pixel for a disocclusion hole must be strictly behind the occluding weapon/player
    // (at least 15% further away), never equal depth (which would stamp a ghost copy).
    return cInv < rInv * 0.85 && (rInv - cInv) > 0.0002;
}

float FindNearestForegroundZ(float2 srcUV)
{
    const int2 maxDc = int2(int(DepthWidth) - 1, int(DepthHeight) - 1);
    const int2 center = clamp(int2(srcUV * float2(DepthWidth, DepthHeight)), int2(0, 0), maxDc);
    float bestZ = DepthTex.Load(int3(center, 0));
    float bestInv = InvDistProxy(bestZ);
    static const int2 kCross[4] = { int2(2, 0), int2(-2, 0), int2(0, 2), int2(0, -2) };
    [unroll]
    for (int i = 0; i < 4; ++i) {
        const float z = DepthTex.Load(int3(clamp(center + kCross[i], int2(0, 0), maxDc), 0));
        const float inv = InvDistProxy(z);
        if (isfinite(z) && inv > bestInv) {
            bestInv = inv;
            bestZ = z;
        }
    }
    return bestZ;
}

bool TrySampleDonor(
    Texture2D<float4> donorColor,
    Texture2D<float> donorDepth,
    row_major float4x4 targetToDonor,
    float2 ndc,
    float guessZ,
    bool rejectCloserThanRef,
    float refForegroundZ,
    out float3 outRgb)
{
    outRgb = float3(0.0, 0.0, 0.0);
    uint dw = 0, dh = 0;
    donorDepth.GetDimensions(dw, dh);
    if (dw == 0 || dh == 0) { return false; }
    const float2 dSize = float2(dw, dh);
    const int2 dMax = int2(int(dw) - 1, int(dh) - 1);

    float z = guessZ;
    float2 duv = float2(-1.0, -1.0);
    [unroll]
    for (int step = 0; step < 2; ++step) {
        const float4 clip = mul(float4(ndc, z, 1.0), targetToDonor);
        if (clip.w <= 1e-5) { return false; }
        const float2 dndc = clip.xy / clip.w;
        duv = float2(dndc.x * 0.5 + 0.5, 0.5 - dndc.y * 0.5);
        if (duv.x < 0.002 || duv.x > 0.998 || duv.y < 0.002 || duv.y > 0.998) { return false; }
        const int2 dc = clamp(int2(duv * dSize), int2(0, 0), dMax);
        const float dz = donorDepth.Load(int3(dc, 0));
        if (dz < 0.0 || !isfinite(dz)) { return false; }
        z = dz;
    }
    if (rejectCloserThanRef && !IsStrictlyFurther(z, refForegroundZ)) {
        return false;
    }
    outRgb = donorColor.SampleLevel(LinearClamp, duv, 0).rgb;
    return true;
}

// Directional motion-edge blur along the warp shift direction (fallback when neither
// NextReal nor PrevReal covers an uncovered border strip).
float4 BlurUncoveredEdge(float2 uv, float4 centerColor)
{
    const float2 size = float2(OutputWidth, OutputHeight);
    const float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    const float farZ = (DepthInverted != 0) ? 0.0001 : 0.9999;
    const float4 clip = mul(float4(ndc, farZ, 1.0), TargetToRendered);
    if (clip.w <= 1e-5) { return centerColor; }
    const float2 came = clip.xy / clip.w;
    const float2 moved = float2(came.x - ndc.x, ndc.y - came.y) * size * 0.5;
    const float shift = length(moved);
    if (shift < 1.0) { return centerColor; }
    const float over = max((abs(came.x) - 1.0) * size.x, (abs(came.y) - 1.0) * size.y) * 0.5;
    const float soft = max(3.0, shift * 0.25);
    const float madeUp = smoothstep(-soft, soft, over);
    if (madeUp <= 0.001) { return centerColor; }

    const float2 dir = (moved / shift) / size;
    const float radius = clamp(shift * 0.22, 2.0, 18.0) * madeUp;
    float3 acc = centerColor.rgb * 0.24;
    float wSum = 0.24;
    static const float offs[6] = { -1.0, -0.66, -0.33, 0.33, 0.66, 1.0 };
    static const float weights[6] = { 0.08, 0.13, 0.17, 0.17, 0.13, 0.08 };
    [unroll]
    for (int i = 0; i < 6; ++i) {
        const float2 suv = clamp(uv + dir * (offs[i] * radius), float2(0.0, 0.0), float2(1.0, 1.0));
        acc += HudlessTex.SampleLevel(LinearClamp, suv, 0).rgb * weights[i];
        wSum += weights[i];
    }
    return float4(lerp(centerColor.rgb, acc / wSum, madeUp), centerColor.a);
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= OutputWidth || id.y >= OutputHeight) return;

    const float2 size = float2(OutputWidth, OutputHeight);
    const float2 uv = (float2(id.xy) + 0.5) / size;
    const int2 depthCoord = clamp(
        int2(uv * float2(DepthWidth, DepthHeight)),
        int2(0, 0),
        int2(int(DepthWidth) - 1, int(DepthHeight) - 1));

    if (FinishNgx != 0) {
        // HudlessTex holds NVIDIA's warped pure HUD-free world.
        float4 color = HudlessTex.Load(int3(id.xy, 0));
        const bool isHeld = (HasNoWarpMask != 0) && (NoWarpMaskTex.Load(int3(depthCoord, 0)) > 0.5);

        uint fillKind = 0; // 0 = none, 1 = NextReal, 2 = PrevReal, 3 = unfilled edge
        if (!isHeld && (FillEdgesAndHoles != 0 || DebugView != 0)) {
            const float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
            const float farZ = (DepthInverted != 0) ? 0.0001 : 0.9999;
            const float depth = DepthTex.Load(int3(depthCoord, 0));

            // 1. Uncovered screen edge detection (far-plane + actual pixel depth).
            float edgeWeight = 0.0;
            const float4 farClip = mul(float4(ndc, farZ, 1.0), TargetToRendered);
            if (farClip.w > 1e-5) {
                const float2 cameFar = farClip.xy / farClip.w;
                const float overFar = max((abs(cameFar.x) - 1.0) * size.x, (abs(cameFar.y) - 1.0) * size.y) * 0.5;
                edgeWeight = smoothstep(-2.0, 1.5, overFar);
            }

            // 2. Disocclusion hole detection behind held weapon / 3rd-person player:
            // pixel P is NOT held, yet where P came from in the rendered frame IS held.
            float holeWeight = 0.0;
            float holeForegroundZ = depth;
            const float4 pixClip = mul(float4(ndc, depth, 1.0), TargetToRendered);
            if (pixClip.w > 1e-5) {
                const float2 camePix = pixClip.xy / pixClip.w;
                const float overPix = max((abs(camePix.x) - 1.0) * size.x, (abs(camePix.y) - 1.0) * size.y) * 0.5;
                edgeWeight = max(edgeWeight, smoothstep(-2.0, 1.5, overPix));

                if (HasNoWarpMask != 0 && edgeWeight < 0.99) {
                    const float2 srcUV = float2(camePix.x * 0.5 + 0.5, 0.5 - camePix.y * 0.5);
                    if (srcUV.x >= 0.0 && srcUV.x <= 1.0 && srcUV.y >= 0.0 && srcUV.y <= 1.0) {
                        const float m = NoWarpMaskTex.SampleLevel(LinearClamp, srcUV, 0);
                        if (m > 0.05) {
                            holeWeight = smoothstep(0.05, 0.45, m);
                            holeForegroundZ = FindNearestForegroundZ(srcUV);
                        }
                    }
                }
            }

            const float fillW = max(edgeWeight, holeWeight);
            if (fillW > 0.01) {
                const bool isHole = (holeWeight > edgeWeight);
                const float guessZ = farZ;
                bool filled = false;
                if (FillEdgesAndHoles != 0) {
                    float3 donorRgb = float3(0.0, 0.0, 0.0);
                    // BgCache already excludes every masked player/hair/weapon pixel (storing -1.0
                    // when no unmasked background history exists), so blended-hair holes where
                    // DepthTex holds background depth still accept sharp BgCache pixels cleanly.
                    const bool rejectNext = isHole && (NextIsBgCache == 0);
                    if (HasNextReal != 0 &&
                        TrySampleDonor(NextRealColorTex, NextRealDepthTex, TargetToNext, ndc, guessZ, rejectNext, holeForegroundZ, donorRgb)) {
                        color.rgb = lerp(color.rgb, donorRgb, fillW);
                        fillKind = 1;
                        filled = true;
                    } else if (HasPrevReal != 0 &&
                        TrySampleDonor(PrevRealColorTex, PrevRealDepthTex, TargetToPrev, ndc, guessZ, isHole, holeForegroundZ, donorRgb)) {
                        color.rgb = lerp(color.rgb, donorRgb, fillW);
                        fillKind = 2;
                        filled = true;
                    }
                }
                if (!filled && edgeWeight > 0.05) {
                    fillKind = 3;
                }
            }
        }

        if (EdgeBlend != 0 && fillKind != 1 && fillKind != 2) {
            color = BlurUncoveredEdge(uv, color);
        }

        if (DebugView != 0) {
            if (isHeld) {
                color.rgb = lerp(color.rgb, float3(0.1, 0.95, 0.2), 0.35);
            } else if (fillKind == 1) {
                color.rgb = lerp(color.rgb, float3(0.15, 0.45, 1.0), 0.45);
            } else if (fillKind == 2) {
                color.rgb = lerp(color.rgb, float3(0.1, 0.9, 0.95), 0.45);
            } else if (fillKind == 3) {
                color.rgb = lerp(color.rgb, float3(1.0, 0.55, 0.1), 0.45);
            }
        }

        OutputTex[id.xy] = CompositeUI(color, int3(id.xy, 0));
        return;
    }

    bool skipWarp = false;
    if (HasNoWarpMask != 0) {
        if (NoWarpMaskTex.Load(int3(depthCoord, 0)) > 0.0) {
            skipWarp = true;
        }
    }

    const float4 hudDst = HudlessTex.Load(int3(id.xy, 0));
    float4 worldColor = hudDst;
    if (!skipWarp) {
        const float depth = DepthTex.Load(int3(depthCoord, 0));
        const float farZ = (DepthInverted != 0) ? 0.0001 : 0.9999;
        const float2 ndc = float2(uv.x * 2.0 - 1.0, (1.0 - uv.y) * 2.0 - 1.0);
        const float4 renderedClip = mul(float4(ndc.x, ndc.y, depth, 1.0), TargetToRendered);
        bool needDonor = true;
        bool isHole = false;
        float holeForegroundZ = depth;
        if (renderedClip.w > 1e-5) {
            const float2 srcNdc = renderedClip.xy / renderedClip.w;
            const float2 srcUV = float2(srcNdc.x * 0.5 + 0.5, 0.5 - srcNdc.y * 0.5);
            if (srcUV.x >= 0.0 && srcUV.x <= 1.0 && srcUV.y >= 0.0 && srcUV.y <= 1.0) {
                bool srcMasked = false;
                if (HasNoWarpMask != 0) {
                    const int2 srcDepthCoord = clamp(
                        int2(srcUV * float2(DepthWidth, DepthHeight)),
                        int2(0, 0),
                        int2(int(DepthWidth) - 1, int(DepthHeight) - 1));
                    if (NoWarpMaskTex.Load(int3(srcDepthCoord, 0)) > 0.0) {
                        srcMasked = true;
                        isHole = true;
                        holeForegroundZ = FindNearestForegroundZ(srcUV);
                    }
                }
                if (!srcMasked) {
                    worldColor = HudlessTex.SampleLevel(LinearClamp, srcUV, 0);
                    needDonor = false;
                }
            }
        }
        if (needDonor && FillEdgesAndHoles != 0) {
            float3 donorRgb = float3(0.0, 0.0, 0.0);
            const bool rejectNext = isHole && (NextIsBgCache == 0);
            if (HasNextReal != 0 &&
                TrySampleDonor(NextRealColorTex, NextRealDepthTex, TargetToNext, ndc, farZ, rejectNext, holeForegroundZ, donorRgb)) {
                worldColor = float4(donorRgb, 1.0);
            } else if (HasPrevReal != 0 &&
                TrySampleDonor(PrevRealColorTex, PrevRealDepthTex, TargetToPrev, ndc, farZ, isHole, holeForegroundZ, donorRgb)) {
                worldColor = float4(donorRgb, 1.0);
            }
        }
    }

    OutputTex[id.xy] = CompositeUI(worldColor, int3(id.xy, 0));
}
)";

        bool ComputeDepthThreshold(const WarpInputs& inputs, float& outThreshold) noexcept
        {
            outThreshold = 0.0f;
            if (!(inputs.noWarpDistance > 0.0f) || !std::isfinite(inputs.noWarpDistance)) {
                return false;
            }
            const auto& p = inputs.renderedViewToClip;
            if (std::isfinite(p._33) && std::isfinite(p._34) && std::isfinite(p._43) &&
                std::abs(p._34) >= 0.5f && std::abs(p._43) > 1e-6f) {
                const float z = (p._33 / p._34) + (p._43 / inputs.noWarpDistance);
                if (std::isfinite(z) && z > 0.0f && z < 1.0f) {
                    outThreshold = z;
                    return true;
                }
                return false;
            }
            const float n = inputs.cameraNear;
            const float f = inputs.cameraFar;
            if (!(n > 0.0f) || !(f > n) || !std::isfinite(n) || !std::isfinite(f)) {
                return false;
            }
            const float d = inputs.noWarpDistance;
            const float z = inputs.depthInverted
                ? (n * (f - d)) / (d * (f - n))
                : (f * (d - n)) / (d * (f - n));
            if (std::isfinite(z) && z > 0.0f && z < 1.0f) {
                outThreshold = z;
                return true;
            }
            return false;
        }
    }

    void PopulateNgxParameters(NVSDK_NGX_Parameter* params, const NgxEvalBinding& b)
    {
        if (!params) { return; }
        params->Set("Latewarp.Backbuffer", b.backbuffer);
        params->Set("Latewarp.HudlessColor", b.hudless);
        params->Set("Latewarp.UIColorAlpha", b.ui);
        params->Set("Depth", b.depth);
        params->Set("MotionVectors", static_cast<ID3D12Resource*>(nullptr));
        params->Set("Latewarp.NoWarpMask", b.noWarpMask);
        params->Set("Output", b.output);

        SetNgxSubrect(params, "Latewarp.Backbuffer", b.backbuffer ? b.outputWidth : 0u, b.backbuffer ? b.outputHeight : 0u);
        SetNgxSubrect(params, "Latewarp.HudlessColor", b.outputWidth, b.outputHeight);
        SetNgxSubrect(params, "Latewarp.UIColorAlpha", b.ui ? b.outputWidth : 0u, b.ui ? b.outputHeight : 0u);
        SetNgxSubrect(params, "Latewarp.Depth", b.depthWidth ? b.depthWidth : b.outputWidth,
            b.depthHeight ? b.depthHeight : b.outputHeight);
        SetNgxSubrect(params, "Latewarp.MV", 0u, 0u);
        SetNgxSubrect(params, "Latewarp.Output", b.outputWidth, b.outputHeight);
        SetNgxSubrect(params, "Latewarp.NoWarpMask", b.noWarpMask ? b.maskWidth : 0u, b.noWarpMask ? b.maskHeight : 0u);

        params->Set("Latewarp.MatrixBuffer", static_cast<void*>(b.matrixBuffer));
        if (!b.matrixBuffer && b.targetWorldToView && b.targetViewToClip &&
            b.renderedWorldToView && b.renderedViewToClip) {
            params->Set("Latewarp.WorldToViewMatrix", b.targetWorldToView);
            params->Set("Latewarp.ViewToClipMatrix", b.targetViewToClip);
            params->Set("Latewarp.PrevRenderedWorldToViewMatrix", b.renderedWorldToView);
            params->Set("Latewarp.PrevRenderedViewToClipMatrix", b.renderedViewToClip);
        }

        params->Set("Latewarp.DepthInverted", b.depthInverted ? 1u : 0u);
        params->Set("Latewarp.EvalFlags", 0u);
        params->Set("Latewarp.UsePremultiplyUIAlpha", b.premultipliedUI ? 1u : 0u);
        params->Set("Latewarp.IsRenderedFrame", 0u);
        params->Set("Latewarp.FrameID", b.frameId);
    }

    LatewarpPass::~LatewarpPass()
    {
        ResetAfterRetirement();
    }

    void LatewarpPass::ConfigureRuntime(const RuntimeProbeResult& probe, const std::filesystem::path& logDir)
    {
        runtimeProbe_ = probe;
        ngxLogDir_ = logDir;
        if (!ngxReady_) {
            ngxTried_ = false; // Allow Rescan DLL to retry NGX init cleanly.
        }
        if (!probe.Available()) {
            ngxStatus_ = probe.rejectionReason.empty() ? "nvngx_latewarp.dll not found" : probe.rejectionReason;
        }
    }

    DXGI_FORMAT LatewarpPass::TypedUAVFormat(DXGI_FORMAT format) noexcept
    {
        switch (format) {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
            return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
            return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        case DXGI_FORMAT_R10G10B10A2_UNORM:
            return DXGI_FORMAT_R10G10B10A2_UNORM;
        case DXGI_FORMAT_R16G16B16A16_UNORM:
            return DXGI_FORMAT_R16G16B16A16_UNORM;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
            return DXGI_FORMAT_R16G16B16A16_FLOAT;
        default:
            return DXGI_FORMAT_UNKNOWN;
        }
    }

    DXGI_FORMAT LatewarpPass::TypedSRVFormat(DXGI_FORMAT format) noexcept
    {
        return TypedUAVFormat(format);
    }

    bool LatewarpPass::CanCompareUI(ID3D12Resource* composed, ID3D12Resource* clean, ID3D12Resource* destination) noexcept
    {
        if (!composed || !clean || !destination || composed == clean) { return false; }
        const auto dst = destination->GetDesc();
        const auto format = TypedSRVFormat(dst.Format);
        const auto matches = [&](ID3D12Resource* image) {
            const auto desc = image->GetDesc();
            return desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && desc.DepthOrArraySize == 1 &&
                desc.SampleDesc.Count == 1 && !(desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) &&
                desc.Width == dst.Width && desc.Height == dst.Height && TypedSRVFormat(desc.Format) == format;
        };
        return format != DXGI_FORMAT_UNKNOWN && matches(composed) && matches(clean);
    }

    DXGI_FORMAT LatewarpPass::DepthSRVFormat(DXGI_FORMAT format) noexcept
    {
        switch (format) {
        case DXGI_FORMAT_R32_FLOAT:
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT:
            return DXGI_FORMAT_R32_FLOAT;
        case DXGI_FORMAT_R24G8_TYPELESS:
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
        case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
            return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
        case DXGI_FORMAT_R32G8X24_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
            return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        default:
            return DXGI_FORMAT_UNKNOWN;
        }
    }

    HRESULT LatewarpPass::EnsureOutputTarget(ID3D12Device* device, UINT width, UINT height, DXGI_FORMAT format)
    {
        const DXGI_FORMAT uavFormat = TypedUAVFormat(format);
        if (uavFormat == DXGI_FORMAT_UNKNOWN) { return DXGI_ERROR_UNSUPPORTED; }
        if (output_ && outputWidth_ == width && outputHeight_ == height && outputFormat_ == uavFormat) {
            return S_OK;
        }
        output_.Reset();
        finishOutput_.Reset();
        outputWidth_ = 0;
        outputHeight_ = 0;
        outputFormat_ = DXGI_FORMAT_UNKNOWN;
        const HRESULT hr = D3D12Helpers::CreateDefaultTexture2D(
            device, width, height, uavFormat, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, &output_);
        if (FAILED(hr)) { return hr; }
        outputWidth_ = width;
        outputHeight_ = height;
        outputFormat_ = uavFormat;
        return S_OK;
    }

    HRESULT LatewarpPass::EnsureMaskResources(ID3D12Device* device, UINT width, UINT height)
    {
        if (!maskRoot_ || !maskPso_) {
            ComPtr<ID3DBlob> csBlob;
            ComPtr<ID3DBlob> errBlob;
            HRESULT hr = ::D3DCompile(kDepthMaskShader, std::strlen(kDepthMaskShader),
                "TRP_Reflex2Mask.hlsl", nullptr, nullptr, "main", "cs_5_0",
                D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &csBlob, &errBlob);
            if (FAILED(hr)) { return hr; }

            D3D12_DESCRIPTOR_RANGE srvRange{};
            srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            srvRange.NumDescriptors = 2; // t0: depth, t1: objects
            srvRange.BaseShaderRegister = 0;

            D3D12_DESCRIPTOR_RANGE uavRange{};
            uavRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
            uavRange.NumDescriptors = 1; // u0
            uavRange.BaseShaderRegister = 0;

            std::array<D3D12_ROOT_PARAMETER, 3> params{};
            params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
            params[0].Descriptor.ShaderRegister = 0;
            params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

            params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[1].DescriptorTable = { 1, &srvRange };
            params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

            params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[2].DescriptorTable = { 1, &uavRange };
            params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

            D3D12_ROOT_SIGNATURE_DESC rsDesc{};
            rsDesc.NumParameters = static_cast<UINT>(params.size());
            rsDesc.pParameters = params.data();

            ComPtr<ID3DBlob> sigBlob;
            hr = ::D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &sigBlob, &errBlob);
            if (FAILED(hr)) { return hr; }
            hr = device->CreateRootSignature(0, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(),
                IID_PPV_ARGS(&maskRoot_));
            if (FAILED(hr)) { return hr; }

            D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
            psoDesc.pRootSignature = maskRoot_.Get();
            psoDesc.CS = { csBlob->GetBufferPointer(), csBlob->GetBufferSize() };
            hr = device->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&maskPso_));
            if (FAILED(hr)) { maskRoot_.Reset(); return hr; }

            auto cleanupMaskSlots = [&] {
                const D3D12_RANGE emptyRange{ 0, 0 };
                for (std::size_t j = 0; j < kWarpSlots; ++j) {
                    if (maskCBs_[j] && maskCBMapped_[j]) {
                        maskCBs_[j]->Unmap(0, &emptyRange);
                        maskCBMapped_[j] = nullptr;
                    }
                    maskCBs_[j].Reset();
                    maskHeaps_[j].Reset();
                }
                maskPso_.Reset();
                maskRoot_.Reset();
            };

            for (std::size_t i = 0; i < kWarpSlots; ++i) {
                D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
                heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
                heapDesc.NumDescriptors = 3; // 2 SRVs + 1 UAV
                heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
                hr = device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&maskHeaps_[i]));
                if (FAILED(hr)) { cleanupMaskSlots(); return hr; }

                D3D12_HEAP_PROPERTIES uploadHeap{};
                uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
                D3D12_RESOURCE_DESC cbDesc{};
                cbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                cbDesc.Width = kMaskCBAlignedSize;
                cbDesc.Height = 1;
                cbDesc.DepthOrArraySize = 1;
                cbDesc.MipLevels = 1;
                cbDesc.SampleDesc.Count = 1;
                cbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                hr = device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &cbDesc,
                    D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&maskCBs_[i]));
                if (FAILED(hr)) { cleanupMaskSlots(); return hr; }
                D3D12_RANGE readRange{ 0, 0 };
                hr = maskCBs_[i]->Map(0, &readRange, &maskCBMapped_[i]);
                if (FAILED(hr)) { cleanupMaskSlots(); return hr; }
            }
        }

        if (maskTex_ && maskWidth_ == width && maskHeight_ == height) {
            return S_OK;
        }
        maskTex_.Reset();
        maskWidth_ = 0;
        maskHeight_ = 0;
        maskCacheSeq_ = 0;
        maskCacheDepth_ = nullptr;
        const HRESULT hr = D3D12Helpers::CreateDefaultTexture2D(
            device, width, height, DXGI_FORMAT_R8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, &maskTex_);
        if (FAILED(hr)) { return hr; }
        maskWidth_ = width;
        maskHeight_ = height;
        return S_OK;
    }

    ID3D12Resource* LatewarpPass::RecordDepthNoWarpMask(ID3D12Device* device, ID3D12GraphicsCommandList* list,
        std::size_t slot, const WarpInputs& inputs)
    {
        if (inputs.noWarpMask) { return inputs.noWarpMask; }
        const auto depthDesc = inputs.depth->GetDesc();
        const DXGI_FORMAT depthSrvFmt = DepthSRVFormat(depthDesc.Format);
        if (depthSrvFmt == DXGI_FORMAT_UNKNOWN) { return nullptr; }
        const UINT width = static_cast<UINT>(depthDesc.Width);
        const UINT height = depthDesc.Height;
        if (!width || !height) { return nullptr; }

        bool useObjects = false;
        if (inputs.objects) {
            const auto od = inputs.objects->GetDesc();
            useObjects = (od.Width == depthDesc.Width && od.Height == depthDesc.Height &&
                DepthSRVFormat(od.Format) == DXGI_FORMAT_R32_FLOAT);
        }
        const std::uint32_t targetGroup = inputs.objectMaskGroup ? inputs.objectMaskGroup : 1u;
        float threshold = 0.0f;
        // In 1st person (group 1), union the exact object mask with the near-depth threshold
        // so alpha-blended weapon enchants, spells, and modded attachments are also held cleanly.
        const bool hasDepthThreshold = (targetGroup == 1u || !useObjects) && ComputeDepthThreshold(inputs, threshold);
        if (!useObjects && !hasDepthThreshold) { return nullptr; }
        if (FAILED(EnsureMaskResources(device, width, height))) { return nullptr; }

        const int clampedMargin = std::clamp(inputs.maskMarginPx, 0, 8);
        const float effectiveThreshold = hasDepthThreshold ? threshold : -1.0f;
        if (inputs.snapshotSeq != 0 && maskTex_ &&
            maskCacheSeq_ == inputs.snapshotSeq &&
            maskCacheGroup_ == targetGroup &&
            maskCacheMargin_ == clampedMargin &&
            maskCacheUsedObjects_ == useObjects &&
            maskCacheDepth_ == inputs.depth &&
            std::abs(maskCacheThreshold_ - effectiveThreshold) <= 1e-6f) {
            return maskTex_.Get();
        }

        DepthMaskCB cb{};
        cb.width = width;
        cb.height = height;
        cb.depthInverted = inputs.depthInverted ? 1u : 0u;
        cb.depthThreshold = threshold;
        cb.useObjects = useObjects ? 1u : 0u;
        cb.useDepthFallback = hasDepthThreshold ? 1u : 0u;
        cb.targetGroup = targetGroup;
        cb.band = static_cast<std::uint32_t>(clampedMargin);
        std::memcpy(maskCBMapped_[slot], &cb, sizeof(cb));

        const UINT stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        const auto cpuBase = maskHeaps_[slot]->GetCPUDescriptorHandleForHeapStart();
        const auto gpuBase = maskHeaps_[slot]->GetGPUDescriptorHandleForHeapStart();
        const auto cpuAt = [&](UINT idx) { return D3D12_CPU_DESCRIPTOR_HANDLE{ cpuBase.ptr + static_cast<SIZE_T>(idx) * stride }; };
        const auto gpuAt = [&](UINT idx) { return D3D12_GPU_DESCRIPTOR_HANDLE{ gpuBase.ptr + static_cast<UINT64>(idx) * stride }; };

        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Texture2D.MipLevels = 1;
        srv.Format = depthSrvFmt;
        device->CreateShaderResourceView(inputs.depth, &srv, cpuAt(0));

        srv.Format = DXGI_FORMAT_R32_FLOAT;
        device->CreateShaderResourceView(useObjects ? inputs.objects : nullptr, &srv, cpuAt(1));

        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
        uav.Format = DXGI_FORMAT_R8_UNORM;
        uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        device->CreateUnorderedAccessView(maskTex_.Get(), nullptr, &uav, cpuAt(2));

        BarrierBatch enter(list);
        enter.Add(inputs.depth, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        if (useObjects) {
            enter.Add(inputs.objects, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        enter.Add(maskTex_.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        enter.Flush();

        ID3D12DescriptorHeap* heaps[] = { maskHeaps_[slot].Get() };
        list->SetDescriptorHeaps(1, heaps);
        list->SetComputeRootSignature(maskRoot_.Get());
        list->SetPipelineState(maskPso_.Get());
        list->SetComputeRootConstantBufferView(0, maskCBs_[slot]->GetGPUVirtualAddress());
        list->SetComputeRootDescriptorTable(1, gpuAt(0));
        list->SetComputeRootDescriptorTable(2, gpuAt(2));
        list->Dispatch((width + 7u) / 8u, (height + 7u) / 8u, 1u);

        BarrierBatch exit(list);
        exit.Add(inputs.depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        if (useObjects) {
            exit.Add(inputs.objects, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        }
        exit.Add(maskTex_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
        exit.Flush();

        if (inputs.snapshotSeq != 0) {
            maskCacheSeq_ = inputs.snapshotSeq;
            maskCacheGroup_ = targetGroup;
            maskCacheMargin_ = clampedMargin;
            maskCacheThreshold_ = effectiveThreshold;
            maskCacheUsedObjects_ = useObjects;
            maskCacheDepth_ = inputs.depth;
        }
        return maskTex_.Get();
    }

    HRESULT LatewarpPass::EnsureBgCacheResources(ID3D12Device* device, UINT width, UINT height, DXGI_FORMAT format)
    {
        const DXGI_FORMAT uavFmt = TypedUAVFormat(format);
        if (uavFmt == DXGI_FORMAT_UNKNOWN) { return DXGI_ERROR_UNSUPPORTED; }

        if (!bgCacheRoot_ || !bgCachePso_) {
            ComPtr<ID3DBlob> csBlob;
            ComPtr<ID3DBlob> errBlob;
            HRESULT hr = ::D3DCompile(kBgCacheShader, std::strlen(kBgCacheShader),
                "TRP_Reflex2BgCache.hlsl", nullptr, nullptr, "main", "cs_5_0",
                D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &csBlob, &errBlob);
            if (FAILED(hr)) { return hr; }

            D3D12_DESCRIPTOR_RANGE srvRange{};
            srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            srvRange.NumDescriptors = 5; // t0..t4
            srvRange.BaseShaderRegister = 0;

            D3D12_DESCRIPTOR_RANGE uavRange{};
            uavRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
            uavRange.NumDescriptors = 2; // u0..u1
            uavRange.BaseShaderRegister = 0;

            std::array<D3D12_ROOT_PARAMETER, 3> params{};
            params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
            params[0].Descriptor.ShaderRegister = 0;
            params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

            params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[1].DescriptorTable = { 1, &srvRange };
            params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

            params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[2].DescriptorTable = { 1, &uavRange };
            params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

            D3D12_STATIC_SAMPLER_DESC sampler{};
            sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
            sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            sampler.MaxLOD = D3D12_FLOAT32_MAX;
            sampler.ShaderRegister = 0;
            sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

            D3D12_ROOT_SIGNATURE_DESC rsDesc{};
            rsDesc.NumParameters = static_cast<UINT>(params.size());
            rsDesc.pParameters = params.data();
            rsDesc.NumStaticSamplers = 1;
            rsDesc.pStaticSamplers = &sampler;

            ComPtr<ID3DBlob> sigBlob;
            hr = ::D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &sigBlob, &errBlob);
            if (FAILED(hr)) { return hr; }
            hr = device->CreateRootSignature(0, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(),
                IID_PPV_ARGS(&bgCacheRoot_));
            if (FAILED(hr)) { return hr; }

            D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
            psoDesc.pRootSignature = bgCacheRoot_.Get();
            psoDesc.CS = { csBlob->GetBufferPointer(), csBlob->GetBufferSize() };
            hr = device->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&bgCachePso_));
            if (FAILED(hr)) { bgCacheRoot_.Reset(); return hr; }

            auto cleanupSlots = [&] {
                const D3D12_RANGE emptyRange{ 0, 0 };
                for (std::size_t j = 0; j < kWarpSlots; ++j) {
                    if (bgCacheCBs_[j] && bgCacheCBMapped_[j]) {
                        bgCacheCBs_[j]->Unmap(0, &emptyRange);
                        bgCacheCBMapped_[j] = nullptr;
                    }
                    bgCacheCBs_[j].Reset();
                    bgCacheHeaps_[j].Reset();
                }
                bgCachePso_.Reset();
                bgCacheRoot_.Reset();
            };

            for (std::size_t i = 0; i < kWarpSlots; ++i) {
                D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
                heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
                heapDesc.NumDescriptors = 7; // 5 SRVs + 2 UAVs
                heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
                hr = device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&bgCacheHeaps_[i]));
                if (FAILED(hr)) { cleanupSlots(); return hr; }

                D3D12_HEAP_PROPERTIES uploadHeap{};
                uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
                D3D12_RESOURCE_DESC cbDesc{};
                cbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                cbDesc.Width = kBgCacheCBAlignedSize;
                cbDesc.Height = 1;
                cbDesc.DepthOrArraySize = 1;
                cbDesc.MipLevels = 1;
                cbDesc.SampleDesc.Count = 1;
                cbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                hr = device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &cbDesc,
                    D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&bgCacheCBs_[i]));
                if (FAILED(hr)) { cleanupSlots(); return hr; }
                D3D12_RANGE readRange{ 0, 0 };
                hr = bgCacheCBs_[i]->Map(0, &readRange, &bgCacheCBMapped_[i]);
                if (FAILED(hr)) { cleanupSlots(); return hr; }
            }
        }

        if (bgCacheColor_[0] && bgCacheColor_[1] && bgCacheDepth_[0] && bgCacheDepth_[1] &&
            bgCacheWidth_ == width && bgCacheHeight_ == height && bgCacheFormat_ == uavFmt) {
            return S_OK;
        }
        for (std::size_t i = 0; i < 2; ++i) {
            bgCacheColor_[i].Reset();
            bgCacheDepth_[i].Reset();
        }
        bgCacheWidth_ = bgCacheHeight_ = 0;
        bgCacheFormat_ = DXGI_FORMAT_UNKNOWN;
        bgCacheValid_ = false;
        bgCacheSeq_ = 0;

        for (std::size_t i = 0; i < 2; ++i) {
            HRESULT hr = D3D12Helpers::CreateDefaultTexture2D(
                device, width, height, uavFmt, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, &bgCacheColor_[i]);
            if (FAILED(hr)) { return hr; }
            hr = D3D12Helpers::CreateDefaultTexture2D(
                device, width, height, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, &bgCacheDepth_[i]);
            if (FAILED(hr)) { return hr; }
        }
        bgCacheWidth_ = width;
        bgCacheHeight_ = height;
        bgCacheFormat_ = uavFmt;
        return S_OK;
    }

    void LatewarpPass::RecordUpdateBgCache(ID3D12Device* device, ID3D12GraphicsCommandList* list,
        std::size_t slot, const WarpInputs& inputs, ID3D12Resource* activeMask)
    {
        if (!inputs.fillEdgesAndHoles || !inputs.hasBgSource ||
            !inputs.bgSourceColor || !inputs.bgSourceDepth || inputs.bgSourceSeq == 0 ||
            inputs.bgSourceSeq == bgCacheSeq_) {
            return;
        }

        const auto colorDesc = inputs.bgSourceColor->GetDesc();
        const auto depthDesc = inputs.bgSourceDepth->GetDesc();
        const DXGI_FORMAT colorSrvFmt = TypedSRVFormat(colorDesc.Format);
        const DXGI_FORMAT depthSrvFmt = DepthSRVFormat(depthDesc.Format);
        const UINT width = static_cast<UINT>(colorDesc.Width);
        const UINT height = colorDesc.Height;
        if (!width || !height || colorSrvFmt == DXGI_FORMAT_UNKNOWN || depthSrvFmt == DXGI_FORMAT_UNKNOWN) {
            return;
        }
        if (FAILED(EnsureBgCacheResources(device, width, height, colorDesc.Format))) {
            return;
        }

        const auto curCam = ReconstructCameraRelativeMatrices(inputs.bgSourceCamera);
        if (!curCam.valid) { return; }

        bool canCarryPrev = false;
        float curToPrev[16]{};
        if (bgCacheValid_) {
            const float dotFwd =
                bgCacheCam_.cameraFwd.x * inputs.bgSourceCamera.cameraFwd.x +
                bgCacheCam_.cameraFwd.y * inputs.bgSourceCamera.cameraFwd.y +
                bgCacheCam_.cameraFwd.z * inputs.bgSourceCamera.cameraFwd.z;
            const float dx = inputs.bgSourceCamera.cameraPos.x - bgCacheCam_.cameraPos.x;
            const float dy = inputs.bgSourceCamera.cameraPos.y - bgCacheCam_.cameraPos.y;
            const float dz = inputs.bgSourceCamera.cameraPos.z - bgCacheCam_.cameraPos.z;
            const float distSq = dx * dx + dy * dy + dz * dz;
            if (dotFwd >= 0.70f && distSq <= 250.0f * 250.0f &&
                BuildClipToDonorMatrix(inputs.bgSourceCamera, curCam, bgCacheCam_, curToPrev)) {
                canCarryPrev = true;
            }
        }

        const std::size_t srcIdx = bgCacheIdx_;
        const std::size_t dstIdx = bgCacheIdx_ ^ 1u;

        BgCacheCB cb{};
        if (canCarryPrev) { std::memcpy(cb.curToPrev, curToPrev, sizeof(curToPrev)); }
        cb.width = width;
        cb.height = height;
        cb.depthWidth = static_cast<UINT>(depthDesc.Width);
        cb.depthHeight = depthDesc.Height;
        cb.hasMask = activeMask ? 1u : 0u;
        cb.hasPrevBg = canCarryPrev ? 1u : 0u;
        cb.depthInverted = inputs.depthInverted ? 1u : 0u;
        std::memcpy(bgCacheCBMapped_[slot], &cb, sizeof(cb));

        const UINT stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        const auto cpuBase = bgCacheHeaps_[slot]->GetCPUDescriptorHandleForHeapStart();
        const auto gpuBase = bgCacheHeaps_[slot]->GetGPUDescriptorHandleForHeapStart();
        const auto cpuAt = [&](UINT idx) { return D3D12_CPU_DESCRIPTOR_HANDLE{ cpuBase.ptr + static_cast<SIZE_T>(idx) * stride }; };
        const auto gpuAt = [&](UINT idx) { return D3D12_GPU_DESCRIPTOR_HANDLE{ gpuBase.ptr + static_cast<UINT64>(idx) * stride }; };

        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Texture2D.MipLevels = 1;

        srv.Format = colorSrvFmt;
        device->CreateShaderResourceView(inputs.bgSourceColor, &srv, cpuAt(0));
        srv.Format = depthSrvFmt;
        device->CreateShaderResourceView(inputs.bgSourceDepth, &srv, cpuAt(1));
        srv.Format = DXGI_FORMAT_R8_UNORM;
        device->CreateShaderResourceView(activeMask, &srv, cpuAt(2));
        srv.Format = bgCacheFormat_;
        device->CreateShaderResourceView(canCarryPrev ? bgCacheColor_[srcIdx].Get() : nullptr, &srv, cpuAt(3));
        srv.Format = DXGI_FORMAT_R32_FLOAT;
        device->CreateShaderResourceView(canCarryPrev ? bgCacheDepth_[srcIdx].Get() : nullptr, &srv, cpuAt(4));

        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
        uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        uav.Format = bgCacheFormat_;
        device->CreateUnorderedAccessView(bgCacheColor_[dstIdx].Get(), nullptr, &uav, cpuAt(5));
        uav.Format = DXGI_FORMAT_R32_FLOAT;
        device->CreateUnorderedAccessView(bgCacheDepth_[dstIdx].Get(), nullptr, &uav, cpuAt(6));

        BarrierBatch enter(list);
        enter.Add(inputs.bgSourceColor, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        enter.Add(inputs.bgSourceDepth, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        if (activeMask) {
            enter.Add(activeMask, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        if (canCarryPrev) {
            enter.Add(bgCacheColor_[srcIdx].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            enter.Add(bgCacheDepth_[srcIdx].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        enter.Add(bgCacheColor_[dstIdx].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        enter.Add(bgCacheDepth_[dstIdx].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        enter.Flush();

        ID3D12DescriptorHeap* heaps[] = { bgCacheHeaps_[slot].Get() };
        list->SetDescriptorHeaps(1, heaps);
        list->SetComputeRootSignature(bgCacheRoot_.Get());
        list->SetPipelineState(bgCachePso_.Get());
        list->SetComputeRootConstantBufferView(0, bgCacheCBs_[slot]->GetGPUVirtualAddress());
        list->SetComputeRootDescriptorTable(1, gpuAt(0));
        list->SetComputeRootDescriptorTable(2, gpuAt(5));
        list->Dispatch((width + 7u) / 8u, (height + 7u) / 8u, 1u);

        BarrierBatch exit(list);
        exit.Add(inputs.bgSourceColor, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        exit.Add(inputs.bgSourceDepth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        if (activeMask) {
            exit.Add(activeMask, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        }
        if (canCarryPrev) {
            exit.Add(bgCacheColor_[srcIdx].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
            exit.Add(bgCacheDepth_[srcIdx].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        }
        exit.Add(bgCacheColor_[dstIdx].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
        exit.Add(bgCacheDepth_[dstIdx].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
        exit.Flush();

        bgCacheIdx_ = dstIdx;
        bgCacheCam_ = inputs.bgSourceCamera;
        bgCacheSeq_ = inputs.bgSourceSeq;
        bgCacheValid_ = true;
    }

    HRESULT LatewarpPass::EnsureDepthReprojResources(ID3D12Device* device, UINT width, UINT height)
    {
        if (!depthReprojRoot_ || !depthReprojPso_) {
            ComPtr<ID3DBlob> csBlob;
            ComPtr<ID3DBlob> errBlob;
            HRESULT hr = ::D3DCompile(kDepthReprojShader, std::strlen(kDepthReprojShader),
                "TRP_Reflex2DepthReproj.hlsl", nullptr, nullptr, "main", "cs_5_0",
                D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &csBlob, &errBlob);
            if (FAILED(hr)) { return hr; }

            D3D12_DESCRIPTOR_RANGE srvRange{};
            srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            srvRange.NumDescriptors = 2; // t0: depth, t1: mask
            srvRange.BaseShaderRegister = 0;

            D3D12_DESCRIPTOR_RANGE uavRange{};
            uavRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
            uavRange.NumDescriptors = 1; // u0: reprojDepth
            uavRange.BaseShaderRegister = 0;

            std::array<D3D12_ROOT_PARAMETER, 3> params{};
            params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
            params[0].Descriptor.ShaderRegister = 0;
            params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

            params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[1].DescriptorTable = { 1, &srvRange };
            params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

            params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[2].DescriptorTable = { 1, &uavRange };
            params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

            D3D12_ROOT_SIGNATURE_DESC rsDesc{};
            rsDesc.NumParameters = static_cast<UINT>(params.size());
            rsDesc.pParameters = params.data();

            ComPtr<ID3DBlob> sigBlob;
            hr = ::D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &sigBlob, &errBlob);
            if (FAILED(hr)) { return hr; }
            hr = device->CreateRootSignature(0, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(),
                IID_PPV_ARGS(&depthReprojRoot_));
            if (FAILED(hr)) { return hr; }

            D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
            psoDesc.pRootSignature = depthReprojRoot_.Get();
            psoDesc.CS = { csBlob->GetBufferPointer(), csBlob->GetBufferSize() };
            hr = device->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&depthReprojPso_));
            if (FAILED(hr)) { depthReprojRoot_.Reset(); return hr; }

            auto cleanupSlots = [&] {
                const D3D12_RANGE emptyRange{ 0, 0 };
                for (std::size_t j = 0; j < kWarpSlots; ++j) {
                    if (depthReprojCBs_[j] && depthReprojCBMapped_[j]) {
                        depthReprojCBs_[j]->Unmap(0, &emptyRange);
                        depthReprojCBMapped_[j] = nullptr;
                    }
                    depthReprojCBs_[j].Reset();
                    depthReprojHeaps_[j].Reset();
                }
                depthReprojPso_.Reset();
                depthReprojRoot_.Reset();
            };

            for (std::size_t i = 0; i < kWarpSlots; ++i) {
                D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
                heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
                heapDesc.NumDescriptors = 3; // 2 SRVs + 1 UAV
                heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
                hr = device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&depthReprojHeaps_[i]));
                if (FAILED(hr)) { cleanupSlots(); return hr; }

                D3D12_HEAP_PROPERTIES uploadHeap{};
                uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
                D3D12_RESOURCE_DESC cbDesc{};
                cbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                cbDesc.Width = kDepthReprojCBAlignedSize;
                cbDesc.Height = 1;
                cbDesc.DepthOrArraySize = 1;
                cbDesc.MipLevels = 1;
                cbDesc.SampleDesc.Count = 1;
                cbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                hr = device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &cbDesc,
                    D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&depthReprojCBs_[i]));
                if (FAILED(hr)) { cleanupSlots(); return hr; }
                D3D12_RANGE readRange{ 0, 0 };
                hr = depthReprojCBs_[i]->Map(0, &readRange, &depthReprojCBMapped_[i]);
                if (FAILED(hr)) { cleanupSlots(); return hr; }
            }
        }

        if (reprojDepthTex_ && reprojDepthWidth_ == width && reprojDepthHeight_ == height) {
            return S_OK;
        }
        reprojDepthTex_.Reset();
        reprojDepthWidth_ = 0;
        reprojDepthHeight_ = 0;
        const HRESULT hr = D3D12Helpers::CreateDefaultTexture2D(
            device, width, height, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, &reprojDepthTex_);
        if (FAILED(hr)) { return hr; }
        reprojDepthWidth_ = width;
        reprojDepthHeight_ = height;
        return S_OK;
    }

    ID3D12Resource* LatewarpPass::RecordReprojectedDepth(ID3D12Device* device, ID3D12GraphicsCommandList* list,
        std::size_t slot, const WarpInputs& inputs, ID3D12Resource* activeMask)
    {
        if (!inputs.reprojectDepthFromSource || !inputs.depth) { return inputs.depth; }
        const auto depthDesc = inputs.depth->GetDesc();
        const DXGI_FORMAT depthSrvFmt = DepthSRVFormat(depthDesc.Format);
        if (depthSrvFmt == DXGI_FORMAT_UNKNOWN) { return inputs.depth; }
        const UINT width = static_cast<UINT>(depthDesc.Width);
        const UINT height = depthDesc.Height;
        if (!width || !height) { return inputs.depth; }

        float mats[32]{};
        if (!BuildLatewarpMatrixBuffer(mats, inputs.renderedWorldToView, inputs.renderedViewToClip,
                inputs.depthSourceWorldToView, inputs.depthSourceViewToClip)) {
            return inputs.depth;
        }
        if (FAILED(EnsureDepthReprojResources(device, width, height))) {
            return inputs.depth;
        }

        ID3D12Resource* validMask = nullptr;
        if (activeMask) {
            const auto md = activeMask->GetDesc();
            if (md.Width == depthDesc.Width && md.Height == depthDesc.Height) {
                validMask = activeMask;
            }
        }

        DepthReprojCB cb{};
        std::memcpy(cb.genToSource, mats, sizeof(float) * 16);
        cb.width = width;
        cb.height = height;
        cb.hasMask = validMask ? 1u : 0u;
        cb.depthInverted = inputs.depthInverted ? 1u : 0u;
        std::memcpy(depthReprojCBMapped_[slot], &cb, sizeof(cb));

        const UINT stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        const auto cpuBase = depthReprojHeaps_[slot]->GetCPUDescriptorHandleForHeapStart();
        const auto gpuBase = depthReprojHeaps_[slot]->GetGPUDescriptorHandleForHeapStart();
        const auto cpuAt = [&](UINT idx) { return D3D12_CPU_DESCRIPTOR_HANDLE{ cpuBase.ptr + static_cast<SIZE_T>(idx) * stride }; };
        const auto gpuAt = [&](UINT idx) { return D3D12_GPU_DESCRIPTOR_HANDLE{ gpuBase.ptr + static_cast<UINT64>(idx) * stride }; };

        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Texture2D.MipLevels = 1;
        srv.Format = depthSrvFmt;
        device->CreateShaderResourceView(inputs.depth, &srv, cpuAt(0));
        srv.Format = DXGI_FORMAT_R8_UNORM;
        device->CreateShaderResourceView(validMask, &srv, cpuAt(1));

        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
        uav.Format = DXGI_FORMAT_R32_FLOAT;
        uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        device->CreateUnorderedAccessView(reprojDepthTex_.Get(), nullptr, &uav, cpuAt(2));

        BarrierBatch enter(list);
        enter.Add(inputs.depth, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        if (validMask) {
            enter.Add(validMask, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        enter.Add(reprojDepthTex_.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        enter.Flush();

        ID3D12DescriptorHeap* heaps[] = { depthReprojHeaps_[slot].Get() };
        list->SetDescriptorHeaps(1, heaps);
        list->SetComputeRootSignature(depthReprojRoot_.Get());
        list->SetPipelineState(depthReprojPso_.Get());
        list->SetComputeRootConstantBufferView(0, depthReprojCBs_[slot]->GetGPUVirtualAddress());
        list->SetComputeRootDescriptorTable(1, gpuAt(0));
        list->SetComputeRootDescriptorTable(2, gpuAt(2));
        list->Dispatch((width + 7u) / 8u, (height + 7u) / 8u, 1u);

        BarrierBatch exit(list);
        exit.Add(inputs.depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        if (validMask) {
            exit.Add(validMask, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        }
        exit.Add(reprojDepthTex_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
        exit.Flush();

        return reprojDepthTex_.Get();
    }

    HRESULT LatewarpPass::EnsureMatrixBuffers(ID3D12Device* device)
    {
        for (std::size_t i = 0; i < matrixBuffers_.size(); ++i) {
            if (matrixBuffers_[i] && matrixMapped_[i]) { continue; }
            D3D12_HEAP_PROPERTIES heap{};
            heap.Type = D3D12_HEAP_TYPE_UPLOAD;
            D3D12_RESOURCE_DESC desc{};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            desc.Width = 256; // 128-byte [M, invM] payload, 256-byte aligned.
            desc.Height = 1;
            desc.DepthOrArraySize = 1;
            desc.MipLevels = 1;
            desc.SampleDesc.Count = 1;
            desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            HRESULT hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&matrixBuffers_[i]));
            if (FAILED(hr)) { return hr; }
            D3D12_RANGE readRange{ 0, 0 };
            void* mapped = nullptr;
            hr = matrixBuffers_[i]->Map(0, &readRange, &mapped);
            if (FAILED(hr)) { matrixBuffers_[i].Reset(); return hr; }
            matrixMapped_[i] = static_cast<float*>(mapped);
            DirectX::XMFLOAT4X4 id{};
            DirectX::XMStoreFloat4x4(&id, DirectX::XMMatrixIdentity());
            std::memcpy(matrixMapped_[i], &id, sizeof(id));
            std::memcpy(matrixMapped_[i] + 16, &id, sizeof(id));
        }
        return S_OK;
    }

    HRESULT LatewarpPass::EnsureShaderPipeline(ID3D12Device* device)
    {
        if (shaderRoot_ && shaderPso_) { return S_OK; }

        ComPtr<ID3DBlob> csBlob;
        ComPtr<ID3DBlob> errBlob;
        HRESULT hr = ::D3DCompile(kBuiltinWarpShader, std::strlen(kBuiltinWarpShader),
            "TRP_Reflex2Warp.hlsl", nullptr, nullptr, "main", "cs_5_0",
            D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &csBlob, &errBlob);
        if (FAILED(hr)) {
            shaderStatus_ = errBlob
                ? std::format("shader compile failed: {}", static_cast<const char*>(errBlob->GetBufferPointer()))
                : std::format("shader compile failed (0x{:08X})", static_cast<std::uint32_t>(hr));
            return hr;
        }

        D3D12_DESCRIPTOR_RANGE srvRange{};
        srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srvRange.NumDescriptors = 9; // t0..t8
        srvRange.BaseShaderRegister = 0;

        D3D12_DESCRIPTOR_RANGE uavRange{};
        uavRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        uavRange.NumDescriptors = 1; // u0
        uavRange.BaseShaderRegister = 0;

        std::array<D3D12_ROOT_PARAMETER, 3> params{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        params[0].Descriptor.ShaderRegister = 0;
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable = { 1, &srvRange };
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[2].DescriptorTable = { 1, &uavRange };
        params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        D3D12_STATIC_SAMPLER_DESC sampler{};
        sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.MaxLOD = D3D12_FLOAT32_MAX;
        sampler.ShaderRegister = 0;
        sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        D3D12_ROOT_SIGNATURE_DESC rsDesc{};
        rsDesc.NumParameters = static_cast<UINT>(params.size());
        rsDesc.pParameters = params.data();
        rsDesc.NumStaticSamplers = 1;
        rsDesc.pStaticSamplers = &sampler;

        ComPtr<ID3DBlob> sigBlob;
        hr = ::D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &sigBlob, &errBlob);
        if (FAILED(hr)) {
            shaderStatus_ = std::format("root signature serialize failed (0x{:08X})", static_cast<std::uint32_t>(hr));
            return hr;
        }
        hr = device->CreateRootSignature(0, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(),
            IID_PPV_ARGS(&shaderRoot_));
        if (FAILED(hr)) {
            shaderStatus_ = std::format("CreateRootSignature failed (0x{:08X})", static_cast<std::uint32_t>(hr));
            return hr;
        }

        D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
        psoDesc.pRootSignature = shaderRoot_.Get();
        psoDesc.CS = { csBlob->GetBufferPointer(), csBlob->GetBufferSize() };
        hr = device->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&shaderPso_));
        if (FAILED(hr)) {
            shaderRoot_.Reset();
            shaderStatus_ = std::format("CreateComputePipelineState failed (0x{:08X})", static_cast<std::uint32_t>(hr));
            return hr;
        }

        auto cleanupShaderSlots = [&] {
            const D3D12_RANGE emptyRange{ 0, 0 };
            for (std::size_t j = 0; j < kWarpSlots; ++j) {
                if (shaderCBs_[j] && shaderCBMapped_[j]) {
                    shaderCBs_[j]->Unmap(0, &emptyRange);
                    shaderCBMapped_[j] = nullptr;
                }
                shaderCBs_[j].Reset();
                shaderHeaps_[j].Reset();
            }
            shaderPso_.Reset();
            shaderRoot_.Reset();
        };

        for (std::size_t i = 0; i < kWarpSlots; ++i) {
            D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
            heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            heapDesc.NumDescriptors = 10; // 9 SRVs + 1 UAV
            heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            hr = device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&shaderHeaps_[i]));
            if (FAILED(hr)) { cleanupShaderSlots(); return hr; }

            D3D12_HEAP_PROPERTIES uploadHeap{};
            uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
            D3D12_RESOURCE_DESC cbDesc{};
            cbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            cbDesc.Width = kBuiltinCBAlignedSize;
            cbDesc.Height = 1;
            cbDesc.DepthOrArraySize = 1;
            cbDesc.MipLevels = 1;
            cbDesc.SampleDesc.Count = 1;
            cbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            hr = device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &cbDesc,
                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&shaderCBs_[i]));
            if (FAILED(hr)) { cleanupShaderSlots(); return hr; }
            D3D12_RANGE readRange{ 0, 0 };
            hr = shaderCBs_[i]->Map(0, &readRange, &shaderCBMapped_[i]);
            if (FAILED(hr)) { cleanupShaderSlots(); return hr; }
        }

        shaderStatus_ = "ready";
        return S_OK;
    }

    bool LatewarpPass::PublicNgxInitialized() noexcept
    {
        return publicNgxInitialized.load(std::memory_order_acquire);
    }

    bool LatewarpPass::EnsureNvidiaInitialized([[maybe_unused]] ID3D12Device* device)
    {
#if defined(TRP_REFLEX2_NO_NGX)
        ngxStatus_ = "NGX disabled in this build";
        return false;
#else
        if (ngxTried_) { return ngxReady_; }
        ngxTried_ = true;
        if (runtimeProbe_.restartRequired) {
            ngxStatus_ = "Restart required";
            return false;
        }
        if (!runtimeProbe_.Available()) {
            ngxStatus_ = runtimeProbe_.rejectionReason.empty()
                ? "nvngx_latewarp.dll not found"
                : runtimeProbe_.rejectionReason;
            return false;
        }
        std::error_code ec;
        const auto logDir = ngxLogDir_.empty() ? runtimeProbe_.path.parent_path() : ngxLogDir_;
        std::filesystem::create_directories(logDir, ec);

        const auto featureDir = runtimeProbe_.path.parent_path().wstring();
        const wchar_t* paths[] = { featureDir.c_str() };
        NVSDK_NGX_FeatureCommonInfo common{};
        common.PathListInfo.Path = paths;
        common.PathListInfo.Length = 1;
        common.LoggingInfo.MinimumLoggingLevel = NVSDK_NGX_LOGGING_LEVEL_ON;

        // This path is used when we initialize NGX first. With DLSS-G, Streamline
        // has already supplied the search paths for this session.
        const auto initRes = NVSDK_NGX_D3D12_Init(
            kLatewarpAppId, logDir.c_str(), device, &common, NVSDK_NGX_Version_API);
        if (!NVSDK_NGX_SUCCEED(initRes)) {
            ngxStatus_ = std::format("NGX init failed (0x{:08X})", static_cast<std::uint32_t>(initRes));
            return false;
        }
        // A refused feature or a later pass reset does not undo NGX startup.
        publicNgxInitialized.store(true, std::memory_order_release);
        if (ngxParams_) { NVSDK_NGX_D3D12_DestroyParameters(ngxParams_); ngxParams_ = nullptr; }
        const auto paramRes = NVSDK_NGX_D3D12_AllocateParameters(&ngxParams_);
        if (!NVSDK_NGX_SUCCEED(paramRes) || !ngxParams_) {
            ngxParams_ = nullptr;
            ngxStatus_ = std::format("NGX AllocateParameters failed (0x{:08X})", static_cast<std::uint32_t>(paramRes));
            return false;
        }
        ngxReady_ = true;
        ngxStatus_ = "ready (" + runtimeProbe_.summary + ")";
        return true;
#endif
    }

    bool LatewarpPass::UpdateMatrixBufferForSlot(std::size_t slot,
        const DirectX::XMFLOAT4X4& targetWorldToView,
        const DirectX::XMFLOAT4X4& targetViewToClip,
        const DirectX::XMFLOAT4X4& renderedWorldToView,
        const DirectX::XMFLOAT4X4& renderedViewToClip) noexcept
    {
        if (slot >= matrixMapped_.size() || !matrixMapped_[slot]) { return false; }
        float mats[32]{};
        const bool ok = BuildLatewarpMatrixBuffer(mats, targetWorldToView, targetViewToClip,
            renderedWorldToView, renderedViewToClip);
        std::memcpy(matrixMapped_[slot], mats, sizeof(mats));
        return ok;
    }

    bool LatewarpPass::UpdateShaderMatricesForSlot(std::size_t slot,
        const DirectX::XMFLOAT4X4& targetWorldToView,
        const DirectX::XMFLOAT4X4& targetViewToClip,
        const DirectX::XMFLOAT4X4& renderedWorldToView,
        const DirectX::XMFLOAT4X4& renderedViewToClip,
        const sl::Constants* renderedCamera,
        const sl::Constants* nextDonorCamera,
        const sl::Constants* prevDonorCamera) noexcept
    {
        if (slot >= shaderCBMapped_.size() || !shaderCBMapped_[slot]) { return false; }
        float mats[32]{};
        if (!BuildLatewarpMatrixBuffer(mats, targetWorldToView, targetViewToClip,
                renderedWorldToView, renderedViewToClip)) {
            return false;
        }
        auto* dst = static_cast<float*>(shaderCBMapped_[slot]);
        std::memcpy(dst, mats, sizeof(float) * 16);

        if (renderedCamera && (nextDonorCamera || prevDonorCamera)) {
            CameraMatrices targetCam{};
            targetCam.worldToView = targetWorldToView;
            targetCam.viewToClip = targetViewToClip;
            targetCam.valid = true;
            if (nextDonorCamera) {
                float nextMat[16]{};
                if (BuildClipToDonorMatrix(*renderedCamera, targetCam, *nextDonorCamera, nextMat)) {
                    std::memcpy(dst + 16, nextMat, sizeof(nextMat));
                }
            }
            if (prevDonorCamera) {
                float prevMat[16]{};
                if (BuildClipToDonorMatrix(*renderedCamera, targetCam, *prevDonorCamera, prevMat)) {
                    std::memcpy(dst + 32, prevMat, sizeof(prevMat));
                }
            }
        }
        return true;
    }

    HRESULT LatewarpPass::RecordNvidia([[maybe_unused]] ID3D12Device* device,
        [[maybe_unused]] ID3D12GraphicsCommandList* list,
        [[maybe_unused]] std::size_t slot,
        [[maybe_unused]] const WarpInputs& inputs,
        [[maybe_unused]] ID3D12Resource* activeMask,
        std::string* outStatus)
    {
#if defined(TRP_REFLEX2_NO_NGX)
        if (outStatus) { *outStatus = "NGX disabled in this build"; }
        return E_NOTIMPL;
#else
        if (!EnsureNvidiaInitialized(device)) {
            if (outStatus) { *outStatus = ngxStatus_; }
            return E_FAIL;
        }
        const auto dstDesc = inputs.destination->GetDesc();
        const auto depthDesc = inputs.depth->GetDesc();
        const UINT width = static_cast<UINT>(dstDesc.Width);
        const UINT height = dstDesc.Height;
        const UINT depthW = static_cast<UINT>(depthDesc.Width);
        const UINT depthH = depthDesc.Height;

        HRESULT hr = EnsureOutputTarget(device, width, height, dstDesc.Format);
        if (FAILED(hr)) {
            ngxStatus_ = std::format("unsupported output format {} (0x{:08X})",
                static_cast<unsigned>(dstDesc.Format), static_cast<std::uint32_t>(hr));
            if (outStatus) { *outStatus = ngxStatus_; }
            return hr;
        }

        if (inputs.useMatrixBuffer) {
            hr = EnsureMatrixBuffers(device);
            if (FAILED(hr)) {
                ngxStatus_ = std::format("MatrixBuffer allocation failed (0x{:08X})", static_cast<std::uint32_t>(hr));
                if (outStatus) { *outStatus = ngxStatus_; }
                return hr;
            }
            UpdateMatrixBufferForSlot(slot, inputs.targetWorldToView, inputs.targetViewToClip,
                inputs.renderedWorldToView, inputs.renderedViewToClip);
        }

        if (!ngxFeature_ || ngxWidth_ != width || ngxHeight_ != height) {
            if (ngxFeature_) {
                NVSDK_NGX_D3D12_ReleaseFeature(ngxFeature_);
                ngxFeature_ = nullptr;
                ngxWidth_ = ngxHeight_ = 0;
            }
            ngxParams_->Set("Latewarp.Output.Width", width);
            ngxParams_->Set("Latewarp.Output.Height", height);
            const auto createRes = NVSDK_NGX_D3D12_CreateFeature(list, kLatewarpFeature, ngxParams_, &ngxFeature_);
            if (!NVSDK_NGX_SUCCEED(createRes) || !ngxFeature_) {
                ngxFeature_ = nullptr;
                ngxReady_ = false; // Do not retry a refused feature every frame.
                ngxStatus_ = std::format("NGX CreateFeature(15) failed (0x{:08X})", static_cast<std::uint32_t>(createRes));
                if (outStatus) { *outStatus = ngxStatus_; }
                return E_FAIL;
            }
            ngxWidth_ = width;
            ngxHeight_ = height;
        }

        // HUD-laid-on-last: always feed NVIDIA pure HUD-free world (Backbuffer=nullptr,
        // UIColorAlpha=nullptr), then apply edge feathering + crisp UI composite in one
        // post-warp compute pass (works identically across SDR/HDR10, native & post-FG).
        BarrierBatch enter(list);
        enter.Add(inputs.hudless, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        enter.Add(inputs.depth, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        if (activeMask) {
            enter.Add(activeMask, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        enter.Add(output_.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        enter.Flush();

        NgxEvalBinding binding{};
        binding.hudless = inputs.hudless;
        binding.backbuffer = nullptr;
        binding.depth = inputs.depth;
        binding.ui = nullptr;
        binding.noWarpMask = activeMask;
        binding.output = output_.Get();
        binding.matrixBuffer = inputs.useMatrixBuffer ? matrixBuffers_[slot].Get() : nullptr;
        binding.outputWidth = width;
        binding.outputHeight = height;
        binding.depthWidth = depthW;
        binding.depthHeight = depthH;
        if (activeMask) {
            const auto md = activeMask->GetDesc();
            binding.maskWidth = static_cast<UINT>(md.Width);
            binding.maskHeight = md.Height;
        }
        binding.depthInverted = inputs.depthInverted;
        binding.premultipliedUI = false;
        binding.frameId = ++ngxFrameId_;

        if (!inputs.useMatrixBuffer) {
            std::memcpy(ngxMatrices_[0], &inputs.targetWorldToView, sizeof(float) * 16);
            std::memcpy(ngxMatrices_[1], &inputs.targetViewToClip, sizeof(float) * 16);
            std::memcpy(ngxMatrices_[2], &inputs.renderedWorldToView, sizeof(float) * 16);
            std::memcpy(ngxMatrices_[3], &inputs.renderedViewToClip, sizeof(float) * 16);
            binding.targetWorldToView = ngxMatrices_[0];
            binding.targetViewToClip = ngxMatrices_[1];
            binding.renderedWorldToView = ngxMatrices_[2];
            binding.renderedViewToClip = ngxMatrices_[3];
        }

        PopulateNgxParameters(ngxParams_, binding);
        const auto evalRes = NVSDK_NGX_D3D12_EvaluateFeature(list, ngxFeature_, ngxParams_, nullptr);

        // Restore input states to COMMON; run finish pass (donor edge/hole fill + crisp UI) or copy.
        if (NVSDK_NGX_SUCCEED(evalRes)) {
            const bool wantEdgeBlend = inputs.edgeBlend;
            const bool wantDonorFill = inputs.fillEdgesAndHoles &&
                ((inputs.hasNextReal && inputs.nextRealColor && inputs.nextRealDepth) ||
                 (inputs.hasPrevReal && inputs.prevRealColor && inputs.prevRealDepth));
            const bool wantFinish = (inputs.ui != nullptr) || wantEdgeBlend || wantDonorFill || inputs.debugView;
            BarrierBatch toNext(list);
            toNext.Add(inputs.hudless, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
            toNext.Add(inputs.depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
            if (activeMask) {
                toNext.Add(activeMask, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
            }
            if (wantFinish) {
                toNext.Add(output_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
                toNext.Flush();
                // The NGX output contains no HUD. If composition fails, leave the
                // original destination intact and allow Auto to retry via TRP.
                const auto finish = RecordFinishNgx(device, list, slot, inputs, activeMask, output_.Get());
                if (finish != S_OK) {
                    ngxStatus_ = "Frame Warp could not composite the HUD";
                    if (outStatus) { *outStatus = ngxStatus_; }
                    return FAILED(finish) ? finish : E_FAIL;
                }
                ngxStatus_ = "Active (NVIDIA Reflex 2)";
                if (outStatus) { *outStatus = ngxStatus_; }
                return S_OK;
            }
            toNext.Add(output_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
            toNext.Add(inputs.destination, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
            toNext.Flush();
            list->CopyResource(inputs.destination, output_.Get());

            BarrierBatch exit(list);
            exit.Add(output_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
            exit.Add(inputs.destination, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
            exit.Flush();

            ngxStatus_ = "Active (NVIDIA Reflex 2)";
            if (outStatus) { *outStatus = ngxStatus_; }
            return S_OK;
        }

        // Restore states even on failure so the caller's command list stays coherent.
        BarrierBatch restore(list);
        restore.Add(inputs.hudless, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        restore.Add(inputs.depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        if (activeMask) {
            restore.Add(activeMask, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        }
        restore.Add(output_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
        restore.Flush();

        ngxStatus_ = std::format("NGX EvaluateFeature failed (0x{:08X})", static_cast<std::uint32_t>(evalRes));
        if (outStatus) { *outStatus = ngxStatus_; }
        return E_FAIL;
#endif
    }

    HRESULT LatewarpPass::RecordFinishNgx(ID3D12Device* device, ID3D12GraphicsCommandList* list,
        std::size_t slot, const WarpInputs& inputs, ID3D12Resource* activeMask, ID3D12Resource* warped)
    {
        if (!device || !list || slot >= kWarpSlots || !inputs.hudless || !inputs.depth ||
            !inputs.destination || !warped) {
            return E_INVALIDARG;
        }
        return RecordBuiltinShader(device, list, slot, inputs, activeMask, nullptr, warped);
    }

    HRESULT LatewarpPass::RecordBuiltinShader(ID3D12Device* device, ID3D12GraphicsCommandList* list, std::size_t slot,
        const WarpInputs& source, ID3D12Resource* activeMask, std::string* outStatus, ID3D12Resource* finishNgxSource)
    {
        const bool finishNgx = finishNgxSource != nullptr;
        WarpInputs inputs = source;
        if (finishNgx) {
            inputs.hudless = finishNgxSource; // t0 = warped pure HUD-free world
        }
        HRESULT hr = EnsureShaderPipeline(device);
        if (FAILED(hr)) {
            if (outStatus) { *outStatus = shaderStatus_; }
            return hr;
        }
        const auto dstDesc = inputs.destination->GetDesc();
        const auto hudDesc = inputs.hudless->GetDesc();
        const auto depthDesc = inputs.depth->GetDesc();
        const UINT width = static_cast<UINT>(dstDesc.Width);
        const UINT height = dstDesc.Height;

        const DXGI_FORMAT hudSrvFmt = TypedSRVFormat(hudDesc.Format);
        const DXGI_FORMAT depthSrvFmt = DepthSRVFormat(depthDesc.Format);
        if (hudSrvFmt == DXGI_FORMAT_UNKNOWN || depthSrvFmt == DXGI_FORMAT_UNKNOWN) {
            shaderStatus_ = std::format("unsupported guide format hud={} depth={}",
                static_cast<unsigned>(hudDesc.Format), static_cast<unsigned>(depthDesc.Format));
            if (outStatus) { *outStatus = shaderStatus_; }
            return DXGI_ERROR_UNSUPPORTED;
        }
        hr = EnsureOutputTarget(device, width, height, dstDesc.Format);
        if (FAILED(hr)) {
            shaderStatus_ = std::format("unsupported output format {} (0x{:08X})",
                static_cast<unsigned>(dstDesc.Format), static_cast<std::uint32_t>(hr));
            if (outStatus) { *outStatus = shaderStatus_; }
            return hr;
        }
        if (finishNgx && !finishOutput_) {
            hr = D3D12Helpers::CreateDefaultTexture2D(device, width, height, outputFormat_,
                D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, &finishOutput_);
            if (FAILED(hr)) { return hr; }
        }
        ID3D12Resource* targetOut = finishNgx ? finishOutput_.Get() : output_.Get();

        float mats[32]{};
        if (!BuildLatewarpMatrixBuffer(mats, inputs.targetWorldToView, inputs.targetViewToClip,
                inputs.renderedWorldToView, inputs.renderedViewToClip)) {
            if (outStatus) { *outStatus = "invalid camera matrix"; }
            return S_FALSE;
        }

        const bool validNextReal = inputs.hasNextReal && inputs.nextRealColor && inputs.nextRealDepth &&
            TypedSRVFormat(inputs.nextRealColor->GetDesc().Format) != DXGI_FORMAT_UNKNOWN &&
            DepthSRVFormat(inputs.nextRealDepth->GetDesc().Format) != DXGI_FORMAT_UNKNOWN;
        const bool validPrevReal = inputs.hasPrevReal && inputs.prevRealColor && inputs.prevRealDepth &&
            TypedSRVFormat(inputs.prevRealColor->GetDesc().Format) != DXGI_FORMAT_UNKNOWN &&
            DepthSRVFormat(inputs.prevRealDepth->GetDesc().Format) != DXGI_FORMAT_UNKNOWN;

        BuiltinWarpCB cb{};
        std::memcpy(cb.targetToRendered, mats, sizeof(float) * 16);
        if (validNextReal) { std::memcpy(cb.targetToNext, inputs.targetToNext, sizeof(float) * 16); }
        if (validPrevReal) { std::memcpy(cb.targetToPrev, inputs.targetToPrev, sizeof(float) * 16); }
        cb.outputWidth = width;
        cb.outputHeight = height;
        cb.depthWidth = static_cast<UINT>(depthDesc.Width);
        cb.depthHeight = depthDesc.Height;
        cb.hasUI = inputs.ui ? 1u : 0u;
        cb.premultipliedUI = inputs.premultipliedUI ? 1u : 0u;
        cb.hasNoWarpMask = activeMask ? 1u : 0u;
        cb.hasUIReference = inputs.uiReference ? 1u : 0u;
        cb.edgeBlend = inputs.edgeBlend ? 1u : 0u;
        cb.finishNgx = finishNgx ? 1u : 0u;
        cb.depthInverted = inputs.depthInverted ? 1u : 0u;
        cb.hasNextReal = validNextReal ? 1u : 0u;
        cb.hasPrevReal = validPrevReal ? 1u : 0u;
        cb.fillEdgesAndHoles = inputs.fillEdgesAndHoles ? 1u : 0u;
        cb.debugView = inputs.debugView ? 1u : 0u;
        cb.nextIsBgCache = (validNextReal && inputs.nextRealIsBgCache) ? 1u : 0u;
        std::memcpy(shaderCBMapped_[slot], &cb, sizeof(cb));

        const UINT stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        const auto cpuBase = shaderHeaps_[slot]->GetCPUDescriptorHandleForHeapStart();
        const auto gpuBase = shaderHeaps_[slot]->GetGPUDescriptorHandleForHeapStart();
        const auto cpuAt = [&](UINT idx) { return D3D12_CPU_DESCRIPTOR_HANDLE{ cpuBase.ptr + static_cast<SIZE_T>(idx) * stride }; };
        const auto gpuAt = [&](UINT idx) { return D3D12_GPU_DESCRIPTOR_HANDLE{ gpuBase.ptr + static_cast<UINT64>(idx) * stride }; };

        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Texture2D.MipLevels = 1;

        // t0: HudlessColor (or warped NGX output when finishNgx)
        srv.Format = hudSrvFmt;
        device->CreateShaderResourceView(inputs.hudless, &srv, cpuAt(0));

        // t1: Depth
        srv.Format = depthSrvFmt;
        device->CreateShaderResourceView(inputs.depth, &srv, cpuAt(1));

        // t2: UI (or null SRV)
        if (inputs.ui) {
            const DXGI_FORMAT uiFmt = TypedSRVFormat(inputs.ui->GetDesc().Format);
            srv.Format = uiFmt != DXGI_FORMAT_UNKNOWN ? uiFmt : hudSrvFmt;
            device->CreateShaderResourceView(inputs.ui, &srv, cpuAt(2));
        } else {
            srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            device->CreateShaderResourceView(nullptr, &srv, cpuAt(2));
        }

        // t3: NoWarpMask (or null SRV)
        srv.Format = DXGI_FORMAT_R8_UNORM;
        device->CreateShaderResourceView(activeMask, &srv, cpuAt(3));

        // t4: real HUD-less reference, independent of the warped/generated world at t0.
        srv.Format = inputs.uiReference ? TypedSRVFormat(inputs.uiReference->GetDesc().Format) : DXGI_FORMAT_R8G8B8A8_UNORM;
        device->CreateShaderResourceView(inputs.uiReference, &srv, cpuAt(4));

        // t5/t6: NextRealColor / NextRealDepth (or null SRVs)
        if (validNextReal) {
            srv.Format = TypedSRVFormat(inputs.nextRealColor->GetDesc().Format);
            device->CreateShaderResourceView(inputs.nextRealColor, &srv, cpuAt(5));
            srv.Format = DepthSRVFormat(inputs.nextRealDepth->GetDesc().Format);
            device->CreateShaderResourceView(inputs.nextRealDepth, &srv, cpuAt(6));
        } else {
            srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            device->CreateShaderResourceView(nullptr, &srv, cpuAt(5));
            srv.Format = DXGI_FORMAT_R32_FLOAT;
            device->CreateShaderResourceView(nullptr, &srv, cpuAt(6));
        }

        // t7/t8: PrevRealColor / PrevRealDepth (or null SRVs)
        if (validPrevReal) {
            srv.Format = TypedSRVFormat(inputs.prevRealColor->GetDesc().Format);
            device->CreateShaderResourceView(inputs.prevRealColor, &srv, cpuAt(7));
            srv.Format = DepthSRVFormat(inputs.prevRealDepth->GetDesc().Format);
            device->CreateShaderResourceView(inputs.prevRealDepth, &srv, cpuAt(8));
        } else {
            srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            device->CreateShaderResourceView(nullptr, &srv, cpuAt(7));
            srv.Format = DXGI_FORMAT_R32_FLOAT;
            device->CreateShaderResourceView(nullptr, &srv, cpuAt(8));
        }

        // u0: Output
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
        uav.Format = outputFormat_;
        uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        device->CreateUnorderedAccessView(targetOut, nullptr, &uav, cpuAt(9));

        // Deduplicate SRV resource transitions (e.g. nextRealDepth may alias inputs.depth on real frames).
        std::array<ID3D12Resource*, 9> srvResources{};
        std::size_t srvCount = 0;
        auto pushSrv = [&](ID3D12Resource* r) {
            if (!r) { return; }
            for (std::size_t i = 0; i < srvCount; ++i) {
                if (srvResources[i] == r) { return; }
            }
            if (srvCount < srvResources.size()) { srvResources[srvCount++] = r; }
        };
        pushSrv(inputs.hudless);
        pushSrv(inputs.uiReference);
        pushSrv(inputs.depth);
        pushSrv(inputs.ui);
        pushSrv(activeMask);
        if (validNextReal) {
            pushSrv(inputs.nextRealColor);
            pushSrv(inputs.nextRealDepth);
        }
        if (validPrevReal) {
            pushSrv(inputs.prevRealColor);
            pushSrv(inputs.prevRealDepth);
        }

        BarrierBatch enter(list);
        for (std::size_t i = 0; i < srvCount; ++i) {
            enter.Add(srvResources[i], D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        enter.Add(targetOut, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        enter.Flush();

        ID3D12DescriptorHeap* heaps[] = { shaderHeaps_[slot].Get() };
        list->SetDescriptorHeaps(1, heaps);
        list->SetComputeRootSignature(shaderRoot_.Get());
        list->SetPipelineState(shaderPso_.Get());
        list->SetComputeRootConstantBufferView(0, shaderCBs_[slot]->GetGPUVirtualAddress());
        list->SetComputeRootDescriptorTable(1, gpuAt(0));
        list->SetComputeRootDescriptorTable(2, gpuAt(9));
        list->Dispatch((width + 7u) / 8u, (height + 7u) / 8u, 1u);

        BarrierBatch toCopy(list);
        for (std::size_t i = 0; i < srvCount; ++i) {
            toCopy.Add(srvResources[i], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        }
        toCopy.Add(targetOut, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        toCopy.Add(inputs.destination, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        toCopy.Flush();

        list->CopyResource(inputs.destination, targetOut);

        BarrierBatch exit(list);
        exit.Add(targetOut, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        exit.Add(inputs.destination, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        exit.Flush();

        if (!finishNgx) {
            shaderStatus_ = "Active (TRP)";
            if (outStatus) { *outStatus = shaderStatus_; }
        }
        return S_OK;
    }

    HRESULT LatewarpPass::Record(ID3D12Device* device, ID3D12GraphicsCommandList* list, std::size_t slot,
        BackendMode requestedBackend, const WarpInputs& inputs,
        BackendMode* outUsedBackend, std::string* outStatus)
    {
        if (!device || !list || slot >= kWarpSlots ||
            !inputs.hudless || !inputs.depth || !inputs.destination) {
            if (outStatus) { *outStatus = "missing warp inputs"; }
            return S_FALSE;
        }

        if (inputs.uiReference && !CanCompareUI(inputs.ui, inputs.uiReference, inputs.destination)) {
            if (outStatus) { *outStatus = "Incompatible HUD reference"; }
            return DXGI_ERROR_UNSUPPORTED;
        }
        if (inputs.ui) {
            const auto ui = inputs.ui->GetDesc();
            const auto dst = inputs.destination->GetDesc();
            if (ui.Width != dst.Width || ui.Height != dst.Height || TypedSRVFormat(ui.Format) == DXGI_FORMAT_UNKNOWN) {
                if (outStatus) { *outStatus = "Incompatible HUD texture"; }
                return DXGI_ERROR_UNSUPPORTED;
            }
        }
        ID3D12Resource* activeMask = RecordDepthNoWarpMask(device, list, slot, inputs);
        RecordUpdateBgCache(device, list, slot, inputs, activeMask);
        WarpInputs effectiveInputs = inputs;
        if (bgCacheValid_ && effectiveInputs.fillEdgesAndHoles && inputs.hasBgSource) {
            CameraMatrices targetCam{};
            targetCam.worldToView = inputs.targetWorldToView;
            targetCam.viewToClip = inputs.targetViewToClip;
            targetCam.depthInverted = inputs.depthInverted;
            targetCam.valid = true;
            if (BuildClipToDonorMatrix(inputs.renderedCamera, targetCam, bgCacheCam_, effectiveInputs.targetToNext)) {
                effectiveInputs.nextRealColor = bgCacheColor_[bgCacheIdx_].Get();
                effectiveInputs.nextRealDepth = bgCacheDepth_[bgCacheIdx_].Get();
                effectiveInputs.hasNextReal = true;
                effectiveInputs.nextRealIsBgCache = true;
            }
        }
        effectiveInputs.depth = RecordReprojectedDepth(device, list, slot, inputs, activeMask);

        if (requestedBackend == BackendMode::NvidiaLatewarp) {
            const HRESULT hr = RecordNvidia(device, list, slot, effectiveInputs, activeMask, outStatus);
            if (outUsedBackend) { *outUsedBackend = BackendMode::NvidiaLatewarp; }
            return hr;
        }
        if (requestedBackend == BackendMode::BuiltinShader) {
            const HRESULT hr = RecordBuiltinShader(device, list, slot, effectiveInputs, activeMask, outStatus);
            if (outUsedBackend) { *outUsedBackend = BackendMode::BuiltinShader; }
            return hr;
        }

        // Auto: try NVIDIA nvngx_latewarp.dll when available; fall back seamlessly to Built-in shader.
        if (runtimeProbe_.CanInitialize() && (!ngxTried_ || ngxReady_)) {
            const HRESULT hr = RecordNvidia(device, list, slot, effectiveInputs, activeMask, outStatus);
            if (SUCCEEDED(hr)) {
                if (outUsedBackend) { *outUsedBackend = BackendMode::NvidiaLatewarp; }
                return hr;
            }
        }
        const HRESULT hr = RecordBuiltinShader(device, list, slot, effectiveInputs, activeMask, outStatus);
        if (outUsedBackend) { *outUsedBackend = BackendMode::BuiltinShader; }
        return hr;
    }

    void LatewarpPass::DiscardRecording() noexcept
    {
        maskCacheSeq_ = 0;
        maskCacheDepth_ = nullptr;
        bgCacheValid_ = false;
        bgCacheSeq_ = 0;
    }

    void LatewarpPass::ResetAfterRetirement()
    {
#if !defined(TRP_REFLEX2_NO_NGX)
        if (ngxFeature_) {
            NVSDK_NGX_D3D12_ReleaseFeature(ngxFeature_);
            ngxFeature_ = nullptr;
        }
        if (ngxParams_) {
            NVSDK_NGX_D3D12_DestroyParameters(ngxParams_);
            ngxParams_ = nullptr;
        }
        ngxWidth_ = 0;
        ngxHeight_ = 0;
        ngxReady_ = false;
        ngxTried_ = false;
#endif
        output_.Reset();
        finishOutput_.Reset();
        outputWidth_ = 0;
        outputHeight_ = 0;
        outputFormat_ = DXGI_FORMAT_UNKNOWN;

        const D3D12_RANGE emptyRange{ 0, 0 };
        for (std::size_t i = 0; i < maskCBs_.size(); ++i) {
            if (maskCBs_[i] && maskCBMapped_[i]) {
                maskCBs_[i]->Unmap(0, &emptyRange);
                maskCBMapped_[i] = nullptr;
            }
            maskCBs_[i].Reset();
            maskHeaps_[i].Reset();
        }
        maskTex_.Reset();
        maskWidth_ = 0;
        maskHeight_ = 0;
        maskCacheSeq_ = 0;
        maskCacheGroup_ = 0;
        maskCacheMargin_ = -1;
        maskCacheThreshold_ = -1.0f;
        maskCacheUsedObjects_ = false;
        maskCacheDepth_ = nullptr;
        maskPso_.Reset();
        maskRoot_.Reset();

        for (std::size_t i = 0; i < depthReprojCBs_.size(); ++i) {
            if (depthReprojCBs_[i] && depthReprojCBMapped_[i]) {
                depthReprojCBs_[i]->Unmap(0, &emptyRange);
                depthReprojCBMapped_[i] = nullptr;
            }
            depthReprojCBs_[i].Reset();
            depthReprojHeaps_[i].Reset();
        }
        reprojDepthTex_.Reset();
        reprojDepthWidth_ = 0;
        reprojDepthHeight_ = 0;
        depthReprojPso_.Reset();
        depthReprojRoot_.Reset();

        for (std::size_t i = 0; i < bgCacheCBs_.size(); ++i) {
            if (bgCacheCBs_[i] && bgCacheCBMapped_[i]) {
                bgCacheCBs_[i]->Unmap(0, &emptyRange);
                bgCacheCBMapped_[i] = nullptr;
            }
            bgCacheCBs_[i].Reset();
            bgCacheHeaps_[i].Reset();
        }
        for (std::size_t i = 0; i < 2; ++i) {
            bgCacheColor_[i].Reset();
            bgCacheDepth_[i].Reset();
        }
        bgCacheWidth_ = bgCacheHeight_ = 0;
        bgCacheFormat_ = DXGI_FORMAT_UNKNOWN;
        bgCacheIdx_ = 0;
        bgCacheValid_ = false;
        bgCacheSeq_ = 0;
        bgCacheCam_ = {};
        bgCachePso_.Reset();
        bgCacheRoot_.Reset();

        for (std::size_t i = 0; i < matrixBuffers_.size(); ++i) {
            if (matrixBuffers_[i] && matrixMapped_[i]) {
                matrixBuffers_[i]->Unmap(0, &emptyRange);
                matrixMapped_[i] = nullptr;
            }
            matrixBuffers_[i].Reset();
        }
        for (std::size_t i = 0; i < shaderCBs_.size(); ++i) {
            if (shaderCBs_[i] && shaderCBMapped_[i]) {
                shaderCBs_[i]->Unmap(0, &emptyRange);
                shaderCBMapped_[i] = nullptr;
            }
            shaderCBs_[i].Reset();
            shaderHeaps_[i].Reset();
        }
        shaderPso_.Reset();
        shaderRoot_.Reset();
    }
}
