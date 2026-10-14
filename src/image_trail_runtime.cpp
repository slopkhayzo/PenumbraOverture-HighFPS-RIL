#include "image_trail_runtime.h"

#include "post_effect_timing.h"

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace pofps::image_trail {
namespace {

constexpr std::size_t kActiveOffset = 0x28;
constexpr std::size_t kFirstPassOffset = 0x29;
constexpr std::size_t kAmountOffset = 0x30;
constexpr float kReferenceRateHz = 60.0F;

template <typename T>
T ReadAt(const void* const object, const std::size_t offset) noexcept {
    T value{};
    std::memcpy(&value,
                static_cast<const std::uint8_t*>(object) + offset,
                sizeof(value));
    return value;
}

template <typename T>
void WriteAt(void* const object, const std::size_t offset,
             const T& value) noexcept {
    std::memcpy(static_cast<std::uint8_t*>(object) + offset,
                &value, sizeof(value));
}

} // namespace

BeginResult Runtime::Begin(void* const renderer,
                           const float frameTimeSeconds) noexcept {
    if (overrideActive_) {
        return {BeginKind::reentrant, stockAmount_, stockAmount_};
    }
    if (renderer == nullptr) {
        return {};
    }

    const std::uint8_t active = ReadAt<std::uint8_t>(renderer, kActiveOffset);
    const std::uint8_t firstPass =
        ReadAt<std::uint8_t>(renderer, kFirstPassOffset);
    const float stockAmount = ReadAt<float>(renderer, kAmountOffset);
    if (active > 1 || firstPass > 1) {
        return {BeginKind::invalid, stockAmount, stockAmount};
    }
    if (active == 0) {
        return {BeginKind::inactive, stockAmount, stockAmount};
    }
    if (firstPass != 0) {
        return {BeginKind::firstPass, stockAmount, stockAmount};
    }

    float correctedAmount = 0.0F;
    if (!post_effect::CorrectImageTrailAmount(
            stockAmount, frameTimeSeconds, kReferenceRateHz,
            correctedAmount)) {
        return {BeginKind::invalid, stockAmount, stockAmount};
    }

    renderer_ = renderer;
    stockAmount_ = stockAmount;
    overrideActive_ = true;
    WriteAt(renderer_, kAmountOffset, correctedAmount);
    return {BeginKind::applied, stockAmount, correctedAmount};
}

EndKind Runtime::End() noexcept {
    if (!overrideActive_ || renderer_ == nullptr) {
        return EndKind::none;
    }
    WriteAt(renderer_, kAmountOffset, stockAmount_);
    const float restored = ReadAt<float>(renderer_, kAmountOffset);
    const bool exact = std::memcmp(&restored, &stockAmount_,
                                   sizeof(restored)) == 0;
    renderer_ = nullptr;
    stockAmount_ = 0.0F;
    overrideActive_ = false;
    return exact ? EndKind::restored : EndKind::restoreFailed;
}

void Runtime::Reset() noexcept {
    if (overrideActive_ && renderer_ != nullptr) {
        WriteAt(renderer_, kAmountOffset, stockAmount_);
    }
    renderer_ = nullptr;
    stockAmount_ = 0.0F;
    overrideActive_ = false;
}

} // namespace pofps::image_trail
