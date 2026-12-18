#pragma once

#include "D3D11ContextIsolation.h"
#include "D3D11FrameCopy.h"
#include <cstdint>
#include <limits>

namespace TheosRenderPipeline
{
    // D3D11 snapshots at explicit producer boundaries. Shared D3D12 resources
    // and their fences remain owned by the NVIDIA backend. No CS object layout,
    // private symbol address or shader bytecode identity is needed here.
    class CommunityShaderFrame
    {
    public:
        using Dispatch = void (STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT);
        enum class PresentationState { Ready, NoScene, AwaitingTransform, AwaitingCopy, ExtentMismatch, FormatMismatch };

        // The immediate context as the producer holds it. It can be a distinct
        // interface pointer from the one used for guide capture.
        void SetProducerContext(ID3D11DeviceContext* context) { producerContext_ = context; }

        HRESULT CaptureGuides(ID3D11DeviceContext* context, std::uint64_t frame,
            ID3D11Texture2D* motion, ID3D11Texture2D* depth, FrameExtent renderExtent,
            FrameExtent outputExtent, bool watchBottledMotion = false)
        {
            if (frame == frame_) { return S_FALSE; }
            frame_ = frame;
            bottled_ = {};
            guidesReady_ = sceneReady_ = sceneFinal_ = encodedReady_ = consumed_ = false;
            sceneSource_.Reset(); encodedSource_.Reset(); uiSource_.Reset();
            render_ = renderExtent; output_ = outputExtent;
            if (!render_.width || !render_.height || !output_.width || !output_.height ||
                render_.width > output_.width || render_.height > output_.height ||
                !context || !motion || !depth) {
                guideRefusal_ = std::format("inputs: render={}x{} output={}x{} context={} motion={} depth={}", render_.width,
                    render_.height, output_.width, output_.height, context != nullptr, motion != nullptr, depth != nullptr);
                return E_INVALIDARG;
            }
            D3D11ContextIsolation::Scope scope{isolation_, context};
            if (!scope) { guideRefusal_ = "context isolation unavailable"; return E_NOINTERFACE; }
            // Which producer texture was refused, and for what: the HRESULT is the
            // same for a format, a binding, a size and a foreign device.
            const auto refuse = [&](HRESULT failure, const char* stage, const char* step,
                                    ID3D11Texture2D* source, ID3D11Texture2D* target) {
                guideRefusal_ = std::format("{} hr=0x{:08X}{}{}: {}", stage, static_cast<std::uint32_t>(failure),
                    step ? " at " : "", step ? step : "", D3D11FrameCopy::Describe(context, source, target, render_));
                return failure;
            };
            auto result = Ensure(context, motion, render_, DXGI_FORMAT_UNKNOWN, D3D11_BIND_SHADER_RESOURCE, motion_);
            if (FAILED(result)) { return refuse(result, "motion target", nullptr, motion, motion_.Get()); }
            result = Ensure(context, depth, render_, DXGI_FORMAT_R32_FLOAT,
                D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, depth_);
            if (FAILED(result)) { return refuse(result, "depth target", nullptr, depth, depth_.Get()); }
            result = D3D11FrameCopy::Color(context, motion, motion_.Get(), render_);
            if (FAILED(result)) { return refuse(result, "motion copy", nullptr, motion, motion_.Get()); }
            result = depthCopy_.Copy(context, depth, depth_.Get(), render_);
            if (FAILED(result)) {
                return refuse(result, "depth copy", D3D11FrameCopy::Depth::Name(depthCopy_.Refused()), depth, depth_.Get());
            }
            guidesReady_ = true;
            if (watchBottledMotion) {
                bottled_.motion = motion;
                bottled_.depth = depth;
            }
            return result;
        }

