#include "FrameGen/FloatingMarkerReprojector.h"
#include "FrameGen/WorldAttachedUIPolicy.h"
#include "FrameGen/NativeUIComposition.h"
#include "FrameGen/WorldUIComposePass.h"

#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

using Microsoft::WRL::ComPtr;
using namespace TheosRenderPipeline;

namespace
{
    int g_failures = 0;

    void Check(bool condition, const char* message)
    {
        if (!condition) {
            std::fprintf(stderr, "FAIL: %s\n", message);
            ++g_failures;
        }
    }

    bool NearByte(std::uint8_t actual, std::uint8_t expected, int tolerance = 1)
    {
        return std::abs(static_cast<int>(actual) - static_cast<int>(expected)) <= tolerance;
    }

    std::array<std::uint8_t, 4> ComposeOver(std::array<std::uint8_t, 4> dst, std::array<std::uint8_t, 4> src)
    {
        const float a = src[3] / 255.0f;
        std::array<std::uint8_t, 4> out{};
        for (int c = 0; c < 3; ++c) {
            const float v = std::clamp(src[c] / 255.0f + (dst[c] / 255.0f) * (1.0f - a), 0.0f, 1.0f);
            out[c] = static_cast<std::uint8_t>(std::lround(v * 255.0f));
        }
        out[3] = std::max(src[3], dst[3]);
        return out;
    }

    void TestPolicyClassification()
    {
        using namespace WorldAttachedUI;

        Settings s{};
        Check(!s.enabled, "world-attached UI defaults off");
        Check(s.syncHudMarkersEveryFrame, "per-frame HUD marker sync defaults on");
        s.enabled = false;
        Check(ClassifyMenu("BTPS Menu", s) == MenuRoute::None, "disabled policy routes nothing");
        Check(ClassifyMenu("HUD Menu", s) == MenuRoute::None, "disabled policy does not split HUD Menu");

        s.enabled = true;
        Check(ClassifyMenu("HUD Menu", s) == MenuRoute::SplitHudMarkers, "HUD Menu routes to clip split");
        Check(ClassifyMenu("BTPS Menu", s) == MenuRoute::WholeMenu, "BTPS Menu routes whole-menu");
        Check(ClassifyMenu("BTPS Ovelay Menu", s) == MenuRoute::WholeMenu, "BTPS Ovelay Menu (mod spelling) routes whole-menu");
        Check(ClassifyMenu("BTPS Overlay Menu", s) == MenuRoute::WholeMenu, "BTPS Overlay Menu routes whole-menu");
        Check(ClassifyMenu("Floating Damage V2", s) == MenuRoute::WholeMenu, "Floating Damage V2 routes whole-menu");
        Check(ClassifyMenu("InventoryMenu", s) == MenuRoute::None, "protected system menu never routes");
        Check(ClassifyMenu("Main Menu", s) == MenuRoute::None, "Main Menu never routes");

        s.hudMarkers = false;
        Check(ClassifyMenu("HUD Menu", s) == MenuRoute::SplitHudMarkers, "HUD Menu still splits for BTPS moreHUD companion when BTPS is enabled");
        s.btps = false;
        Check(ClassifyMenu("HUD Menu", s) == MenuRoute::None, "disabling HUD markers and BTPS disables HUD split");
        Check(ClassifyMenu("BTPS Menu", s) == MenuRoute::None, "BTPS toggle disables BTPS routing");
        s.floatingDamage = false;
        Check(ClassifyMenu("Floating Damage V2", s) == MenuRoute::None, "Floating Damage toggle disables routing");

        // World-attached HUD clip name matching (vanilla + Status Indicator Framework + BTPS/moreHUD).
        Check(IsWorldAttachedHudClipName("FloatingQuestMarkerInstance"), "vanilla FloatingQuestMarkerInstance matches");
        Check(IsWorldAttachedHudClipName("FloatingQuestMarkers"), "FloatingQuestMarkers matches");
        Check(IsWorldAttachedHudClipName("sif_12345_0"), "SIF icon clip matches");
        Check(IsWorldAttachedHudClipName("SIF_FF001234_1"), "SIF icon clip matches case-insensitively");
        Check(IsBtpsCompanionHudClipName("AHZWidgetContainer"), "moreHUD AHZWidgetContainer matches BTPS companion");
        Check(!IsBtpsCompanionHudClipName("CompassShoutMeterHolder"), "compass does not match BTPS companion");
        Check(!IsWorldAttachedHudClipName("CompassShoutMeterHolder"), "compass does not match world clip");
        Check(!IsWorldAttachedHudClipName("CrosshairInstance"), "crosshair does not match world clip");
        Check(!IsWorldAttachedHudClipName("Health"), "health bar does not match world clip");

        // Controller extra-menu management and protection.
        auto& ctrl = Controller::Get();
        ctrl.ResetTelemetry();
        ctrl.SetEnabled(true);
        ctrl.SetExtraMenuEnabled("CustomMarkerMenu", true);
        ctrl.SetExtraMenuEnabled("InventoryMenu", true); // must be rejected
        const auto ctrlSettings = ctrl.GetSettings();
        Check(ClassifyMenu("CustomMarkerMenu", ctrlSettings) == MenuRoute::WholeMenu, "extra menu routes whole-menu");
        Check(ClassifyMenu("InventoryMenu", ctrlSettings) == MenuRoute::None, "protected menu cannot be added to extraMenus");
        ctrl.SetExtraMenuEnabled("CustomMarkerMenu", false);
        Check(!ctrl.IsExtraMenuEnabled("CustomMarkerMenu"), "extra menu can be removed");
        ctrl.SetEnabled(false);
    }

