#pragma once

// The render-state model (render-thread plan, Phase 4): what frames read
// instead of live objects. This step: the model-matrix arena.
//
// GetModelMatrix (iRenderable vtable slot 18, patched per class the first
// time cRenderList::Add sees it) and iRenderable::GetInvModelMatrix (one
// implementation, detoured) answer:
//  - on the main thread while the render list is built: with a copy in the
//    back arena (so the list's stored pointers lead to copies);
//  - inside a frame: from the front arena, interpolated for the frame;
//  - anywhere else (the tick): as the game does.

#include "presentation_clock.h"
#include "rigid_transform.h"

#include <array>
#include <cstdint>
#include <string>

namespace pofps::render_state {

// invModelMatrixTrampoline: the original iRenderable::GetInvModelMatrix
// (MinHook trampoline).
void Configure(bool enabled) noexcept;
[[nodiscard]] bool Enabled() noexcept;

void SetInvModelMatrixOriginal(void* trampoline) noexcept;
void* InvModelMatrixDetour() noexcept;

// Main thread.
void OnRenderListAdd(void* object) noexcept;
void BeginRenderList(std::uint64_t tickSerial) noexcept;
// Main thread: the list is built, nothing frames see has changed yet.
void FinishRenderList() noexcept;
// Frames draw what was built last. No frame may be drawing and the main thread
// may not be building or ticking; on whichever thread holds the world then.
void PublishRenderList() noexcept;

// The thread drawing the frame, around cScene::Render.
void BeginFrame(const clock::Sample& sample) noexcept;
void EndFrame() noexcept;

// --- The camera proxy and the frame's scene render ---------------------
//
// The frame draws with a render-owned copy of the scene's camera (a byte copy
// made once; its plain fields and update flags refreshed from the live camera
// every frame), never with the live camera the tick moves. The camera runtime
// writes the interpolated pose into the copy (camera::Runtime::SetWriteTarget).
// cScene::Render is drawn by the plugin with the copy: RenderWorld, the
// updater's OnPostSceneDraw, post effects, the drawer and OnPostGUIDraw, the
// calls read out of cScene::Render's own code (verified byte for byte).

// sceneRender: cScene::Render (the mapped address).
[[nodiscard]] bool ConfigureCamera(bool enabled, void* sceneRender) noexcept;
[[nodiscard]] bool CameraProxyEnabled() noexcept;
// Frame thread: the proxy refreshed from the live camera, or null.
[[nodiscard]] void* RefreshCameraProxy(void* liveCamera) noexcept;
// With the tick running beside frames (Phase 7), the proxy is refreshed from a
// copy of the live camera taken when the list is published, under the same
// conditions as PublishRenderList.
void PublishCamera(void* liveCamera) noexcept;
// Frame thread: draws cScene::Render with the proxy. False when the scene is
// not a 3D scene with a camera (the caller runs the original then).
[[nodiscard]] bool RenderScene(void* scene, void* updater, float frameTime, void* proxy) noexcept;

// --- Two render lists --------------------------------------------------
//
// The main thread builds each list into the back list (the plugin's copy of
// cRenderer3D::UpdateRenderList, the engine's calls read out of its verified
// code) and publishes it to the renderer and post effects; frames draw the
// front list. Needs the camera proxy (frames set the renderer's frustum from
// it).
[[nodiscard]] bool ConfigureLists(bool enabled) noexcept;
[[nodiscard]] bool ListsEnabled() noexcept;
// Main thread, in cScene::UpdateRenderList's place. False: not a 3D scene to
// build (the caller runs the original).
[[nodiscard]] bool UpdateRenderList(void* scene, float frameTime) noexcept;
// Frame thread: the renderer's render-settings frustum from the frame camera.
void SetFrameFrustum(void* scene, void* camera) noexcept;

// --- Light proxies -------------------------------------------------------
//
// Frames draw with copies of the list's lights (render_state_lights.cpp),
// interpolated between ticks, and with copies of their shadow casters' bounding
// volumes. Needs the arena and the two lists.
[[nodiscard]] bool ConfigureLights(bool enabled) noexcept;
[[nodiscard]] bool LightsEnabled() noexcept;
struct Hook {
    void* target = nullptr;
    void* detour = nullptr;
    void** original = nullptr;
    const wchar_t* name = L"";
};
// The functions to detour for them.
[[nodiscard]] std::array<Hook, 3> LightHooks() noexcept;

// --- Particle emitters, billboards and beams -----------------------------
//
// Copied with the list (render_state_effects.cpp); frames move the copies
// between ticks and build the emitters' vertices from them. Needs the arena,
// the two lists and the camera proxy. While on, the engine's emitter
// UpdateGraphics must not run on the main thread: the caller detours
// EmitterUpdateGraphicsTarget, hands over its trampoline and skips the call.
[[nodiscard]] bool ConfigureEffects(bool enabled) noexcept;
[[nodiscard]] bool EffectsEnabled() noexcept;
[[nodiscard]] Hook EffectHook() noexcept;
[[nodiscard]] void* EmitterUpdateGraphicsTarget() noexcept;
void SetEmitterUpdateGraphics(void* trampoline) noexcept;
// Frame thread, once the frame's camera is final and before it draws.
// moveParticles: interpolate the particles' positions, not only the camera.
void PresentEffects(void* camera, const clock::Sample& sample, float frameTime,
                    bool moveParticles) noexcept;

// --- Skinning -------------------------------------------------------------
//
// Frames skin the list's animated meshes from copied bone matrices
// (render_state_skinning.cpp). Needs the arena and the two lists. The caller
// detours SubMeshUpdateGraphicsTarget, hands over its trampoline, and calls the
// engine's function only when CaptureSkinned returns false.
[[nodiscard]] bool ConfigureSkinning(bool enabled) noexcept;
[[nodiscard]] bool SkinningEnabled() noexcept;
[[nodiscard]] void* SubMeshUpdateGraphicsTarget() noexcept;
void SetSubMeshUpdateGraphics(void* trampoline) noexcept;
[[nodiscard]] bool CaptureSkinned(void* subMesh) noexcept;
struct SkinningKinds {
    bool hands = true;
    bool world = true;
    bool ragdoll = true;
};
// Frame thread, before the frame draws. interpolate: which kinds of mesh move
// between ticks; the others are shown as the tick left them.
void PresentSkinning(void* camera, const clock::Sample& sample, float frameTime,
                     const SkinningKinds& interpolate) noexcept;

// --- The GUI queue and the item glow (Phase 5) ----------------------------
//
// In play, cUpdater::OnDraw runs once per tick on the main thread; frames draw
// copies of what it queued (render_state_gui.cpp), and the item glow from a
// list of the glowing items. Needs the arena, the two lists and the proxy.
struct GuiCursor {
    float x = 0.0F;  // where the tick drew the pointer (the 800x600 GUI space)
    float y = 0.0F;
    bool mouse = false;  // a GUI pointer the mouse moves, with this sensitivity
    float sensitivity = 0.0F;
};
using UpdaterDrawFn = void (*)(void* updater);
[[nodiscard]] bool ConfigureGui(bool enabled) noexcept;
[[nodiscard]] bool GuiEnabled() noexcept;
[[nodiscard]] std::array<Hook, 3> GuiHooks() noexcept;
// Main thread, before a render list is built: the game's cInit.
void SetGameInit(void* init) noexcept;
// Main thread, after the render list: runs onDraw and keeps what it queued,
// for PublishRenderList. False when the game is not in play (a menu, a loading
// screen): nothing was run, and frames will run OnDraw themselves.
bool BuildGui(void* updater, UpdaterDrawFn onDraw, const GuiCursor& cursor) noexcept;
// The published queue's pointer, or null when frames run OnDraw (not in play).
[[nodiscard]] const GuiCursor* FrontGuiCursor() noexcept;
// Frame thread, before the frame draws: how far its pointer is from there.
void SetGuiPointerShift(float x, float y) noexcept;
// Frame thread: hands the published queue to the game's own drawer, for a
// frame drawn by the original cScene::Render.
void QueueGuiForGame() noexcept;

// --- The player's hands ---------------------------------------------------
//
// Main thread: an entity cPlayerHands::Update placed, in the tick it belongs to.
void MarkHandsEntity(const void* entity, std::uint64_t tickSerial) noexcept;
// Frame thread, after BeginFrame: moves the hands with the mouse-previewed camera.
void CorrectHands(const transform::Matrix& correction) noexcept;

// --- Deferred deletion (Phase 6) ----------------------------------------
//
// Each routed renderable class's deleting destructor (vtable slot 4, and the
// primary vtable of lights and particle emitters) is patched too: on the main thread, while deferral is active, a deletion is
// queued until the caller flushes: after the next list is published (no list
// frames draw refers to the object then), or when deferral stops.
void ConfigureDeferredDeletes(bool enabled) noexcept;
// Main thread: on while the render thread's frame loop runs.
void SetDeferredDeletesActive(bool active) noexcept;
void FlushDeferredDeletes() noexcept;

// --- The tick beside the frames (Phase 7) -------------------------------
//
// What the main thread may do in a tick that frames cannot run beside. The
// callback takes the world lock when a tick runs without it, before the call
// goes through (for a load: before the file is read).
enum class Conflict : int { load, unload, drawScene, container, timer, count };
using EscalateFn = void (*)(Conflict conflict);
// Needs everything above. False when something is missing or the code differs.
// Before ConfigureConcurrent: every copy is configured and the code matches.
[[nodiscard]] bool ConcurrentAvailable() noexcept;
// Every part of the render state off, as if never configured. Before hooks.
void ConfigureNothing() noexcept;
[[nodiscard]] bool ConfigureConcurrent(bool enabled, EscalateFn escalate) noexcept;
[[nodiscard]] bool ConcurrentConfigured() noexcept;
[[nodiscard]] std::array<Hook, 4> ConcurrentHooks() noexcept;
// Frames draw a published list and GUI queue, nothing live.
[[nodiscard]] bool FramesUseCopiesOnly() noexcept;

[[nodiscard]] std::wstring ReportLine();

} // namespace pofps::render_state
