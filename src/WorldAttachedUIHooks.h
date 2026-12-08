#pragma once

namespace TheosRenderPipeline::WorldAttachedUI
{
    // Install engine entry detours (NiCamera::WorldPtToScreenPt3) during single-threaded
    // plugin startup so worker threads never race with live code patching.
    void InstallStartupHooks();

    // RAII scope around MenuManagerDrawInterfaceStart. Observes open Scaleform
    // gameplay menus and, while enabled on the dedicated native-UI route,
    // routes allowlisted world-attached menus and HUD Menu floating markers
    // into NvidiaHost's world-UI render target.
    class ScopedInterfaceDraw
    {
    public:
        ScopedInterfaceDraw();
        ~ScopedInterfaceDraw();
        ScopedInterfaceDraw(const ScopedInterfaceDraw&) = delete;
        ScopedInterfaceDraw& operator=(const ScopedInterfaceDraw&) = delete;

    private:
        bool active_{};
    };
}
