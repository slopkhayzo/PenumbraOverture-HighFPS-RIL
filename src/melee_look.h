#pragma once

#include <cstdint>

// The hammer (the player's melee weapon state): whether mouse movement turns
// the camera now, so the mouse overlay and the axis correction can follow it
// as they do with empty hands.
namespace pofps::melee_look {

constexpr std::int32_t kStateWeaponMelee = 7;

struct HammerState {
    std::int32_t attackState = 0;
    bool buttonDown = false;
    bool simpleSwing = false;
};

// True when the game's weapon gives mouse movement straight to the camera,
// without looking at it: not swinging, or the button let go in the normal
// swing mode.
bool CameraTurns(const HammerState& hammer) noexcept;

// Checks this game's weapon code once; false leaves the hammer as before.
bool Configure() noexcept;
bool Known() noexcept;

enum class Look { notMelee, turns, swinging };

// For the player object; notMelee when not in the weapon state or unknown.
Look Read(const void* player) noexcept;

} // namespace pofps::melee_look
