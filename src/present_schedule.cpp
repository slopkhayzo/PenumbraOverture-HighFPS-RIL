#include "present_schedule.h"

#include <algorithm>
#include <cmath>
#include <functional>

namespace pofps::schedule {

double FineClock::Update(const double counterMs, const double ticksMs) noexcept {
    const double offset = ticksMs - counterMs;
    if (!valid_ || std::abs(offset - offset_) > kResyncMs) {
        offset_ = offset;
        valid_ = true;
    } else {
        const double elapsed = (std::max)(0.0, counterMs - lastCounterMs_);
        offset_ = (std::max)(offset_ - elapsed * kDecayPerMs, offset);
    }
    lastCounterMs_ = counterMs;
    return counterMs + offset_;
}

void DelayControl::Configure(const double fixedMs) noexcept {
    *this = {};
    if (std::isfinite(fixedMs) && fixedMs >= 0.0) {
        fixed_ = true;
        delay_ = (std::min)(fixedMs, kMaximumMs);
    }
}

double DelayControl::Note(const double latenessMs) noexcept {
    if (fixed_ || !std::isfinite(latenessMs) || latenessMs > kMaximumMs) {
        return delay_;
    }
    recent_[next_] = (std::max)(0.0, latenessMs);
    next_ = (next_ + 1) % recent_.size();
    count_ = (std::min)(count_ + 1, recent_.size());
    std::array<double, 3> latest{};
    std::partial_sort_copy(recent_.begin(), recent_.begin() + count_, latest.begin(), latest.end(),
                           std::greater<>());
    const double wanted = (std::min)(latest.back() + kMarginMs, kMaximumMs);
    delay_ = wanted > delay_ ? (std::min)(delay_ + kRaiseMs, wanted)
                             : (std::max)(delay_ - kLowerMs, wanted);
    return delay_;
}

bool ShownPhase(const double nowMs, const double delayMs, const double dueMs, const double stepMs,
                double& alpha) noexcept {
    alpha = 0.0;
    if (!std::isfinite(nowMs) || !std::isfinite(delayMs) || !std::isfinite(dueMs) ||
        !std::isfinite(stepMs) || stepMs < 1.0 || stepMs > 1000.0) {
        return false;
    }
    const double raw = (nowMs - delayMs - dueMs) / stepMs;
    if (raw < -2.0 || raw > 2.25) {
        return false;
    }
    alpha = std::clamp(raw, 0.0, 1.0);
    return true;
}

} // namespace pofps::schedule
