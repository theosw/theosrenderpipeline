#include "Reflex2LatewarpPass.h"
#include "D3D12Helpers.h"

#include <d3dcompiler.h>
#if !defined(TRP_REFLEX2_NO_NGX)
#include <nvsdk_ngx.h>
#endif

#include <algorithm>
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
            std::uint32_t band{};
            std::uint32_t targetGroup{};
            std::uint32_t padding{};
        };
        constexpr UINT kMaskCBAlignedSize = (sizeof(DepthMaskCB) + 255u) & ~255u;

        // Converts either exact packed object classification (1 = 1P hands/weapons,
        // 2 = 3P player character) or raw hardware depth to an R8_UNORM NoWarpMask.
        constexpr char kDepthMaskShader[] = R"(
cbuffer MaskConstants : register(b0)
{
    uint Width;
    uint Height;
    uint DepthInverted;
    float DepthThreshold;
    uint UseObjects;
    uint Band;
    uint TargetGroup;
};

Texture2D<float> DepthTex : register(t0);
Texture2D<float> ObjectsTex : register(t1);
RWTexture2D<float> MaskOut : register(u0);

bool IsTargetObject(int2 p)
{
    const uint packed = asuint(ObjectsTex.Load(int3(p, 0)));
    const float z = asfloat(packed & ~7u);
    const float d = DepthTex.Load(int3(p, 0));
    return (packed & 7u) == TargetGroup && isfinite(z) && isfinite(d) &&
        abs(z - d) <= max(0.00000024, abs(d) * 0.000002);
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= Width || id.y >= Height) return;
    if (UseObjects != 0) {
        const int2 p = int2(id.xy);
        bool fixedPixel = IsTargetObject(p);
        if (!fixedPixel && Band != 0) {
            const int2 maxC = int2(int(Width) - 1, int(Height) - 1);
            fixedPixel =
                IsTargetObject(clamp(p + int2(1, 0), int2(0, 0), maxC)) ||
                IsTargetObject(clamp(p - int2(1, 0), int2(0, 0), maxC)) ||
                IsTargetObject(clamp(p + int2(0, 1), int2(0, 0), maxC)) ||
                IsTargetObject(clamp(p - int2(0, 1), int2(0, 0), maxC));
            if (!fixedPixel && Band >= 2) {
                fixedPixel =
                    IsTargetObject(clamp(p + int2(2, 0), int2(0, 0), maxC)) ||
                    IsTargetObject(clamp(p - int2(2, 0), int2(0, 0), maxC)) ||
                    IsTargetObject(clamp(p + int2(0, 2), int2(0, 0), maxC)) ||
                    IsTargetObject(clamp(p - int2(0, 2), int2(0, 0), maxC)) ||
                    IsTargetObject(clamp(p + int2(1, 1), int2(0, 0), maxC)) ||
                    IsTargetObject(clamp(p - int2(1, 1), int2(0, 0), maxC)) ||
                    IsTargetObject(clamp(p + int2(1, -1), int2(0, 0), maxC)) ||
                    IsTargetObject(clamp(p - int2(1, -1), int2(0, 0), maxC));
            }
        }
        MaskOut[id.xy] = fixedPixel ? 1.0 : 0.0;
        return;
    }
    const float d = DepthTex.Load(int3(id.xy, 0));
    const bool isNear = (DepthInverted != 0) ? (d > DepthThreshold) : (d < DepthThreshold);
    MaskOut[id.xy] = isNear ? 1.0 : 0.0;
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
            std::uint32_t outputWidth{};
            std::uint32_t outputHeight{};
            std::uint32_t depthWidth{};
            std::uint32_t depthHeight{};
            std::uint32_t hasUI{};
            std::uint32_t premultipliedUI{};
            std::uint32_t hasNoWarpMask{};
            std::uint32_t hasBackbuffer{};
            std::uint32_t edgeBlend{};
            std::uint32_t finishNgx{};
            std::uint32_t depthInverted{};
            std::uint32_t padding{};
        };
        constexpr UINT kBuiltinCBAlignedSize = (sizeof(BuiltinWarpCB) + 255u) & ~255u;

        // Depth-aware camera reprojection compute shader + post-NGX finish pass
        // (directional motion-edge blur matching chasmlol's SMEAR_SOURCE + crisp HUD-last composite).
        constexpr char kBuiltinWarpShader[] = R"(
cbuffer WarpConstants : register(b0)
{
    row_major float4x4 TargetToRendered;
    uint OutputWidth;
    uint OutputHeight;
    uint DepthWidth;
    uint DepthHeight;
    uint HasUI;
    uint PremultipliedUI;
    uint HasNoWarpMask;
    uint HasBackbuffer;
    uint EdgeBlend;
    uint FinishNgx;
    uint DepthInverted;
};

Texture2D<float4> HudlessTex : register(t0);
Texture2D<float> DepthTex : register(t1);
Texture2D<float4> UITex : register(t2);
Texture2D<float> NoWarpMaskTex : register(t3);
Texture2D<float4> BackbufferTex : register(t4);
RWTexture2D<float4> OutputTex : register(u0);
SamplerState LinearClamp : register(s0);

