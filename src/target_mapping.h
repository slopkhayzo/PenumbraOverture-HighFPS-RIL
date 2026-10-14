#pragma once

#include <Windows.h>

#include <string>

namespace pofps::target {

struct Mapping {
    void* gameRun = nullptr;
    void* logicTimerReset = nullptr;
    void* logicTimerEndUpdateLoop = nullptr;
    void* logicTimerGetStepSize = nullptr;
    void* logicTimerWantUpdate = nullptr;
    void* updaterUpdate = nullptr;
    void* updaterOnDraw = nullptr;
    void* updaterOnPostBufferSwap = nullptr;
    void* sceneUpdateRenderList = nullptr;
    void* sceneRender = nullptr;
    void* cameraSetPosition = nullptr;
    void* cameraSetPitch = nullptr;
    void* cameraSetYaw = nullptr;
    void* cameraSetRoll = nullptr;
    void* nodeSetMatrix = nullptr;
    void* nodeDestructor = nullptr;
    void* playerHandsUpdate = nullptr;
    void* entitySetMatrix = nullptr;
    void* meshGetModelMatrix = nullptr;
    void* meshUpdateGraphics = nullptr;
    void* subMeshUpdateGraphics = nullptr;
    void* particleEmitterUpdateGraphics = nullptr;
    void* renderableGetInvModelMatrix = nullptr;
    void* rendererPostEffectsRenderMotionBlur = nullptr;
    void* rendererPostEffectsRenderImageTrail = nullptr;
    void* buttonHandlerUpdate = nullptr;
    void* mouseSdlUpdate = nullptr;
    void* playerAddYaw = nullptr;
    void* playerAddPitch = nullptr;
    void* sdlGetTicks = nullptr;
    void* sdlGlSwapBuffers = nullptr;
    void* sdlPollEvent = nullptr;
    void* sdlGetRelativeMouseState = nullptr;
    void* sdlPumpEvents = nullptr;
    void* newtonUpdate = nullptr;
};

[[nodiscard]] bool ResolveInitialLoopMapping(HMODULE executable,
                                             Mapping& mapping,
                                             std::wstring& error) noexcept;

} // namespace pofps::target
