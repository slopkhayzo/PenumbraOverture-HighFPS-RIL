#pragma once

// Frame captures for picture checks (render-thread plan, Phase 4).
//
// During a session, the first frame drawn after each capture tick shows that
// tick's state exactly (the presentation clock's alpha is forced to 1 for it),
// and right before its swap the back buffer is read: a hash goes to
// captures.csv for every capture tick, and listed ticks are also saved as BMP.
// Two runs of a recording can then be compared frame by frame; two plain runs
// give the noise floor (film grain, flicker and other time-driven effects).

#include <cstdint>
#include <string>
#include <vector>

namespace pofps::frame_capture {

struct Settings {
    std::wstring directory;            // empty: off
    std::uint32_t every = 0;           // hash every N session ticks (0: off)
    std::vector<std::uint32_t> images; // session ticks saved as BMP
};

[[nodiscard]] Settings LoadSettings(const std::wstring& iniPath);
void Configure(const Settings& settings) noexcept;
[[nodiscard]] bool Enabled() noexcept;

// Before the frame's presentation phase is evaluated: true when this frame is
// a capture frame (show `completedTicks` exactly: force alpha to 1).
// `completedTicks` = session ticks completed so far (session::CurrentTick).
[[nodiscard]] bool BeginFrame(std::int64_t completedTicks) noexcept;
// Right before the swap, on the thread that owns the GL context.
void BeforeSwap() noexcept;
// Right after it: what is drawn next goes to a framebuffer of the capture's.
void AfterSwap() noexcept;
void Stop() noexcept;

} // namespace pofps::frame_capture
