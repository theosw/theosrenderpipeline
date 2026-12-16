#include <PCH.h>
#include "OverlayGameInput.h"
#include "OverlayUI.h"
#include "FrameGen/Reflex2CameraPredictor.h"

namespace TheosRenderPipeline::Overlay
{
    namespace
    {
        class GameInput final : public RE::BSTEventSink<RE::InputEvent*>
        {
        public:
            RE::BSEventNotifyControl ProcessEvent(RE::InputEvent* const* events,
                RE::BSTEventSource<RE::InputEvent*>*) override
            {
                const auto pressed = CollectGameHotkeyPresses(events ? *events : nullptr, RE::INPUT_DEVICE::kKeyboard);
                // Even an empty batch closes the previous matching interval.
                OverlayUI::GetSingleton()->ObserveGameHotkeys(pressed);
                if (const int wheel = CollectGameWheel(events ? *events : nullptr, RE::INPUT_DEVICE::kMouse,
                        RE::BSWin32MouseDevice::Keys::kWheelUp, RE::BSWin32MouseDevice::Keys::kWheelDown)) {
                    OverlayUI::GetSingleton()->ObserveGameWheel(wheel);
                }
                TheosRenderPipeline::Reflex2::RawMouseInput::Get().OnGameInputPoll();
                return RE::BSEventNotifyControl::kContinue;
            }
        };
    }

    void RegisterGameInput()
    {
        static GameInput sink;
        static bool registered = false;
        if (registered) { return; }
        if (auto* manager = RE::BSInputDeviceManager::GetSingleton()) {
            manager->AddEventSink(&sink);
            registered = true;
            logger::info("[Overlay Input] Skyrim keyboard event sink registered");
        } else {
            logger::warn("[Overlay Input] Skyrim input manager unavailable; window hotkeys remain active");
        }
    }
}
