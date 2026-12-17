#include "guard_thunks.h"

#include <Windows.h>

#include <cstring>
#include <vector>

namespace pofps::guard {
namespace {

Callback g_callback = nullptr;
std::vector<void*> g_originals;
std::uint8_t* g_thunks = nullptr;
constexpr std::size_t kThunkSize = 10;

} // namespace

extern "C" void* __cdecl PofpsGuardEnter(const std::uint32_t slot,
                                         const std::uint32_t caller) {
    g_callback(slot, caller);
    return g_originals[slot];
}

namespace {

__declspec(naked) void GuardCommon() {
    // Entry: [esp] = slot (pushed by the slot's thunk), [esp+4] = the caller's
    // return address, then the method's arguments; ecx = this. Calls
    // PofpsGuardEnter(slot, caller) with eax/ecx/edx preserved, puts the
    // original method where the slot was and "returns" into it, so the method
    // sees exactly its caller's stack.
    __asm {
        push eax
        push ecx
        push edx
        mov eax, [esp + 16]
        push eax
        mov eax, [esp + 16]
        push eax
        call PofpsGuardEnter
        add esp, 8
        mov [esp + 12], eax
        pop edx
        pop ecx
        pop eax
        ret
    }
}

} // namespace

bool Build(void* const* originals, const std::size_t count, const Callback callback,
           void** replacements) noexcept {
    if (g_thunks != nullptr || count == 0 || callback == nullptr) {
        return false;
    }
    try {
        g_originals.assign(originals, originals + count);
    } catch (...) {
        return false;
    }
    g_thunks = static_cast<std::uint8_t*>(VirtualAlloc(
        nullptr, count * kThunkSize, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (g_thunks == nullptr) {
        return false;
    }
    g_callback = callback;
    for (std::size_t slot = 0; slot < count; ++slot) {
        std::uint8_t* thunk = g_thunks + slot * kThunkSize;
        thunk[0] = 0x68;  // push imm32 (the slot)
        const std::uint32_t value = static_cast<std::uint32_t>(slot);
        std::memcpy(thunk + 1, &value, sizeof(value));
        thunk[5] = 0xE9;  // jmp rel32 GuardCommon
        const std::int32_t rel = static_cast<std::int32_t>(
            reinterpret_cast<std::intptr_t>(&GuardCommon) -
            reinterpret_cast<std::intptr_t>(thunk + kThunkSize));
        std::memcpy(thunk + 6, &rel, sizeof(rel));
        replacements[slot] = thunk;
    }
    FlushInstructionCache(GetCurrentProcess(), g_thunks, count * kThunkSize);
    return true;
}

} // namespace pofps::guard