    void TestD3D11NativeUICompositionWithWorldUI()
    {
        ComPtr<ID3D11Device> device;
        ComPtr<ID3D11DeviceContext> context;
        const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
        const HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0,
            &level, 1, D3D11_SDK_VERSION, &device, nullptr, &context);
        Check(SUCCEEDED(hr) && device && context, "D3D11 WARP device created");
        if (FAILED(hr)) { return; }

        constexpr UINT kWidth = 4;
        constexpr UINT kHeight = 2;
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = kWidth;
        desc.Height = kHeight;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;

        const std::array<std::uint8_t, 4> scenePx{ 40, 80, 120, 255 };
        const std::array<std::uint8_t, 4> worldUIPx{ 100, 50, 0, 128 };
        const std::array<std::uint8_t, 4> staticUIPx{ 0, 0, 128, 128 };
        const std::array<std::uint8_t, 4> clearPx{ 0, 0, 0, 0 };

        std::vector<std::array<std::uint8_t, 4>> sceneData(kWidth * kHeight, scenePx);
        D3D11_SUBRESOURCE_DATA initScene{ sceneData.data(), kWidth * 4, 0 };

        ComPtr<ID3D11Texture2D> scene, presentation;
        Check(SUCCEEDED(device->CreateTexture2D(&desc, &initScene, &scene)), "create D3D11 scene");
        Check(SUCCEEDED(device->CreateTexture2D(&desc, &initScene, &presentation)), "create D3D11 presentation");

        NativeUIComposition comp;
        Check(comp.Initialize(device.Get(), context.Get(), scene.Get(), desc, true), "NativeUIComposition initialized dedicated");
        Check(comp.WorldUIAvailable(), "WorldUI texture allocated in dedicated mode");

        // Populate worldUI (every pixel has worldUIPx) and static UI (pixel 0 has staticUIPx, pixel 1 transparent).
        std::vector<std::array<std::uint8_t, 4>> worldData(kWidth * kHeight, worldUIPx);
        std::vector<std::array<std::uint8_t, 4>> staticData(kWidth * kHeight, clearPx);
        staticData[0] = staticUIPx;
        context->UpdateSubresource(comp.WorldUITexture(), 0, nullptr, worldData.data(), kWidth * 4, 0);
        context->UpdateSubresource(comp.RenderTexture(), 0, nullptr, staticData.data(), kWidth * 4, 0);

        Check(comp.ComposeWithWorldUI(context.Get(), presentation.Get(), true), "ComposeWithWorldUI succeeded");

        D3D11_TEXTURE2D_DESC stagingDesc = desc;
        stagingDesc.Usage = D3D11_USAGE_STAGING;
        stagingDesc.BindFlags = 0;
        stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> readbackPres, readbackTagged;
        Check(SUCCEEDED(device->CreateTexture2D(&stagingDesc, nullptr, &readbackPres)), "create presentation staging");
        Check(SUCCEEDED(device->CreateTexture2D(&stagingDesc, nullptr, &readbackTagged)), "create tagged UI staging");

