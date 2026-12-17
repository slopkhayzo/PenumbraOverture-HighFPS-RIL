#pragma once

#include <string>

namespace pofps {

struct FeatureSettings {
    bool renderUnlock = false;
    bool presentationLimiter = false;
    bool cameraInterpolation = false;
    bool handsRootInterpolation = false;
    bool worldRootInterpolation = false;
    bool handsPoseInterpolation = false;
    bool worldPoseInterpolation = false;
    bool ragdollPoseInterpolation = false;
    bool particleInterpolation = false;
    bool imageTrailTiming = false;
    bool motionBlurTiming = false;
    bool mouseOverlay = false;
    bool mouseAxisCorrection = false;
    bool interactionCursorInterpolation = false;
    bool guiMouseOverlay = false;
    bool rawMouse = false;
};

struct Settings {
    bool enabled = true;
    bool diagnostics = true;
    bool telemetry = true;
    bool motionTrace = false;
    int reportIntervalSeconds = 5;
    int targetFps = 0;
    FeatureSettings features{};
};

// true/1/yes/on, false/0/no/off; anything else, or no such key: the fallback.
[[nodiscard]] bool ReadBool(const std::wstring& path, const wchar_t* section,
                            const wchar_t* key, bool fallback) noexcept;
[[nodiscard]] Settings LoadSettings(const std::wstring& path) noexcept;
[[nodiscard]] bool AnyBehaviorFeatureEnabled(const FeatureSettings& features) noexcept;

} // namespace pofps
