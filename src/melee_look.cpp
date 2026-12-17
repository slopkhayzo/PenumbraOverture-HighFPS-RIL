#include "melee_look.h"

#include "guarded_memory.h"

#include <Windows.h>

#include <array>
#include <cstddef>
#include <cstdint>

namespace pofps::melee_look {
namespace {

constexpr std::uintptr_t kImageBase = 0x00400000;

// cPlayer: +0x2C8 the state, +0x2D0 the first of its state objects.
constexpr std::size_t kPlayerState = 0x2C8;
constexpr std::size_t kPlayerStates = 0x2D0;
// cPlayerState_WeaponMelee: its vtable, and +0x14 its weapon (the HUD model).
constexpr std::uintptr_t kMeleeStateVtable = 0x6463B0;
constexpr std::size_t kStateHudWeapon = 0x14;
// cHudModel_WeaponMelee: +0x148 the attack state, +0x1F0 the button held,
// +0x110 the game's init object, whose +0x111 is the simple swing option.
constexpr std::size_t kAttackState = 0x148;
constexpr std::size_t kButtonDown = 0x1F0;
constexpr std::size_t kInit = 0x110;
constexpr std::size_t kSimpleSwing = 0x111;

// The state's OnAddYaw (vtable slot 0x4C) gives the movement to the weapon's
// OnMouseMove; that returns true at once in the cases CameraTurns names, and
// otherwise the simple swing option. Both are checked up to these reads.
constexpr std::uintptr_t kStateAddYaw = 0x496360;
constexpr std::uintptr_t kStateAddYawSlot = kMeleeStateVtable + 0x4C;
constexpr std::array<std::uint8_t, 37> kStateAddYawCode = {
    0x83, 0xEC, 0x08, 0x8B, 0x44, 0x24, 0x0C, 0x8B, 0x49, 0x14, 0x8D, 0x14, 0x24,
    0x52, 0x89, 0x44, 0x24, 0x04, 0xC7, 0x44, 0x24, 0x08, 0x00, 0x00, 0x00, 0x00,
    0xE8, 0xE1, 0xAF, 0xFA, 0xFF, 0x83, 0xC4, 0x08, 0xC2, 0x04, 0x00};
constexpr std::uintptr_t kMouseMove = 0x441360;
constexpr std::array<std::uint8_t, 67> kMouseMoveCode = {
    0x81, 0xEC, 0x84, 0x00, 0x00, 0x00, 0x53, 0x55, 0x56, 0x8B, 0xE9, 0x8B, 0x85, 0x48,
    0x01, 0x00, 0x00, 0x57, 0x33, 0xFF, 0x3B, 0xC7, 0x0F, 0x84, 0x2D, 0x03, 0x00, 0x00,
    0x8A, 0x8D, 0xF0, 0x01, 0x00, 0x00, 0x84, 0xC9, 0x75, 0x14, 0x8B, 0x8D, 0x10, 0x01,
    0x00, 0x00, 0x8A, 0x91, 0x11, 0x01, 0x00, 0x00, 0x84, 0xD2, 0x0F, 0x84, 0x0F, 0x03,
    0x00, 0x00, 0x83, 0xF8, 0x01, 0x0F, 0x85, 0xFC, 0x00, 0x00, 0x00};
// Where both early jumps land: return true.
constexpr std::uintptr_t kMouseMoveTrue = 0x4416A9;
constexpr std::array<std::uint8_t, 13> kMouseMoveTrueCode = {
    0x5F, 0x5E, 0x5D, 0xB0, 0x01, 0x5B, 0x81, 0xC4, 0x84, 0x00, 0x00, 0x00, 0xC2};

bool g_known = false;

template <std::size_t N>
bool CodeMatches(const std::uintptr_t address, const std::array<std::uint8_t, N>& expected) {
    std::array<std::uint8_t, N> actual{};
    return memory::TryCopy(actual.data(), reinterpret_cast<const void*>(address), N) &&
           actual == expected;
}

template <typename T>
bool ReadAt(const void* object, const std::size_t offset, T& value) noexcept {
    return object != nullptr &&
           memory::TryRead(static_cast<const std::uint8_t*>(object) + offset, value);
}

} // namespace

bool CameraTurns(const HammerState& hammer) noexcept {
    return hammer.attackState == 0 || (!hammer.buttonDown && !hammer.simpleSwing);
}

bool Configure() noexcept {
    std::uintptr_t slot = 0;
    g_known = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr)) == kImageBase &&
              memory::TryRead(reinterpret_cast<const void*>(kStateAddYawSlot), slot) &&
              slot == kStateAddYaw && CodeMatches(kStateAddYaw, kStateAddYawCode) &&
              CodeMatches(kMouseMove, kMouseMoveCode) &&
              CodeMatches(kMouseMoveTrue, kMouseMoveTrueCode);
    return g_known;
}

bool Known() noexcept {
    return g_known;
}

Look Read(const void* player) noexcept {
    std::int32_t state = 0;
    if (!g_known || !ReadAt(player, kPlayerState, state) || state != kStateWeaponMelee) {
        return Look::notMelee;
    }
    const void* const* states = nullptr;
    const void* object = nullptr;
    std::uintptr_t vtable = 0;
    const void* hud = nullptr;
    const void* init = nullptr;
    HammerState hammer{};
    std::uint8_t buttonDown = 0;
    std::uint8_t simpleSwing = 0;
    if (!ReadAt(player, kPlayerStates, states) || states == nullptr ||
        !memory::TryRead(states + kStateWeaponMelee, object) ||
        !ReadAt(object, 0, vtable) || vtable != kMeleeStateVtable ||
        !ReadAt(object, kStateHudWeapon, hud) ||
        !ReadAt(hud, kAttackState, hammer.attackState) ||
        !ReadAt(hud, kButtonDown, buttonDown) || !ReadAt(hud, kInit, init) ||
        !ReadAt(init, kSimpleSwing, simpleSwing)) {
        return Look::swinging;  // unreadable: leave it to the game, as before
    }
    hammer.buttonDown = buttonDown != 0;
    hammer.simpleSwing = simpleSwing != 0;
    return CameraTurns(hammer) ? Look::turns : Look::swinging;
}

} // namespace pofps::melee_look