// Directional motion-edge blur along the warp shift direction (only on newly uncovered
// screen borders; never blends the unwarped frame on top, eliminating border double-vision).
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

    const float2 uv = (float2(id.xy) + 0.5) / float2(OutputWidth, OutputHeight);
    const int2 depthCoord = clamp(
        int2(uv * float2(DepthWidth, DepthHeight)),
        int2(0, 0),
        int2(int(DepthWidth) - 1, int(DepthHeight) - 1));

    if (FinishNgx != 0) {
        // HudlessTex holds NVIDIA's warped pure HUD-free world; optional directional blur
        // softens uncovered border edges, then crisp UITex is composited last.
        float4 color = HudlessTex.Load(int3(id.xy, 0));
        if (EdgeBlend != 0) {
            color = BlurUncoveredEdge(uv, color);
        }
        if (HasUI != 0) {
            const float4 ui = UITex.Load(int3(id.xy, 0));
            const float a = saturate(ui.a);
            if (PremultipliedUI != 0) {
                color.rgb = color.rgb * (1.0 - a) + ui.rgb;
            } else {
                color.rgb = lerp(color.rgb, ui.rgb, a);
            }
            color.a = 1.0;
        }
        OutputTex[id.xy] = color;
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
        const float2 ndc = float2(uv.x * 2.0 - 1.0, (1.0 - uv.y) * 2.0 - 1.0);
        const float4 renderedClip = mul(float4(ndc.x, ndc.y, depth, 1.0), TargetToRendered);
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
                    }
                }
                if (!srcMasked) {
                    worldColor = HudlessTex.SampleLevel(LinearClamp, srcUV, 0);
                }
            }
        }
    }

    if (HasUI != 0) {
        const float4 ui = UITex.Load(int3(id.xy, 0));
        const float a = saturate(ui.a);
        if (PremultipliedUI != 0) {
            worldColor.rgb = worldColor.rgb * (1.0 - a) + ui.rgb;
        } else {
            worldColor.rgb = lerp(worldColor.rgb, ui.rgb, a);
        }
        worldColor.a = 1.0;
    }

    OutputTex[id.xy] = worldColor;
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
        float threshold = 0.0f;
        if (!useObjects && !ComputeDepthThreshold(inputs, threshold)) { return nullptr; }
        if (FAILED(EnsureMaskResources(device, width, height))) { return nullptr; }

        DepthMaskCB cb{};
        cb.width = width;
        cb.height = height;
        cb.depthInverted = inputs.depthInverted ? 1u : 0u;
        cb.depthThreshold = threshold;
        cb.useObjects = useObjects ? 1u : 0u;
        cb.targetGroup = inputs.objectMaskGroup ? inputs.objectMaskGroup : 1u;
        cb.band = useObjects ? (cb.targetGroup == 2u ? 2u : 1u) : 0u;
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

        return maskTex_.Get();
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
        srvRange.NumDescriptors = 5; // t0..t4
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
            heapDesc.NumDescriptors = 6; // 5 SRVs + 1 UAV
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

    bool LatewarpPass::EnsureNvidiaInitialized([[maybe_unused]] ID3D12Device* device)
    {
#if defined(TRP_REFLEX2_NO_NGX)
        ngxStatus_ = "NGX disabled in this build";
        return false;
#else
        if (ngxTried_) { return ngxReady_; }
        ngxTried_ = true;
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

        // Streamline may already have initialized NGX on this D3D12 device; this registers
        // Latewarp's search directory without ever tearing down shared NGX core on exit.
        const auto initRes = NVSDK_NGX_D3D12_Init(
            kLatewarpAppId, logDir.c_str(), device, &common, NVSDK_NGX_Version_API);
        if (!NVSDK_NGX_SUCCEED(initRes)) {
            ngxStatus_ = std::format("NGX init failed (0x{:08X})", static_cast<std::uint32_t>(initRes));
            return false;
        }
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

        // Restore input states to COMMON; run finish pass (edge blend + crisp UI) or copy.
        if (NVSDK_NGX_SUCCEED(evalRes)) {
            const bool wantEdgeBlend = inputs.edgeBlend && !inputs.useMatrixBuffer;
            const bool wantFinish = (inputs.ui != nullptr) || wantEdgeBlend;
            BarrierBatch toNext(list);
            toNext.Add(inputs.hudless, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
            toNext.Add(inputs.depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
            if (activeMask) {
                toNext.Add(activeMask, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
            }
            if (wantFinish) {
                toNext.Add(output_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
                toNext.Flush();
                if (RecordFinishNgx(device, list, slot, inputs, output_.Get()) == S_OK) {
                    ngxStatus_ = "active (" + runtimeProbe_.summary + ")";
                    if (outStatus) { *outStatus = ngxStatus_; }
                    return S_OK;
                }
                // Fall back to direct copy if finish shader allocation ever fails.
                BarrierBatch fallbackCopy(list);
                fallbackCopy.Add(output_.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
                fallbackCopy.Add(inputs.destination, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
                fallbackCopy.Flush();
            } else {
                toNext.Add(output_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
                toNext.Add(inputs.destination, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
                toNext.Flush();
            }

            list->CopyResource(inputs.destination, output_.Get());

            BarrierBatch exit(list);
            exit.Add(output_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
            exit.Add(inputs.destination, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
            exit.Flush();

            ngxStatus_ = "active (" + runtimeProbe_.summary + ")";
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
        std::size_t slot, const WarpInputs& inputs, ID3D12Resource* warped)
    {
        if (!device || !list || slot >= kWarpSlots || !inputs.hudless || !inputs.depth ||
            !inputs.destination || !warped) {
            return E_INVALIDARG;
        }
        return RecordBuiltinShader(device, list, slot, inputs, nullptr, nullptr, warped);
    }

    HRESULT LatewarpPass::RecordBuiltinShader(ID3D12Device* device, ID3D12GraphicsCommandList* list, std::size_t slot,
        const WarpInputs& source, ID3D12Resource* activeMask, std::string* outStatus, ID3D12Resource* finishNgxSource)
    {
        const bool finishNgx = finishNgxSource != nullptr;
        WarpInputs inputs = source;
        if (finishNgx) {
            inputs.hudless = finishNgxSource; // t0 = warped pure HUD-free world
            inputs.backbuffer = source.hudless; // t4 = unwarped pure HUD-free world (for edgeBlend)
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

        BuiltinWarpCB cb{};
        std::memcpy(cb.targetToRendered, mats, sizeof(float) * 16);
        cb.outputWidth = width;
        cb.outputHeight = height;
        cb.depthWidth = static_cast<UINT>(depthDesc.Width);
        cb.depthHeight = depthDesc.Height;
        cb.hasUI = inputs.ui ? 1u : 0u;
        cb.premultipliedUI = inputs.premultipliedUI ? 1u : 0u;
        cb.hasNoWarpMask = activeMask ? 1u : 0u;
        cb.hasBackbuffer = inputs.backbuffer ? 1u : 0u;
        cb.edgeBlend = (inputs.edgeBlend && !(finishNgx && source.useMatrixBuffer)) ? 1u : 0u;
        cb.finishNgx = finishNgx ? 1u : 0u;
        cb.depthInverted = inputs.depthInverted ? 1u : 0u;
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

        // t0: HudlessColor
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

        // t4: Backbuffer (or null SRV)
        if (inputs.backbuffer) {
            const DXGI_FORMAT bbFmt = TypedSRVFormat(inputs.backbuffer->GetDesc().Format);
            srv.Format = bbFmt != DXGI_FORMAT_UNKNOWN ? bbFmt : hudSrvFmt;
            device->CreateShaderResourceView(inputs.backbuffer, &srv, cpuAt(4));
        } else {
            srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            device->CreateShaderResourceView(nullptr, &srv, cpuAt(4));
        }

        // u0: Output
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
        uav.Format = outputFormat_;
        uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        device->CreateUnorderedAccessView(targetOut, nullptr, &uav, cpuAt(5));

        BarrierBatch enter(list);
        enter.Add(inputs.hudless, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        if (inputs.backbuffer && inputs.backbuffer != inputs.hudless) {
            enter.Add(inputs.backbuffer, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        enter.Add(inputs.depth, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        if (inputs.ui) {
            enter.Add(inputs.ui, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        if (activeMask) {
            enter.Add(activeMask, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        enter.Add(targetOut, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        enter.Flush();

        ID3D12DescriptorHeap* heaps[] = { shaderHeaps_[slot].Get() };
        list->SetDescriptorHeaps(1, heaps);
        list->SetComputeRootSignature(shaderRoot_.Get());
        list->SetPipelineState(shaderPso_.Get());
        list->SetComputeRootConstantBufferView(0, shaderCBs_[slot]->GetGPUVirtualAddress());
        list->SetComputeRootDescriptorTable(1, gpuAt(0));
        list->SetComputeRootDescriptorTable(2, gpuAt(5));
        list->Dispatch((width + 7u) / 8u, (height + 7u) / 8u, 1u);

        BarrierBatch toCopy(list);
        toCopy.Add(inputs.hudless, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        if (inputs.backbuffer && inputs.backbuffer != inputs.hudless) {
            toCopy.Add(inputs.backbuffer, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        }
        toCopy.Add(inputs.depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        if (inputs.ui) {
            toCopy.Add(inputs.ui, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        }
        if (activeMask) {
            toCopy.Add(activeMask, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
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
            shaderStatus_ = "active (Built-in D3D12 shader)";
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

        ID3D12Resource* activeMask = RecordDepthNoWarpMask(device, list, slot, inputs);
        WarpInputs effectiveInputs = inputs;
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
        if (runtimeProbe_.Available() && (!ngxTried_ || ngxReady_)) {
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
