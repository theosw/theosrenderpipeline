#pragma once

#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>
#include <mutex>

namespace TheosRenderPipeline
{
    // The inner swapchain can expose a different device and immediate-context
    // interface from the ones returned to Skyrim by an outer D3D11/ENB/ReShade
    // wrapper. Register those exact creation results, rather than admitting
    // arbitrary contexts or leaking the unhooked inner device from GetDevice.
    class NativeUIContexts
    {
    public:
        bool RegisterGameContext(ID3D11DeviceContext* context)
        {
            if (!context || context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) { return false; }
            Microsoft::WRL::ComPtr<ID3D11Device> staleDevice;
            {
                std::lock_guard lock(deviceMutex_);
                staleDevice = std::move(gameDevice_);
            }
            gameContext_ = context;
            return true;
        }

        bool RegisterGameDevice(ID3D11Device* device)
        {
            if (!device || !gameContext_) { return false; }
            Microsoft::WRL::ComPtr<ID3D11DeviceContext> immediate;
            device->GetImmediateContext(&immediate);
            if (!immediate || immediate.Get() != gameContext_.Get()) { return false; }
            Microsoft::WRL::ComPtr<ID3D11Device> previousDevice;
            {
                std::lock_guard lock(deviceMutex_);
                previousDevice = std::move(gameDevice_);
                gameDevice_ = device;
            }
            return true;
        }

        HRESULT QueryGameDevice(REFIID iid, void** outDevice) const
        {
            if (!outDevice) { return E_POINTER; }
            *outDevice = nullptr;
            Microsoft::WRL::ComPtr<ID3D11Device> device;
            {
                std::lock_guard lock(deviceMutex_);
                device = gameDevice_;
            }
            if (!device) { return E_NOINTERFACE; }
            // Outer D3D11 wrappers (such as ENB) can delegate QueryInterface to
            // the backing device, unwrapping themselves even for IID_ID3D11Device.
            // Return the registered game-facing ID3D11Device directly so callers
            // reach the hooked immediate context instead of the inner host one.
            if (iid == __uuidof(ID3D11Device)) {
                *outDevice = device.Detach();
                return S_OK;
            }
            return device->QueryInterface(iid, outDevice);
        }

        bool Contains(ID3D11DeviceContext* host, ID3D11DeviceContext* candidate) const
        {
            return host && candidate && (candidate == host || candidate == gameContext_.Get());
        }

        ID3D11DeviceContext* GameContext() const { return gameContext_.Get(); }
        Microsoft::WRL::ComPtr<ID3D11Device> GameDevice() const
        {
            std::lock_guard lock(deviceMutex_);
            return gameDevice_;
        }
        void ResetAfterRetirement()
        {
            Microsoft::WRL::ComPtr<ID3D11Device> retiredDevice;
            {
                std::lock_guard lock(deviceMutex_);
                retiredDevice = std::move(gameDevice_);
            }
            gameContext_.Reset();
        }

    private:
        mutable std::mutex deviceMutex_;
        Microsoft::WRL::ComPtr<ID3D11DeviceContext> gameContext_;
        Microsoft::WRL::ComPtr<ID3D11Device> gameDevice_;
    };

    // Shared routing boundary for GameSwapChain::GetDevice so production and
    // unit tests exercise the exact E_NOINTERFACE fallback contract.
    template <class QueryHostDevice>
    inline HRESULT RouteSwapChainGetDevice(
        QueryHostDevice&& queryHostDevice,
        IDXGISwapChain* inner,
        REFIID iid,
        void** outDevice)
    {
        if (!outDevice) { return E_POINTER; }
        *outDevice = nullptr;
        const HRESULT result = queryHostDevice(iid, outDevice);
        if (result != E_NOINTERFACE) { return result; }
        return inner ? inner->GetDevice(iid, outDevice) : E_NOINTERFACE;
    }
}
