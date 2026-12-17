#pragma once

// Recorded test sessions in the game (render-thread plan, Phase 0).
//
// Record: from the main menu the plugin loads one save (from a session save
// folder, so autosaves never reach the player's slots), then stores every
// value the game takes from SDL in each tick. Play: the same load, then the
// recorded values instead of live input, with rand() seeded identically at the
// start of every tick. Both write the camera pose after every tick; playback
// compares it with the recording's and quits when the recording ends.
//
// Everything here runs on the game's main thread, called from the telemetry
// detours.

#include <cstdint>
#include <string>

namespace pofps::session {

enum class Mode { off, record, play };

struct Settings {
    Mode mode = Mode::off;
    std::wstring input;        // record: written; play: read
    std::wstring track;        // record: written; play: the recording's, read
    std::wstring playedTrack;  // play: this run's track, written
    std::wstring result;       // key=value summary, written at the end
    std::wstring saveDir;      // replaces the save handler's folder
    std::wstring load;         // passed to LoadGameFromFile, relative to saveDir
    std::uint32_t seed = 1;
    std::string autoInput;     // record: scripted input (session_format.h)
    double autoRecordSeconds = 0.0;  // record: stop after this long (0: F11)
    bool quitAtEnd = true;
    int menuTicks = 120;       // ticks in the main menu before the load
    double frameCap = 0.0;     // frames per second, for capped measurements (0: none)
};

[[nodiscard]] Settings LoadSettings(const std::wstring& iniPath);
[[nodiscard]] const wchar_t* ModeName(Mode mode) noexcept;

// Game access the session needs. Filled from the target mapping.
struct GameAccess {
    void* mainMenuSetActive = nullptr;        // cMainMenu::SetActive(bool)
    void* saveHandlerLoadGameFromFile = nullptr;  // cSaveHandler::LoadGameFromFile(const tWString&)
    std::ptrdiff_t initSaveHandler = 0;       // cInit::mpSaveHandler
    std::ptrdiff_t initMainMenu = 0;          // cInit::mpMainMenu
    std::ptrdiff_t mainMenuActive = 0;        // cMainMenu::mbActive
    std::ptrdiff_t saveHandlerSaveDir = 0;    // cSaveHandler::msSaveDir
};

using PollEventFn = int(__cdecl*)(void* event);
using RelativeMouseFn = std::uint8_t(__cdecl*)(int* x, int* y);

// False (with the reason) when the session cannot run; the game then runs
// normally.
[[nodiscard]] bool Configure(const Settings& settings, const GameAccess& access,
                             std::wstring& error);
[[nodiscard]] bool Enabled() noexcept;

void OnGameRunBegin(void* game) noexcept;
void OnGameRunEnd() noexcept;
// Around cUpdater::Update. buttonHandler may be null before its first update.
void OnTickBegin(void* buttonHandler) noexcept;
void OnTickEnd() noexcept;

// SDL_PollEvent. True when the session produced the result.
[[nodiscard]] bool PollEvent(void* event, PollEventFn original, int& result) noexcept;
// SDL_GetRelativeMouseState during playback: true with the recorded values.
[[nodiscard]] bool ReplayRelativeMouse(RelativeMouseFn original, int& x, int& y,
                                       std::uint8_t& buttons) noexcept;
// SDL_GetRelativeMouseState during recording: adds scripted counts to what
// the game is about to receive and records it.
void RecordRelativeMouse(int& x, int& y, std::uint8_t buttons) noexcept;

// Right before SDL_GL_SwapBuffers, on the drawing thread: waits for the frame's
// slot when [Session] FrameCap is set. For tests: works without a session too,
// so that playing by hand can use the same cap as the replays.
void SetFrameCap(double framesPerSecond) noexcept;
void WaitFrameCap() noexcept;

// Session tick for the frame trace (-1 outside a running session) and F9 count.
[[nodiscard]] std::int64_t CurrentTick() noexcept;
[[nodiscard]] std::uint32_t Markers() noexcept;

} // namespace pofps::session
