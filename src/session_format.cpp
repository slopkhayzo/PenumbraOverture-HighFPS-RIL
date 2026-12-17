#include "session_format.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <utility>

namespace pofps::session {
namespace {

constexpr std::array<char, 4> kMagic{'P', 'O', 'I', 'R'};
constexpr std::uint8_t kTagTick = 1;
constexpr std::uint8_t kTagPoll = 2;
constexpr std::uint8_t kTagRelative = 3;
constexpr std::uint8_t kTagEnd = 0xFF;

class Cursor {
public:
    explicit Cursor(const std::vector<std::uint8_t>& bytes) : bytes_(bytes) {}
    template <typename T>
    bool Read(T& value) {
        if (bytes_.size() - position_ < sizeof(T)) {
            return false;
        }
        std::memcpy(&value, bytes_.data() + position_, sizeof(T));
        position_ += sizeof(T);
        return true;
    }
    bool ReadBytes(void* out, const std::size_t size) {
        if (bytes_.size() - position_ < size) {
            return false;
        }
        std::memcpy(out, bytes_.data() + position_, size);
        position_ += size;
        return true;
    }
    [[nodiscard]] bool AtEnd() const noexcept { return position_ == bytes_.size(); }

private:
    const std::vector<std::uint8_t>& bytes_;
    std::size_t position_ = 0;
};

std::string_view Trim(std::string_view text) {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) {
        text.remove_prefix(1);
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' ||
                             text.back() == '\r' || text.back() == '\n')) {
        text.remove_suffix(1);
    }
    return text;
}

bool ParseDouble(std::string_view text, double& value) {
    text = Trim(text);
    if (text.empty()) {
        return false;
    }
    const std::string copy(text);
    char* end = nullptr;
    value = std::strtod(copy.c_str(), &end);
    return end == copy.c_str() + copy.size() && std::isfinite(value);
}

bool ParseInt(std::string_view text, std::int32_t& value) {
    text = Trim(text);
    if (!text.empty() && text.front() == '+') {
        text.remove_prefix(1);
    }
    const auto [ptr, ec] =
        std::from_chars(text.data(), text.data() + text.size(), value);
    return ec == std::errc{} && ptr == text.data() + text.size();
}

bool ParseRange(std::string_view text, double& from, double& to) {
    const std::size_t dash = text.find('-', 1);
    if (dash == std::string_view::npos) {
        return false;
    }
    return ParseDouble(text.substr(0, dash), from) &&
           ParseDouble(text.substr(dash + 1), to) && from >= 0.0 && to > from;
}

bool KeyFromName(std::string_view name, std::int32_t& key) {
    if (name.size() == 1) {
        const char c = name.front();
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
            key = c;
            return true;
        }
        return false;
    }
    if (name == "space") {
        key = 32;
        return true;
    }
    if (name == "shift") {
        key = 304;  // SDLK_LSHIFT
        return true;
    }
    if (name == "ctrl") {
        key = 306;  // SDLK_LCTRL
        return true;
    }
    return false;
}

std::int64_t TickAt(const double seconds, const double ticksPerSecond) {
    return static_cast<std::int64_t>(std::llround(seconds * ticksPerSecond));
}

float WrapAngle(float radians) {
    constexpr float kTwoPi = 6.28318530717958647692F;
    radians = std::fmod(radians, kTwoPi);
    if (radians > kTwoPi * 0.5F) {
        radians -= kTwoPi;
    } else if (radians < -kTwoPi * 0.5F) {
        radians += kTwoPi;
    }
    return radians;
}

}  // namespace

std::uint8_t EventType(const SdlEvent& event) noexcept { return event[0]; }

std::int32_t EventKey(const SdlEvent& event) noexcept {
    const std::uint8_t type = EventType(event);
    if (type != kSdlKeyDown && type != kSdlKeyUp) {
        return -1;
    }
    std::int32_t key = 0;
    std::memcpy(&key, event.data() + kSdlKeysymSymOffset, sizeof(key));
    return key;
}

