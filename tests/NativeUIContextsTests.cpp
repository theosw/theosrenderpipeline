// Verifies game-facing device/context registration, thread-safe QueryGameDevice,
// ENB-style unwrapping wrappers, and RouteSwapChainGetDevice fallback semantics.
#include "FrameGen/NativeUIContexts.h"

#include <dxgi.h>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <thread>

using Microsoft::WRL::ComPtr;
using TheosRenderPipeline::NativeUIContexts;
using TheosRenderPipeline::RouteSwapChainGetDevice;

static void Require(bool ok, const char* why)
{
    if (!ok) { std::fprintf(stderr, "FAIL: %s\n", why); std::exit(1); }
}

namespace
{
    struct WrappedDeviceDouble final : ID3D11Device
    {
        explicit WrappedDeviceDouble(ID3D11DeviceContext* immediate, ID3D11Device* backingForQI = nullptr)
            : immediate_(immediate), backingForQI_(backingForQI) {}

        ULONG RefCount() const { return refs_.load(std::memory_order_acquire); }

        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** object) override
        {
            if (!object) { return E_POINTER; }
            *object = nullptr;
            // Models ENB's ID3D11Device wrapper: QueryInterface forwards to the
            // backing inner device, unwrapping itself even for IID_ID3D11Device.
            if (backingForQI_) {
                return backingForQI_->QueryInterface(iid, object);
            }
            if (iid == __uuidof(IUnknown) || iid == __uuidof(ID3D11Device)) {
                *object = static_cast<ID3D11Device*>(this);
                AddRef();
                return S_OK;
            }
            return E_NOINTERFACE;
        }
        ULONG STDMETHODCALLTYPE AddRef() override { return refs_.fetch_add(1, std::memory_order_relaxed) + 1; }
        ULONG STDMETHODCALLTYPE Release() override { return refs_.fetch_sub(1, std::memory_order_acq_rel) - 1; }

        void STDMETHODCALLTYPE GetImmediateContext(ID3D11DeviceContext** context) override
        {
            if (!context) { return; }
            *context = immediate_.Get();
            if (*context) { (*context)->AddRef(); }
        }