        // Bottled's DLSS EncodeTextures dispatch reads the engine motion/depth
        // at t2/t3 and writes two R8 masks and filtered motion at u0/u1/u2.
        // The observer runs BEFORE Dispatch. Only retain the output here. The
        // producer writes it once, then reads it for DLSS on the same context.
        void ObserveBottledMotion(ID3D11DeviceContext* context, UINT x, UINT y, UINT z)
        {
            using Microsoft::WRL::ComPtr;
            if (!bottled_.motion || bottled_.ambiguous || z != 1 ||
                x != (render_.width + 7) / 8 || y != (render_.height + 7) / 8 ||
                !isolation_.Accepts(context, producerContext_)) { return; }
            ID3D11ShaderResourceView* inputs[2]{};
            context->CSGetShaderResources(2, 2, inputs);
            ComPtr<ID3D11ShaderResourceView> motion, depth;
            motion.Attach(inputs[0]); depth.Attach(inputs[1]);
            if (!References(motion.Get(), bottled_.motion.Get()) || !References(depth.Get(), bottled_.depth.Get())) { return; }

            ID3D11UnorderedAccessView* outputs[3]{};
            context->CSGetUnorderedAccessViews(0, 3, outputs);
            ComPtr<ID3D11UnorderedAccessView> mask, transparency, vectors;
            mask.Attach(outputs[0]); transparency.Attach(outputs[1]); vectors.Attach(outputs[2]);
            const auto matches = [](ID3D11UnorderedAccessView* view, DXGI_FORMAT format) {
                if (!view) { return false; }
                D3D11_UNORDERED_ACCESS_VIEW_DESC desc{};
                view->GetDesc(&desc);
                return desc.ViewDimension == D3D11_UAV_DIMENSION_TEXTURE2D && !desc.Texture2D.MipSlice && desc.Format == format;
            };
            D3D11_TEXTURE2D_DESC source{}, target{};
            bottled_.motion->GetDesc(&source);
            if ((source.Format != DXGI_FORMAT_R16G16_FLOAT && source.Format != DXGI_FORMAT_R32G32_FLOAT) ||
                !matches(mask.Get(), DXGI_FORMAT_R8_UNORM) || !matches(transparency.Get(), DXGI_FORMAT_R8_UNORM) ||
                !matches(vectors.Get(), source.Format)) { return; }
            auto output = Texture(vectors.Get());
            if (!D3D11FrameCopy::ValidResources(context, output.Get(), bottled_.motion.Get())) { return; }
            output->GetDesc(&target);
            if (!render_.Fits(target) || target.Width != source.Width || target.Height != source.Height ||
                target.Format != source.Format) { return; }
            ComPtr<ID3D11ComputeShader> shader;
            context->CSGetShader(&shader, nullptr, nullptr);
            if (!shader) { return; }
            // Two matching dispatches leave the producer's choice uncertain.
            if (bottled_.output) { bottled_.ambiguous = true; bottled_.output.Reset(); return; }
            bottled_.output = std::move(output);
        }

        ID3D11Texture2D* BottledMotion() const { return bottled_.output.Get(); }
        // The last CaptureGuides failure; empty until one happens.
        const std::string& GuideRefusal() const { return guideRefusal_; }

        HRESULT CaptureScene(ID3D11DeviceContext* context, ID3D11Texture2D* scene)
        {
            if (!guidesReady_ || sceneReady_ || consumed_ || !scene) { return E_UNEXPECTED; }
            D3D11ContextIsolation::Scope scope{isolation_, context};
            if (!scope) { return E_NOINTERFACE; }
            auto result = Ensure(context, scene, output_, DXGI_FORMAT_UNKNOWN,
                D3D11_BIND_SHADER_RESOURCE, scene_);
            if (SUCCEEDED(result)) { result = D3D11FrameCopy::Color(context, scene, scene_.Get(), output_); }
            if (FAILED(result)) { return result; }
            Microsoft::WRL::ComPtr<ID3D11Device> device;
            context->GetDevice(&device);
            if (!sceneSRV_ || sceneSRVSource_.Get() != scene_.Get()) {
                result = device->CreateShaderResourceView(scene_.Get(), nullptr, sceneSRV_.ReleaseAndGetAddressOf());
                if (FAILED(result)) { return result; }
                sceneSRVSource_ = scene_;
            }
            sceneSource_ = scene;
            sceneReady_ = true;
            sceneFinal_ = false;
            return S_OK;
        }

