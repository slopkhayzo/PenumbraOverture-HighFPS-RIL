#pragma once

// Per-frame trace for judder measurements (render-thread plan, Phase 0).
//
// One row per presented frame (between two SDL_GL_SwapBuffers returns): the
// present interval, how many fixed ticks ran in the frame and how long the
// frame's parts took on the main thread, plus the presentation clock's shown
// time. Rows are buffered in chunks and written by a background thread, so no
// file I/O happens on the game's thread.

#include <cstdint>
#include <string>

namespace pofps::frame_trace {

enum class Part : int {
    tick = 0,        // cUpdater::Update (all fixed ticks of the frame)
    renderList = 1,  // cScene::UpdateRenderList
    onDraw = 2,      // cUpdater::OnDraw
    scene = 3,       // cScene::Render, including the plugin's interpolation
    swap = 4,        // SDL_GL_SwapBuffers
    // UpdateGraphics the render-list update runs (skinning, bone matrices,
    // particle vertices): a part of renderList.
    renderListGraphics = 5,
    count = 6,
};

[[nodiscard]] bool Start(const std::wstring& path) noexcept;
[[nodiscard]] bool Active() noexcept;

// Main thread only. Begin/End pairs may not nest for the same part.
void Begin(Part part) noexcept;
void End(Part part) noexcept;
void NoteTick() noexcept;
// Adds QPC ticks to a part directly (for parts timed piecewise).
void AddTicks(Part part, std::int64_t ticks) noexcept;
[[nodiscard]] std::int64_t Now() noexcept;
// Shown simulation time of the frame (seconds), NaN when not interpolated.
void NoteShownTime(double seconds) noexcept;
// Session tick (-1 outside a playing/recording session) and F9 markers.
void NoteSession(std::int64_t sessionTick, std::uint32_t markers) noexcept;
// Closes the frame; call right after the swap returns.
void EndFrame() noexcept;

// Writes what is buffered and stops the writer. Safe to call twice.
void Stop() noexcept;

} // namespace pofps::frame_trace
