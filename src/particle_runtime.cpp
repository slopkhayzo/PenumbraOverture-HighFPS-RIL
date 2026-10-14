#include "particle_runtime.h"

#include "guarded_memory.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace pofps::particle {
namespace {

constexpr std::ptrdiff_t kParticleVectorBeginOffset = -0x68;
constexpr std::ptrdiff_t kParticleVectorEndOffset = -0x64;
constexpr std::ptrdiff_t kParticleVectorCapacityOffset = -0x60;
constexpr std::ptrdiff_t kActiveParticleCountOffset = -0x5C;
constexpr std::ptrdiff_t kGraphicsDirtyOffset = -0x04;
constexpr std::ptrdiff_t kDrawTypeOffset = 0x450;
constexpr std::ptrdiff_t kEmitterTypeOffset = 0x460;
constexpr std::size_t kUpdateGraphicsVtableIndex = 20;
constexpr std::size_t kPositionOffset = 0x00;
constexpr std::size_t kLastPositionOffset = 0x0C;
constexpr std::uint32_t kLineDrawType = 2;
constexpr std::uint32_t kBeamEmitterType = 1;

const std::uint8_t* Offset(const void* const base,
                           const std::ptrdiff_t offset) noexcept {
    return static_cast<const std::uint8_t*>(base) + offset;
}

std::uint8_t* Offset(void* const base,
                     const std::ptrdiff_t offset) noexcept {
    return static_cast<std::uint8_t*>(base) + offset;
}

template <typename T>
bool ReadAt(const void* const base, const std::ptrdiff_t offset,
            T& value) noexcept {
    return memory::TryReadAt(base, offset, value);
}

template <typename Vector>
bool IsFinite(const Vector& value) noexcept {
    return std::isfinite(value.x) && std::isfinite(value.y) &&
           std::isfinite(value.z);
}

template <typename Vector>
bool Equal(const Vector& left, const Vector& right) noexcept {
    return std::memcmp(&left, &right, sizeof(left)) == 0;
}

} // namespace

void Runtime::Configure(const RuntimeFunctions& functions) noexcept {
    Reset();
    functions_ = functions;
}

void Runtime::Reset() noexcept {
    calls_ = {};
    restore_ = {};
    callCount_ = 0;
    collecting_ = false;
    presenting_ = false;
}

void Runtime::BeginCollection() noexcept {
    calls_ = {};
    callCount_ = 0;
    collecting_ = true;
}

void Runtime::EndCollection() noexcept { collecting_ = false; }

ObserveResult Runtime::Observe(void* const emitter, void* const camera,
                               const float frameTime,
                               void* const renderList) noexcept {
    if (!collecting_ || emitter == nullptr || camera == nullptr ||
        !std::isfinite(frameTime)) {
        return ObserveResult::invalid;
    }
    if (!memory::HasVtableEntry(emitter, kUpdateGraphicsVtableIndex,
                                functions_.updateGraphicsTarget)) {
        return ObserveResult::invalid;
    }
    std::uint32_t drawType = 0;
    std::uint32_t emitterType = 0;
    if (!ReadAt(emitter, kDrawTypeOffset, drawType) || drawType > 3 ||
        !ReadAt(emitter, kEmitterTypeOffset, emitterType) || emitterType > 1) {
        return ObserveResult::invalid;
    }
    if (emitterType == kBeamEmitterType) {
        return ObserveResult::ignoredBeam;
    }
    if (drawType == kLineDrawType) {
        return ObserveResult::ignoredLine;
    }
    for (std::size_t index = 0; index < callCount_; ++index) {
        if (calls_[index].emitter == emitter) {
            return ObserveResult::duplicate;
        }
    }
    if (callCount_ == calls_.size()) {
        return ObserveResult::capacityExhausted;
    }
    calls_[callCount_++] = {emitter, camera, renderList, frameTime};
    return ObserveResult::added;
}

bool Runtime::ValidateEmitter(void* const emitter,
                              std::uint32_t& activeCount,
                              void**& particles,
                              std::uint8_t*& dirty) const noexcept {
    if (emitter == nullptr || functions_.updateGraphics == nullptr ||
        functions_.updateGraphicsTarget == nullptr) {
        return false;
    }
    void** end = nullptr;
    void** capacity = nullptr;
    std::uint32_t drawType = 0;
    std::uint32_t emitterType = 0;
    std::uint8_t dirtyValue = 0;
    if (!memory::HasVtableEntry(emitter, kUpdateGraphicsVtableIndex,
                                functions_.updateGraphicsTarget) ||
        !ReadAt(emitter, kParticleVectorBeginOffset, particles) ||
        !ReadAt(emitter, kParticleVectorEndOffset, end) ||
        !ReadAt(emitter, kParticleVectorCapacityOffset, capacity) ||
        !ReadAt(emitter, kActiveParticleCountOffset, activeCount) ||
        !ReadAt(emitter, kDrawTypeOffset, drawType) || drawType > 3 ||
        drawType == kLineDrawType ||
        !ReadAt(emitter, kEmitterTypeOffset, emitterType) ||
        emitterType != 0 ||
        !ReadAt(emitter, kGraphicsDirtyOffset, dirtyValue) || dirtyValue > 1) {
        return false;
    }
    dirty = Offset(emitter, kGraphicsDirtyOffset);
    if (particles == nullptr) {
        return false;
    }
    const auto beginAddress = reinterpret_cast<std::uintptr_t>(particles);
    const auto endAddress = reinterpret_cast<std::uintptr_t>(end);
    const auto capacityAddress = reinterpret_cast<std::uintptr_t>(capacity);
    if (endAddress < beginAddress || capacityAddress < endAddress ||
        (endAddress - beginAddress) % sizeof(void*) != 0 ||
        (capacityAddress - beginAddress) % sizeof(void*) != 0) {
        return false;
    }
    const auto vectorCount = static_cast<std::size_t>(
        (endAddress - beginAddress) / sizeof(void*));
    const auto vectorCapacity = static_cast<std::size_t>(
        (capacityAddress - beginAddress) / sizeof(void*));
    return activeCount <= vectorCount && vectorCount <= vectorCapacity &&
           activeCount <= kMaximumParticlesPerEmitter;
}