        // The scene keeps changing after CaptureScene: Skyrim draws its screen
        // blood on the framebuffer once post-processing has returned, and a
        // producer can add lens and screen effects at the interface entry.
        // Copy the same resource again where the engine is about to draw its
        // first menu, so the HUD-less image is the presented scene without
        // its UI. Under CS HDR Display that resource is the redirected FP16
        // scene, which the engine's screen blood never reaches. A plain copy
        // needs no pipeline state, so nothing is swapped or restored here.
        // One attempt per captured scene: a later copy could contain UI, and
        // a failed one keeps the earlier snapshot. S_FALSE = nothing to do.
        HRESULT RefreshScene(ID3D11DeviceContext* context)
        {
            if (!sceneReady_ || sceneFinal_ || consumed_ || encodedSource_ || !sceneSource_) { return S_FALSE; }
            sceneFinal_ = true;
            if (!isolation_.Accepts(context, producerContext_)) { return E_NOINTERFACE; }
            return D3D11FrameCopy::Color(context, sceneSource_.Get(), scene_.Get(), output_);
        }

        // Called immediately before a producer Dispatch. Match its actual scene
        // resource and full-size output, replay into our own target with null UI,
        // then restore all changed slots. The caller still performs the original
        // dispatch exactly once. Unrelated passes are left alone.
        HRESULT CaptureDisplayTransform(ID3D11DeviceContext* context,
            UINT x, UINT y, UINT z, Dispatch dispatch)
        {
            if (!sceneReady_ || consumed_ || encodedReady_ || !isolation_.Accepts(context, producerContext_) ||
                !dispatch || !x || !y || z != 1) { return S_FALSE; }
            Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> source, ui;
            ID3D11ShaderResourceView* views[2]{};
            context->CSGetShaderResources(0, 2, views);
            source.Attach(views[0]); ui.Attach(views[1]);
            if (!source || !ui || !References(source.Get(), sceneSource_.Get()) ||
                !References(ui.Get(), uiSource_.Get())) { return S_FALSE; }
            Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> destination;
            Microsoft::WRL::ComPtr<ID3D11ComputeShader> shader;
            context->CSGetUnorderedAccessViews(0, 1, &destination);
            context->CSGetShader(&shader, nullptr, nullptr);
            auto output = Texture(destination.Get());
            if (!shader || !output) { return S_FALSE; }
            // Replaying a pass must never write a second producer resource.
            Microsoft::WRL::ComPtr<ID3D11Device> device; context->GetDevice(&device);
            const UINT slots = device->GetFeatureLevel() >= D3D_FEATURE_LEVEL_11_1 ?
                D3D11_1_UAV_SLOT_COUNT : D3D11_PS_CS_UAV_REGISTER_COUNT;
            ID3D11UnorderedAccessView* others[D3D11_1_UAV_SLOT_COUNT]{};
            context->CSGetUnorderedAccessViews(1, slots - 1, others);
            bool additionalOutput = false;
            for (UINT i = 0; i < slots - 1; ++i) {
                if (others[i]) { additionalOutput = true; others[i]->Release(); }
            }
            if (additionalOutput) { return S_FALSE; }
            D3D11_TEXTURE2D_DESC desc{}; output->GetDesc(&desc);
            if (desc.Width != output_.width || desc.Height != output_.height ||
                !output_.Fits(desc) || References(destination.Get(), sceneSource_.Get())) { return S_FALSE; }
            auto result = Ensure(context, output.Get(), output_, DXGI_FORMAT_UNKNOWN,
                D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, encoded_);
            if (FAILED(result)) { return result; }
            D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
            destination->GetDesc(&uavDesc);
            if (!encodedUAV_ || encodedUAVSource_.Get() != encoded_.Get() || encodedUAVFormat_ != uavDesc.Format) {
                const auto* descPtr = uavDesc.ViewDimension == D3D11_UAV_DIMENSION_TEXTURE2D ? &uavDesc : nullptr;
                result = device->CreateUnorderedAccessView(encoded_.Get(), descPtr, encodedUAV_.ReleaseAndGetAddressOf());
                if (FAILED(result)) { return result; }
                encodedUAVSource_ = encoded_;
                encodedUAVFormat_ = uavDesc.Format;
            }
            ID3D11ShaderResourceView* cleanViews[]{sceneSRV_.Get(), nullptr};
            auto* cleanOutput = encodedUAV_.Get();
            context->CSSetShaderResources(0, 2, cleanViews);
            context->CSSetUnorderedAccessViews(0, 1, &cleanOutput, nullptr);
            dispatch(context, x, y, z);
            auto* originalOutput = destination.Get();
            UINT keepCounter = ~0u;
            context->CSSetUnorderedAccessViews(0, 1, &originalOutput, &keepCounter);
            context->CSSetShaderResources(0, 2, views);
            encodedSource_ = output;
            return S_OK;
        }

