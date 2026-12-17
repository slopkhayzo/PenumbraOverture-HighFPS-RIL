#include "present_schedule.h"

#include <cmath>
#include <cstdlib>
#include <iostream>

namespace {

using namespace pofps::schedule;

void Require(const bool condition, const char* message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        std::exit(1);
    }
}

void FineClockFollowsTheCoarseOne() {
    FineClock clock;
    double last = 0.0;
    for (int i = 0; i < 200000; ++i) {
        const double time = 5000.0 + i * 0.37;             // the counter's start is arbitrary
        const double ticks = std::floor(i * 0.37 + 0.25);  // the same clock in whole milliseconds
        const double fine = clock.Update(time, ticks);
        Require(fine >= ticks, "the fine clock is never before the coarse one");
        Require(fine < ticks + 1.05, "the fine clock is within a millisecond");
        if (i > 100) {
            Require(std::abs(fine - last - 0.37) < 0.02, "the fine clock runs evenly");
        }
        last = fine;
    }
    Require(std::abs(clock.Update(90000.0, 10.0) - 10.0) < 1.0e-9, "a jump is followed at once");
}

void DelayCoversTheLateness() {
    DelayControl control;
    control.Configure(-1.0);
    double last = 0.0;
    for (int i = 0; i < 300; ++i) {
        const double delay = control.Note(i % 10 == 0 ? 5.0 : 3.0);
        Require(delay - last <= 0.2501 && last - delay <= 0.0501, "the delay moves slowly");
        last = delay;
    }
    Require(std::abs(last - 5.3) < 1.0e-9, "the delay is the largest recent lateness and a margin");
    Require(control.Note(50.0) == last, "a hitch does not count");
    control.Note(11.0);
    Require(control.Note(11.0) == last, "nor do two late ticks");
    Require(control.Note(std::nan("")) == last, "a broken value does not count");
    for (int i = 0; i < 1000; ++i) {
        last = control.Note(1.0);
    }
    Require(std::abs(last - 1.3) < 1.0e-9, "the delay comes down again");
    control.Configure(4.0);
    Require(control.Note(9.0) == 4.0, "a fixed delay stays");
    control.Configure(100.0);
    Require(control.DelayMs() == DelayControl::kMaximumMs, "a fixed delay is limited");
}

void PhaseIsDelayed() {
    double alpha = -1.0;
    Require(ShownPhase(110.0, 5.0, 100.0, 10.0, alpha) && std::abs(alpha - 0.5) < 1.0e-12,
            "the phase counts from the due time plus the delay");
    Require(ShownPhase(103.0, 5.0, 100.0, 10.0, alpha) && alpha == 0.0, "early shows the older state");
    Require(ShownPhase(119.0, 5.0, 100.0, 10.0, alpha) && alpha == 1.0, "late shows the newer state");
    Require(!ShownPhase(200.0, 5.0, 100.0, 10.0, alpha), "long overdue is no phase");
    Require(!ShownPhase(110.0, 5.0, 100.0, 0.0, alpha), "no step is no phase");
    Require(!ShownPhase(110.0, std::nan(""), 100.0, 10.0, alpha), "a broken delay is no phase");
}

} // namespace

int main() {
    FineClockFollowsTheCoarseOne();
    DelayCoversTheLateness();
    PhaseIsDelayed();
    std::cout << "present_schedule tests passed\n";
    return 0;
}
