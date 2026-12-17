#include "session_runtime.h"

#include "guarded_memory.h"
#include "logger.h"
#include "session_format.h"

#include <Windows.h>

#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace pofps::session {
namespace {

// cGame (initial-loop ledger), cScene (camera runtime), cButtonHandler and
// cInit (mouse runtime), cMainMenu and cSaveHandler (the Continue button,
// research/analysis/session-start-functions.txt).
constexpr std::ptrdiff_t kGameDone = 0x00;
constexpr std::ptrdiff_t kGameScene = 0x3C;
constexpr std::ptrdiff_t kSceneActiveCamera = 0x64;
constexpr std::ptrdiff_t kCameraPosition = 0x04;
constexpr std::ptrdiff_t kCameraPitch = 0x20;
constexpr std::ptrdiff_t kCameraYaw = 0x24;
constexpr std::ptrdiff_t kButtonHandlerInit = 0x2C;
constexpr std::ptrdiff_t kMainMenuInit = 0x20;
constexpr int kMenuWaitLimitTicks = 60 * 180;
constexpr std::uint32_t kFlushTicks = 600;

enum class State { off, waitingForMenu, running, done };

// The game's MSVCP71 basic_string<unsigned short> (tWString), driven through
// the runtime's own exports so the plugin never depends on its layout.
using StringCtorFn = void*(__fastcall*)(void* self, void*, const wchar_t* text);
using StringDtorFn = void(__fastcall*)(void* self, void*);
using StringAssignFn = void*(__fastcall*)(void* self, void*, const wchar_t* text);
using StringCStrFn = const wchar_t*(__fastcall*)(const void* self, void*);
using SrandFn = void(__cdecl*)(unsigned int seed);
using SetActiveFn = void(__fastcall*)(void* menu, void*, bool active);
using LoadGameFn = void(__fastcall*)(void* handler, void*, const void* file);

struct Runtime {
    StringCtorFn stringCtor = nullptr;
    StringDtorFn stringDtor = nullptr;
    StringAssignFn stringAssign = nullptr;
    StringCStrFn stringCStr = nullptr;
    SrandFn srand = nullptr;
};

Settings g_settings{};
GameAccess g_access{};
Runtime g_runtime{};
State g_state = State::off;
void* g_game = nullptr;
std::uint32_t g_tick = 0;
int g_menuTicks = 0;
int g_waitTicks = 0;
bool g_insideTick = false;
std::uint32_t g_markers = 0;
bool g_stopRequested = false;
bool g_liveQuit = false;
std::uint64_t g_pollsOutsideTicks = 0;
std::uint32_t g_seed = 0;

Writer g_writer;
std::FILE* g_inputFile = nullptr;
Script g_script{};
std::deque<SdlEvent> g_scripted;

Player g_player;
std::vector<TrackPoint> g_recordedTrack;
TrackComparison g_comparison;
std::FILE* g_trackFile = nullptr;

std::wstring Narrow(const std::string& text) {
    return std::wstring(text.begin(), text.end());
}

// Paths and summaries here are ASCII; anything else becomes '?'.
std::string ToAscii(const std::wstring& text) {
    std::string out;
    out.reserve(text.size());
    for (const wchar_t c : text) {
        out.push_back(c < 0x80 ? static_cast<char>(c) : '?');
    }
    return out;
}

std::wstring ReadString(const std::wstring& ini, const wchar_t* key,
                        const wchar_t* fallback = L"") {
    std::array<wchar_t, 2048> buffer{};
    const DWORD length = GetPrivateProfileStringW(
        L"Session", key, fallback, buffer.data(),
        static_cast<DWORD>(buffer.size()), ini.c_str());
    std::wstring value(buffer.data(), length);
    while (!value.empty() && (value.back() == L' ' || value.back() == L'\t')) {
        value.pop_back();
    }
    while (!value.empty() && (value.front() == L' ' || value.front() == L'\t')) {
        value.erase(value.begin());
    }
    return value;
}

std::uint32_t TickSeed(const std::uint32_t seed, const std::uint32_t tick) {
    std::uint32_t value = seed ^ (tick * 0x9E3779B1U);
    value ^= value >> 16;
    value *= 0x85EBCA6BU;
    value ^= value >> 13;
    return value;
}

bool OpenFile(const std::wstring& path, const wchar_t* mode, std::FILE*& file) {
    file = nullptr;
    return !path.empty() && _wfopen_s(&file, path.c_str(), mode) == 0 &&
           file != nullptr;
}

void FlushInput() {
    if (g_inputFile == nullptr) {
        return;
    }
    const std::vector<std::uint8_t> bytes = g_writer.Take();
    if (!bytes.empty()) {
        std::fwrite(bytes.data(), 1, bytes.size(), g_inputFile);
    }
    std::fflush(g_inputFile);
}

bool ReadCamera(TrackPoint& point) {
    void* scene = nullptr;
    void* camera = nullptr;
    std::array<float, 3> position{};
    if (!memory::TryReadAt(g_game, kGameScene, scene) ||
        !memory::TryReadAt(scene, kSceneActiveCamera, camera) ||
        !memory::TryReadAt(camera, kCameraPosition, position) ||
        !memory::TryReadAt(camera, kCameraYaw, point.yaw) ||
        !memory::TryReadAt(camera, kCameraPitch, point.pitch)) {
        return false;
    }
    point.x = position[0];
    point.y = position[1];
    point.z = position[2];
    return true;
}

void Quit() {
    if (!memory::TryWriteAt(g_game, kGameDone, static_cast<std::uint8_t>(1))) {
        logger::Write(L"Session: could not set cGame's done flag; quit the game by hand.");
    }
}

void NoteEvent(const SdlEvent& event, const bool watchStop) {
    if (EventType(event) != kSdlKeyDown) {
        return;
    }
    const std::int32_t key = EventKey(event);
    if (key == kSdlkF9) {
        ++g_markers;
    } else if (key == kSdlkF11 && watchStop) {
        g_stopRequested = true;
    }
}

void WriteResult(const wchar_t* status) {
    std::wostringstream text;
    text << L"mode=" << ModeName(g_settings.mode) << L"\nstatus=" << status
         << L"\nticks=" << g_tick << L"\nseed=" << g_seed
         << L"\nmarkers=" << g_markers
         << L"\npolls_outside_ticks=" << g_pollsOutsideTicks;
    if (g_settings.mode == Mode::play) {
        text << L"\nrecording_ticks=" << g_player.TickCount()
             << L"\ncompared_ticks=" << g_comparison.Count()
             << L"\ncamera_max_m=" << g_comparison.MaxDistance()
             << L"\ncamera_max_tick=" << g_comparison.MaxTick()
             << L"\ncamera_mean_m=" << g_comparison.MeanDistance()
             << L"\ncamera_max_angle_rad=" << g_comparison.MaxAngle()
             << L"\nfirst_divergence_tick=" << g_comparison.FirstDivergence()
             << L"\nmismatches=" << g_player.Mismatches()
             << L"\nunconsumed=" << g_player.Unconsumed();
    }
    text << L"\n";
    const std::wstring summary = text.str();
    std::FILE* file = nullptr;
    if (OpenFile(g_settings.result, L"wb", file)) {
        const std::string bytes = ToAscii(summary);
        std::fwrite(bytes.data(), 1, bytes.size(), file);
        std::fclose(file);
    }
    std::wstring line = summary;
    for (wchar_t& c : line) {
        if (c == L'\n') {
            c = L' ';
        }
    }
    logger::Write(L"Session finished: " + line);
}

void Finish(const wchar_t* status) {
    if (g_state != State::running) {
        return;
    }
    g_state = State::done;
    if (g_settings.mode == Mode::record) {
        g_writer.End();
        FlushInput();
    }
    if (g_inputFile != nullptr) {
        std::fclose(g_inputFile);
        g_inputFile = nullptr;
    }
    if (g_trackFile != nullptr) {
        std::fclose(g_trackFile);
        g_trackFile = nullptr;
    }
    WriteResult(status);
}

bool StartSession(void* init, void* menu) {
    void* saveHandler = nullptr;
    if (!memory::TryReadAt(init, g_access.initSaveHandler, saveHandler) ||
        saveHandler == nullptr) {
        logger::Write(L"Session: the save handler is unavailable.");
        return false;
    }
    void* const saveDir =
        static_cast<std::uint8_t*>(saveHandler) + g_access.saveHandlerSaveDir;
    const wchar_t* original = g_runtime.stringCStr(saveDir, nullptr);
    logger::Write(std::wstring(L"Session: save folder ") +
                  (original != nullptr ? original : L"<null>") + L" -> " +
                  g_settings.saveDir);
    g_runtime.stringAssign(saveDir, nullptr, g_settings.saveDir.c_str());

    if (g_settings.mode == Mode::record) {
        if (!OpenFile(g_settings.input, L"wb", g_inputFile)) {
            logger::Write(L"Session: cannot write " + g_settings.input);
            return false;
        }
        g_writer.Begin({1, 60, static_cast<std::uint32_t>(kSdlEventSize), g_seed});
        FlushInput();
    }
    const std::wstring trackPath =
        g_settings.mode == Mode::record ? g_settings.track : g_settings.playedTrack;
    if (OpenFile(trackPath, L"wb", g_trackFile)) {
        std::fputs("tick,x,y,z,yaw,pitch,markers\n", g_trackFile);
    } else {
        logger::Write(L"Session: no camera track will be written (" + trackPath + L").");
    }

    logger::Write(L"Session: loading " + g_settings.load + L" from the main menu.");
    // The load itself may draw random numbers (map setup); seed it too.
    g_runtime.srand(TickSeed(g_seed, 0xFFFFFFFFU));
    reinterpret_cast<SetActiveFn>(g_access.mainMenuSetActive)(menu, nullptr, false);
    alignas(8) std::array<std::uint8_t, 64> file{};
    g_runtime.stringCtor(file.data(), nullptr, g_settings.load.c_str());
    reinterpret_cast<LoadGameFn>(g_access.saveHandlerLoadGameFromFile)(
        saveHandler, nullptr, file.data());
    g_runtime.stringDtor(file.data(), nullptr);

    g_state = State::running;
    g_tick = 0;
    logger::Write(std::wstring(L"Session: ") + ModeName(g_settings.mode) +
                  L" starts at the next tick (seed " + std::to_wstring(g_seed) + L").");
    return true;
}

void WaitForMenu(void* buttonHandler) {
    ++g_waitTicks;
    if (g_waitTicks > kMenuWaitLimitTicks) {
        logger::Write(L"Session: the main menu never became active; giving up.");
        g_state = State::running;
        Finish(L"no-menu");
        if (g_settings.quitAtEnd) {
            Quit();
        }
        return;
    }
    void* init = nullptr;
    void* menu = nullptr;
    void* menuInit = nullptr;
    std::uint8_t active = 0;
    if (!memory::TryReadAt(buttonHandler, kButtonHandlerInit, init) ||
        !memory::TryReadAt(init, g_access.initMainMenu, menu) ||
        !memory::TryReadAt(menu, kMainMenuInit, menuInit) || menuInit != init ||
        !memory::TryReadAt(menu, g_access.mainMenuActive, active) || active == 0) {
        g_menuTicks = 0;
        return;
    }
    if (++g_menuTicks < g_settings.menuTicks) {
        return;
    }
    if (!StartSession(init, menu)) {
        g_state = State::running;
        Finish(L"start-failed");
        if (g_settings.quitAtEnd) {
            Quit();
        }
    }
}

bool LoadRecordedTrack(const std::wstring& path, std::wstring& error) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) {
        error = L"cannot read the recording's track " + path;
        return false;
    }
    std::string line;
    while (std::getline(stream, line)) {
        TrackPoint point{};
        if (ParseTrackLine(line, point) && point.tick == g_recordedTrack.size()) {
            g_recordedTrack.push_back(point);
        }
    }
    return true;
}