        // The owner calls this only for a copy into its known presentation
        // buffer. A similar-looking intermediate shader is not a display pass.
        bool ConfirmPresentationCopy(ID3D11Resource* source)
        {
            if (!sceneReady_ || consumed_ || encodedReady_ ||
                !D3D11FrameCopy::SameObject(source, encodedSource_.Get())) { return false; }
            encodedReady_ = true;
            return true;
        }

        void SetUIBoundary(ID3D11Texture2D* texture)
        {
            // The interface has been drawn: on a direct framebuffer the scene
            // resource now holds UI, so it can no longer refresh the snapshot.
            sceneFinal_ = true;
            if (!sceneReady_ || consumed_) { return; }
            if (!D3D11FrameCopy::SameObject(texture, sceneSource_.Get())) { uiSource_ = uiSurface_ = texture; }
            else { uiSurface_.Reset(); } // Drawn on the scene itself: no separate surface is in use.
        }

        // The completed scene resource of this frame while it may still be
        // read again: captured, and no menu drawn on it yet.
        ID3D11Texture2D* OpenScene() const
        {
            return sceneReady_ && !sceneFinal_ && !consumed_ && !encodedSource_ ? sceneSource_.Get() : nullptr;
        }
        // The producer's separate UI surface as seen at the last world frame's
        // interface boundary (CS HDR Display). It outlives the frame: the next
        // frame's interface draws on it before this owner sees that boundary.
        ID3D11Texture2D* UISurface() const { return uiSurface_.Get(); }

        PresentationState PresentationStatus(const D3D11_TEXTURE2D_DESC& presentation) const
        {
            if (!sceneReady_ || consumed_) { return PresentationState::NoScene; }
            // A separate UI target implies a later compositor. Even identical
            // formats do not prove its color conversion is a passthrough.
            if (uiSource_ && !encodedReady_) {
                return encodedSource_ ? PresentationState::AwaitingCopy : PresentationState::AwaitingTransform;
            }
            auto* texture = encodedReady_ ? encoded_.Get() : scene_.Get();
            D3D11_TEXTURE2D_DESC desc{}; texture->GetDesc(&desc);
            if (desc.Width != presentation.Width || desc.Height != presentation.Height) { return PresentationState::ExtentMismatch; }
            return desc.Format == presentation.Format ? PresentationState::Ready : PresentationState::FormatMismatch;
        }

        ID3D11Texture2D* Hudless(const D3D11_TEXTURE2D_DESC& presentation) const
        {
            return PresentationStatus(presentation) == PresentationState::Ready ?
                (encodedReady_ ? encoded_.Get() : scene_.Get()) : nullptr;
        }

        bool Ready() const { return guidesReady_ && sceneReady_ && !consumed_; }
        void Consume() { consumed_ = true; bottled_ = {}; }
        ID3D11Texture2D* Motion() const { return guidesReady_ ? motion_.Get() : nullptr; }
        ID3D11Texture2D* Depth() const { return guidesReady_ ? depth_.Get() : nullptr; }
        FrameExtent RenderExtent() const { return render_; }
        FrameExtent OutputExtent() const { return output_; }
        std::uint64_t Frame() const { return frame_; }
        D3D11ContextIsolation& Isolation() { return isolation_; }