        context->CopyResource(readbackPres.Get(), presentation.Get());
        context->CopyResource(readbackTagged.Get(), comp.TaggedTexture());

        D3D11_MAPPED_SUBRESOURCE mappedPres{}, mappedTagged{};
        Check(SUCCEEDED(context->Map(readbackPres.Get(), 0, D3D11_MAP_READ, 0, &mappedPres)), "map presentation");
        Check(SUCCEEDED(context->Map(readbackTagged.Get(), 0, D3D11_MAP_READ, 0, &mappedTagged)), "map tagged UI");

        const auto* presRow = static_cast<const std::uint8_t*>(mappedPres.pData);
        const auto* taggedRow = static_cast<const std::uint8_t*>(mappedTagged.pData);

        const auto expectedWorldOverScene = ComposeOver(scenePx, worldUIPx);
        const auto expectedFullOverlap = ComposeOver(expectedWorldOverScene, staticUIPx);

        // Pixel 0: static UI over (worldUI over scene); TaggedTexture contains ONLY staticUIPx.
        for (int c = 0; c < 4; ++c) {
            Check(NearByte(presRow[c], expectedFullOverlap[c]), "D3D11 pixel 0 = staticUI over (worldUI over scene)");
            Check(NearByte(taggedRow[c], staticUIPx[c]), "D3D11 tagged UI pixel 0 = staticUI only");
        }
        // Pixel 1: worldUI over scene; TaggedTexture MUST remain transparent (no worldUI leakage).
        for (int c = 0; c < 4; ++c) {
            Check(NearByte(presRow[4 + c], expectedWorldOverScene[c]), "D3D11 pixel 1 = worldUI over scene");
            Check(taggedRow[4 + c] == 0, "D3D11 tagged UI pixel 1 has zero worldUI leakage");
        }
        context->Unmap(readbackPres.Get(), 0);
        context->Unmap(readbackTagged.Get(), 0);

        // Verify worldUIDrawn == false skips worldUI even if texture is non-empty.
        context->UpdateSubresource(presentation.Get(), 0, nullptr, sceneData.data(), kWidth * 4, 0);
        Check(comp.ComposeWithWorldUI(context.Get(), presentation.Get(), false), "ComposeWithWorldUI(false) succeeded");
        context->CopyResource(readbackPres.Get(), presentation.Get());
        Check(SUCCEEDED(context->Map(readbackPres.Get(), 0, D3D11_MAP_READ, 0, &mappedPres)), "map presentation (no worldUI)");
        presRow = static_cast<const std::uint8_t*>(mappedPres.pData);
        for (int c = 0; c < 4; ++c) {
            Check(NearByte(presRow[4 + c], scenePx[c]), "D3D11 pixel 1 untouched when worldUIDrawn is false");
        }
        context->Unmap(readbackPres.Get(), 0);

