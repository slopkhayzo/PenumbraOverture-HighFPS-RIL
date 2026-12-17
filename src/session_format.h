#pragma once

// Recorded test sessions: the input file format, scripted test input, and the
// camera-track comparison. Pure code: no game addresses, no Windows calls.
//
// A recording holds, per fixed tick, every value the game took from SDL in
// that tick, in call order: each SDL_PollEvent result (with the event) and
// each SDL_GetRelativeMouseState result. Replaying the same values in the same
// order, with rand() seeded the same way at the start of every tick, makes the
// game compute the same ticks.

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace pofps::session {

// SDL 1.2 on x86: SDL_Event is a 20-byte union (SDL_KeyboardEvent is the
// largest member: type, which, state, pad, then a 16-byte SDL_keysym).
inline constexpr std::size_t kSdlEventSize = 20;
inline constexpr std::uint8_t kSdlKeyDown = 2;
inline constexpr std::uint8_t kSdlKeyUp = 3;
inline constexpr std::uint8_t kSdlQuit = 12;
inline constexpr std::size_t kSdlKeysymSymOffset = 8;
inline constexpr std::int32_t kSdlkF9 = 290;
inline constexpr std::int32_t kSdlkF11 = 292;

using SdlEvent = std::array<std::uint8_t, kSdlEventSize>;

[[nodiscard]] std::uint8_t EventType(const SdlEvent& event) noexcept;
// SDLKey of a key event, or -1 for any other event.
[[nodiscard]] std::int32_t EventKey(const SdlEvent& event) noexcept;
[[nodiscard]] SdlEvent MakeKeyEvent(bool down, std::int32_t key) noexcept;

enum class CallKind : std::uint8_t {
    poll = 2,
    relativeMouse = 3,
};

struct Call {
    CallKind kind = CallKind::poll;
    // poll: SDL_PollEvent's return value; event valid when result != 0.
    std::int32_t result = 0;
    SdlEvent event{};
    // relativeMouse
    std::int32_t x = 0;
    std::int32_t y = 0;
    std::uint8_t buttons = 0;
};

struct Header {
    std::uint32_t version = 1;
    std::uint32_t ticksPerSecond = 60;
    std::uint32_t eventSize = static_cast<std::uint32_t>(kSdlEventSize);
    std::uint32_t seed = 0;
};

// Appends records to a byte buffer; the caller writes Take() to disk.
class Writer {
public:
    void Begin(const Header& header);
    void BeginTick(std::uint32_t tick);
    void Add(const Call& call);
    void End();
    [[nodiscard]] std::vector<std::uint8_t> Take();
    [[nodiscard]] std::size_t Pending() const noexcept { return bytes_.size(); }

private:
    void Put(const void* data, std::size_t size);
    std::vector<std::uint8_t> bytes_;
};

struct Recording {
    Header header{};
    // calls[tick] = the calls of that tick, in order.
    std::vector<std::vector<Call>> ticks;
    bool complete = false;  // the end record was present
};

// Parses a whole file. A file cut short (the game crashed or was killed while
// recording) yields the complete ticks before the cut and complete = false.
[[nodiscard]] bool Parse(const std::vector<std::uint8_t>& bytes,
                         Recording& recording, std::string& error);

// Serves one recorded tick's calls in order during playback.
class Player {
public:
    void Load(Recording recording);
    [[nodiscard]] std::size_t TickCount() const noexcept;
    // False once every recorded tick has been served.
    [[nodiscard]] bool BeginTick(std::uint32_t tick);
    // Next poll result of this tick; 0 when the tick has no more events. A
    // relative-mouse record found where a poll was expected counts as a
    // mismatch and is left in place.
    [[nodiscard]] std::int32_t NextPoll(SdlEvent& event);
    [[nodiscard]] std::uint8_t NextRelativeMouse(std::int32_t& x,
                                                 std::int32_t& y);
    // Calls left unconsumed in the current tick, and order mismatches so far.
    [[nodiscard]] std::uint64_t Mismatches() const noexcept { return mismatches_; }
    [[nodiscard]] std::uint64_t Unconsumed() const noexcept { return unconsumed_; }
    void EndTick();

private:
    Recording recording_{};
    const std::vector<Call>* current_ = nullptr;
    std::size_t next_ = 0;
    std::uint64_t mismatches_ = 0;
    std::uint64_t unconsumed_ = 0;
};

// Scripted input for unattended recorder tests, in seconds from tick 0:
//   "w:1-3;d:2-2.5;mouse=8/-2:3-4"
// holds W from 1 s to 3 s and D from 2 s to 2.5 s, and adds (8, -2) relative
// mouse counts per tick from 3 s to 4 s. Keys are single lowercase letters,
// digits, "space", "shift", "ctrl" or "e".
struct ScriptedKey {
    std::int32_t key = 0;
    double from = 0.0;
    double to = 0.0;
};
struct ScriptedMouse {
    std::int32_t dx = 0;
    std::int32_t dy = 0;
    double from = 0.0;
    double to = 0.0;
};
struct Script {
    std::vector<ScriptedKey> keys;
    std::vector<ScriptedMouse> mouse;
};
[[nodiscard]] bool ParseScript(std::string_view text, Script& script,
                               std::string& error);
// Key events that begin in tick `tick` (key down at `from`, up at `to`).
void ScriptedKeyEvents(const Script& script, std::uint32_t tick,
                       double ticksPerSecond, std::vector<SdlEvent>& out);
void ScriptedMouseCounts(const Script& script, std::uint32_t tick,
                         double ticksPerSecond, std::int32_t& dx,
                         std::int32_t& dy);

// Camera pose after a tick.
struct TrackPoint {
    std::uint32_t tick = 0;
    float x = 0.0F;
    float y = 0.0F;
    float z = 0.0F;
    float yaw = 0.0F;
    float pitch = 0.0F;
    std::uint32_t markers = 0;
};
[[nodiscard]] std::string FormatTrackLine(const TrackPoint& point);
[[nodiscard]] bool ParseTrackLine(std::string_view line, TrackPoint& point);

class TrackComparison {
public:
    explicit TrackComparison(double threshold = 0.01) : threshold_(threshold) {}
    void Add(const TrackPoint& recorded, const TrackPoint& played);
    [[nodiscard]] std::uint64_t Count() const noexcept { return count_; }
    [[nodiscard]] double MaxDistance() const noexcept { return max_; }
    [[nodiscard]] std::uint32_t MaxTick() const noexcept { return maxTick_; }
    [[nodiscard]] double MeanDistance() const noexcept;
    [[nodiscard]] double MaxAngle() const noexcept { return maxAngle_; }
    // First tick off by more than the threshold, or -1.
    [[nodiscard]] std::int64_t FirstDivergence() const noexcept { return first_; }

private:
    double threshold_;
    std::uint64_t count_ = 0;
    double sum_ = 0.0;
    double max_ = 0.0;
    std::uint32_t maxTick_ = 0;
    double maxAngle_ = 0.0;
    std::int64_t first_ = -1;
};

}  // namespace pofps::session
