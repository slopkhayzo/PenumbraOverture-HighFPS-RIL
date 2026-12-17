#pragma once

// Model-matrix arena (render-thread plan, Phase 4).
//
// While the render list is built (main thread), every renderable's
// GetModelMatrix / GetInvModelMatrix answer with a copy in the arena of the
// list being built, so the list's stored matrix pointers lead to copies, not
// to live objects the next tick rewrites. Frames read the front arena: the
// same getters answer from it, and each frame first interpolates the front
// arena's matrices from the previous arena's (the render list built one tick
// earlier) at the presentation clock's alpha. Pure code: no game addresses.

#include "presentation_clock.h"
#include "rigid_transform.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace pofps::arena {

struct Slot {
    const void* object = nullptr;
    // What frames read: interpolated each frame from rawModel / rawNull.
    transform::Matrix model{};      // GetModelMatrix(camera)
    transform::Matrix modelNull{};  // GetModelMatrix(NULL)
    transform::Matrix inverse{};    // GetInvModelMatrix()
    // As captured while the list was built (the tick's state).
    transform::Matrix rawModel{};
    transform::Matrix rawNull{};
    transform::Matrix rawInverse{};
    void* bounds = nullptr;  // a copy of the bounding volume (casters, effects)
    void* proxy = nullptr;   // a copy of the object (emitters, billboards, beams)
    bool hands = false;      // the player's hands or something attached to them
    bool hasModel = false;
    bool hasNull = false;
    bool hasInverse = false;
};

class Arena {
public:
    static constexpr std::size_t kCapacity = 8192;

    Arena();
    void Clear(std::uint64_t tickSerial) noexcept;
    // Slots never move once handed out (the render list keeps pointers into
    // them). Null when the arena is full.
    [[nodiscard]] Slot* FindOrAdd(const void* object) noexcept;
    [[nodiscard]] Slot* Find(const void* object) noexcept;
    [[nodiscard]] const Slot* Find(const void* object) const noexcept;
    [[nodiscard]] std::uint64_t TickSerial() const noexcept { return tickSerial_; }
    [[nodiscard]] std::size_t Size() const noexcept { return count_; }
    [[nodiscard]] Slot& At(std::size_t index) noexcept { return (*slots_)[index]; }
    [[nodiscard]] bool Contains(const void* address) const noexcept {
        return address >= slots_->data() && address < slots_->data() + kCapacity;
    }
    [[nodiscard]] std::uint32_t Overflows() const noexcept { return overflows_; }

private:
    static constexpr std::size_t kBuckets = kCapacity * 2;
    [[nodiscard]] static std::size_t Hash(const void* object) noexcept;
    std::unique_ptr<std::array<Slot, kCapacity>> slots_;
    std::unique_ptr<std::array<std::uint16_t, kBuckets>> buckets_;  // index + 1, 0 = empty
    std::size_t count_ = 0;
    std::uint64_t tickSerial_ = 0;
    std::uint32_t overflows_ = 0;
};

struct FrameResult {
    std::uint32_t slots = 0;
    std::uint32_t interpolated = 0;
    std::uint32_t unchanged = 0;
    std::uint32_t snapped = 0;       // no previous slot, non-rigid or a jump
    bool serialsMatch = false;       // the clock's pair is (previous, front)
};

// Three arenas: the back one being built, the front one frames draw, and the
// previous front (the older interpolation endpoint).
class Store {
public:
    // Main thread, as the render list update begins: the oldest arena,
    // cleared, becomes the back arena.
    Arena& BeginBuild(std::uint64_t tickSerial) noexcept;
    [[nodiscard]] int BackIndex() const noexcept { return building_ ? back_ : -1; }
    [[nodiscard]] Arena* Back() noexcept { return building_ ? &arenas_[back_] : nullptr; }
    // Main thread, when the list is built (with frames held off): the back
    // arena becomes the front one.
    void Publish() noexcept;
    [[nodiscard]] Arena* Front() noexcept { return front_ < 0 ? nullptr : &arenas_[front_]; }
    [[nodiscard]] Arena* Previous() noexcept {
        return previous_ < 0 ? nullptr : &arenas_[previous_];
    }
    // Frame: front matrices interpolated from the previous arena's. With an
    // invalid sample or serials that do not match the arenas, the front
    // arena's captured matrices are shown as they are.
    FrameResult Interpolate(const clock::Sample& sample) noexcept;
    void Reset() noexcept;

private:
    std::array<Arena, 3> arenas_{};
    int front_ = -1;
    int previous_ = -1;
    int back_ = -1;
    bool building_ = false;
};

// Rigid interpolation of one model matrix with the 1.x jump limits; false
// (result = newer) for non-rigid matrices or jumps.
[[nodiscard]] bool InterpolateModel(const transform::Matrix& older, const transform::Matrix& newer,
                                    double alpha, transform::Matrix& result) noexcept;

} // namespace pofps::arena