SdlEvent MakeKeyEvent(const bool down, const std::int32_t key) noexcept {
    SdlEvent event{};
    event[0] = down ? kSdlKeyDown : kSdlKeyUp;
    event[2] = down ? 1 : 0;  // state: SDL_PRESSED / SDL_RELEASED
    std::memcpy(event.data() + kSdlKeysymSymOffset, &key, sizeof(key));
    if (down && key > 0 && key < 128) {
        const std::uint16_t unicode = static_cast<std::uint16_t>(key);
        std::memcpy(event.data() + 16, &unicode, sizeof(unicode));
    }
    return event;
}

void Writer::Put(const void* data, const std::size_t size) {
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    bytes_.insert(bytes_.end(), bytes, bytes + size);
}

void Writer::Begin(const Header& header) {
    Put(kMagic.data(), kMagic.size());
    Put(&header.version, sizeof(header.version));
    Put(&header.ticksPerSecond, sizeof(header.ticksPerSecond));
    Put(&header.eventSize, sizeof(header.eventSize));
    Put(&header.seed, sizeof(header.seed));
}

void Writer::BeginTick(const std::uint32_t tick) {
    Put(&kTagTick, 1);
    Put(&tick, sizeof(tick));
}

void Writer::Add(const Call& call) {
    if (call.kind == CallKind::poll) {
        Put(&kTagPoll, 1);
        const std::uint8_t has = call.result != 0 ? 1 : 0;
        Put(&has, 1);
        if (has != 0) {
            Put(call.event.data(), call.event.size());
        }
    } else {
        Put(&kTagRelative, 1);
        Put(&call.x, sizeof(call.x));
        Put(&call.y, sizeof(call.y));
        Put(&call.buttons, sizeof(call.buttons));
    }
}

void Writer::End() { Put(&kTagEnd, 1); }

std::vector<std::uint8_t> Writer::Take() { return std::exchange(bytes_, {}); }

bool Parse(const std::vector<std::uint8_t>& bytes, Recording& recording,
           std::string& error) {
    recording = {};
    Cursor cursor(bytes);
    std::array<char, 4> magic{};
    if (!cursor.ReadBytes(magic.data(), magic.size()) || magic != kMagic) {
        error = "not a recording (bad magic)";
        return false;
    }
    Header& header = recording.header;
    if (!cursor.Read(header.version) || !cursor.Read(header.ticksPerSecond) ||
        !cursor.Read(header.eventSize) || !cursor.Read(header.seed)) {
        error = "truncated header";
        return false;
    }
    if (header.version != 1) {
        error = "unsupported version";
        return false;
    }
    if (header.eventSize != kSdlEventSize) {
        error = "event size differs from this build's SDL_Event";
        return false;
    }
    std::vector<Call>* tick = nullptr;
    while (!cursor.AtEnd()) {
        std::uint8_t tag = 0;
        if (!cursor.Read(tag)) {
            break;
        }
        if (tag == kTagEnd) {
            recording.complete = true;
            break;
        }
        if (tag == kTagTick) {
            std::uint32_t index = 0;
            if (!cursor.Read(index)) {
                break;
            }
            if (index != recording.ticks.size()) {
                error = "tick numbers are not consecutive";
                return false;
            }
            recording.ticks.emplace_back();
            tick = &recording.ticks.back();
            continue;
        }
        if (tick == nullptr) {
            error = "call record before the first tick";
            return false;
        }
        Call call{};
        if (tag == kTagPoll) {
            std::uint8_t has = 0;
            if (!cursor.Read(has)) {
                break;
            }
            call.kind = CallKind::poll;
            call.result = has;
            if (has != 0 && !cursor.ReadBytes(call.event.data(), call.event.size())) {
                break;
            }
        } else if (tag == kTagRelative) {
            call.kind = CallKind::relativeMouse;
            if (!cursor.Read(call.x) || !cursor.Read(call.y) ||
                !cursor.Read(call.buttons)) {
                break;
            }
        } else {
            error = "unknown record tag";
            return false;
        }
        tick->push_back(call);
    }
    if (!recording.complete && !recording.ticks.empty()) {
        // The last tick may have been cut in the middle: drop it.
        recording.ticks.pop_back();
    }
    return true;
}

