#include "camera_runtime.h"

#include "guarded_memory.h"

#include <Windows.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <cstddef>
#include <cstdint>

namespace pofps::camera {
namespace {

constexpr std::size_t kSceneActiveCameraOffset = 0x64;
constexpr std::size_t kCameraPositionOffset = 0x04;
constexpr std::size_t kCameraPitchOffset = 0x20;
constexpr std::size_t kCameraYawOffset = 0x24;
constexpr std::size_t kCameraRollOffset = 0x28;
constexpr std::size_t kCameraPitchHighOffset = 0x2C;
constexpr std::size_t kCameraPitchLowOffset = 0x30;
constexpr std::size_t kCameraYawHighOffset = 0x34;
constexpr std::size_t kCameraYawLowOffset = 0x38;
constexpr std::size_t kCameraRotateModeOffset = 0x3C;
constexpr std::size_t kGetTypeVtableIndex = 3;
constexpr std::uint32_t kEulerAnglesMode = 0;
constexpr int kCameraType3D = 1;

// Page-queries a camera's GetType target the first time it is seen and
// remembers the answer, so the presentation path never repeats the query.
bool IsExecutable(const void* address) noexcept {
    static const void* validated = nullptr;
    if (address == nullptr) {
        return false;
    }
    if (address == validated) {
        return true;
    }
    MEMORY_BASIC_INFORMATION memory{};
    if (VirtualQuery(address, &memory, sizeof(memory)) != sizeof(memory) ||
        memory.State != MEM_COMMIT ||
        (memory.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0) {
        return false;
    }
    const DWORD executable = PAGE_EXECUTE | PAGE_EXECUTE_READ |
                             PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    if ((memory.Protect & executable) == 0) {
        return false;
    }
    validated = address;
    return true;
}

template <typename T>
bool ReadAt(const void* base, const std::size_t offset, T& value) noexcept {
    return memory::TryReadAt(base, static_cast<std::ptrdiff_t>(offset),
                             value);
}

bool LimitsAreFinite(const float pitchHigh, const float pitchLow,
                     const float yawHigh, const float yawLow) noexcept {
    constexpr float kMaximumSaneAngle = 1000.0F;
    return std::isfinite(pitchHigh) && std::isfinite(pitchLow) &&
           std::isfinite(yawHigh) && std::isfinite(yawLow) &&
           std::abs(pitchHigh) <= kMaximumSaneAngle &&
           std::abs(pitchLow) <= kMaximumSaneAngle &&
           std::abs(yawHigh) <= kMaximumSaneAngle &&
           std::abs(yawLow) <= kMaximumSaneAngle;
}

} // namespace

void Runtime::Configure(const Functions& functions) noexcept {
    functions_ = functions;
    Reset();
}

void Runtime::Reset() noexcept {
    history_.Reset();
    scene_ = nullptr;
    camera_ = nullptr;
    overriddenCamera_ = nullptr;
    authoritativePose_ = {};
    authoritativeLimits_ = {};
    overrideActive_ = false;
}

FrameResult Runtime::CaptureCompletedTick(
    const std::uint64_t tickSerial,
    const std::uint64_t clockGeneration) noexcept {
    if (scene_ == nullptr) {
        return FrameResult::noScene;
    }
    void* selected = nullptr;
    bool is3D = false;
    if (!SelectCamera(scene_, selected, is3D)) {
        history_.Reset();
        camera_ = nullptr;
        return FrameResult::noCamera;
    }
    if (!is3D) {
        history_.Reset();
        camera_ = nullptr;
        return FrameResult::notCamera3D;
    }
    Pose current{};
    if (!ReadPose(selected, current)) {
        history_.Reset();
        camera_ = nullptr;
        return FrameResult::invalidCamera;
    }
    if (camera_ != selected) {
        history_.Reset();
        camera_ = selected;
        (void)history_.Publish(tickSerial, clockGeneration, current);
        return FrameResult::identityChanged;
    }
    const PublishResult published =
        history_.Publish(tickSerial, clockGeneration, current);
    if (published.kind == PublishKind::appended ||
        published.kind == PublishKind::unchanged) {
        return FrameResult::captured;
    }
    return FrameResult::historyReset;
}

bool Runtime::SelectCamera(void* scene, void*& camera, bool& is3D) const noexcept {
    camera = nullptr;
    is3D = false;
    if (!ReadAt(scene, kSceneActiveCameraOffset, camera) || camera == nullptr) {
        return false;
    }
    void** vtable = nullptr;
    void* getTypeAddress = nullptr;
    if (!ReadAt(camera, 0, vtable) || vtable == nullptr ||
        !ReadAt(vtable, kGetTypeVtableIndex * sizeof(void*), getTypeAddress) ||
        !IsExecutable(getTypeAddress)) {
        return false;
    }
    using GetTypeFn = int(__thiscall*)(void*);
    const auto getType = reinterpret_cast<GetTypeFn>(getTypeAddress);
    is3D = getType(camera) == kCameraType3D;
    return true;
}

bool Runtime::ReadPose(void* camera, Pose& pose,
                       AngularLimits* const limits) const noexcept {
    std::uint32_t rotateMode = 0;
    AngularLimits readLimits{};
    if (!ReadAt(camera, kCameraPositionOffset, pose.position) ||
        !ReadAt(camera, kCameraPitchOffset, pose.pitch) ||
        !ReadAt(camera, kCameraYawOffset, pose.yaw) ||
        !ReadAt(camera, kCameraRollOffset, pose.roll) ||
        !ReadAt(camera, kCameraPitchHighOffset, readLimits.pitchHigh) ||
        !ReadAt(camera, kCameraPitchLowOffset, readLimits.pitchLow) ||
        !ReadAt(camera, kCameraYawHighOffset, readLimits.yawHigh) ||
        !ReadAt(camera, kCameraYawLowOffset, readLimits.yawLow) ||
        !ReadAt(camera, kCameraRotateModeOffset, rotateMode) ||
        rotateMode != kEulerAnglesMode || !IsFinite(pose) ||
        !LimitsAreFinite(readLimits.pitchHigh, readLimits.pitchLow,
                        readLimits.yawHigh, readLimits.yawLow)) {
        return false;
    }
    constexpr float kMaximumSanePosition = 10000000.0F;
    if (std::abs(pose.position.x) > kMaximumSanePosition ||
        std::abs(pose.position.y) > kMaximumSanePosition ||
        std::abs(pose.position.z) > kMaximumSanePosition) {
        return false;
    }
    if (limits != nullptr) {
        *limits = readLimits;
    }
    return true;
}

bool Runtime::SetPose(void* camera, const Pose& pose,
                      const AngularLimits& limits) const noexcept {
    if (camera != nullptr && camera == writeTarget_ && IsFinite(pose)) {
        // The proxy: write the fields as cCamera3D's setters do (pitch and yaw
        // clamped to nonzero limits; view and move matrices marked stale),
        // without its embedded node, which is shared with the live camera.
        constexpr std::ptrdiff_t kViewUpdated = 0x8D1;
        constexpr std::ptrdiff_t kMoveUpdated = 0x8D3;
        Pose target = pose;
        if (limits.yawHigh != 0.0F || limits.yawLow != 0.0F) {
            target.yaw = RebaseAngleNear(target.yaw, authoritativePose_.yaw);
        }
        AngularLimits own{};
        Pose ignored{};
        if (!ReadPose(camera, ignored, &own)) {
            return false;
        }
        if (own.pitchHigh != 0.0F || own.pitchLow != 0.0F) {
            target.pitch = (std::min)((std::max)(target.pitch, own.pitchLow), own.pitchHigh);
        }
        if (own.yawHigh != 0.0F || own.yawLow != 0.0F) {
            target.yaw = (std::min)((std::max)(target.yaw, own.yawLow), own.yawHigh);
        }
        auto* bytes = static_cast<std::uint8_t*>(camera);
        std::memcpy(bytes + kCameraPositionOffset, &target.position, sizeof(target.position));
        std::memcpy(bytes + kCameraPitchOffset, &target.pitch, sizeof(float));
        std::memcpy(bytes + kCameraYawOffset, &target.yaw, sizeof(float));
        std::memcpy(bytes + kCameraRollOffset, &target.roll, sizeof(float));
        bytes[kViewUpdated] = 1;
        bytes[kMoveUpdated] = 1;
        return true;
    }
    if (camera == nullptr || !IsFinite(pose) ||
        functions_.setPosition == nullptr || functions_.setPitch == nullptr ||
        functions_.setYaw == nullptr || functions_.setRoll == nullptr) {
        return false;
    }
    using SetPositionFn = void(__thiscall*)(void*, const Vec3&);
    using SetAngleFn = void(__thiscall*)(void*, float);
    const auto setPosition =
        reinterpret_cast<SetPositionFn>(functions_.setPosition);
    const auto setPitch = reinterpret_cast<SetAngleFn>(functions_.setPitch);
    const auto setYaw = reinterpret_cast<SetAngleFn>(functions_.setYaw);
    const auto setRoll = reinterpret_cast<SetAngleFn>(functions_.setRoll);

    Pose target = pose;
    if (limits.yawHigh != 0.0F || limits.yawLow != 0.0F) {
        target.yaw = RebaseAngleNear(target.yaw, authoritativePose_.yaw);
    }
    setPosition(camera, target.position);
    setPitch(camera, target.pitch);
    setYaw(camera, target.yaw);
    setRoll(camera, target.roll);

    Pose applied{};
    return ReadPose(camera, applied) && NearlyEqual(applied, target, 1.0e-4F);
}

FrameResult Runtime::Apply(void* scene, const std::uint64_t tickSerial,
                           const clock::Sample& clockSample) noexcept {
    if (overrideActive_) {
        return FrameResult::applyFailed;
    }
    scene_ = scene;
    void* selected = nullptr;
    bool is3D = false;
    if (!SelectCamera(scene, selected, is3D)) {
        history_.Reset();
        camera_ = nullptr;
        return FrameResult::noCamera;
    }
    if (!is3D) {
        history_.Reset();
        camera_ = nullptr;
        return FrameResult::notCamera3D;
    }

    Pose current{};
    AngularLimits limits{};
    // The proxy holds what was last published; the tick may be moving the
    // live camera right now.
    if (!ReadPose(writeTarget_ != nullptr ? writeTarget_ : selected, current, &limits)) {
        history_.Reset();
        camera_ = nullptr;
        return FrameResult::invalidCamera;
    }
    if (camera_ != selected) {
        history_.Reset();
        camera_ = selected;
        (void)history_.Publish(tickSerial, clockSample.generation, current);
        return FrameResult::identityChanged;
    }

    const SampleResult sampled = history_.Evaluate(clockSample);
    if (sampled.kind == SampleKind::clockUnavailable ||
        sampled.kind == SampleKind::generationMismatch) {
        return FrameResult::clockUnavailable;
    }
    if (sampled.kind == SampleKind::snapshotsMissing) {
        return FrameResult::snapshotsMissing;
    }
    if (sampled.kind != SampleKind::applied) {
        return FrameResult::invalidCamera;
    }

    authoritativePose_ = current;
    authoritativeLimits_ = limits;
    overriddenCamera_ = writeTarget_ != nullptr ? writeTarget_ : selected;
    if (!SetPose(overriddenCamera_, sampled.pose, authoritativeLimits_)) {
        (void)SetPose(overriddenCamera_, authoritativePose_,
                      authoritativeLimits_);
        overriddenCamera_ = nullptr;
        return FrameResult::applyFailed;
    }
    overrideActive_ = true;
    return FrameResult::applied;
}

bool Runtime::ApplyAngularPreview(const float pitchDelta,
                                  const float yawDelta, Pose* const before,
                                  Pose* const after) noexcept {
    if (!overrideActive_ || overriddenCamera_ == nullptr ||
        !std::isfinite(pitchDelta) || !std::isfinite(yawDelta)) {
        return false;
    }
    Pose pose{};
    if (!ReadPose(overriddenCamera_, pose)) {
        return false;
    }
    const Pose original = pose;
    pose.pitch += pitchDelta;
    pose.yaw += yawDelta;
    if (!IsFinite(pose) ||
        !SetPose(overriddenCamera_, pose, authoritativeLimits_)) {
        return false;
    }
    Pose applied{};
    if (!ReadPose(overriddenCamera_, applied)) {
        return false;
    }
    if (before != nullptr) {
        *before = original;
    }
    if (after != nullptr) {
        *after = applied;
    }
    return true;
}

FrameResult Runtime::Restore() noexcept {
    if (!overrideActive_) {
        return FrameResult::restored;
    }
    const bool restored = SetPose(overriddenCamera_, authoritativePose_,
                                  authoritativeLimits_);
    overrideActive_ = false;
    overriddenCamera_ = nullptr;
    return restored ? FrameResult::restored : FrameResult::restoreFailed;
}

const wchar_t* FrameResultName(const FrameResult result) noexcept {
    switch (result) {
    case FrameResult::applied: return L"applied";
    case FrameResult::restored: return L"restored";
    case FrameResult::captured: return L"captured";
    case FrameResult::noScene: return L"no-scene";
    case FrameResult::noCamera: return L"no-camera";
    case FrameResult::notCamera3D: return L"not-camera-3d";
    case FrameResult::identityChanged: return L"identity-changed";
    case FrameResult::invalidCamera: return L"invalid-camera";
    case FrameResult::historyReset: return L"history-reset";
    case FrameResult::clockUnavailable: return L"clock-unavailable";
    case FrameResult::snapshotsMissing: return L"snapshots-missing";
    case FrameResult::applyFailed: return L"apply-failed";
    case FrameResult::restoreFailed: return L"restore-failed";
    }
    return L"unknown";
}

} // namespace pofps::camera