double g_frameCap = 0.0;

} // namespace

const wchar_t* ModeName(const Mode mode) noexcept {
    switch (mode) {
    case Mode::record:
        return L"record";
    case Mode::play:
        return L"play";
    default:
        return L"off";
    }
}

void SetFrameCap(const double framesPerSecond) noexcept {
    g_frameCap = framesPerSecond;
}

void WaitFrameCap() noexcept {
    if (!(g_frameCap > 0.0)) {
        return;
    }
    static std::int64_t frequency = 0;
    static std::int64_t due = 0;
    LARGE_INTEGER value{};
    if (frequency == 0) {
        QueryPerformanceFrequency(&value);
        frequency = value.QuadPart;
    }
    const auto period = static_cast<std::int64_t>(
        static_cast<double>(frequency) / g_frameCap);
    QueryPerformanceCounter(&value);
    // A late frame moves the following slots; it is not caught up.
    if (value.QuadPart >= due) {
        due = value.QuadPart + period;
        return;
    }
    while (value.QuadPart < due) {
        YieldProcessor();
        QueryPerformanceCounter(&value);
    }
    due += period;
}

Settings LoadSettings(const std::wstring& ini) {
    Settings s{};
    const std::wstring mode = ReadString(ini, L"Mode", L"off");
    s.mode = mode == L"record" ? Mode::record : mode == L"play" ? Mode::play : Mode::off;
    s.input = ReadString(ini, L"Input");
    s.track = ReadString(ini, L"Track");
    s.playedTrack = ReadString(ini, L"PlayedTrack");
    s.result = ReadString(ini, L"Result");
    s.saveDir = ReadString(ini, L"SaveDir");
    for (wchar_t& c : s.saveDir) {
        if (c == L'\\') {
            c = L'/';
        }
    }
    if (!s.saveDir.empty() && s.saveDir.back() != L'/') {
        s.saveDir += L'/';
    }
    s.load = ReadString(ini, L"Load");
    s.seed = static_cast<std::uint32_t>(
        GetPrivateProfileIntW(L"Session", L"Seed", 1, ini.c_str()));
    const std::wstring autoInput = ReadString(ini, L"AutoInput");
    s.autoInput = ToAscii(autoInput);
    s.autoRecordSeconds = _wtof(ReadString(ini, L"AutoRecordSeconds", L"0").c_str());
    s.quitAtEnd = ReadString(ini, L"QuitAtEnd", L"true") != L"false";
    s.menuTicks = static_cast<int>(
        GetPrivateProfileIntW(L"Session", L"MenuTicks", 120, ini.c_str()));
    s.frameCap = _wtof(ReadString(ini, L"FrameCap", L"0").c_str());
    return s;
}