void Player::Load(Recording recording) {
    recording_ = std::move(recording);
    current_ = nullptr;
    next_ = 0;
    mismatches_ = 0;
    unconsumed_ = 0;
}

std::size_t Player::TickCount() const noexcept { return recording_.ticks.size(); }

bool Player::BeginTick(const std::uint32_t tick) {
    if (tick >= recording_.ticks.size()) {
        current_ = nullptr;
        return false;
    }
    current_ = &recording_.ticks[tick];
    next_ = 0;
    return true;
}

std::int32_t Player::NextPoll(SdlEvent& event) {
    if (current_ == nullptr || next_ >= current_->size()) {
        return 0;
    }
    const Call& call = (*current_)[next_];
    if (call.kind != CallKind::poll) {
        ++mismatches_;
        return 0;
    }
    ++next_;
    if (call.result != 0) {
        event = call.event;
    }
    return call.result;
}

std::uint8_t Player::NextRelativeMouse(std::int32_t& x, std::int32_t& y) {
    x = 0;
    y = 0;
    if (current_ == nullptr || next_ >= current_->size()) {
        ++mismatches_;
        return 0;
    }
    // Polls the game skipped (it read fewer events than were recorded) would
    // desynchronize everything after them; count them and move on to the
    // next relative-mouse record.
    while (next_ < current_->size() &&
           (*current_)[next_].kind != CallKind::relativeMouse) {
        ++mismatches_;
        ++next_;
    }
    if (next_ >= current_->size()) {
        return 0;
    }
    const Call& call = (*current_)[next_++];
    x = call.x;
    y = call.y;
    return call.buttons;
}

void Player::EndTick() {
    if (current_ != nullptr && next_ < current_->size()) {
        unconsumed_ += current_->size() - next_;
    }
    current_ = nullptr;
    next_ = 0;
}

bool ParseScript(std::string_view text, Script& script, std::string& error) {
    script = {};
    while (!text.empty()) {
        const std::size_t semicolon = text.find(';');
        std::string_view entry = Trim(text.substr(0, semicolon));
        text = semicolon == std::string_view::npos ? std::string_view{}
                                                   : text.substr(semicolon + 1);
        if (entry.empty()) {
            continue;
        }
        const std::size_t colon = entry.rfind(':');
        if (colon == std::string_view::npos) {
            error = "missing ':' in '" + std::string(entry) + "'";
            return false;
        }
        const std::string_view what = Trim(entry.substr(0, colon));
        double from = 0.0;
        double to = 0.0;
        if (!ParseRange(entry.substr(colon + 1), from, to)) {
            error = "bad time range in '" + std::string(entry) + "'";
            return false;
        }
        if (what.substr(0, 6) == "mouse=") {
            const std::string_view counts = what.substr(6);
            const std::size_t slash = counts.find('/');
            ScriptedMouse mouse{};
            if (slash == std::string_view::npos ||
                !ParseInt(counts.substr(0, slash), mouse.dx) ||
                !ParseInt(counts.substr(slash + 1), mouse.dy)) {
                error = "bad mouse counts in '" + std::string(entry) + "'";
                return false;
            }
            mouse.from = from;
            mouse.to = to;
            script.mouse.push_back(mouse);
            continue;
        }
        ScriptedKey key{};
        if (!KeyFromName(what, key.key)) {
            error = "unknown key '" + std::string(what) + "'";
            return false;
        }
        key.from = from;
        key.to = to;
        script.keys.push_back(key);
    }
    return true;
}