// One guarded pass over the emitter's particles: no page queries and no
// per-particle calls. Nothing is written to the game here.
bool Runtime::CaptureParticles(void** const particles,
                               const std::uint32_t count, const float alpha,
                               bool& changed) noexcept {
    changed = false;
    __try {
        for (std::uint32_t index = 0; index < count; ++index) {
            void* const particle = particles[index];
            if (particle == nullptr) {
                return false;
            }
            RestoreEntry& entry = restore_[index];
            Vector3 previous;
            std::memcpy(&entry.position, Offset(particle, kPositionOffset),
                        sizeof(Vector3));
            std::memcpy(&previous, Offset(particle, kLastPositionOffset),
                        sizeof(Vector3));
            entry.particle = particle;
            entry.interpolated = {
                previous.x + (entry.position.x - previous.x) * alpha,
                previous.y + (entry.position.y - previous.y) * alpha,
                previous.z + (entry.position.z - previous.z) * alpha,
            };
            if (!IsFinite(entry.position) || !IsFinite(previous) ||
                !IsFinite(entry.interpolated)) {
                return false;
            }
            changed = changed || !Equal(entry.position, entry.interpolated);
        }
        return true;
    } __except (memory::FaultFilter(GetExceptionCode())) {
        return false;
    }
}

bool Runtime::WriteParticles(const std::uint32_t count,
                             const bool interpolated) noexcept {
    bool written = true;
    for (std::uint32_t index = 0; index < count; ++index) {
        const RestoreEntry& entry = restore_[index];
        // Guarded per particle so one bad entry cannot strand the rest in
        // their temporary positions.
        written = memory::TryWrite(
                      Offset(entry.particle, kPositionOffset),
                      interpolated ? entry.interpolated : entry.position) &&
                  written;
    }
    return written;
}

bool Runtime::PresentOne(const Call& call, const double alpha,
                         BatchResult& result) noexcept {
    std::uint32_t activeCount = 0;
    void** particles = nullptr;
    std::uint8_t* dirty = nullptr;
    if (!ValidateEmitter(call.emitter, activeCount, particles, dirty)) {
        return false;
    }
    if (activeCount == 0) {
        ++result.stationarySkipped;
        return true;
    }

    bool changed = false;
    if (!CaptureParticles(particles, activeCount, static_cast<float>(alpha),
                          changed)) {
        return false;
    }
    if (!changed) {
        ++result.stationarySkipped;
        return true;
    }

    std::uint8_t savedDirty = 0;
    if (!memory::TryRead(dirty, savedDirty)) {
        return false;
    }
    if (!WriteParticles(activeCount, true) ||
        !memory::TryWrite(dirty, std::uint8_t{1})) {
        if (!WriteParticles(activeCount, false) ||
            !memory::TryWrite(dirty, savedDirty)) {
            ++result.restoreFailed;
        }
        return false;
    }

    using UpdateGraphicsFn =
        void(__thiscall*)(void*, void*, float, void*);
    const auto update =
        reinterpret_cast<UpdateGraphicsFn>(functions_.updateGraphics);
    update(call.emitter, call.camera, call.frameTime, call.renderList);
    ++result.regenerated;

    const bool particlesRestored = WriteParticles(activeCount, false);
    if (!memory::TryWrite(dirty, savedDirty) || !particlesRestored) {
        ++result.restoreFailed;
        return false;
    }
    result.particles += activeCount;
    ++result.applied;
    return true;
}

BatchResult Runtime::Present(const clock::Sample& clockSample) noexcept {
    BatchResult result{};
    if (presenting_) {
        ++result.invalid;
        return result;
    }
    presenting_ = true;
    for (std::size_t index = 0; index < callCount_; ++index) {
        ++result.targets;
        if (clockSample.kind != clock::SampleKind::interpolated ||
            !std::isfinite(clockSample.alpha) || clockSample.alpha < 0.0 ||
            clockSample.alpha > 1.0) {
            ++result.clockWait;
            continue;
        }
        if (!PresentOne(calls_[index], clockSample.alpha, result)) {
            ++result.invalid;
        }
    }
    presenting_ = false;
    return result;
}

} // namespace pofps::particle
