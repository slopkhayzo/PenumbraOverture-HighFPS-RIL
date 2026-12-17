#pragma once

#include "target_mapping.h"

#include <string>

namespace pofps::telemetry {

[[nodiscard]] bool Install(const target::Mapping& mapping,
                           int reportIntervalSeconds,
                           bool telemetryEnabled,
                           bool renderUnlockEnabled,
                           bool cameraInterpolationEnabled,
                           bool handsRootInterpolationEnabled,
                           bool worldRootInterpolationEnabled,
                           bool handsPoseInterpolationEnabled,
                           bool worldPoseInterpolationEnabled,
                           bool ragdollPoseInterpolationEnabled,
                           bool particleInterpolationEnabled,
                           bool imageTrailTimingEnabled,
                           bool motionBlurTimingEnabled,
                           bool mouseOverlayEnabled,
                           bool mouseAxisCorrectionEnabled,
                           bool interactionCursorInterpolationEnabled,
                           bool guiMouseOverlayEnabled,
                           bool sessionActive,
                           bool traceActive,
                           // Non-null: the render thread is enabled.
                           void* fetchOcclusionQueries,
                           // Non-null: the matrix arena is enabled.
                           void* renderListAdd,
                           bool concurrent, double presentDelayMs,
                           std::wstring& error) noexcept;
void Shutdown() noexcept;

} // namespace pofps::telemetry