bool Configure(const Settings& settings, const GameAccess& access,
               std::wstring& error) {
    g_settings = settings;
    g_access = access;
    g_state = State::off;
    if (settings.mode == Mode::off) {
        return true;
    }
    if (access.mainMenuSetActive == nullptr ||
        access.saveHandlerLoadGameFromFile == nullptr) {
        error = L"the main-menu and save-load functions were not found";
        return false;
    }
    if (settings.saveDir.empty() || settings.load.empty()) {
        error = L"SaveDir and Load are required";
        return false;
    }
    const HMODULE msvcp = GetModuleHandleW(L"msvcp71.dll");
    const HMODULE msvcr = GetModuleHandleW(L"msvcr71.dll");
    if (msvcp == nullptr || msvcr == nullptr) {
        error = L"msvcp71.dll/msvcr71.dll are not loaded";
        return false;
    }
    g_runtime.stringCtor = reinterpret_cast<StringCtorFn>(GetProcAddress(
        msvcp, "??0?$basic_string@GU?$char_traits@G@std@@V?$allocator@G@2@@std@@QAE@PBG@Z"));
    g_runtime.stringDtor = reinterpret_cast<StringDtorFn>(GetProcAddress(
        msvcp, "??1?$basic_string@GU?$char_traits@G@std@@V?$allocator@G@2@@std@@QAE@XZ"));
    g_runtime.stringAssign = reinterpret_cast<StringAssignFn>(GetProcAddress(
        msvcp,
        "?assign@?$basic_string@GU?$char_traits@G@std@@V?$allocator@G@2@@std@@QAEAAV12@PBG@Z"));
    g_runtime.stringCStr = reinterpret_cast<StringCStrFn>(GetProcAddress(
        msvcp, "?c_str@?$basic_string@GU?$char_traits@G@std@@V?$allocator@G@2@@std@@QBEPBGXZ"));
    g_runtime.srand = reinterpret_cast<SrandFn>(GetProcAddress(msvcr, "srand"));
    if (g_runtime.stringCtor == nullptr || g_runtime.stringDtor == nullptr ||
        g_runtime.stringAssign == nullptr || g_runtime.stringCStr == nullptr ||
        g_runtime.srand == nullptr) {
        error = L"a basic_string<unsigned short> or srand export is missing";
        return false;
    }

    if (settings.mode == Mode::record) {
        g_seed = settings.seed;
        std::string scriptError;
        if (!settings.autoInput.empty() &&
            !ParseScript(settings.autoInput, g_script, scriptError)) {
            error = L"AutoInput: " + Narrow(scriptError);
            return false;
        }
    } else {
        std::ifstream stream(settings.input, std::ios::binary);
        if (!stream) {
            error = L"cannot read the recording " + settings.input;
            return false;
        }
        const std::vector<std::uint8_t> bytes(
            (std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
        Recording recording;
        std::string parseError;
        if (!Parse(bytes, recording, parseError)) {
            error = L"recording: " + Narrow(parseError);
            return false;
        }
        if (recording.ticks.empty()) {
            error = L"the recording has no ticks";
            return false;
        }
        g_seed = recording.header.seed;
        logger::Write(L"Session: recording " + settings.input + L" has " +
                      std::to_wstring(recording.ticks.size()) + L" ticks" +
                      (recording.complete ? L"." : L" (cut short; playing what is there)."));
        g_player.Load(std::move(recording));
        if (!settings.track.empty() && !LoadRecordedTrack(settings.track, error)) {
            return false;
        }
    }
    g_state = State::waitingForMenu;
    return true;
}

bool Enabled() noexcept { return g_state != State::off; }

void OnGameRunBegin(void* game) noexcept { g_game = game; }

void OnGameRunEnd() noexcept {
    if (g_state == State::running) {
        Finish(g_settings.mode == Mode::record ? L"game-ended" : L"aborted");
    }
}

void OnTickBegin(void* buttonHandler) noexcept {
    if (g_state == State::waitingForMenu) {
        WaitForMenu(buttonHandler);
    }
    if (g_state != State::running) {
        return;
    }
    g_insideTick = true;
    g_runtime.srand(TickSeed(g_seed, g_tick));
    if (g_settings.mode == Mode::record) {
        g_writer.BeginTick(g_tick);
        std::vector<SdlEvent> events;
        ScriptedKeyEvents(g_script, g_tick, 60.0, events);
        g_scripted.insert(g_scripted.end(), events.begin(), events.end());
    } else {
        (void)g_player.BeginTick(g_tick);
    }
}

void OnTickEnd() noexcept {
    if (g_state != State::running || !g_insideTick) {
        return;
    }
    g_insideTick = false;
    TrackPoint point{};
    point.tick = g_tick;
    point.markers = g_markers;
    const bool camera = ReadCamera(point);
    if (camera && g_trackFile != nullptr) {
        const std::string line = FormatTrackLine(point) + "\n";
        std::fwrite(line.data(), 1, line.size(), g_trackFile);
    }
    const std::uint32_t done = g_tick + 1;
    if (g_settings.mode == Mode::record) {
        if (done % kFlushTicks == 0) {
            FlushInput();
            if (g_trackFile != nullptr) {
                std::fflush(g_trackFile);
            }
        }
        const bool timeUp = g_settings.autoRecordSeconds > 0.0 &&
                            done >= g_settings.autoRecordSeconds * 60.0;
        g_tick = done;
        if (g_stopRequested || timeUp) {
            Finish(g_stopRequested ? L"stopped-f11" : L"time-up");
            if (timeUp || g_settings.quitAtEnd) {
                Quit();
            }
        }
        return;
    }
    if (camera && g_tick < g_recordedTrack.size()) {
        g_comparison.Add(g_recordedTrack[g_tick], point);
    }
    g_player.EndTick();
    g_tick = done;
    if (g_liveQuit) {
        Finish(L"quit-by-user");
    } else if (done >= g_player.TickCount()) {
        Finish(L"completed");
        if (g_settings.quitAtEnd) {
            Quit();
        }
    }
}

bool PollEvent(void* event, PollEventFn original, int& result) noexcept {
    if (g_state != State::running || event == nullptr) {
        return false;
    }
    SdlEvent bytes{};
    if (!g_insideTick) {
        ++g_pollsOutsideTicks;
        if (g_settings.mode == Mode::record) {
            return false;
        }
        // Playback: drain live input; only a quit gets through.
        while ((result = original(event)) != 0) {
            std::memcpy(bytes.data(), event, bytes.size());
            if (EventType(bytes) == kSdlQuit) {
                g_liveQuit = true;
                return true;
            }
        }
        return true;
    }
    if (g_settings.mode == Mode::record) {
        if (!g_scripted.empty()) {
            bytes = g_scripted.front();
            g_scripted.pop_front();
            std::memcpy(event, bytes.data(), bytes.size());
            result = 1;
        } else {
            result = original(event);
            if (result != 0) {
                std::memcpy(bytes.data(), event, bytes.size());
            }
        }
        Call call{};
        call.kind = CallKind::poll;
        call.result = result != 0 ? 1 : 0;
        call.event = bytes;
        g_writer.Add(call);
        if (result != 0) {
            NoteEvent(bytes, true);
        }
        return true;
    }
    result = g_player.NextPoll(bytes);
    if (result != 0) {
        std::memcpy(event, bytes.data(), bytes.size());
        NoteEvent(bytes, false);
        return true;
    }
    while (original(event) != 0) {
        std::memcpy(bytes.data(), event, bytes.size());
        if (EventType(bytes) == kSdlQuit) {
            g_liveQuit = true;
            result = 1;
            return true;
        }
    }
    return true;
}

bool ReplayRelativeMouse(RelativeMouseFn original, int& x, int& y,
                         std::uint8_t& buttons) noexcept {
    if (g_state != State::running || g_settings.mode != Mode::play) {
        return false;
    }
    int liveX = 0;
    int liveY = 0;
    (void)original(&liveX, &liveY);  // keep SDL's accumulator drained
    if (!g_insideTick) {
        x = 0;
        y = 0;
        buttons = 0;
        return true;
    }
    std::int32_t rx = 0;
    std::int32_t ry = 0;
    buttons = g_player.NextRelativeMouse(rx, ry);
    x = rx;
    y = ry;
    return true;
}

void RecordRelativeMouse(int& x, int& y, const std::uint8_t buttons) noexcept {
    if (g_state != State::running || g_settings.mode != Mode::record ||
        !g_insideTick) {
        return;
    }
    std::int32_t dx = 0;
    std::int32_t dy = 0;
    ScriptedMouseCounts(g_script, g_tick, 60.0, dx, dy);
    x += dx;
    y += dy;
    Call call{};
    call.kind = CallKind::relativeMouse;
    call.x = x;
    call.y = y;
    call.buttons = buttons;
    g_writer.Add(call);
}

std::int64_t CurrentTick() noexcept {
    return g_state == State::running ? static_cast<std::int64_t>(g_tick) : -1;
}

std::uint32_t Markers() noexcept { return g_markers; }

} // namespace pofps::session
