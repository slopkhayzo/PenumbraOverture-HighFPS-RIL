#include "matrix_arena.h"

#include <cmath>
#include <cstring>

namespace pofps::arena {
namespace {

float TranslationDistance(const transform::Matrix& a, const transform::Matrix& b) noexcept {
    const float dx = a.values[3] - b.values[3];
    const float dy = a.values[7] - b.values[7];
    const float dz = a.values[11] - b.values[11];
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}

} // namespace

Arena::Arena()
    : slots_(std::make_unique<std::array<Slot, kCapacity>>()),
      buckets_(std::make_unique<std::array<std::uint16_t, kBuckets>>()) {
    buckets_->fill(0);
}

std::size_t Arena::Hash(const void* object) noexcept {
    std::uintptr_t value = reinterpret_cast<std::uintptr_t>(object);
    value ^= value >> 15;
    value *= 0x2C1B3C6DU;
    value ^= value >> 12;
    return static_cast<std::size_t>(value) & (kBuckets - 1);
}

void Arena::Clear(const std::uint64_t tickSerial) noexcept {
    for (std::size_t i = 0; i < count_; ++i) {
        (*slots_)[i] = Slot{};
    }
    buckets_->fill(0);
    count_ = 0;
    tickSerial_ = tickSerial;
    overflows_ = 0;
}

Slot* Arena::Find(const void* object) noexcept {
    return const_cast<Slot*>(static_cast<const Arena*>(this)->Find(object));
}

const Slot* Arena::Find(const void* object) const noexcept {
    if (object == nullptr) {
        return nullptr;
    }
    for (std::size_t probe = 0, b = Hash(object); probe < kBuckets;
         ++probe, b = (b + 1) & (kBuckets - 1)) {
        const std::uint16_t entry = (*buckets_)[b];
        if (entry == 0) {
            return nullptr;
        }
        const Slot& slot = (*slots_)[entry - 1];
        if (slot.object == object) {
            return &slot;
        }
    }
    return nullptr;
}

Slot* Arena::FindOrAdd(const void* object) noexcept {
    if (object == nullptr) {
        return nullptr;
    }
    std::size_t b = Hash(object);
    for (std::size_t probe = 0; probe < kBuckets; ++probe, b = (b + 1) & (kBuckets - 1)) {
        const std::uint16_t entry = (*buckets_)[b];
        if (entry == 0) {
            break;
        }
        if ((*slots_)[entry - 1].object == object) {
            return &(*slots_)[entry - 1];
        }
    }
    if (count_ >= kCapacity) {
        ++overflows_;
        return nullptr;
    }
    Slot& slot = (*slots_)[count_];
    slot = Slot{};
    slot.object = object;
    (*buckets_)[b] = static_cast<std::uint16_t>(count_ + 1);
    ++count_;
    return &slot;
}

bool InterpolateModel(const transform::Matrix& older, const transform::Matrix& newer,
                      const double alpha, transform::Matrix& result) noexcept {
    if (!transform::IsRigid(older) || !transform::IsRigid(newer) ||
        TranslationDistance(older, newer) > transform::History::kMaximumPositionDeltaPerTick ||
        transform::OrientationDistance(older, newer) >
            transform::History::kMaximumOrientationDeltaPerTick ||
        !transform::Interpolate(older, newer, alpha, result)) {
        result = newer;
        return false;
    }
    return true;
}

Arena& Store::BeginBuild(const std::uint64_t tickSerial) noexcept {
    int oldest = 0;
    while (oldest == front_ || oldest == previous_) {
        ++oldest;
    }
    back_ = oldest;
    building_ = true;
    arenas_[back_].Clear(tickSerial);
    return arenas_[back_];
}

void Store::Publish() noexcept {
    if (!building_) {
        return;
    }
    previous_ = front_;
    front_ = back_;
    back_ = -1;
    building_ = false;
}

void Store::Reset() noexcept {
    front_ = previous_ = back_ = -1;
    building_ = false;
}

FrameResult Store::Interpolate(const clock::Sample& sample) noexcept {
    FrameResult result{};
    Arena* front = Front();
    if (front == nullptr) {
        return result;
    }
    Arena* previous = Previous();
    result.slots = static_cast<std::uint32_t>(front->Size());
    result.serialsMatch = previous != nullptr &&
                          sample.kind == clock::SampleKind::interpolated &&
                          sample.newerSerial == front->TickSerial() &&
                          sample.olderSerial == previous->TickSerial();
    const double alpha = sample.alpha;
    for (std::size_t i = 0; i < front->Size(); ++i) {
        Slot& slot = front->At(i);
        const Slot* old = result.serialsMatch ? previous->Find(slot.object) : nullptr;
        if (slot.hasModel) {
            if (old != nullptr && old->hasModel &&
                transform::NearlyEqual(old->rawModel, slot.rawModel, 0.0F)) {
                slot.model = slot.rawModel;
                ++result.unchanged;
            } else if (old != nullptr && old->hasModel &&
                       InterpolateModel(old->rawModel, slot.rawModel, alpha, slot.model)) {
                ++result.interpolated;
            } else {
                slot.model = slot.rawModel;
                ++result.snapped;
            }
        }
        if (slot.hasNull) {
            if (old != nullptr && old->hasNull &&
                InterpolateModel(old->rawNull, slot.rawNull, alpha, slot.modelNull)) {
                // interpolated
            } else {
                slot.modelNull = slot.rawNull;
            }
        }
        if (slot.hasInverse) {
            // The inverse of what is shown, when that is rigid; else as captured.
            const transform::Matrix& shown = slot.hasNull ? slot.modelNull : slot.model;
            if (!((slot.hasNull || slot.hasModel) && transform::IsRigid(shown) &&
                  transform::InverseRigid(shown, slot.inverse))) {
                slot.inverse = slot.rawInverse;
            }
        }
    }
    return result;
}

} // namespace pofps::arena
