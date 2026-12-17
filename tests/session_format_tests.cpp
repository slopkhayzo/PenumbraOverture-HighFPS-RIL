#include "session_format.h"

#include <cmath>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

namespace {

using namespace pofps::session;

void Require(const bool condition, const char* message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        std::exit(1);
    }
}

Call Poll(const SdlEvent* event) {
    Call call{};
    call.kind = CallKind::poll;
    call.result = event != nullptr ? 1 : 0;
    if (event != nullptr) {
        call.event = *event;
    }
    return call;
}

Call Relative(const std::int32_t x, const std::int32_t y, const std::uint8_t b) {
    Call call{};
    call.kind = CallKind::relativeMouse;
    call.x = x;
    call.y = y;
    call.buttons = b;
    return call;
}

std::vector<std::uint8_t> TwoTicks(const bool end) {
    Writer writer;
    writer.Begin({1, 60, static_cast<std::uint32_t>(kSdlEventSize), 1234});
    const SdlEvent w = MakeKeyEvent(true, 'w');
    writer.BeginTick(0);
    writer.Add(Poll(&w));
    writer.Add(Poll(nullptr));
    writer.Add(Relative(5, -3, 1));
    writer.BeginTick(1);
    writer.Add(Poll(nullptr));
    writer.Add(Relative(0, 0, 0));
    writer.Add(Relative(-7, 2, 0));
    if (end) {
        writer.End();
    }
    return writer.Take();
}

void TestRoundTrip() {
    Recording recording;
    std::string error;
    Require(Parse(TwoTicks(true), recording, error), "parse failed");
    Require(recording.complete, "end record not seen");
    Require(recording.header.seed == 1234, "seed lost");
    Require(recording.ticks.size() == 2, "wrong tick count");
    Require(recording.ticks[0].size() == 3 && recording.ticks[1].size() == 3,
            "wrong call counts");
    Require(EventKey(recording.ticks[0][0].event) == 'w', "event bytes lost");
    Require(recording.ticks[1][2].x == -7 && recording.ticks[1][2].y == 2,
            "relative counts lost");
}

void TestTruncated() {
    std::vector<std::uint8_t> bytes = TwoTicks(false);
    bytes.resize(bytes.size() - 3);  // cut inside tick 1's last record
    Recording recording;
    std::string error;
    Require(Parse(bytes, recording, error), "truncated parse failed");
    Require(!recording.complete, "truncated file marked complete");
    Require(recording.ticks.size() == 1, "cut tick was not dropped");
    Require(!Parse(std::vector<std::uint8_t>{1, 2, 3}, recording, error),
            "garbage accepted");
}

void TestPlayback() {
    Recording recording;
    std::string error;
    Require(Parse(TwoTicks(true), recording, error), "parse failed");
    Player player;
    player.Load(recording);
    Require(player.TickCount() == 2, "player tick count");
    Require(player.BeginTick(0), "tick 0 missing");
    SdlEvent event{};
    Require(player.NextPoll(event) == 1 && EventKey(event) == 'w', "first poll");
    Require(player.NextPoll(event) == 0, "end of events");
    std::int32_t x = 0;
    std::int32_t y = 0;
    Require(player.NextRelativeMouse(x, y) == 1 && x == 5 && y == -3,
            "relative mouse");
    player.EndTick();
    Require(player.Mismatches() == 0 && player.Unconsumed() == 0, "clean tick");

    // The game skips the poll and reads the mouse twice: one mismatch for the
    // skipped poll, both mouse records served in order.
    Require(player.BeginTick(1), "tick 1 missing");
    Require(player.NextRelativeMouse(x, y) == 0 && x == 0 && y == 0,
            "first relative after skip");
    Require(player.NextRelativeMouse(x, y) == 0 && x == -7 && y == 2,
            "second relative");
    Require(player.Mismatches() == 1, "skipped poll not counted");
    // Polling past the end yields no event.
    Require(player.NextPoll(event) == 0, "poll past end");
    player.EndTick();
    Require(!player.BeginTick(2), "tick past the end served");
}

void TestScript() {
    Script script;
    std::string error;
    Require(ParseScript("w:1-3; d:2-2.5;mouse=8/-2:3-4", script, error), error.c_str());
    Require(script.keys.size() == 2 && script.mouse.size() == 1, "script entries");
    std::vector<SdlEvent> events;
    ScriptedKeyEvents(script, 60, 60.0, events);
    Require(events.size() == 1 && EventType(events[0]) == kSdlKeyDown &&
                EventKey(events[0]) == 'w',
            "w down at 1 s");
    events.clear();
    ScriptedKeyEvents(script, 150, 60.0, events);
    Require(events.size() == 1 && EventType(events[0]) == kSdlKeyUp &&
                EventKey(events[0]) == 'd',
            "d up at 2.5 s");
    std::int32_t dx = 0;
    std::int32_t dy = 0;
    ScriptedMouseCounts(script, 180, 60.0, dx, dy);
    Require(dx == 8 && dy == -2, "mouse inside range");
    dx = dy = 0;
    ScriptedMouseCounts(script, 240, 60.0, dx, dy);
    Require(dx == 0 && dy == 0, "mouse range end is exclusive");
    Require(!ParseScript("q:3-1", script, error), "reversed range accepted");
    Require(!ParseScript("f1:1-2", script, error), "unknown key accepted");
    Require(!ParseScript("mouse=3:1-2", script, error), "bad mouse accepted");
}

void TestTrack() {
    TrackPoint p{17, 1.25F, -3.5F, 1e-7F, 3.1F, -0.4F, 2};
    TrackPoint q{};
    Require(ParseTrackLine(FormatTrackLine(p), q), "track line parse");
    Require(q.tick == 17 && q.x == p.x && q.y == p.y && q.z == p.z &&
                q.yaw == p.yaw && q.pitch == p.pitch && q.markers == 2,
            "track line not exact");
    Require(!ParseTrackLine("tick,x,y,z,yaw,pitch,markers", q), "header parsed");
    Require(!ParseTrackLine("1,2,3", q), "short line parsed");

    TrackComparison comparison(0.01);
    TrackPoint a{0, 0, 0, 0, 3.14F, 0, 0};
    TrackPoint b{0, 0, 0, 0, -3.14F, 0, 0};
    comparison.Add(a, b);
    Require(comparison.MaxDistance() == 0.0 && comparison.FirstDivergence() == -1,
            "identical positions");
    Require(comparison.MaxAngle() < 0.01, "yaw wrap not handled");
    b.tick = 5;
    b.x = 0.5F;
    comparison.Add(a, b);
    Require(comparison.FirstDivergence() == 5 && comparison.MaxTick() == 5,
            "divergence tick");
    Require(std::abs(comparison.MeanDistance() - 0.25) < 1e-9, "mean distance");
}

}  // namespace

int main() {
    TestRoundTrip();
    TestTruncated();
    TestPlayback();
    TestScript();
    TestTrack();
    std::cout << "session_format tests passed\n";
    return 0;
}
