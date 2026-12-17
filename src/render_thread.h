#pragma once

// The game's OpenGL context on a thread of its own (render-thread plan,
// Phase 2).
//
// Once the game is in play, the main thread hands its GL context to a render
// thread and takes a second context that shares the first one's objects (an
// upload context: textures, vertex buffers and programs it creates or fills
// are visible to the render thread after a fence). The main thread hands each
// render call over (cScene::Render, SwapBuffers, FetchOcclusionQueries) and
// waits for it; in this phase nothing overlaps.
//
// Every other slot of the low-level graphics object (cLowLevelGraphicsSDL) is
// guarded: when the main thread calls one while the render thread owns the
// context (a loading screen draws and swaps from inside the tick, for
// example), the context moves back to the main thread first and the game runs
// serially until enough frames pass without such a call. That is the serial
// path, taken automatically, and each guarded slot is logged once with its
// caller: the GL census of what the main thread does outside the render.

#include <cstdint>
#include <string>

namespace pofps::render_thread {

struct Settings {
    bool enabled = false;
    // Frames in a row without a guarded main-thread call before the context
    // moves (again) to the render thread.
    int activateFrames = 60;
    // Busy-wait before sleeping, on each side of a hand-over.
    int mainSpinMicroseconds = 50;
    int renderSpinMicroseconds = 300;
    // Phase 3: the render thread draws frames on its own loop (under the
    // world lock), the main thread only ticks.
    bool loop = false;
    // Phase 7: in play, ticks run beside the frames.
    bool concurrent = false;
    // How late frames show the world, in milliseconds; below 0: as late as
    // the ticks' results come.
    double presentDelayMs = -1.0;
    // What frames draw from copies. Every key defaults to [RenderThread]
    // Enabled; single ones are switched for tests only.
    bool arena = false;
    bool deferDeletes = false;
    bool cameraProxy = false;
    bool twoLists = false;
    bool lights = false;
    bool effects = false;
    bool skinning = false;
    bool gui = false;
    // Tests: move the context to the main thread every N ticks (as a load
    // does), and count every Nth occlusion query result as lost.
    int stressMoves = 0;
    int testLostQueries = 0;

    // The mode the plugin ships: all of it, or none.
    [[nodiscard]] bool Complete() const noexcept {
        return enabled && loop && concurrent && arena && deferDeletes && cameraProxy &&
               twoLists && lights && effects && skinning && gui;
    }
};

[[nodiscard]] Settings LoadSettings(const std::wstring& iniPath);

void Configure(const Settings& settings) noexcept;
[[nodiscard]] bool Enabled() noexcept;

// cGame::Run start and end (main thread). The end moves the context back so
// the game's shutdown runs with it.
void OnGameRunBegin(void* game) noexcept;
void OnGameRunEnd() noexcept;

// Main thread, at every cScene::Render, before the call: patches the guards on
// first use and moves the context to the render thread when it may.
void BeforeSceneRender() noexcept;

// True when the render thread owns the context; calls from the main thread
// must then be handed over.
[[nodiscard]] bool Active() noexcept;

using Call = void (*)(void* context);
// Main thread: runs `call(context)` on the render thread and waits. False
// (nothing run) when the render thread does not own the context.
[[nodiscard]] bool RunOnRenderThread(Call call, void* context) noexcept;

// Main thread: brackets a render call that runs on the main thread itself
// (the serial path), so the low-level graphics calls inside it do not count
// as calls from outside the render.
void EnterInlineRenderCall() noexcept;
void LeaveInlineRenderCall() noexcept;

// --- Phase 3: the render thread's own frame loop -------------------------
//
// With the loop on, the render thread draws frames back to back by calling
// the frame function under the world lock; the main thread takes the lock for
// its ticks (and render-list update) and otherwise leaves the render thread
// alone. Requests (context moves, hand-overs) are served between frames. A
// context move back to the main thread stops the loop.

using FrameFn = void (*)();
// frame runs under the world lock; present (the swap) after it is released.
void SetFrameFunction(FrameFn frame, FrameFn present) noexcept;
// Main thread, while it holds the world lock. False unless the render thread
// owns the context.
[[nodiscard]] bool StartLoop() noexcept;
[[nodiscard]] bool LoopActive() noexcept;
[[nodiscard]] bool LoopConfigured() noexcept;
// Called on the main thread right after the loop stops (a context move back:
// a load, a loading screen); deferred work tied to the loop ends there.
void SetLoopStoppedCallback(void (*callback)()) noexcept;
void MainAcquireWorld() noexcept;
void MainReleaseWorld() noexcept;
[[nodiscard]] bool MainHoldsWorld() noexcept;
[[nodiscard]] bool OnMainThread() noexcept;
// Main thread, early in a tick: the test of [RenderThread] StressMoves.
void StressMove() noexcept;
// Phase 7, for what a tick did without the lock. Main thread: the GL work
// issued so far comes before what the render thread does after the wait.
void PlaceWorldFence() noexcept;
// Render thread.
void WaitWorldFence() noexcept;
// Render thread: SwapBuffers of the game's low-level graphics object.
void SwapOnThisThread() noexcept;

// One line for the telemetry report (counters since the last line).
[[nodiscard]] std::wstring ReportLine();

} // namespace pofps::render_thread