        void ResetAfterRetirement()
        {
            bottled_ = {};
            isolation_.ResetAfterRetirement(); depthCopy_.ResetAfterRetirement();
            motion_.Reset(); depth_.Reset(); scene_.Reset(); sceneSource_.Reset(); uiSource_.Reset(); uiSurface_.Reset();
            encoded_.Reset(); encodedSource_.Reset(); encodedUAV_.Reset(); encodedUAVSource_.Reset();
            encodedUAVFormat_ = DXGI_FORMAT_UNKNOWN;
            sceneSRV_.Reset(); sceneSRVSource_.Reset();
            guidesReady_ = sceneReady_ = sceneFinal_ = encodedReady_ = consumed_ = false;
            frame_ = (std::numeric_limits<std::uint64_t>::max)(); render_ = output_ = {};
        }

        static Microsoft::WRL::ComPtr<ID3D11Texture2D> Texture(ID3D11View* view)
        {
            Microsoft::WRL::ComPtr<ID3D11Resource> resource;
            Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
            if (view) { view->GetResource(&resource); }
            if (resource) { resource.As(&texture); }
            return texture;
        }

    private:
        static bool References(ID3D11View* view, ID3D11Texture2D* texture)
        {
            return D3D11FrameCopy::SameObject(Texture(view).Get(), texture);
        }

        static HRESULT Ensure(ID3D11DeviceContext* context, ID3D11Texture2D* source,
            FrameExtent extent, DXGI_FORMAT format, UINT bindings,
            Microsoft::WRL::ComPtr<ID3D11Texture2D>& target)
        {
            D3D11_TEXTURE2D_DESC desc{}; source->GetDesc(&desc);
            if (!extent.Fits(desc)) { return E_INVALIDARG; }
            Microsoft::WRL::ComPtr<ID3D11Device> device, sourceDevice;
            context->GetDevice(&device); source->GetDevice(&sourceDevice);
            if (!D3D11FrameCopy::SameObject(device.Get(), sourceDevice.Get())) { return E_INVALIDARG; }
            desc.Width = extent.width; desc.Height = extent.height;
            if (format != DXGI_FORMAT_UNKNOWN) { desc.Format = format; }
            desc.Usage = D3D11_USAGE_DEFAULT; desc.BindFlags = bindings;
            desc.CPUAccessFlags = desc.MiscFlags = 0;
            if (target) {
                Microsoft::WRL::ComPtr<ID3D11Device> targetDevice;
                target->GetDevice(&targetDevice);
                D3D11_TEXTURE2D_DESC old{}; target->GetDesc(&old);
                if (D3D11FrameCopy::SameObject(device.Get(), targetDevice.Get()) &&
                    old.Width == desc.Width && old.Height == desc.Height && old.Format == desc.Format) { return S_OK; }
            }
            Microsoft::WRL::ComPtr<ID3D11Texture2D> next;
            const auto result = device->CreateTexture2D(&desc, nullptr, &next);
            if (SUCCEEDED(result)) { target = std::move(next); }
            return result;
        }

        D3D11ContextIsolation isolation_;
        struct {
            Microsoft::WRL::ComPtr<ID3D11Texture2D> motion, depth, output;
            bool ambiguous{};
        } bottled_;
        D3D11FrameCopy::Depth depthCopy_;
        std::string guideRefusal_;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> motion_, depth_, scene_, sceneSource_, uiSource_, uiSurface_, encoded_, encodedSource_;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> sceneSRV_;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> sceneSRVSource_, encodedUAVSource_;
        Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> encodedUAV_;
        DXGI_FORMAT encodedUAVFormat_{DXGI_FORMAT_UNKNOWN};
        FrameExtent render_{}, output_{};
        std::uint64_t frame_{(std::numeric_limits<std::uint64_t>::max)()};
        ID3D11DeviceContext* producerContext_{};
        bool guidesReady_{}, sceneReady_{}, encodedReady_{}, consumed_{};
        // The scene snapshot may no longer be refreshed from its source.
        bool sceneFinal_{};
    };
}