void ScriptedKeyEvents(const Script& script, const std::uint32_t tick,
                       const double ticksPerSecond, std::vector<SdlEvent>& out) {
    for (const ScriptedKey& key : script.keys) {
        if (TickAt(key.from, ticksPerSecond) == tick) {
            out.push_back(MakeKeyEvent(true, key.key));
        }
        if (TickAt(key.to, ticksPerSecond) == tick) {
            out.push_back(MakeKeyEvent(false, key.key));
        }
    }
}

void ScriptedMouseCounts(const Script& script, const std::uint32_t tick,
                         const double ticksPerSecond, std::int32_t& dx,
                         std::int32_t& dy) {
    for (const ScriptedMouse& mouse : script.mouse) {
        if (tick >= TickAt(mouse.from, ticksPerSecond) &&
            tick < TickAt(mouse.to, ticksPerSecond)) {
            dx += mouse.dx;
            dy += mouse.dy;
        }
    }
}

std::string FormatTrackLine(const TrackPoint& p) {
    char buffer[192];
    const int length = std::snprintf(buffer, sizeof(buffer),
                                     "%u,%.9g,%.9g,%.9g,%.9g,%.9g,%u", p.tick,
                                     p.x, p.y, p.z, p.yaw, p.pitch, p.markers);
    return std::string(buffer, length > 0 ? static_cast<std::size_t>(length) : 0);
}

bool ParseTrackLine(std::string_view line, TrackPoint& p) {
    line = Trim(line);
    if (line.empty() || line.front() < '0' || line.front() > '9') {
        return false;
    }
    std::array<std::string_view, 7> fields{};
    for (std::size_t i = 0; i < fields.size(); ++i) {
        const std::size_t comma = line.find(',');
        if ((comma == std::string_view::npos) != (i + 1 == fields.size())) {
            return false;
        }
        fields[i] = line.substr(0, comma);
        line = comma == std::string_view::npos ? std::string_view{}
                                               : line.substr(comma + 1);
    }
    std::int32_t tick = 0;
    std::int32_t markers = 0;
    std::array<double, 5> values{};
    if (!ParseInt(fields[0], tick) || !ParseInt(fields[6], markers) || tick < 0 ||
        markers < 0) {
        return false;
    }
    for (std::size_t i = 0; i < values.size(); ++i) {
        if (!ParseDouble(fields[i + 1], values[i])) {
            return false;
        }
    }
    p.tick = static_cast<std::uint32_t>(tick);
    p.x = static_cast<float>(values[0]);
    p.y = static_cast<float>(values[1]);
    p.z = static_cast<float>(values[2]);
    p.yaw = static_cast<float>(values[3]);
    p.pitch = static_cast<float>(values[4]);
    p.markers = static_cast<std::uint32_t>(markers);
    return true;
}

void TrackComparison::Add(const TrackPoint& a, const TrackPoint& b) {
    const double dx = static_cast<double>(a.x) - b.x;
    const double dy = static_cast<double>(a.y) - b.y;
    const double dz = static_cast<double>(a.z) - b.z;
    const double distance = std::sqrt(dx * dx + dy * dy + dz * dz);
    const double angle = (std::max)(std::fabs(WrapAngle(a.yaw - b.yaw)),
                                    std::fabs(WrapAngle(a.pitch - b.pitch)));
    ++count_;
    sum_ += distance;
    if (distance > max_ || count_ == 1) {
        max_ = distance;
        maxTick_ = b.tick;
    }
    maxAngle_ = (std::max)(maxAngle_, angle);
    if (first_ < 0 && distance > threshold_) {
        first_ = b.tick;
    }
}

double TrackComparison::MeanDistance() const noexcept {
    return count_ == 0 ? 0.0 : sum_ / static_cast<double>(count_);
}

}  // namespace pofps::session
