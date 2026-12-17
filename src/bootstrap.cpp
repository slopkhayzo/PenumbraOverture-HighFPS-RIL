#include "bootstrap.h"

#include "config.h"
#include "frame_capture.h"
#include "frame_trace.h"
#include "host_validation.h"
#include "logger.h"
#include "query_watch.h"
#include "raw_mouse.h"
#include "render_state.h"
#include "render_thread.h"
#include "session_runtime.h"
#include "target_mapping.h"
#include "telemetry.h"

#include <array>
#include <bit>
#include <iomanip>
#include <sstream>
#include <string>

namespace pofps {
namespace {

std::wstring ModulePath(const HMODULE module) {
    std::array<wchar_t, 32768> buffer{};
    const DWORD length = GetModuleFileNameW(module, buffer.data(),
                                            static_cast<DWORD>(buffer.size()));
    if (length == 0 || length >= buffer.size()) {
        return {};
    }
    return std::wstring(buffer.data(), length);
}

std::wstring IniPath(const HMODULE module) {
    std::wstring path = ModulePath(module);
    const std::size_t dot = path.find_last_of(L'.');
    if (dot != std::wstring::npos) {
        path.resize(dot);
    }
    path += L".ini";
    return path;
}

bool WaitForRuntimeModules() noexcept {
    constexpr DWORD kTimeoutMilliseconds = 10000;
    constexpr DWORD kPollMilliseconds = 25;
    DWORD elapsed = 0;
    while (elapsed < kTimeoutMilliseconds) {
        if (GetModuleHandleW(L"SDL.dll") != nullptr &&
            GetModuleHandleW(L"Newton.dll") != nullptr) {
            return true;
        }
        Sleep(kPollMilliseconds);
        elapsed += kPollMilliseconds;
    }
    return false;
}

std::wstring BoolText(const bool value) { return value ? L"true" : L"false"; }

// What the render thread adds to the hook transaction; null: not used.
struct RenderThreadHooks {
    void* fetchOcclusionQueries = nullptr;
    void* renderListAdd = nullptr;
};

void DisarmRenderThread() noexcept {
    render_state::ConfigureNothing();
    render_thread::Configure({});
}

// The logical processors this process may run on.
int ProcessorCount() noexcept {
    DWORD_PTR process = 0;
    DWORD_PTR system = 0;
    if (!GetProcessAffinityMask(GetCurrentProcess(), &process, &system) || process == 0) {
        return 2;  // unknown, or processors in several groups
    }
    return std::popcount(process);
}

// Drawing on a thread of its own (render-thread plan). The shipped mode is all
// or nothing: when any part does not match this game, none is used and the
// game draws on its main thread, as without [RenderThread]. Single parts (some
// keys switched off) are for tests and stay as far as they can be configured.
RenderThreadHooks ArmRenderThread(const render_thread::Settings& settings,
                                  const target::Mapping& mapping,
                                  const bool renderUnlock) {
    const bool anything = settings.enabled || settings.arena || settings.cameraProxy;
    if (!anything) {
        return {};
    }
    const auto off = [](const std::wstring& reason) {
        DisarmRenderThread();
        logger::Write(L"Render thread off: " + reason + L"; the game draws on its main thread.");
        return RenderThreadHooks{};
    };
    if (settings.enabled && !renderUnlock) {
        // It draws frames whenever it can; the game's 60 FPS limit is a part
        // of the main thread's loop.
        return off(L"it needs [Features] RenderUnlock");
    }
    if (settings.enabled && ProcessorCount() < 2) {
        return off(L"the game may use only one processor");
    }
    target::RenderThreadMapping addresses{};
    std::wstring error;
    if (!target::ResolveRenderThreadMapping(GetModuleHandleW(nullptr), addresses, error)) {
        return off(error);
    }
    RenderThreadHooks hooks{};
    std::wstring missing;
    const auto part = [&missing](const bool wanted, const bool configured, const wchar_t* name) {
        if (wanted && !configured) {
            missing += (missing.empty() ? L"" : L", ") + std::wstring(name);
        }
    };
    if (settings.arena) {
        render_state::Configure(true);
        render_state::ConfigureDeferredDeletes(settings.deferDeletes);
        hooks.renderListAdd = addresses.renderListAdd;
    }
    part(settings.cameraProxy,
         settings.cameraProxy && render_state::ConfigureCamera(true, mapping.sceneRender),
         L"camera");
    part(settings.twoLists,
         settings.twoLists && render_state::CameraProxyEnabled() &&
             render_state::ConfigureLists(true),
         L"render lists");
    const bool copies = settings.arena && render_state::ListsEnabled();
    part(settings.lights, settings.lights && copies && render_state::ConfigureLights(true),
         L"lights");
    part(settings.effects, settings.effects && copies && render_state::ConfigureEffects(true),
         L"effects");
    part(settings.skinning, settings.skinning && copies && render_state::ConfigureSkinning(true),
         L"skinning");
    part(settings.gui, settings.gui && copies && render_state::ConfigureGui(true), L"GUI");
    if (settings.Complete()) {
        part(true, missing.empty() && render_state::ConcurrentAvailable(),
             L"resources and updater");
        if (!missing.empty()) {
            return off(L"this game's code differs (" + missing + L")");
        }
    } else if (!missing.empty()) {
        logger::Write(L"Render state, parts not available: " + missing + L".");
    }
    if (settings.enabled && !query_watch::Configure(settings.testLostQueries)) {
        return off(L"this game's code differs (occlusion queries)");
    }
    if (settings.enabled) {
        hooks.fetchOcclusionQueries = addresses.fetchOcclusionQueries;
        render_thread::Configure(settings);
    }
    logger::Write(settings.Complete()
                      ? L"Render thread: on; it takes over after " +
                            std::to_wstring(settings.activateFrames) +
                            L" frames without drawing from the game's own thread."
                      : L"Render thread: test configuration, not all parts are on.");
    return hooks;
}

std::wstring PointerText(const void* pointer) {
    std::wostringstream stream;
    stream << L"0x" << std::hex << std::uppercase
           << reinterpret_cast<std::uintptr_t>(pointer);
    return stream.str();
}

} // namespace

DWORD WINAPI BootstrapThread(void* const parameter) noexcept {
    const HMODULE plugin = static_cast<HMODULE>(parameter);
    if (!logger::Initialize(plugin)) {
        return 1;
    }

    logger::Write(std::wstring(L"PenumbraOverture.FPSFix ") +
                  PENUMBRA_OVERTURE_FPS_FIX_VERSION +
                  L" diagnostic bootstrap starting (x86)");
    logger::Write(L"Log path: " + logger::Path());

    const std::wstring iniPath = IniPath(plugin);
    const Settings settings = LoadSettings(iniPath);
    logger::Write(L"Configuration: " + iniPath);
    logger::Write(L"Enabled=" + BoolText(settings.enabled) +
                  L", Diagnostics=" + BoolText(settings.diagnostics) +
                  L", Telemetry=" + BoolText(settings.telemetry));
    if (!settings.enabled) {
        logger::Write(L"Plugin disabled by configuration; no host scan performed.");
        return 0;
    }

    FeatureSettings unsupportedFeatures = settings.features;
    unsupportedFeatures.renderUnlock = false;
    unsupportedFeatures.cameraInterpolation = false;
    unsupportedFeatures.handsRootInterpolation = false;
    unsupportedFeatures.worldRootInterpolation = false;
    unsupportedFeatures.handsPoseInterpolation = false;
    unsupportedFeatures.worldPoseInterpolation = false;
    unsupportedFeatures.ragdollPoseInterpolation = false;
    unsupportedFeatures.particleInterpolation = false;
    unsupportedFeatures.imageTrailTiming = false;
    unsupportedFeatures.motionBlurTiming = false;
    unsupportedFeatures.mouseOverlay = false;
    unsupportedFeatures.mouseAxisCorrection = false;
    unsupportedFeatures.interactionCursorInterpolation = false;
    unsupportedFeatures.guiMouseOverlay = false;
    if (AnyBehaviorFeatureEnabled(unsupportedFeatures)) {
        logger::Write(
            L"WARNING: one or more requested behavior features are not yet "
            L"implemented and will remain inactive.");
    }

    const host::Report report = host::ValidateMainImage();
    if (!report.compatibleForDiagnostics) {
        logger::Write(L"Host validation failed closed: " + report.error);
        return 2;
    }

    if (!WaitForRuntimeModules()) {
        logger::Write(L"Host validation failed: SDL.dll/Newton.dll did not load within 10 seconds.");
        return 3;
    }

    std::wostringstream identity;
    identity << L"Diagnostic host accepted: path=" << report.imagePath
             << L", base=0x" << std::hex << std::uppercase << report.imageBase
             << L", imageSize=0x" << report.imageSize
             << L", timestamp=0x" << report.timestamp;
    logger::Write(identity.str());

    target::Mapping mapping{};
    std::wstring mappingError;
    if (!target::ResolveInitialLoopMapping(GetModuleHandleW(nullptr), mapping,
                                           mappingError)) {
        logger::Write(L"Initial loop mapping failed closed: " + mappingError);
        return 4;
    }
    logger::Write(L"Initial loop signatures accepted: cGame::Run=" +
                  PointerText(mapping.gameRun) + L", cLogicTimer::WantUpdate=" +
                  PointerText(mapping.logicTimerWantUpdate) + L", cUpdater::Update=" +
                  PointerText(mapping.updaterUpdate) + L", cScene::Render=" +
                  PointerText(mapping.sceneRender));
    logger::Write(L"Presentation imports accepted: SDL_GetTicks=" +
                  PointerText(mapping.sdlGetTicks) + L", SDL_GL_SwapBuffers=" +
                  PointerText(mapping.sdlGlSwapBuffers));
    logger::Write(L"Cadence imports accepted: NewtonUpdate=" +
                  PointerText(mapping.newtonUpdate) + L", SDL_PollEvent=" +
                  PointerText(mapping.sdlPollEvent) +
                  L", SDL_GetRelativeMouseState=" +
                  PointerText(mapping.sdlGetRelativeMouseState) +
                  L", SDL_PumpEvents=" + PointerText(mapping.sdlPumpEvents));
    logger::Write(L"Camera mappings accepted: SetPosition=" +
                  PointerText(mapping.cameraSetPosition) + L", SetPitch=" +
                  PointerText(mapping.cameraSetPitch) + L", SetYaw=" +
                  PointerText(mapping.cameraSetYaw) + L", SetRoll=" +
                  PointerText(mapping.cameraSetRoll));
    logger::Write(L"Mouse mappings accepted: cMouseSDL::Update=" +
                  PointerText(mapping.mouseSdlUpdate) +
                  L", cButtonHandler::Update=" +
                  PointerText(mapping.buttonHandlerUpdate) +
                  L", cPlayer::AddYaw=" + PointerText(mapping.playerAddYaw) +
                  L", cPlayer::AddPitch=" +
                  PointerText(mapping.playerAddPitch));
    logger::Write(L"World-root mapping accepted: cNode3D::SetMatrix=" +
                  PointerText(mapping.nodeSetMatrix) +
                  L", cNode3D::~cNode3D=" +
                  PointerText(mapping.nodeDestructor) +
                  L", cMeshEntity::GetModelMatrix=" +
                  PointerText(mapping.meshGetModelMatrix) +
                  L", iRenderable::GetInvModelMatrix=" +
                  PointerText(mapping.renderableGetInvModelMatrix));
    logger::Write(L"Hands-root mapping accepted: cPlayerHands::Update=" +
                  PointerText(mapping.playerHandsUpdate) +
                  L", iEntity3D::SetMatrix=" +
                  PointerText(mapping.entitySetMatrix));
    logger::Write(L"Skeletal-pose mappings accepted: cMeshEntity::UpdateGraphics=" +
                  PointerText(mapping.meshUpdateGraphics) +
                  L", cSubMeshEntity::UpdateGraphics=" +
                  PointerText(mapping.subMeshUpdateGraphics));
    logger::Write(L"Particle mapping accepted: iParticleEmitter3D::UpdateGraphics=" +
                  PointerText(mapping.particleEmitterUpdateGraphics));
    logger::Write(L"Post-effect mapping accepted: cRendererPostEffects::RenderImageTrail=" +
                  PointerText(mapping.rendererPostEffectsRenderImageTrail));
    logger::Write(L"Motion-blur mapping accepted: cRendererPostEffects::RenderMotionBlur=" +
                  PointerText(mapping.rendererPostEffectsRenderMotionBlur));
    // Recorded test sessions and the frame trace (render-thread plan, Phase 0).
    bool sessionActive = false;
    const session::Settings sessionSettings = session::LoadSettings(iniPath);
    session::SetFrameCap(sessionSettings.frameCap);
    if (sessionSettings.mode != session::Mode::off) {
        target::SessionMapping sessionMapping{};
        std::wstring sessionError;
        session::GameAccess access{};
        if (target::ResolveSessionMapping(GetModuleHandleW(nullptr),
                                          sessionMapping, sessionError)) {
            access.mainMenuSetActive = sessionMapping.mainMenuSetActive;
            access.saveHandlerLoadGameFromFile =
                sessionMapping.saveHandlerLoadGameFromFile;
            access.initSaveHandler = 0x19C;
            access.initMainMenu = 0x1D8;
            access.mainMenuActive = 0xC0;
            access.saveHandlerSaveDir = 0x28;
            sessionActive = session::Configure(sessionSettings, access, sessionError);
        }
        if (sessionActive) {
            logger::Write(std::wstring(L"Session ") +
                          session::ModeName(sessionSettings.mode) +
                          L" armed: load " + sessionSettings.load + L" from " +
                          sessionSettings.saveDir + L" once the main menu is up.");
        } else {
            logger::Write(L"Session disabled: " + sessionError);
        }
    }
    frame_capture::Configure(frame_capture::LoadSettings(iniPath));
    if (frame_capture::Enabled()) {
        logger::Write(L"Frame captures on (session ticks, alpha forced to 1 on capture frames).");
    }
    std::array<wchar_t, 1024> traceBuffer{};
    const DWORD traceLength = GetPrivateProfileStringW(
        L"Trace", L"File", L"", traceBuffer.data(),
        static_cast<DWORD>(traceBuffer.size()), iniPath.c_str());
    const std::wstring tracePath(traceBuffer.data(), traceLength);
    bool traceActive = false;
    if (!tracePath.empty()) {
        traceActive = frame_trace::Start(tracePath);
        logger::Write(traceActive ? L"Frame trace: " + tracePath
                                  : L"Frame trace could not be opened: " + tracePath);
    }

    const render_thread::Settings renderThreadSettings = render_thread::LoadSettings(iniPath);
    RenderThreadHooks renderThreadHooks =
        ArmRenderThread(renderThreadSettings, mapping, settings.features.renderUnlock);

    if (!sessionActive && !traceActive && renderThreadHooks.fetchOcclusionQueries == nullptr &&
        renderThreadHooks.renderListAdd == nullptr &&
        !settings.telemetry && !settings.features.renderUnlock &&
        !settings.features.cameraInterpolation &&
        !settings.features.handsRootInterpolation &&
        !settings.features.worldRootInterpolation &&
        !settings.features.handsPoseInterpolation &&
        !settings.features.worldPoseInterpolation &&
        !settings.features.ragdollPoseInterpolation &&
        !settings.features.particleInterpolation &&
        !settings.features.imageTrailTiming &&
        !settings.features.motionBlurTiming &&
        !settings.features.mouseOverlay &&
        !settings.features.mouseAxisCorrection &&
        !settings.features.interactionCursorInterpolation &&
        !settings.features.guiMouseOverlay && !settings.features.rawMouse) {
        logger::Write(L"Diagnostic mapping complete. Telemetry is disabled; no hooks installed.");
        return 0;
    }

    if (settings.features.rawMouse) {
        std::wstring rawError;
        logger::Write(raw_mouse::Install(mapping.sdlGetRelativeMouseState, rawError)
                          ? std::wstring(L"Raw mouse: mouse motion comes from raw input.")
                          : L"Raw mouse off: " + rawError + L"; SDL's motion is used.");
    }

    std::wstring telemetryError;
    const auto install = [&] {
        return telemetry::Install(
            mapping, settings.reportIntervalSeconds,
            settings.telemetry, settings.features.renderUnlock,
            settings.features.cameraInterpolation,
            settings.features.handsRootInterpolation,
            settings.features.worldRootInterpolation,
            settings.features.handsPoseInterpolation,
            settings.features.worldPoseInterpolation,
            settings.features.ragdollPoseInterpolation,
            settings.features.particleInterpolation,
            settings.features.imageTrailTiming,
            settings.features.motionBlurTiming,
            settings.features.mouseOverlay,
            settings.features.mouseAxisCorrection,
            settings.features.interactionCursorInterpolation,
            settings.features.guiMouseOverlay,
            sessionActive, traceActive,
            renderThreadHooks.fetchOcclusionQueries, renderThreadHooks.renderListAdd,
            renderThreadHooks.fetchOcclusionQueries != nullptr && renderThreadSettings.loop &&
            renderThreadSettings.concurrent,
            renderThreadSettings.presentDelayMs,
            telemetryError);
    };
    bool installed = install();
    if (!installed && (renderThreadHooks.fetchOcclusionQueries != nullptr ||
                       renderThreadHooks.renderListAdd != nullptr)) {
        logger::Write(L"Render thread off: its hooks could not be installed (" +
                      telemetryError + L"); the game draws on its main thread.");
        DisarmRenderThread();
        renderThreadHooks = {};
        telemetryError.clear();
        installed = install();
    }
    if (!installed) {
        logger::Write(L"Telemetry hook transaction failed closed: " + telemetryError);
        return 5;
    }
    logger::Write(L"Hook transaction committed: render unlock=" +
                  BoolText(settings.features.renderUnlock) +
                  L", camera interpolation=" +
                  BoolText(settings.features.cameraInterpolation) +
                  L", hands-root interpolation=" +
                  BoolText(settings.features.handsRootInterpolation) +
                  L", world-root interpolation=" +
                  BoolText(settings.features.worldRootInterpolation) +
                  L", hands-pose interpolation=" +
                  BoolText(settings.features.handsPoseInterpolation) +
                  L", world-pose interpolation=" +
                  BoolText(settings.features.worldPoseInterpolation) +
                  L", ragdoll-pose interpolation=" +
                  BoolText(settings.features.ragdollPoseInterpolation) +
                  L", particle interpolation=" +
                  BoolText(settings.features.particleInterpolation) +
                  L", image-trail timing=" +
                  BoolText(settings.features.imageTrailTiming) +
                  L", motion-blur timing=" +
                  BoolText(settings.features.motionBlurTiming) +
                  L", mouse overlay=" +
                  BoolText(settings.features.mouseOverlay &&
                           settings.features.cameraInterpolation) +
                  L", mouse axis correction=" +
                  BoolText(settings.features.mouseAxisCorrection) +
                  L", interaction cursor interpolation=" +
                  BoolText(settings.features.interactionCursorInterpolation) +
                  L", GUI mouse overlay=" +
                  BoolText(settings.features.guiMouseOverlay) +
                  L", raw mouse=" + BoolText(raw_mouse::Installed()) +
                  L".");
    return 0;
}

} // namespace pofps
