#pragma once

// Mouse motion from raw input instead of SDL's cursor warping.
//
// In relative mode SDL 1.2 (windib) turns every WM_MOUSEMOVE into "position in
// the message minus window centre" and warps the cursor back to the centre. A
// mouse report already queued when the warp happens still carries a position
// measured from before it, so that motion is counted again and the view jumps.
// The more often events are pumped and the higher the mouse's polling rate,
// the more often it happens: with this game's SDL.dll, at 330 pumps per second
// and 1000 Hz, SDL reports about 1.6 times the real motion.
//
// Here a thread of the plugin receives raw input, and every read of SDL's
// relative mouse state returns that motion instead. SDL still handles its own
// messages and keeps the cursor in the window; its counts only drain. Raw
// counts are scaled by the Windows pointer speed, as the cursor's were;
// Windows' pointer acceleration ("Enhance pointer precision") does not apply.
//
// Off (SDL's counts pass through) when the SDL build is not the one examined,
// while SDL is not in relative mode, while no window of the game's process is
// in the foreground, and for good if raw input stops arriving while SDL still
// sees motion.

#include <Windows.h>

#include <cstdint>
#include <string>

namespace pofps::raw_mouse {

// Scaled motion not handed over yet; fractions are kept.
class Accumulator {
  public:
    void Add(double x, double y) noexcept;
    // Whole counts since the last call; the rest stays for the next one.
    void Take(int& x, int& y) noexcept;
    void Clear() noexcept;

  private:
    double x_ = 0.0;
    double y_ = 0.0;
};

// Cursor pixels per mouse count for a SPI_GETMOUSESPEED value (1 to 20),
// without acceleration.
[[nodiscard]] double PointerSpeedScale(int speed) noexcept;

using RelativeMouseFn = std::uint8_t(__cdecl*)(int*, int*);

// sdlFunction: any address inside SDL.dll. Checks the build and starts the
// thread. Returns false, changing nothing, when either fails.
[[nodiscard]] bool Install(const void* sdlFunction, std::wstring& error) noexcept;
[[nodiscard]] bool Installed() noexcept;

// Every read of SDL's relative state goes through here (one thread: the
// game's). Calls original, which drains SDL's own counts and gives the
// buttons, then puts the raw motion in their place when it applies.
std::uint8_t Read(RelativeMouseFn original, int* x, int* y) noexcept;

// Counts given and what SDL would have given while active, and the state.
[[nodiscard]] std::wstring ReportLine();

} // namespace pofps::raw_mouse
