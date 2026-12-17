#include "melee_look.h"

#include <iostream>

namespace {

int Fail(const char* message) {
    std::cerr << "FAIL: " << message << '\n';
    return 1;
}

} // namespace

int main() {
    using pofps::melee_look::CameraTurns;
    using pofps::melee_look::HammerState;

    // Not swinging: the camera turns, whatever the button or the option.
    if (!CameraTurns({0, false, false}) || !CameraTurns({0, true, false}) ||
        !CameraTurns({0, true, true}) || !CameraTurns({0, false, true})) {
        return Fail("not swinging");
    }
    // A swing held: the weapon reads the movement.
    for (int state = 1; state <= 5; ++state) {
        if (CameraTurns({state, true, false}) || CameraTurns({state, true, true})) {
            return Fail("swing held");
        }
    }
    // Let go: the normal swing mode turns the camera, the simple one does not
    // without looking at the movement.
    if (!CameraTurns({5, false, false}) || CameraTurns({2, false, true})) {
        return Fail("button let go");
    }
    // Outside the game (the code check fails) nobody is in the weapon state.
    int fakePlayer[256] = {};
    fakePlayer[0x2C8 / 4] = pofps::melee_look::kStateWeaponMelee;
    if (pofps::melee_look::Configure() || pofps::melee_look::Known() ||
        pofps::melee_look::Read(fakePlayer) != pofps::melee_look::Look::notMelee) {
        return Fail("unknown code");
    }
    std::cout << "melee_look tests passed\n";
    return 0;
}
