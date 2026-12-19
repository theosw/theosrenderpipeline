#pragma once
#include "FrameGen/NeuralObjectCapture.h"
#include <atomic>

namespace TheosRenderPipeline::NeuralObjects
{
    void Install();
    void Configure(bool enabled);
    void ConfigureWarp(bool firstPerson, bool thirdPerson = false);
    bool CurrentFirstPerson();
    bool CurrentPlayer();
    bool Active();
    bool WarpActive();
    void ResetAfterRetirement();
    void RecordDraw(ID3D11DeviceContext* context, const std::function<void()>& draw);
    void RecordWarpDraw(ID3D11DeviceContext* context, const std::function<void()>& draw);
    ID3D11Texture2D* Current();
    ID3D11Texture2D* CurrentWarp();
    const char* Status();
    // Whether object rules can work: Skyrim 1.5.97/1.6.1170/GOG 1.6.1179 and no conflicting patch. The
    // hook itself installs only when a group is first switched on.
    bool Available();
}
