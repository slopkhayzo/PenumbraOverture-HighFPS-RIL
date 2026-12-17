#include "config.h"

#include <Windows.h>

#include <algorithm>
#include <array>
#include <cwctype>
#include <string_view>

namespace pofps {

bool ReadBool(const std::wstring& path, const wchar_t* section,
              const wchar_t* key, const bool fallback) noexcept {
    std::array<wchar_t, 32> buffer{};
    const wchar_t* defaultValue = fallback ? L"true" : L"false";
    const DWORD length = GetPrivateProfileStringW(
        section, key, defaultValue, buffer.data(),
        static_cast<DWORD>(buffer.size()), path.c_str());

    std::wstring value(buffer.data(), length);
    value.erase(value.begin(), std::find_if(value.begin(), value.end(),
                                            [](const wchar_t ch) {
                                                return !std::iswspace(ch);
                                            }));
    value.erase(std::find_if(value.rbegin(), value.rend(),
                             [](const wchar_t ch) {
                                 return !std::iswspace(ch);
                             }).base(),
                value.end());
    std::transform(value.begin(), value.end(), value.begin(),
                   [](const wchar_t ch) {
                       return static_cast<wchar_t>(std::towlower(ch));
                   });

    if (value == L"1" || value == L"true" || value == L"yes" ||
        value == L"on") {
        return true;
    }
    if (value == L"0" || value == L"false" || value == L"no" ||
        value == L"off") {
        return false;
    }
    return fallback;
}

Settings LoadSettings(const std::wstring& path) noexcept {
    Settings result{};
    result.enabled = ReadBool(path, L"General", L"Enabled", true);
    result.diagnostics = ReadBool(path, L"General", L"Diagnostics", true);
    result.telemetry = ReadBool(path, L"Telemetry", L"Enabled", true);
    result.motionTrace = ReadBool(path, L"Telemetry", L"MotionTrace", false);
    result.reportIntervalSeconds = std::clamp(
        static_cast<int>(GetPrivateProfileIntW(
            L"Telemetry", L"ReportIntervalSeconds", 5, path.c_str())),
        1, 3600);

    FeatureSettings& f = result.features;
    f.renderUnlock = ReadBool(path, L"Features", L"RenderUnlock", false);
    f.presentationLimiter =
        ReadBool(path, L"Features", L"PresentationLimiter", false);
    f.cameraInterpolation =
        ReadBool(path, L"Features", L"CameraInterpolation", false);
    f.handsRootInterpolation =
        ReadBool(path, L"Features", L"HandsRootInterpolation", false);
    f.worldRootInterpolation =
        ReadBool(path, L"Features", L"WorldRootInterpolation", false);
    f.handsPoseInterpolation =
        ReadBool(path, L"Features", L"HandsPoseInterpolation", false);
    f.worldPoseInterpolation =
        ReadBool(path, L"Features", L"WorldPoseInterpolation", false);
    f.ragdollPoseInterpolation =
        ReadBool(path, L"Features", L"RagdollPoseInterpolation", false);
    f.particleInterpolation =
        ReadBool(path, L"Features", L"ParticleInterpolation", false);
    f.imageTrailTiming =
        ReadBool(path, L"Features", L"ImageTrailTiming", false);
    f.motionBlurTiming =
        ReadBool(path, L"Features", L"MotionBlurTiming", false);
    f.mouseOverlay = ReadBool(path, L"Features", L"MouseOverlay", false);
    f.mouseAxisCorrection =
        ReadBool(path, L"Features", L"MouseAxisCorrection", false);
    f.interactionCursorInterpolation = ReadBool(
        path, L"Features", L"InteractionCursorInterpolation", false);
    f.guiMouseOverlay = ReadBool(path, L"Features", L"GuiMouseOverlay", false);
    f.rawMouse = ReadBool(path, L"Features", L"RawMouse", false);

    result.targetFps = std::clamp(
        static_cast<int>(GetPrivateProfileIntW(
            L"Timing", L"TargetFPS", 0, path.c_str())),
        0, 1000);
    return result;
}

bool AnyBehaviorFeatureEnabled(const FeatureSettings& f) noexcept {
    return f.renderUnlock || f.presentationLimiter || f.cameraInterpolation ||
           f.handsRootInterpolation || f.worldRootInterpolation ||
           f.handsPoseInterpolation || f.worldPoseInterpolation ||
           f.ragdollPoseInterpolation || f.particleInterpolation ||
           f.imageTrailTiming || f.motionBlurTiming || f.mouseOverlay ||
           f.mouseAxisCorrection || f.interactionCursorInterpolation ||
           f.guiMouseOverlay || f.rawMouse;
}

} // namespace pofps
