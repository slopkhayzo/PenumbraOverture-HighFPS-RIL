#pragma once

// When frames show what (render-thread plan, Phase 7).
//
// With the tick running beside the frames, a tick's result is ready some time
// after the tick was due. Frames therefore show the world a little late, by a
// delay that covers how late ticks usually are, so that the next state is
// there when the shown time reaches it. Pure code: no game addresses.

#include <array>
#include <cstddef>

namespace pofps::schedule {

// The logic timer counts whole SDL milliseconds. This is the same clock with
// the performance counter's resolution: the counter plus the largest offset
// seen between the two, which is the one right after a millisecond begins.
class FineClock {
public:
    // Both in milliseconds. Never before ticksMs, less than about 1 ms after.
    double Update(double counterMs, double ticksMs) noexcept;

private:
    static constexpr double kResyncMs = 3.0;
    static constexpr double kDecayPerMs = 1.0e-4;  // follows clocks that drift apart
    double offset_ = 0.0;
    double lastCounterMs_ = 0.0;
    bool valid_ = false;
};

// The presentation delay: the lateness of the last two seconds of ticks, but
// for the two latest ones, plus a margin, approached slowly so the shown time
// never jumps. (For the odd later tick, frames hold the newest state a little.)
class DelayControl {
public:
    static constexpr double kMarginMs = 0.3;
    static constexpr double kMaximumMs = 12.0;  // a later tick is a hitch, not the rule

    // fixedMs < 0: follow the lateness.
    void Configure(double fixedMs) noexcept;
    // One finished tick, how long after its due time it was ready. The delay.
    double Note(double latenessMs) noexcept;
    [[nodiscard]] double DelayMs() const noexcept { return delay_; }

private:
    static constexpr double kRaiseMs = 0.25;  // per tick
    static constexpr double kLowerMs = 0.05;
    std::array<double, 120> recent_{};
    std::size_t next_ = 0;
    std::size_t count_ = 0;
    double delay_ = 0.0;
    bool fixed_ = false;
};

// Where a frame stands between the older state (0) and the newer one (1),
// which was due at dueMs; the next one is due a step later. False when the
// timer's values make no sense or the shown state is long overdue.
[[nodiscard]] bool ShownPhase(double nowMs, double delayMs, double dueMs, double stepMs,
                              double& alpha) noexcept;

} // namespace pofps::schedule