        comp.ResetAfterRetirement();
        Check(!comp.WorldUIAvailable(), "ResetAfterRetirement clears WorldUI");
    }

    void TestD3D12WorldUIComposePass()
    {
        ComPtr<IDXGIFactory4> factory;
        Check(SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))), "create DXGI factory");
        if (!factory) { return; }
        ComPtr<IDXGIAdapter> warp;
        Check(SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))), "enum WARP adapter");
        ComPtr<ID3D12Device> device;
        Check(SUCCEEDED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))), "create D3D12 WARP device");
        if (!device) { return; }

        D3D12_COMMAND_QUEUE_DESC qdesc{};
        qdesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        ComPtr<ID3D12CommandQueue> queue;
        ComPtr<ID3D12CommandAllocator> alloc;
        ComPtr<ID3D12GraphicsCommandList> list;
        ComPtr<ID3D12Fence> fence;
        Check(SUCCEEDED(device->CreateCommandQueue(&qdesc, IID_PPV_ARGS(&queue))), "create queue");
        Check(SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))), "create alloc");
        Check(SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&list))), "create list");
        Check(SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))), "create fence");
        HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        UINT64 fenceValue = 0;

        constexpr UINT kWidth = 4;
        constexpr UINT kHeight = 2;
        constexpr UINT kRowPitch = 256; // D3D12_TEXTURE_DATA_PITCH_ALIGNMENT
        D3D12_RESOURCE_DESC texDesc{};
        texDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        texDesc.Width = kWidth;
        texDesc.Height = kHeight;
        texDesc.DepthOrArraySize = 1;
        texDesc.MipLevels = 1;
        texDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        texDesc.SampleDesc.Count = 1;

        D3D12_HEAP_PROPERTIES defaultHeap{}; defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_HEAP_PROPERTIES uploadHeap{}; uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_HEAP_PROPERTIES readbackHeap{}; readbackHeap.Type = D3D12_HEAP_TYPE_READBACK;

        ComPtr<ID3D12Resource> hudless, worldUI, ui;
        Check(SUCCEEDED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &texDesc,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&hudless))), "create D3D12 hudless");
        Check(SUCCEEDED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &texDesc,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&worldUI))), "create D3D12 worldUI");
        Check(SUCCEEDED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &texDesc,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&ui))), "create D3D12 ui");

        auto createBuf = [&](const D3D12_HEAP_PROPERTIES& heap, D3D12_RESOURCE_STATES state, ComPtr<ID3D12Resource>& out) {
            D3D12_RESOURCE_DESC bd{};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            bd.Width = kRowPitch * kHeight;
            bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
            bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            return SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bd, state, nullptr, IID_PPV_ARGS(&out)));
        };
        ComPtr<ID3D12Resource> upHudless, upWorldUI, upUI, rbHudless, rbComposed;
        Check(createBuf(uploadHeap, D3D12_RESOURCE_STATE_GENERIC_READ, upHudless), "upload hudless");
        Check(createBuf(uploadHeap, D3D12_RESOURCE_STATE_GENERIC_READ, upWorldUI), "upload worldUI");
        Check(createBuf(uploadHeap, D3D12_RESOURCE_STATE_GENERIC_READ, upUI), "upload ui");
        Check(createBuf(readbackHeap, D3D12_RESOURCE_STATE_COPY_DEST, rbHudless), "readback hudless");
        Check(createBuf(readbackHeap, D3D12_RESOURCE_STATE_COPY_DEST, rbComposed), "readback composed");

        const std::array<std::uint8_t, 4> scenePx{ 40, 80, 120, 255 };
        const std::array<std::uint8_t, 4> worldUIPx{ 100, 50, 0, 128 };
        const std::array<std::uint8_t, 4> staticUIPx{ 0, 0, 128, 128 };
        const std::array<std::uint8_t, 4> clearPx{ 0, 0, 0, 0 };

        auto fillUpload = [&](ID3D12Resource* buf, std::array<std::uint8_t, 4> px0, std::array<std::uint8_t, 4> rest) {
            std::uint8_t* ptr = nullptr;
            buf->Map(0, nullptr, reinterpret_cast<void**>(&ptr));
            for (UINT y = 0; y < kHeight; ++y) {
                for (UINT x = 0; x < kWidth; ++x) {
                    const auto px = (x == 0 && y == 0) ? px0 : rest;
                    for (int c = 0; c < 4; ++c) { ptr[y * kRowPitch + x * 4 + c] = px[c]; }
                }
            }
            buf->Unmap(0, nullptr);
        };
        fillUpload(upHudless.Get(), scenePx, scenePx);
        fillUpload(upWorldUI.Get(), worldUIPx, worldUIPx);
        fillUpload(upUI.Get(), staticUIPx, clearPx);

        auto copyUploadToTex = [&](ID3D12Resource* srcBuf, ID3D12Resource* dstTex) {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition = { dstTex, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST };
            list->ResourceBarrier(1, &b);
            D3D12_TEXTURE_COPY_LOCATION dst{ dstTex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { 0 } };
            D3D12_TEXTURE_COPY_LOCATION src{};
            src.pResource = srcBuf;
            src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            src.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, kWidth, kHeight, 1, kRowPitch };
            list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
            list->ResourceBarrier(1, &b);
        };
        auto copyTexToReadback = [&](ID3D12Resource* srcTex, ID3D12Resource* dstBuf) {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition = { srcTex, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE };
            list->ResourceBarrier(1, &b);
            D3D12_TEXTURE_COPY_LOCATION src{ srcTex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { 0 } };
            D3D12_TEXTURE_COPY_LOCATION dst{};
            dst.pResource = dstBuf;
            dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            dst.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, kWidth, kHeight, 1, kRowPitch };
            list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
            list->ResourceBarrier(1, &b);
        };

        copyUploadToTex(upHudless.Get(), hudless.Get());
        copyUploadToTex(upWorldUI.Get(), worldUI.Get());
        copyUploadToTex(upUI.Get(), ui.Get());

        SourceDLSSG::WorldUIComposePass pass;
        Check(SUCCEEDED(pass.EnsureTargets(device.Get(), kWidth, kHeight, DXGI_FORMAT_R8G8B8A8_UNORM)), "WorldUIComposePass EnsureTargets");
        Check(pass.TargetsMatch(kWidth, kHeight, DXGI_FORMAT_R8G8B8A8_UNORM), "WorldUIComposePass TargetsMatch");

        ID3D12Resource* composed = nullptr;
        Check(SUCCEEDED(pass.Record(device.Get(), list.Get(), 0, hudless.Get(), worldUI.Get(), ui.Get(), &composed)), "WorldUIComposePass Record (Late NR rebuild)");
        Check(composed != nullptr, "WorldUIComposePass returned composed resource");
        copyTexToReadback(hudless.Get(), rbHudless.Get());
        if (composed) { copyTexToReadback(composed, rbComposed.Get()); }

        Check(SUCCEEDED(list->Close()), "close D3D12 list");
        ID3D12CommandList* lists[]{ list.Get() };
        queue->ExecuteCommandLists(1, lists);
        ++fenceValue;
        queue->Signal(fence.Get(), fenceValue);
        fence->SetEventOnCompletion(fenceValue, event);
        WaitForSingleObject(event, 10000);

        const auto expectedWorldOverScene = ComposeOver(scenePx, worldUIPx);
        const auto expectedFullOverlap = ComposeOver(expectedWorldOverScene, staticUIPx);

        std::uint8_t* ptrH = nullptr;
        std::uint8_t* ptrC = nullptr;
        rbHudless->Map(0, nullptr, reinterpret_cast<void**>(&ptrH));
        rbComposed->Map(0, nullptr, reinterpret_cast<void**>(&ptrC));
        for (int c = 0; c < 4; ++c) {
            Check(NearByte(ptrH[c], expectedWorldOverScene[c]), "D3D12 hudless pixel 0 = worldUI over hudless");
            Check(NearByte(ptrH[4 + c], expectedWorldOverScene[c]), "D3D12 hudless pixel 1 = worldUI over hudless");
            Check(NearByte(ptrC[c], expectedFullOverlap[c]), "D3D12 composed pixel 0 = ui over (worldUI over hudless)");
            Check(NearByte(ptrC[4 + c], expectedWorldOverScene[c]), "D3D12 composed pixel 1 = worldUI over hudless");
        }
        rbHudless->Unmap(0, nullptr);
        rbComposed->Unmap(0, nullptr);

        // Invalid argument check.
        Check(FAILED(pass.Record(device.Get(), list.Get(), 99, hudless.Get(), worldUI.Get())), "rejects out-of-range slot");
        Check(FAILED(pass.Record(device.Get(), nullptr, 0, hudless.Get(), worldUI.Get())), "rejects null list");

        // Test RecordStampGuides: worldUI covers pixel (0,0) ONLY (16x16 worldUI -> 8x8 guides).
        {
            constexpr UINT kGW = 8, kGH = 4;
            constexpr UINT kGRowPitch = 256;
            D3D12_RESOURCE_DESC wDesc = texDesc; wDesc.Width = 16; wDesc.Height = 8;
            D3D12_RESOURCE_DESC mDesc = texDesc; mDesc.Width = kGW; mDesc.Height = kGH; mDesc.Format = DXGI_FORMAT_R32G32_FLOAT;
            D3D12_RESOURCE_DESC dDesc = texDesc; dDesc.Width = kGW; dDesc.Height = kGH; dDesc.Format = DXGI_FORMAT_R32_FLOAT;

            ComPtr<ID3D12Resource> wTex, mTex, dTex;
            Check(SUCCEEDED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &wDesc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&wTex))), "create stamp worldUI");
            Check(SUCCEEDED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &mDesc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&mTex))), "create stamp motion");
            Check(SUCCEEDED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &dDesc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&dTex))), "create stamp depth");

            auto createSizedBuf = [&](const D3D12_HEAP_PROPERTIES& heap, D3D12_RESOURCE_STATES state, UINT64 size, ComPtr<ID3D12Resource>& out) {
                D3D12_RESOURCE_DESC bd{};
                bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                bd.Width = size; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
                bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                return SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bd, state, nullptr, IID_PPV_ARGS(&out)));
            };
            ComPtr<ID3D12Resource> upW, upM, upD, rbM, rbD;
            Check(createSizedBuf(uploadHeap, D3D12_RESOURCE_STATE_GENERIC_READ, kGRowPitch * 8, upW), "upW");
            Check(createSizedBuf(uploadHeap, D3D12_RESOURCE_STATE_GENERIC_READ, kGRowPitch * kGH, upM), "upM");
            Check(createSizedBuf(uploadHeap, D3D12_RESOURCE_STATE_GENERIC_READ, kGRowPitch * kGH, upD), "upD");
            Check(createSizedBuf(readbackHeap, D3D12_RESOURCE_STATE_COPY_DEST, kGRowPitch * kGH, rbM), "rbM");
            Check(createSizedBuf(readbackHeap, D3D12_RESOURCE_STATE_COPY_DEST, kGRowPitch * kGH, rbD), "rbD");

            // Fill wTex: opaque icon only in top-left 4x2 texels, transparent everywhere else.
            {
                std::uint8_t* p = nullptr; upW->Map(0, nullptr, reinterpret_cast<void**>(&p));
                std::fill(p, p + kGRowPitch * 8, std::uint8_t{ 0 });
                for (UINT y = 0; y < 2; ++y) {
                    for (UINT x = 0; x < 4; ++x) {
                        p[y * kGRowPitch + x * 4 + 0] = 255;
                        p[y * kGRowPitch + x * 4 + 3] = 255;
                    }
                }
                upW->Unmap(0, nullptr);
            }
            // Fill mTex with background MV (0.01, -0.02) and dTex with background depth 0.5.
            {
                std::uint8_t* pm = nullptr; upM->Map(0, nullptr, reinterpret_cast<void**>(&pm));
                std::uint8_t* pd = nullptr; upD->Map(0, nullptr, reinterpret_cast<void**>(&pd));
                for (UINT y = 0; y < kGH; ++y) {
                    auto* rm = reinterpret_cast<float*>(pm + y * kGRowPitch);
                    auto* rd = reinterpret_cast<float*>(pd + y * kGRowPitch);
                    for (UINT x = 0; x < kGW; ++x) {
                        rm[x * 2 + 0] = 0.01f; rm[x * 2 + 1] = -0.02f;
                        rd[x] = 0.5f;
                    }
                }
                upM->Unmap(0, nullptr); upD->Unmap(0, nullptr);
            }

            Check(SUCCEEDED(alloc->Reset()), "reset alloc for stamp");
            Check(SUCCEEDED(list->Reset(alloc.Get(), nullptr)), "reset list for stamp");
            auto uploadTex = [&](ID3D12Resource* buf, ID3D12Resource* tex, DXGI_FORMAT fmt, UINT w, UINT h) {
                D3D12_RESOURCE_BARRIER b{}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                b.Transition = { tex, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST };
                list->ResourceBarrier(1, &b);
                D3D12_TEXTURE_COPY_LOCATION dst{ tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { 0 } };
                D3D12_TEXTURE_COPY_LOCATION src{}; src.pResource = buf; src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                src.PlacedFootprint.Footprint = { fmt, w, h, 1, kGRowPitch };
                list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
                b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST; b.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
                list->ResourceBarrier(1, &b);
            };
            auto downloadTex = [&](ID3D12Resource* tex, ID3D12Resource* buf, DXGI_FORMAT fmt, UINT w, UINT h) {
                D3D12_RESOURCE_BARRIER b{}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                b.Transition = { tex, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE };
                list->ResourceBarrier(1, &b);
                D3D12_TEXTURE_COPY_LOCATION src{ tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { 0 } };
                D3D12_TEXTURE_COPY_LOCATION dst{}; dst.pResource = buf; dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                dst.PlacedFootprint.Footprint = { fmt, w, h, 1, kGRowPitch };
                list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
                b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE; b.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
                list->ResourceBarrier(1, &b);
            };

            uploadTex(upW.Get(), wTex.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, 16, 8);
            uploadTex(upM.Get(), mTex.Get(), DXGI_FORMAT_R32G32_FLOAT, kGW, kGH);
            uploadTex(upD.Get(), dTex.Get(), DXGI_FORMAT_R32_FLOAT, kGW, kGH);

            Check(SUCCEEDED(pass.EnsureGuideTargets(device.Get(), kGW, kGH, DXGI_FORMAT_R32G32_FLOAT, DXGI_FORMAT_R32_FLOAT)), "EnsureGuideTargets");
            WorldAttachedUI::MotionEntry entry{};
            entry.centerU = 0.1f; entry.centerV = 0.1f;
            entry.mvU = -0.05f; entry.mvV = 0.03f;
            entry.radiusSq = 0.25f * 0.25f;
            std::array<WorldAttachedUI::MotionEntry, 1> entries{ entry };
            Check(SUCCEEDED(pass.RecordStampGuides(device.Get(), list.Get(), 0, wTex.Get(), mTex.Get(), dTex.Get(), false, entries)), "RecordStampGuides");

            downloadTex(mTex.Get(), rbM.Get(), DXGI_FORMAT_R32G32_FLOAT, kGW, kGH);
            downloadTex(dTex.Get(), rbD.Get(), DXGI_FORMAT_R32_FLOAT, kGW, kGH);
            Check(SUCCEEDED(list->Close()), "close stamp list");
            ID3D12CommandList* slists[]{ list.Get() };
            queue->ExecuteCommandLists(1, slists);
            ++fenceValue;
            queue->Signal(fence.Get(), fenceValue);
            fence->SetEventOnCompletion(fenceValue, event);
            WaitForSingleObject(event, 10000);

            std::uint8_t* pm = nullptr; rbM->Map(0, nullptr, reinterpret_cast<void**>(&pm));
            std::uint8_t* pd = nullptr; rbD->Map(0, nullptr, reinterpret_cast<void**>(&pd));
            const auto* rowM0 = reinterpret_cast<const float*>(pm);
            const auto* rowD0 = reinterpret_cast<const float*>(pd);
            // Pixel (0,0) is covered by worldUI -> stamped with icon MV and foreground depth 0.001
            Check(std::abs(rowM0[0] - (-0.05f)) < 1e-4f && std::abs(rowM0[1] - 0.03f) < 1e-4f, "stamped icon pixel has exact icon MV");
            Check(std::abs(rowD0[0] - 0.001f) < 1e-4f, "stamped icon pixel has foreground depth");
            // Pixel (7,3) is outside worldUI -> retains background MV (0.01, -0.02) and depth 0.5
            const auto* rowM3 = reinterpret_cast<const float*>(pm + 3 * kGRowPitch);
            const auto* rowD3 = reinterpret_cast<const float*>(pd + 3 * kGRowPitch);
            Check(std::abs(rowM3[7 * 2 + 0] - 0.01f) < 1e-4f && std::abs(rowM3[7 * 2 + 1] - (-0.02f)) < 1e-4f, "background pixel keeps original MV");
            Check(std::abs(rowD3[7] - 0.5f) < 1e-4f, "background pixel keeps original depth");
            rbM->Unmap(0, nullptr); rbD->Unmap(0, nullptr);
        }

        pass.ResetAfterRetirement();
        Check(!pass.HasTargets() && !pass.HasGuideTargets(), "ResetAfterRetirement releases D3D12 targets");
        CloseHandle(event);
    }

    void TestFloatingMarkerReprojection()
    {
        using namespace WorldAttachedUI;

        // 32:9 ultrawide stage rect (-640, 0, 1920, 720) with HUDMovieBaseInstance offset.
        StageTransform xform{};
        xform.rectLeft = -640.0;
        xform.rectTop = 0.0;
        xform.stageW = 2560.0;
        xform.stageH = 720.0;
        xform.originX = 640.0;
        xform.originY = 479.0;
        xform.scaleX = 1.0;
        xform.scaleY = 1.0;

        // Marker at local (-22.4, -321.75) -> stage (617.6, 157.25) -> UV (0.49125, 0.21840)
        // NiCamera yOut = 1 - v = 0.78160
        double u = 0.0, v = 0.0;
        Check(StageLocalToUV(-22.4, -321.75, xform, u, v), "StageLocalToUV succeeds");
        Check(std::abs(u - 0.49125) < 1e-4 && std::abs(v - (157.25 / 720.0)) < 1e-4, "StageLocalToUV matches ultrawide stage");

        std::vector<ScreenProjection> projections = {
            ScreenProjection{Vec3{10.0f, 20.0f, 30.0f}, 0.01f, 0.50f, 0.90f, true}, // edge-clamped, should be ignored
            ScreenProjection{Vec3{100.0f, 200.0f, 300.0f}, 0.49125f, 0.78160f, 0.95f, true}, // matching interior marker
            ScreenProjection{Vec3{400.0f, 500.0f, 600.0f}, 0.50f, 0.50f, -0.2f, true}, // behind camera, should be ignored
        };
        std::vector<bool> used(projections.size(), false);
        const int idx = MatchProjectionForTarget(u, v, projections, used);
        Check(idx == 1, "matches interior projection and ignores edge/behind-camera entries");
        Check(MatchProjectionForTarget(u, v, projections, used) == -1, "already-used projection is not double-matched");

        CapturedTarget target{};
        target.name = "target0";
        target.worldPos = projections[1].worldPos;
        target.sxAdv = projections[1].sx;
        target.syAdv = projections[1].sy;
        target.szAdv = projections[1].sz;
        target.localXAdv = -22.4;
        target.localYAdv = -321.75;

        // Camera pans right: projected x decreases by -0.0022266 (-5.70 stage px), y decreases by 0.005 (+3.60 stage px in flipped Y).
        double newX = 0.0, newY = 0.0;
        Check(ComputeReprojectedLocalPosition(target, xform, target.sxAdv - 0.0022265625f, target.syAdv - 0.005f, 0.95f, newX, newY),
            "reprojects delta accurately");
        Check(std::abs(newX - (-28.10)) < 1e-2, "X delta shifts left by 5.70 stage px");
        Check(std::abs(newY - (-318.15)) < 1e-2, "Y delta respects NiCamera bottom-up -> Scaleform top-down flip");

        // Behind camera returns BehindCamera (so PostDisplay temporarily hides the clip instead of leaving it stale).
        Check(!ComputeReprojectedLocalPosition(target, xform, 0.5f, 0.5f, -0.1f, newX, newY), "rejects behind-camera sz <= 0");
        Check(EvaluateReprojectedLocalPosition(target, xform, true, 0.5f, 0.5f, -0.1f, newX, newY) == ReprojectResult::BehindCamera,
            "negative sz classifies as BehindCamera");
        Check(EvaluateReprojectedLocalPosition(target, xform, false, 0.0f, 0.0f, 0.0f, newX, newY) == ReprojectResult::BehindCamera,
            "failed projection with zero sz classifies as BehindCamera");
        // Failed projection with valid positive sz (slightly off-screen) clamps instead of hiding.
        Check(EvaluateReprojectedLocalPosition(target, xform, false, target.sxAdv - 0.01f, target.syAdv, 0.95f, newX, newY) == ReprojectResult::Repositioned,
            "off-screen positive sz still repositions and clamps");
        // Discontinuous teleport rejected as Unchanged.
        Check(EvaluateReprojectedLocalPosition(target, xform, true, 0.99f, 0.5f, 0.95f, newX, newY) == ReprojectResult::Unchanged,
            "rejects wild single-frame teleport as Unchanged");

        // Safe-rect clamping preserves margin.
        CapturedTarget nearEdge = target;
        nearEdge.sxAdv = 0.95f;
        nearEdge.localXAdv = (xform.rectLeft + 0.95 * xform.stageW) - xform.originX;
        Check(ComputeReprojectedLocalPosition(nearEdge, xform, 1.05f, nearEdge.syAdv, 0.95f, newX, newY),
            "clamps marker moving past right border");
        const double clampedStageX = xform.originX + newX * xform.scaleX;
        Check(std::abs(clampedStageX - (xform.rectLeft + xform.stageW - 35.0)) < 1e-4,
            "right border clamped to safe margin 35 px");
    }
}

int main()
{
    TestPolicyClassification();
    TestFloatingMarkerReprojection();
    TestD3D11NativeUICompositionWithWorldUI();
    TestD3D12WorldUIComposePass();
    if (g_failures == 0) {
        std::printf("WorldAttachedUITests: all checks passed\n");
        return 0;
    }
    std::fprintf(stderr, "WorldAttachedUITests: %d failure(s)\n", g_failures);
    return 1;
}