        HRESULT STDMETHODCALLTYPE CreateBuffer(const D3D11_BUFFER_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Buffer**) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE CreateTexture1D(const D3D11_TEXTURE1D_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Texture1D**) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE CreateTexture2D(const D3D11_TEXTURE2D_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Texture2D**) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE CreateTexture3D(const D3D11_TEXTURE3D_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Texture3D**) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE CreateShaderResourceView(ID3D11Resource*, const D3D11_SHADER_RESOURCE_VIEW_DESC*, ID3D11ShaderResourceView**) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE CreateUnorderedAccessView(ID3D11Resource*, const D3D11_UNORDERED_ACCESS_VIEW_DESC*, ID3D11UnorderedAccessView**) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE CreateRenderTargetView(ID3D11Resource*, const D3D11_RENDER_TARGET_VIEW_DESC*, ID3D11RenderTargetView**) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE CreateDepthStencilView(ID3D11Resource*, const D3D11_DEPTH_STENCIL_VIEW_DESC*, ID3D11DepthStencilView**) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE CreateInputLayout(const D3D11_INPUT_ELEMENT_DESC*, UINT, const void*, SIZE_T, ID3D11InputLayout**) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE CreateVertexShader(const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11VertexShader**) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE CreateGeometryShader(const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11GeometryShader**) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE CreateGeometryShaderWithStreamOutput(const void*, SIZE_T, const D3D11_SO_DECLARATION_ENTRY*, UINT, const UINT*, UINT, UINT, ID3D11ClassLinkage*, ID3D11GeometryShader**) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE CreatePixelShader(const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11PixelShader**) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE CreateHullShader(const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11HullShader**) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE CreateDomainShader(const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11DomainShader**) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE CreateComputeShader(const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11ComputeShader**) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE CreateClassLinkage(ID3D11ClassLinkage**) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE CreateBlendState(const D3D11_BLEND_DESC*, ID3D11BlendState**) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE CreateDepthStencilState(const D3D11_DEPTH_STENCIL_DESC*, ID3D11DepthStencilState**) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE CreateRasterizerState(const D3D11_RASTERIZER_DESC*, ID3D11RasterizerState**) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE CreateSamplerState(const D3D11_SAMPLER_DESC*, ID3D11SamplerState**) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE CreateQuery(const D3D11_QUERY_DESC*, ID3D11Query**) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE CreatePredicate(const D3D11_QUERY_DESC*, ID3D11Predicate**) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE CreateCounter(const D3D11_COUNTER_DESC*, ID3D11Counter**) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE CreateDeferredContext(UINT, ID3D11DeviceContext**) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE OpenSharedResource(HANDLE, REFIID, void**) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE CheckFormatSupport(DXGI_FORMAT, UINT*) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE CheckMultisampleQualityLevels(DXGI_FORMAT, UINT, UINT*) override { return E_NOTIMPL; }
        void STDMETHODCALLTYPE CheckCounterInfo(D3D11_COUNTER_INFO*) override {}
        HRESULT STDMETHODCALLTYPE CheckCounter(const D3D11_COUNTER_DESC*, D3D11_COUNTER_TYPE*, UINT*, LPSTR, UINT*, LPSTR, UINT*, LPSTR, UINT*) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE CheckFeatureSupport(D3D11_FEATURE, void*, UINT) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT*, void*) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void*) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown*) override { return E_NOTIMPL; }
        D3D_FEATURE_LEVEL STDMETHODCALLTYPE GetFeatureLevel() override { return D3D_FEATURE_LEVEL_11_0; }
        UINT STDMETHODCALLTYPE GetCreationFlags() override { return 0; }
        HRESULT STDMETHODCALLTYPE GetDeviceRemovedReason() override { return S_OK; }
        HRESULT STDMETHODCALLTYPE SetExceptionMode(UINT) override { return E_NOTIMPL; }
        UINT STDMETHODCALLTYPE GetExceptionMode() override { return 0; }

    private:
        std::atomic<ULONG> refs_{1};
        ComPtr<ID3D11DeviceContext> immediate_;
        ComPtr<ID3D11Device> backingForQI_;
    };

    struct CountingInnerSwapChain final : IDXGISwapChain
    {
        explicit CountingInnerSwapChain(ID3D11Device* device) : device_(device) {}

        unsigned GetDeviceCalls() const { return getDeviceCalls_.load(std::memory_order_acquire); }

        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** object) override
        {
            if (!object) { return E_POINTER; }
            *object = nullptr;
            if (iid == __uuidof(IUnknown) || iid == __uuidof(IDXGIObject) ||
                iid == __uuidof(IDXGIDeviceSubObject) || iid == __uuidof(IDXGISwapChain)) {
                *object = static_cast<IDXGISwapChain*>(this);
                AddRef();
                return S_OK;
            }
            return E_NOINTERFACE;
        }
        ULONG STDMETHODCALLTYPE AddRef() override { return refs_.fetch_add(1, std::memory_order_relaxed) + 1; }
        ULONG STDMETHODCALLTYPE Release() override { return refs_.fetch_sub(1, std::memory_order_acq_rel) - 1; }
        HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void*) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown*) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT*, void*) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE GetParent(REFIID, void**) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE GetDevice(REFIID iid, void** outDevice) override
        {
            getDeviceCalls_.fetch_add(1, std::memory_order_relaxed);
            if (!outDevice) { return E_POINTER; }
            *outDevice = nullptr;
            return device_ ? device_->QueryInterface(iid, outDevice) : E_NOINTERFACE;
        }
        HRESULT STDMETHODCALLTYPE Present(UINT, UINT) override { return S_OK; }
        HRESULT STDMETHODCALLTYPE GetBuffer(UINT, REFIID, void**) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL, IDXGIOutput*) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL*, IDXGIOutput**) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC*) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT, UINT, UINT, DXGI_FORMAT, UINT) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC*) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput**) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS*) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT*) override { return E_NOTIMPL; }

    private:
        std::atomic<ULONG> refs_{1};
        std::atomic<unsigned> getDeviceCalls_{0};
        ComPtr<ID3D11Device> device_;
    };
}

