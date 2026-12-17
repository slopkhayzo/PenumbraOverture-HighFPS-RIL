#include "raw_mouse.h"

#include <cmath>
#include <iostream>

namespace {

int Fail(const char* message) {
    std::cerr << "FAIL: " << message << '\n';
    return 1;
}

bool Near(const double a, const double b) { return std::fabs(a - b) < 1e-9; }

} // namespace

int main() {
    using pofps::raw_mouse::Accumulator;
    using pofps::raw_mouse::PointerSpeedScale;

    // Windows' pointer speeds without acceleration.
    if (!Near(PointerSpeedScale(10), 1.0) || !Near(PointerSpeedScale(1), 1.0 / 32.0) ||
        !Near(PointerSpeedScale(2), 1.0 / 16.0) || !Near(PointerSpeedScale(3), 1.0 / 8.0) ||
        !Near(PointerSpeedScale(6), 0.5) || !Near(PointerSpeedScale(14), 2.0) ||
        !Near(PointerSpeedScale(20), 3.5) || !Near(PointerSpeedScale(25), 3.5) ||
        !Near(PointerSpeedScale(0), 1.0 / 32.0)) {
        return Fail("pointer speed scale");
    }

    // Fractions are kept, in both directions, and nothing is lost.
    Accumulator motion;
    int x = 0;
    int y = 0;
    for (int i = 0; i < 10; ++i) {
        motion.Add(0.25, -0.25);
    }
    motion.Take(x, y);
    if (x != 2 || y != -2) {
        return Fail("whole counts of 2.5 / -2.5");
    }
    motion.Add(0.5, -0.5);
    motion.Take(x, y);
    if (x != 1 || y != -1) {
        return Fail("the rest is kept");
    }
    motion.Take(x, y);
    if (x != 0 || y != 0) {
        return Fail("nothing left");
    }

    // Bounded for SDL's 16-bit motion; the rest follows in the next read.
    motion.Add(20000.0, -20000.0);
    motion.Take(x, y);
    if (x != 16000 || y != -16000) {
        return Fail("bounded");
    }
    motion.Take(x, y);
    if (x != 4000 || y != -4000) {
        return Fail("the bounded rest follows");
    }

    motion.Add(3.7, 1.2);
    motion.Clear();
    motion.Take(x, y);
    if (x != 0 || y != 0) {
        return Fail("clear");
    }
    std::cout << "raw_mouse tests passed\n";
    return 0;
}
