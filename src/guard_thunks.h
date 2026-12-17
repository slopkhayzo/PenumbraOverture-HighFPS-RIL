#pragma once

// Guard thunks for x86 vtables: a replacement for each slot that first calls
// a callback with the slot index and the caller's return address, then
// continues into the original method with the caller's stack and registers
// (ecx = this, arguments, return value) untouched. One table per process.

#include <cstddef>
#include <cstdint>

namespace pofps::guard {

using Callback = void (*)(std::uint32_t slot, std::uint32_t callerReturnAddress);

// Fills replacements[0..count) with thunks for originals[0..count). The
// originals are copied. False when executable memory is unavailable or a
// table was already built.
[[nodiscard]] bool Build(void* const* originals, std::size_t count, Callback callback,
                         void** replacements) noexcept;

} // namespace pofps::guard