int main()
{
    ComPtr<ID3D11Device> innerDevice, backingWrappedDevice;
    ComPtr<ID3D11DeviceContext> innerContext, wrappedContext, deferredContext;
    Require(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
        D3D11_SDK_VERSION, &innerDevice, nullptr, &innerContext)), "create inner WARP device");
    Require(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
        D3D11_SDK_VERSION, &backingWrappedDevice, nullptr, &wrappedContext)), "create wrapped WARP context");
    Require(SUCCEEDED(innerDevice->CreateDeferredContext(0, &deferredContext)), "create deferred context");

    WrappedDeviceDouble wrappedDevice(wrappedContext.Get());
    WrappedDeviceDouble mismatchedDevice(innerContext.Get());
    CountingInnerSwapChain innerSwapChain(innerDevice.Get());

    NativeUIContexts contexts;
    bool proxyActive = true;
    bool swapChainMatches = true;
    auto route = [&](REFIID iid, void** outDevice) -> HRESULT {
        return RouteSwapChainGetDevice(
            [&](REFIID queryIid, void** queryOut) -> HRESULT {
                if (!queryOut) { return E_POINTER; }
                *queryOut = nullptr;
                if (!proxyActive || !swapChainMatches) { return E_NOINTERFACE; }
                return contexts.QueryGameDevice(queryIid, queryOut);
            },
            &innerSwapChain, iid, outDevice);
    };

    Require(!contexts.RegisterGameContext(nullptr), "null context is rejected");
    Require(!contexts.RegisterGameContext(deferredContext.Get()), "deferred context is rejected");
    Require(!contexts.RegisterGameDevice(&wrappedDevice), "device cannot register before game context");

    // Before device registration, RouteSwapChainGetDevice falls back to inner_->GetDevice().
    {
        ComPtr<ID3D11Device> queried;
        Require(route(IID_PPV_ARGS(&queried)) == S_OK && queried.Get() == innerDevice.Get(),
            "before device registration, RouteSwapChainGetDevice falls back to inner swapchain");
        Require(innerSwapChain.GetDeviceCalls() == 1, "inner swapchain GetDevice was called once before registration");
        Require(route(__uuidof(ID3D11Device), nullptr) == E_POINTER,
            "null output pointer fails with E_POINTER");
        Require(innerSwapChain.GetDeviceCalls() == 1, "null output pointer does not touch inner swapchain");
    }

    Require(contexts.RegisterGameContext(wrappedContext.Get()), "immediate game context registers");
    Require(contexts.Contains(innerContext.Get(), innerContext.Get()), "host context stays admitted");
    Require(contexts.Contains(innerContext.Get(), wrappedContext.Get()), "wrapped game context is admitted");
    Require(!contexts.Contains(innerContext.Get(), deferredContext.Get()), "unregistered context stays rejected");

    Require(!contexts.RegisterGameDevice(nullptr), "null device is rejected");
    Require(!contexts.RegisterGameDevice(&mismatchedDevice),
        "device whose immediate context does not match the hooked game context is rejected");
    Require(contexts.GameDevice().Get() == nullptr, "rejected device leaves slot empty");

    Require(contexts.RegisterGameDevice(&wrappedDevice), "matching wrapped game device registers");
    Require(contexts.GameDevice().Get() == &wrappedDevice, "registered device matches");
    Require(wrappedDevice.RefCount() == 2, "registered device is retained");

    // Active registered route returns the wrapped game device without calling inner_->GetDevice().
    {
        ComPtr<ID3D11Device> queried;
        Require(route(IID_PPV_ARGS(&queried)) == S_OK && queried.Get() == &wrappedDevice,
            "RouteSwapChainGetDevice returns the registered wrapped game device");
        Require(innerSwapChain.GetDeviceCalls() == 1, "inner swapchain GetDevice is bypassed on routed ID3D11Device");
        Require(wrappedDevice.RefCount() == 3, "routed ID3D11Device AddRefs the returned device");

        ComPtr<ID3D11DeviceContext> overlayContext;
        queried->GetImmediateContext(&overlayContext);
        Require(overlayContext.Get() == wrappedContext.Get(),
            "overlay calling swapChain->GetDevice()->GetImmediateContext() reaches the hooked game context");
        Require(contexts.Contains(innerContext.Get(), overlayContext.Get()),
            "returned overlay context is admitted by NativeUIContexts");
    }
    Require(wrappedDevice.RefCount() == 2, "caller release drops its reference cleanly");

    // Inactive proxy or non-matching swapchain falls back to inner_->GetDevice().
    {
        proxyActive = false;
        ComPtr<ID3D11Device> queried;
        Require(route(IID_PPV_ARGS(&queried)) == S_OK && queried.Get() == innerDevice.Get(),
            "inactive proxy falls back to inner swapchain");
        Require(innerSwapChain.GetDeviceCalls() == 2, "inactive proxy calls inner GetDevice");
        proxyActive = true;

        swapChainMatches = false;
        queried.Reset();
        Require(route(IID_PPV_ARGS(&queried)) == S_OK && queried.Get() == innerDevice.Get(),
            "foreign swapchain falls back to inner swapchain");
        Require(innerSwapChain.GetDeviceCalls() == 3, "foreign swapchain calls inner GetDevice");
        swapChainMatches = true;
    }

    // Unsupported wrapper IID returns E_NOINTERFACE and falls back to inner_->GetDevice().
    {
        ComPtr<IDXGIDevice> dxgiDevice;
        Require(route(IID_PPV_ARGS(&dxgiDevice)) == S_OK && dxgiDevice != nullptr,
            "unsupported wrapper IID falls back to inner_->GetDevice()");
        Require(innerSwapChain.GetDeviceCalls() == 4, "unsupported IID invoked inner swapchain fallback");
    }

    // Failures other than E_NOINTERFACE propagate without falling back to inner_->GetDevice().
    {
        ComPtr<ID3D11Device> queried;
        const HRESULT propagated = RouteSwapChainGetDevice(
            [](REFIID, void**) -> HRESULT { return E_OUTOFMEMORY; },
            &innerSwapChain, IID_PPV_ARGS(&queried));
        Require(propagated == E_OUTOFMEMORY && !queried,
            "non-E_NOINTERFACE host errors propagate directly");
        Require(innerSwapChain.GetDeviceCalls() == 4,
            "non-E_NOINTERFACE host errors do not fall back to inner swapchain");
    }

    // ENB-like wrapper whose QueryInterface unwraps back to the inner host device.
    {
        WrappedDeviceDouble unwrappingDevice(wrappedContext.Get(), innerDevice.Get());
        Require(contexts.RegisterGameContext(wrappedContext.Get()), "register wrapped context for unwrapping wrapper");
        Require(contexts.RegisterGameDevice(&unwrappingDevice), "register unwrapping wrapper device");
        Require(unwrappingDevice.RefCount() == 2, "unwrapping wrapper is retained");

        ComPtr<ID3D11Device> queried;
        Require(route(IID_PPV_ARGS(&queried)) == S_OK && queried.Get() == &unwrappingDevice,
            "RouteSwapChainGetDevice(ID3D11Device) preserves wrapper instead of unwrapping through QueryInterface");
        Require(innerSwapChain.GetDeviceCalls() == 4, "unwrapping wrapper route does not hit inner swapchain");
        Require(unwrappingDevice.RefCount() == 3, "direct ID3D11Device return AddRefs the wrapper");

        ComPtr<ID3D11DeviceContext> overlayContext;
        queried->GetImmediateContext(&overlayContext);
        Require(overlayContext.Get() == wrappedContext.Get(),
            "overlay calling GetDevice()->GetImmediateContext() on ENB-like wrapper reaches hooked game context");

        // Other IIDs still delegate through QueryInterface cleanly.
        ComPtr<IDXGIDevice> dxgiDevice;
        Require(route(IID_PPV_ARGS(&dxgiDevice)) == S_OK && dxgiDevice != nullptr,
            "non-ID3D11Device IIDs still delegate through QueryInterface");
        Require(innerSwapChain.GetDeviceCalls() == 4, "delegated IDXGIDevice succeeds without inner fallback");

        ComPtr<IUnknown> backingUnknown, wrapperUnknown;
        Require(SUCCEEDED(innerDevice->QueryInterface(IID_PPV_ARGS(&backingUnknown))), "query inner IUnknown");
        Require(route(IID_PPV_ARGS(&wrapperUnknown)) == S_OK && wrapperUnknown.Get() == backingUnknown.Get(),
            "IUnknown preserves existing QueryInterface delegation");

        queried.Reset();
        Require(unwrappingDevice.RefCount() == 2, "releasing queried wrapper drops its reference cleanly");
        contexts.ResetAfterRetirement();
        Require(unwrappingDevice.RefCount() == 1, "retirement releases unwrapping wrapper cleanly");
        Require(contexts.RegisterGameContext(wrappedContext.Get()) && contexts.RegisterGameDevice(&wrappedDevice),
            "restore wrapped pair for remaining checks");
    }

    // Concurrent GetDevice lookups racing with registration/reset stay reference-safe.
    {
        std::atomic<bool> stop{false};
        std::thread reader([&] {
            while (!stop.load(std::memory_order_acquire)) {
                ComPtr<ID3D11Device> dev;
                const HRESULT hr = contexts.QueryGameDevice(IID_PPV_ARGS(&dev));
                Require((hr == S_OK && dev.Get() == &wrappedDevice) || (hr == E_NOINTERFACE && !dev),
                    "concurrent QueryGameDevice returns either the registered wrapper or E_NOINTERFACE");
            }
        });
        for (int i = 0; i < 1000; ++i) {
            contexts.ResetAfterRetirement();
            Require(contexts.RegisterGameContext(wrappedContext.Get()), "concurrent re-register context");
            Require(contexts.RegisterGameDevice(&wrappedDevice), "concurrent re-register device");
        }
        stop.store(true, std::memory_order_release);
        reader.join();
        Require(wrappedDevice.RefCount() == 2, "concurrent lookups preserve exact refcount");
    }

    // Re-registering a different game context clears the previous device binding.
    Require(contexts.RegisterGameContext(innerContext.Get()), "re-registering context succeeds");
    Require(contexts.GameDevice().Get() == nullptr, "re-registering context clears game device");
    Require(wrappedDevice.RefCount() == 1, "re-registering context releases stale game device");

    Require(contexts.RegisterGameContext(wrappedContext.Get()) && contexts.RegisterGameDevice(&wrappedDevice),
        "re-register wrapped pair");
    contexts.ResetAfterRetirement();
    Require(contexts.GameContext() == nullptr && contexts.GameDevice().Get() == nullptr,
        "ResetAfterRetirement clears both device and context");
    Require(wrappedDevice.RefCount() == 1, "ResetAfterRetirement releases game device");
    {
        ComPtr<ID3D11Device> queried;
        Require(route(IID_PPV_ARGS(&queried)) == S_OK && queried.Get() == innerDevice.Get(),
            "after retirement, RouteSwapChainGetDevice falls back to inner swapchain");
        Require(innerSwapChain.GetDeviceCalls() == 5, "post-retirement fallback calls inner GetDevice");
    }

    std::puts("PASS NativeUIContexts game device registration, synchronization, routing, fallback and retirement");
    return 0;
}
