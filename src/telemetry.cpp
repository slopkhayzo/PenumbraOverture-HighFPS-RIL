#include "telemetry.h"

#include "camera_runtime.h"
#include "entity_root_runtime.h"
#include "frame_capture.h"
#include "frame_trace.h"
#include "guarded_memory.h"
#include "frame_cadence.h"
#include "gui_cursor_runtime.h"
#include "hands_runtime.h"
#include "image_trail_runtime.h"
#include "interaction_cursor_runtime.h"
#include "logger.h"
#include "mesh_cache.h"
#include "motion_blur_runtime.h"
#include "mouse_preview_math.h"
#include "particle_runtime.h"
#include "pose_runtime.h"
#include "present_schedule.h"
#include "presentation_clock.h"
#include "melee_look.h"
#include "query_watch.h"
#include "raw_mouse.h"
#include "render_state.h"
#include "render_thread.h"
#include "session_runtime.h"
#include "world_runtime.h"

#include <MinHook.h>
#include <intrin.h>
#include <Windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <limits>
#include <sstream>
#include <string>

namespace pofps::telemetry {
namespace {

enum class EventKind : std::uint8_t {
    FixedUpdate,
    RenderList,
    OnDraw,
    SceneRender,
    PhysicsStep,
    Swap,
    PostSwap,
};

struct Counters {
    std::atomic<std::uint64_t> fixedUpdates{0};
    std::atomic<std::uint64_t> renderLists{0};
    std::atomic<std::uint64_t> onDraws{0};
    std::atomic<std::uint64_t> sceneRenders{0};
    std::atomic<std::uint64_t> physicsSteps{0};
    std::atomic<std::uint64_t> pollEventCalls{0};
    std::atomic<std::uint64_t> pollEventsReturned{0};
    std::atomic<std::uint64_t> relativeMouseCalls{0};
    std::atomic<std::uint64_t> swaps{0};
    std::atomic<std::uint64_t> postSwaps{0};
};

struct EventSample {
    std::atomic<std::uint64_t> sequence{0};
    std::atomic<DWORD> threadId{0};
    std::atomic<std::uint8_t> kind{0};
};

constexpr std::size_t kSampleCapacity = 96;
Counters g_counters;
std::array<EventSample, kSampleCapacity> g_samples{};
std::atomic<std::uint64_t> g_sequence{0};
std::atomic<std::uint32_t> g_sampleCursor{0};
std::atomic<ULONGLONG> g_lastReportMs{0};
DWORD g_reportIntervalMs = 5000;
bool g_installed = false;
bool g_telemetryEnabled = false;
bool g_renderUnlockEnabled = false;
bool g_sessionActive = false;
bool g_traceActive = false;
bool g_renderThreadInstalled = false;
// Set on the main thread when it polled the mouse for a frame it hands to the
// render thread (SDL must be pumped on the window's thread).
bool g_presentationMousePolled = false;
using FetchOcclusionQueriesFn = void(__fastcall*)(void* self, void*);
using RenderListAddFn = bool(__fastcall*)(void* list, void*, void* object);
RenderListAddFn g_renderListAdd = nullptr;
void* g_invModelMatrixTrampoline = nullptr;

bool __fastcall RenderListAddDetour(void* list, void*, void* object) {
    render_state::OnRenderListAdd(object);
    return g_renderListAdd(list, nullptr, object);
}
FetchOcclusionQueriesFn g_fetchOcclusionQueries = nullptr;
// Phase 3: what the render thread's frame loop draws with, captured from the
// last serial frame, and mouse counts the main thread acquired while it waited
// for the next tick (SDL is pumped on the window's thread only).
void* g_game = nullptr;
void* g_loopScene = nullptr;
void* g_loopUpdater = nullptr;
void* g_loopRenderer = nullptr;
std::int64_t g_lastLoopFrame = 0;
float g_lastRenderFrameTime = 1.0F / 60.0F;
std::atomic<int> g_rawMouseX{0};
std::atomic<int> g_rawMouseY{0};

// Phase 7: in play, the tick runs beside the frames, without the world lock.
// A finished tick (its list, copies and GUI queue built) is handed over with
// g_tickReady; from then until a frame has published it (ready false again)
// the main thread changes nothing, so the frame may read live state while it
// does. Taking the world lock (EscalateWorld) ends that for the rest of the
// tick: its result is then published by the main thread, as without Phase 7.
bool g_concurrent = false;
std::atomic<bool> g_tickReady{false};
bool g_tickBeside = false;         // main: this tick started without the lock
bool g_publishNow = false;         // main: frames may not draw the older state any more
bool g_handOver = false;           // main: built, to be handed over when the thread idles
bool g_commitOutstanding = false;  // a finished tick frames do not know of yet
double g_readyDueMs = 0.0;         // the tick handed over: when it was due
double g_readyStepMs = 0.0;
// The tick frames show (written while publishing).
std::uint64_t g_shownTickSerial = 0;
std::int64_t g_shownSessionTick = -1;
double g_shownDueMs = 0.0;
double g_shownStepMs = 0.0;
SRWLOCK g_fineClockLock = SRWLOCK_INIT;
schedule::FineClock g_fineClock{};
schedule::DelayControl g_delayControl{};  // main
std::atomic<float> g_presentDelayMs{0.0F};

struct ConcurrentStats {
    std::uint64_t beside = 0;     // ticks started without the lock
    std::uint64_t locked = 0;     // ticks with it
    std::uint64_t handedOver = 0;
    std::uint64_t forced = 0;     // published by the main thread: no frame had
    std::uint64_t lateFrames = 0; // frames that had to hold the newest state
    std::uint64_t frames = 0;
    std::array<std::uint64_t, static_cast<std::size_t>(render_state::Conflict::count)> conflicts{};
    double latenessSum = 0.0;
    double latenessMax = 0.0;
};
ConcurrentStats g_concurrentStats{};
// Mouse counts: the main thread moves them (raw, pending, delivered), frames
// add up all a published tick does not know of yet.
SRWLOCK g_mouseLock = SRWLOCK_INIT;
bool g_cameraInterpolationEnabled = false;
bool g_handsRootInterpolationEnabled = false;
bool g_worldRootInterpolationEnabled = false;
bool g_handsPoseInterpolationEnabled = false;
bool g_worldPoseInterpolationEnabled = false;
bool g_ragdollPoseInterpolationEnabled = false;
bool g_particleInterpolationEnabled = false;
bool g_imageTrailTimingEnabled = false;
bool g_motionBlurTimingEnabled = false;
bool g_mouseOverlayEnabled = false;
bool g_mouseAxisCorrectionEnabled = false;
bool g_interactionCursorInterpolationEnabled = false;
bool g_guiMouseOverlayEnabled = false;
thread_local bool g_insideNewtonUpdate = false;
thread_local bool g_insideUpdaterUpdate = false;
thread_local bool g_insideMouseSdlUpdate = false;
thread_local bool g_mouseAxisCorrectionArmed = false;
thread_local float g_mouseYawScale = 1.0F;
thread_local bool g_insidePlayerHandsUpdate = false;
thread_local void* g_currentPlayerHands = nullptr;
cadence::FrameCadence g_swapCadence;
std::int64_t g_qpcFrequency = 0;
double g_updateStepSum = 0.0;
double g_renderFrameTimeSum = 0.0;
float g_renderFrameTimeMin = 0.0F;
float g_renderFrameTimeMax = 0.0F;
std::uint64_t g_updateStepSamples = 0;
std::uint64_t g_renderFrameTimeSamples = 0;
double g_physicsStepSum = 0.0;
std::uint64_t g_physicsStepSamples = 0;
clock::PresentationClock g_presentationClock{};
void* g_logicTimer = nullptr;
std::uint64_t g_tickSerial = 0;
camera::Runtime g_cameraRuntime{};
constexpr std::size_t kCameraResultCount =
    static_cast<std::size_t>(camera::FrameResult::restoreFailed) + 1U;
std::array<std::uint64_t, kCameraResultCount> g_cameraResults{};
interaction_cursor::Runtime g_interactionCursorRuntime{};
constexpr std::size_t kInteractionCursorResultCount =
    static_cast<std::size_t>(
        interaction_cursor::FrameResult::restoreFailed) + 1U;
std::array<std::uint64_t, kInteractionCursorResultCount>
    g_interactionCursorResults{};
gui_cursor::Runtime g_guiCursorRuntime{};
constexpr std::size_t kGuiCursorResultCount =
    static_cast<std::size_t>(gui_cursor::FrameResult::restoreFailed) + 1U;
std::array<std::uint64_t, kGuiCursorResultCount> g_guiCursorResults{};
std::array<std::uint64_t, 5> g_guiCursorOwners{};
hands::Runtime g_handsRuntime{};
hands::BatchResult g_handsStats{};
world::Runtime g_worldRuntime{};
world::BatchResult g_worldStats{};
mesh::Cache g_meshCache{};
mesh::RefreshResult g_meshStats{};
std::uint64_t g_worldStaged = 0;
std::uint64_t g_worldNotifyInvalid = 0;
std::uint64_t g_worldCapacity = 0;
std::uint64_t g_worldForgotten = 0;
std::uint64_t g_meshCollected = 0;
std::uint64_t g_meshDuplicates = 0;
std::uint64_t g_meshCapacity = 0;
std::uint64_t g_handsStaged = 0;
std::uint64_t g_handsIgnored = 0;
std::uint64_t g_handsNotifyInvalid = 0;
std::uint64_t g_handsCapacity = 0;
pose::Runtime g_poseRuntime{};
pose::BatchResult g_poseStats{};
std::uint64_t g_poseCaptured = 0;
std::uint64_t g_poseUnchanged = 0;
std::uint64_t g_poseIgnored = 0;
std::uint64_t g_poseHistoryReset = 0;
std::uint64_t g_poseInvalid = 0;
std::uint64_t g_poseCapacity = 0;
std::uint64_t g_poseSubMeshes = 0;
std::uint64_t g_poseSubMeshDuplicates = 0;
std::uint64_t g_poseSubMeshInvalid = 0;
std::uint64_t g_poseSubMeshCapacity = 0;
entity_root::Runtime g_entityRootRuntime{};
entity_root::BatchResult g_entityRootStats{};
std::uint64_t g_entityRootStaged = 0;
std::uint64_t g_entityRootIgnored = 0;
std::uint64_t g_entityRootNotifyInvalid = 0;
std::uint64_t g_entityRootCapacity = 0;
particle::Runtime g_particleRuntime{};
particle::BatchResult g_particleStats{};
std::uint64_t g_particleCollected = 0;
std::uint64_t g_particleDuplicates = 0;
std::uint64_t g_particleLinesSkipped = 0;
std::uint64_t g_particleBeamsSkipped = 0;
std::uint64_t g_particleInvalid = 0;
std::uint64_t g_particleCapacity = 0;
image_trail::Runtime g_imageTrailRuntime{};
double g_lastImageTrailWallTime = 0.0;
motion_blur::Runtime g_motionBlurRuntime{};
double g_lastMotionBlurWallTime = 0.0;

struct MouseStats {
    std::uint64_t mouseSdlUpdates = 0;
    std::uint64_t buttonHandlerUpdates = 0;
    std::uint64_t presentationPolls = 0;
    std::uint64_t nonzeroPolls = 0;
    std::uint64_t acquiredCounts = 0;
    std::uint64_t deferredFreshCounts = 0;
    std::uint64_t fixedDeliveries = 0;
    std::uint64_t deliveredCounts = 0;
    std::uint64_t immediateFallbacks = 0;
    std::uint64_t ineligibleFrames = 0;
    std::uint64_t previewApplied = 0;
    std::uint64_t previewUnavailable = 0;
    std::uint64_t handsCorrectionBuilt = 0;
    std::uint64_t handsCorrectionApplied = 0;
    std::uint64_t handsCorrectionFailed = 0;
    std::uint64_t overflows = 0;
    std::uint64_t yawCorrections = 0;
    std::uint64_t yawScaleUnavailable = 0;
    double yawScaleSum = 0.0;
    std::array<std::uint64_t, 13> eligibilityRejects{};
};

MouseStats g_mouseStats{};
mouse::RawCounts g_pendingMouseCounts{};
mouse::RawCounts g_deliveredMouseCounts{};
mouse::RawCounts g_inFlightMouseCounts{};  // delivered to a tick not published yet
bool g_deliveryAwaitingButtonHandler = false;
mouse::AngularDelta g_deliveryCandidate{};
bool g_deliveryCandidateReady = false;
mouse::AngularDelta g_deliveryBridge{};
std::uint64_t g_deliveryBridgeSerial = 0;
std::uint64_t g_deliveryBridgeGeneration = 0;
bool g_deliveryBridgeValid = false;
void* g_mouseSdlObject = nullptr;
void* g_buttonHandler = nullptr;

struct ImageTrailStats {
    std::uint64_t calls = 0;
    std::uint64_t inactive = 0;
    std::uint64_t firstPass = 0;
    std::uint64_t applied = 0;
    std::uint64_t invalid = 0;
    std::uint64_t reentrant = 0;
    std::uint64_t restored = 0;
    std::uint64_t restoreFailed = 0;
    double frameTimeSum = 0.0;
    double stockAmountSum = 0.0;
    double correctedAmountSum = 0.0;
};

ImageTrailStats g_imageTrailStats{};

struct MotionBlurStats {
    std::uint64_t calls = 0;
    std::uint64_t inactive = 0;
    std::uint64_t unavailable = 0;
    std::uint64_t firstPass = 0;
    std::uint64_t applied = 0;
    std::uint64_t invalid = 0;
    std::uint64_t reentrant = 0;
    std::uint64_t restored = 0;
    std::uint64_t restoreFailed = 0;
    double frameTimeSum = 0.0;
    double stockScaleSum = 0.0;
    double correctedScaleSum = 0.0;
};

MotionBlurStats g_motionBlurStats{};

struct PhaseStats {
    std::uint64_t interpolated = 0;
    std::uint64_t unavailable = 0;
    std::uint64_t resets = 0;
    std::uint64_t invalidTimer = 0;
    std::uint64_t monotonicViolations = 0;
    std::uint64_t timerResets = 0;
    double alphaSum = 0.0;
    double alphaMin = 0.0;
    double alphaMax = 0.0;
    clock::ResetReason lastResetReason = clock::ResetReason::none;
};

PhaseStats g_phaseStats{};
bool g_hasLastPhase = false;
std::uint64_t g_lastPhaseGeneration = 0;
std::uint64_t g_lastPhaseNewerSerial = 0;
double g_lastAlpha = 0.0;
clock::Sample g_drawPhase{};
bool g_drawPhaseReady = false;
bool g_drawPhaseTimerValid = false;

using UpdaterUpdateFn = void(__thiscall*)(void*, float);
using GameRunFn = void(__thiscall*)(void*);
using LogicTimerResetFn = void(__thiscall*)(void*);
using UpdaterNoArgFn = void(__thiscall*)(void*);
using SceneUpdateRenderListFn = void(__thiscall*)(void*, float);
using SceneRenderFn = void(__thiscall*)(void*, void*, float);
using SdlGlSwapBuffersFn = void(__cdecl*)();
using SdlGetTicksFn = std::uint32_t(__cdecl*)();
using NewtonUpdateFn = void(__cdecl*)(void*, float);
using SdlPollEventFn = int(__cdecl*)(void*);
using SdlGetRelativeMouseStateFn = std::uint8_t(__cdecl*)(int*, int*);
using SdlPumpEventsFn = void(__cdecl*)();
using MouseSdlUpdateFn = void(__thiscall*)(void*);
using ButtonHandlerUpdateFn = void(__thiscall*)(void*, float);
using PlayerAddYawFn = void(__thiscall*)(void*, float);
using NodeSetMatrixFn =
    void(__thiscall*)(void*, const transform::Matrix&, bool);
using PlayerHandsUpdateFn = void(__thiscall*)(void*, float);
using EntitySetMatrixFn =
    void(__thiscall*)(void*, const transform::Matrix&);
using MeshGetModelMatrixFn =
    transform::Matrix*(__thiscall*)(void*, void*);
using UpdateGraphicsFn = void(__thiscall*)(void*, void*, float, void*);
using ImageTrailRenderFn = void(__thiscall*)(void*);

UpdaterUpdateFn g_updaterUpdate = nullptr;
GameRunFn g_gameRun = nullptr;
LogicTimerResetFn g_logicTimerReset = nullptr;
UpdaterNoArgFn g_updaterOnDraw = nullptr;
UpdaterNoArgFn g_updaterOnPostBufferSwap = nullptr;
SceneUpdateRenderListFn g_sceneUpdateRenderList = nullptr;
SceneRenderFn g_sceneRender = nullptr;
SdlGlSwapBuffersFn g_sdlGlSwapBuffers = nullptr;
SdlGetTicksFn g_sdlGetTicks = nullptr;
NewtonUpdateFn g_newtonUpdate = nullptr;
SdlPollEventFn g_sdlPollEvent = nullptr;
SdlGetRelativeMouseStateFn g_sdlGetRelativeMouseState = nullptr;

// SDL's relative mouse state, with raw input's motion when [Features] RawMouse
// applies (raw_mouse.h).
std::uint8_t ReadRelativeMouse(int* x, int* y) noexcept {
    return raw_mouse::Read(g_sdlGetRelativeMouseState, x, y);
}
SdlPumpEventsFn g_sdlPumpEvents = nullptr;
MouseSdlUpdateFn g_mouseSdlUpdate = nullptr;
ButtonHandlerUpdateFn g_buttonHandlerUpdate = nullptr;
PlayerAddYawFn g_playerAddYaw = nullptr;
NodeSetMatrixFn g_nodeSetMatrix = nullptr;
UpdaterNoArgFn g_nodeDestructor = nullptr;
PlayerHandsUpdateFn g_playerHandsUpdate = nullptr;
EntitySetMatrixFn g_entitySetMatrix = nullptr;
MeshGetModelMatrixFn g_meshGetModelMatrix = nullptr;
UpdateGraphicsFn g_meshUpdateGraphics = nullptr;
UpdateGraphicsFn g_subMeshUpdateGraphics = nullptr;
UpdateGraphicsFn g_particleUpdateGraphics = nullptr;
ImageTrailRenderFn g_imageTrailRender = nullptr;
ImageTrailRenderFn g_motionBlurRender = nullptr;

// Wall-clock cost of the plugin's own work around each main scene render.
// The engine render between the prepare and finish halves is excluded.
struct OverheadStat {
    std::int64_t sum = 0;
    std::int64_t max = 0;

    void Add(const std::int64_t ticks) noexcept {
        sum += ticks;
        max = (std::max)(max, ticks);
    }
};

struct OverheadStats {
    OverheadStat prepare{};
    OverheadStat finish{};
    OverheadStat total{};
    OverheadStat world{};
    OverheadStat particles{};
    OverheadStat pose{};
    OverheadStat meshCache{};
    std::uint64_t frames = 0;
    // Whole-call durations, engine work included, so a run with every
    // feature switched off gives the stock baseline for the same scene.
    OverheadStat fixedUpdate{};
    OverheadStat renderList{};
    OverheadStat sceneRender{};
    std::uint64_t fixedUpdates = 0;
    std::uint64_t renderLists = 0;
};

OverheadStats g_overheadStats{};

std::int64_t OverheadNow() noexcept {
    LARGE_INTEGER counter{};
    if (!g_telemetryEnabled || g_qpcFrequency <= 0 ||
        !QueryPerformanceCounter(&counter)) {
        return 0;
    }
    return counter.QuadPart;
}

bool PoseInterpolationEnabled() noexcept {
    return g_handsPoseInterpolationEnabled ||
           g_worldPoseInterpolationEnabled ||
           g_ragdollPoseInterpolationEnabled;
}

double WallTimeSeconds() noexcept {
    LARGE_INTEGER counter{};
    if (g_qpcFrequency <= 0 || !QueryPerformanceCounter(&counter)) {
        return static_cast<double>(GetTickCount64()) / 1000.0;
    }
    return static_cast<double>(counter.QuadPart) /
           static_cast<double>(g_qpcFrequency);
}

template <typename T>
T ReadObject(const void* object, const std::size_t offset) noexcept {
    T value{};
    if (object != nullptr) {
        std::memcpy(&value, static_cast<const std::uint8_t*>(object) + offset,
                    sizeof(value));
    }
    return value;
}

void* CurrentPlayer() noexcept {
    constexpr std::size_t kButtonHandlerPlayerOffset = 0x3C;
    return ReadObject<void*>(g_buttonHandler, kButtonHandlerPlayerOffset);
}

bool ReadLogicTimer(double& nextTickMs, double& stepMs) noexcept {
    constexpr std::ptrdiff_t kNextTickOffset = 0x00;
    constexpr std::ptrdiff_t kStepMillisecondsOffset = 0x08;
    return g_logicTimer != nullptr &&
           memory::TryReadAt(g_logicTimer, kNextTickOffset, nextTickMs) &&
           memory::TryReadAt(g_logicTimer, kStepMillisecondsOffset, stepMs);
}

// The logic timer's clock with the performance counter's resolution.
double FineNowMs() noexcept {
    LARGE_INTEGER counter{};
    AcquireSRWLockExclusive(&g_fineClockLock);
    QueryPerformanceCounter(&counter);
    const double now = g_fineClock.Update(
        static_cast<double>(counter.QuadPart) * 1000.0 / static_cast<double>(g_qpcFrequency),
        static_cast<double>(g_sdlGetTicks()));
    ReleaseSRWLockExclusive(&g_fineClockLock);
    return now;
}

clock::Sample EvaluatePresentationPhase(bool& timerPhaseValid) noexcept {
    double alpha = 0.0;
    if (g_concurrent && g_sdlGetTicks != nullptr && g_qpcFrequency > 0) {
        const double now = FineNowMs();
        const double delay = g_presentDelayMs.load(std::memory_order_relaxed);
        timerPhaseValid = schedule::ShownPhase(now, delay, g_shownDueMs, g_shownStepMs, alpha);
        ++g_concurrentStats.frames;
        if (timerPhaseValid && now - delay > g_shownDueMs + g_shownStepMs) {
            ++g_concurrentStats.lateFrames;
        }
        return g_presentationClock.Evaluate(WallTimeSeconds(), alpha, timerPhaseValid);
    }
    double rawAlpha = 0.0;
    timerPhaseValid = false;
    if (g_logicTimer != nullptr && g_sdlGetTicks != nullptr) {
        constexpr std::size_t kNextTickOffset = 0x00;
        constexpr std::size_t kStepMillisecondsOffset = 0x08;
        double nextTickMilliseconds = 0.0;
        double stepMilliseconds = 0.0;
        const auto* const timer = static_cast<const std::uint8_t*>(g_logicTimer);
        std::memcpy(&nextTickMilliseconds, timer + kNextTickOffset,
                    sizeof(nextTickMilliseconds));
        std::memcpy(&stepMilliseconds, timer + kStepMillisecondsOffset,
                    sizeof(stepMilliseconds));
        timerPhaseValid = clock::LogicTimerAlpha(
            nextTickMilliseconds, stepMilliseconds, 1.0,
            static_cast<double>(g_sdlGetTicks()), 0.0, alpha, &rawAlpha);
    }
    return g_presentationClock.Evaluate(WallTimeSeconds(), alpha,
                                        timerPhaseValid);
}

std::uint64_t CountMagnitude(const mouse::RawCounts counts) noexcept {
    const auto magnitude = [](const std::int64_t value) noexcept {
        return static_cast<std::uint64_t>(value < 0 ? -value : value);
    };
    return magnitude(counts.x) + magnitude(counts.y);
}

struct MouseContext {
    void* player = nullptr;
    void* camera = nullptr;
    float sensitivity = 0.0F;
    float lookSpeed = 0.0F;
    bool invertY = false;
};

struct GuiMouseContext {
    void* owner = nullptr;
    void* player = nullptr;
    gui_cursor::OwnerKind kind = gui_cursor::OwnerKind::mainMenu;
    float sensitivity = 0.0F;
};

enum class MouseEligibility : std::size_t {
    eligible,
    overlayDisabled,
    noButtonHandler,
    noMouseObject,
    buttonState,
    noInit,
    uiOwned,
    haptics,
    noPlayer,
    inactivePlayer,
    deadPlayer,
    playerState,
    noCamera,
    invalidScale,
};

constexpr std::size_t MouseRejectIndex(const MouseEligibility eligibility) {
    return static_cast<std::size_t>(eligibility) - 1;
}

MouseEligibility ReadEligibleMouseContext(MouseContext& context) noexcept {
    context = {};
    if (!g_mouseOverlayEnabled && !g_mouseAxisCorrectionEnabled) {
        return MouseEligibility::overlayDisabled;
    }
    if (g_buttonHandler == nullptr) {
        return MouseEligibility::noButtonHandler;
    }
    if (g_mouseSdlObject == nullptr) {
        return MouseEligibility::noMouseObject;
    }
    constexpr std::size_t kSensitivity = 0x20;
    constexpr std::size_t kInvertY = 0x24;
    constexpr std::size_t kInit = 0x2C;
    constexpr std::size_t kPlayer = 0x3C;
    constexpr std::size_t kButtonState = 0x40;
    constexpr std::int32_t kButtonStateGame = 1;
    constexpr std::size_t kInitInventory = 0x194;
    constexpr std::size_t kInitNotebook = 0x1A8;
    constexpr std::size_t kInitNumericalPanel = 0x1AC;
    constexpr std::size_t kInitDeathMenu = 0x1B0;
    constexpr std::size_t kInventoryActive = 0x5C;
    constexpr std::size_t kNotebookActive = 0x44;
    constexpr std::size_t kNumericalPanelActive = 0x31;
    constexpr std::size_t kDeathMenuActive = 0x2D;
    constexpr std::size_t kInitHasHaptics = 0x84;
    constexpr std::size_t kPlayerActive = 0x1E4;
    constexpr std::size_t kPlayerCamera = 0x1E8;
    constexpr std::size_t kPlayerLookSpeed = 0x1EC;
    constexpr std::size_t kPlayerDeath = 0x298;
    constexpr std::size_t kPlayerDeathActive = 0x00;
    constexpr std::size_t kPlayerState = 0x2C8;
    if (ReadObject<std::int32_t>(g_buttonHandler, kButtonState) !=
        kButtonStateGame) {
        return MouseEligibility::buttonState;
    }
    void* const init = ReadObject<void*>(g_buttonHandler, kInit);
    if (init == nullptr) {
        return MouseEligibility::noInit;
    }
    void* const inventory = ReadObject<void*>(init, kInitInventory);
    void* const notebook = ReadObject<void*>(init, kInitNotebook);
    void* const numericalPanel =
        ReadObject<void*>(init, kInitNumericalPanel);
    void* const deathMenu = ReadObject<void*>(init, kInitDeathMenu);
    if (ReadObject<std::uint8_t>(inventory, kInventoryActive) != 0 ||
        ReadObject<std::uint8_t>(notebook, kNotebookActive) != 0 ||
        ReadObject<std::uint8_t>(numericalPanel,
                                 kNumericalPanelActive) != 0 ||
        ReadObject<std::uint8_t>(deathMenu, kDeathMenuActive) != 0) {
        return MouseEligibility::uiOwned;
    }
    if (ReadObject<std::uint8_t>(init, kInitHasHaptics) != 0) {
        return MouseEligibility::haptics;
    }
    context.player = ReadObject<void*>(g_buttonHandler, kPlayer);
    if (context.player == nullptr) {
        return MouseEligibility::noPlayer;
    }
    if (ReadObject<std::uint8_t>(context.player, kPlayerActive) == 0) {
        return MouseEligibility::inactivePlayer;
    }
    void* const death = ReadObject<void*>(context.player, kPlayerDeath);
    if (death != nullptr &&
        ReadObject<std::uint8_t>(death, kPlayerDeathActive) != 0) {
        return MouseEligibility::deadPlayer;
    }
    // The hammer turns the camera as empty hands do, except while swinging.
    if (ReadObject<std::int32_t>(context.player, kPlayerState) != 0 &&
        melee_look::Read(context.player) != melee_look::Look::turns) {
        return MouseEligibility::playerState;
    }
    context.camera = ReadObject<void*>(context.player, kPlayerCamera);
    context.sensitivity = ReadObject<float>(g_buttonHandler, kSensitivity);
    context.lookSpeed = ReadObject<float>(context.player, kPlayerLookSpeed);
    context.invertY = ReadObject<std::uint8_t>(g_buttonHandler, kInvertY) != 0;
    if (context.camera == nullptr) {
        return MouseEligibility::noCamera;
    }
    if (!std::isfinite(context.sensitivity) ||
        !std::isfinite(context.lookSpeed) || context.sensitivity < 0.0F ||
        context.lookSpeed < 0.0F) {
        return MouseEligibility::invalidScale;
    }
    return MouseEligibility::eligible;
}

bool ReadEligibleGuiMouseContext(GuiMouseContext& context) noexcept {
    context = {};
    if (!g_guiMouseOverlayEnabled || g_buttonHandler == nullptr ||
        g_mouseSdlObject == nullptr) {
        return false;
    }
    constexpr std::size_t kSensitivity = 0x20;
    constexpr std::size_t kInit = 0x2C;
    constexpr std::size_t kPlayer = 0x3C;
    constexpr std::size_t kButtonState = 0x40;
    constexpr std::int32_t kButtonStateGame = 1;
    constexpr std::int32_t kButtonStateMainMenu = 2;
    constexpr std::size_t kInitHasHaptics = 0x84;
    constexpr std::size_t kInitPlayer = 0x18C;
    constexpr std::size_t kInitInventory = 0x194;
    constexpr std::size_t kInitNotebook = 0x1A8;
    constexpr std::size_t kInitNumericalPanel = 0x1AC;
    constexpr std::size_t kInitDeathMenu = 0x1B0;
    constexpr std::size_t kInitMainMenu = 0x1D8;
    constexpr std::size_t kInventoryActive = 0x5C;
    constexpr std::size_t kNotebookActive = 0x44;
    constexpr std::size_t kNumericalPanelActive = 0x31;
    constexpr std::size_t kDeathMenuActive = 0x2D;
    constexpr std::size_t kInventoryMessageActive = 0xB4;
    constexpr std::size_t kMainMenuActionText = 0x60;

    void* const init = ReadObject<void*>(g_buttonHandler, kInit);
    if (init == nullptr ||
        ReadObject<std::uint8_t>(init, kInitHasHaptics) != 0) {
        return false;
    }
    context.sensitivity = ReadObject<float>(g_buttonHandler, kSensitivity);
    if (!std::isfinite(context.sensitivity) || context.sensitivity < 0.0F) {
        return false;
    }
    const std::int32_t state =
        ReadObject<std::int32_t>(g_buttonHandler, kButtonState);
    if (state == kButtonStateMainMenu) {
        context.owner = ReadObject<void*>(init, kInitMainMenu);
        if (context.owner == nullptr ||
            ReadObject<void*>(context.owner, kMainMenuActionText) != nullptr) {
            return false;
        }
        context.kind = gui_cursor::OwnerKind::mainMenu;
        return true;
    }
    if (state != kButtonStateGame) {
        return false;
    }

    void* const deathMenu = ReadObject<void*>(init, kInitDeathMenu);
    void* const numericalPanel =
        ReadObject<void*>(init, kInitNumericalPanel);
    void* const notebook = ReadObject<void*>(init, kInitNotebook);
    void* const inventory = ReadObject<void*>(init, kInitInventory);
    if (ReadObject<std::uint8_t>(deathMenu, kDeathMenuActive) != 0) {
        context.owner = deathMenu;
        context.kind = gui_cursor::OwnerKind::deathMenu;
    } else if (ReadObject<std::uint8_t>(numericalPanel,
                                        kNumericalPanelActive) != 0) {
        context.owner = numericalPanel;
        context.kind = gui_cursor::OwnerKind::numericalPanel;
    } else if (ReadObject<std::uint8_t>(notebook, kNotebookActive) != 0) {
        context.owner = notebook;
        context.kind = gui_cursor::OwnerKind::notebook;
    } else if (ReadObject<std::uint8_t>(inventory, kInventoryActive) != 0 &&
               ReadObject<std::uint8_t>(inventory,
                                        kInventoryMessageActive) == 0) {
        context.owner = inventory;
        context.kind = gui_cursor::OwnerKind::inventory;
    } else {
        return false;
    }
    context.player = ReadObject<void*>(init, kInitPlayer);
    if (context.player == nullptr) {
        context.player = ReadObject<void*>(g_buttonHandler, kPlayer);
    }
    return context.owner != nullptr && context.player != nullptr;
}

bool ReadMouseScreenSize(float& width, float& height) noexcept {
    width = 0.0F;
    height = 0.0F;
    constexpr std::size_t kLowLevelGraphics = 0x64;
    void* const graphics =
        ReadObject<void*>(g_mouseSdlObject, kLowLevelGraphics);
    if (graphics == nullptr) {
        return false;
    }
    void** const vtable = ReadObject<void**>(graphics, 0);
    if (vtable == nullptr || vtable[5] == nullptr) {
        return false;
    }
    struct Vec2 {
        float x;
        float y;
    } screen{};
    using GetVec2Fn = void*(__thiscall*)(void*, Vec2*);
    const auto getScreenSize = reinterpret_cast<GetVec2Fn>(vtable[5]);
    getScreenSize(graphics, &screen);
    width = screen.x;
    height = screen.y;
    return std::isfinite(width) && std::isfinite(height) && width > 0.0F &&
           height > 0.0F;
}

// Frames: the counts the state they show does not contain yet.
mouse::RawCounts UnshownMouseCounts() noexcept {
    if (!render_thread::LoopActive()) {
        return g_pendingMouseCounts;
    }
    AcquireSRWLockShared(&g_mouseLock);
    mouse::RawCounts counts = g_pendingMouseCounts;
    counts.x += g_inFlightMouseCounts.x + g_rawMouseX.load(std::memory_order_relaxed);
    counts.y += g_inFlightMouseCounts.y + g_rawMouseY.load(std::memory_order_relaxed);
    ReleaseSRWLockShared(&g_mouseLock);
    return counts;
}

// What the mouse does in the state frames show: with Phase 7 read when that
// was published, for the tick may be changing it.
MouseContext g_shownMouse{};
MouseEligibility g_shownMouseEligibility = MouseEligibility::noButtonHandler;

MouseEligibility ReadShownMouseContext(MouseContext& context) noexcept {
    if (!g_concurrent) {
        return ReadEligibleMouseContext(context);
    }
    context = g_shownMouse;
    return g_shownMouseEligibility;
}

void PollPresentationMouse() noexcept {
    if (render_thread::LoopActive()) {
        return;  // the main thread polls while it waits for its next tick
    }
    MouseContext context{};
    const MouseEligibility eligibility = ReadEligibleMouseContext(context);
    if (eligibility != MouseEligibility::eligible) {
        ++g_mouseStats.eligibilityRejects[MouseRejectIndex(eligibility)];
        ++g_mouseStats.ineligibleFrames;
        return;
    }
    if (g_sdlPumpEvents == nullptr ||
        g_sdlGetRelativeMouseState == nullptr) {
        ++g_mouseStats.ineligibleFrames;
        return;
    }
    g_sdlPumpEvents();
    int x = 0;
    int y = 0;
    ReadRelativeMouse(&x, &y);
    ++g_mouseStats.presentationPolls;
    if (x == 0 && y == 0) {
        return;
    }
    ++g_mouseStats.nonzeroPolls;
    const mouse::RawCounts acquired{x, y};
    if (!mouse::Accumulate(g_pendingMouseCounts, x, y)) {
        ++g_mouseStats.overflows;
        return;
    }
    g_mouseStats.acquiredCounts += CountMagnitude(acquired);
}

void PollGuiPresentationMouse() noexcept {
    if (render_thread::LoopActive()) {
        return;
    }
    GuiMouseContext context{};
    if (!ReadEligibleGuiMouseContext(context) ||
        g_sdlPumpEvents == nullptr || g_sdlGetRelativeMouseState == nullptr) {
        return;
    }
    g_sdlPumpEvents();
    int x = 0;
    int y = 0;
    ReadRelativeMouse(&x, &y);
    ++g_mouseStats.presentationPolls;
    if (x == 0 && y == 0) {
        return;
    }
    ++g_mouseStats.nonzeroPolls;
    const mouse::RawCounts acquired{x, y};
    if (!mouse::Accumulate(g_pendingMouseCounts, x, y)) {
        ++g_mouseStats.overflows;
        return;
    }
    g_mouseStats.acquiredCounts += CountMagnitude(acquired);
}

// Main thread (Phase 3 loop): pumps SDL and moves the relative mouse counts it
// finds into the raw accumulator, for frames and the next tick to consume.
void AcquireRawMouse() noexcept {
    if (g_sdlPumpEvents == nullptr) {
        return;
    }
    g_sdlPumpEvents();
    if ((!g_mouseOverlayEnabled && !g_guiMouseOverlayEnabled) ||
        g_sdlGetRelativeMouseState == nullptr) {
        return;  // the game's own tick reads what SDL accumulated
    }
    int x = 0;
    int y = 0;
    ReadRelativeMouse(&x, &y);
    ++g_mouseStats.presentationPolls;
    if (x != 0 || y != 0) {
        g_rawMouseX.fetch_add(x, std::memory_order_relaxed);
        g_rawMouseY.fetch_add(y, std::memory_order_relaxed);
    }
}

// Main thread, under the mouse lock: raw counts become pending counts
// (delivered by this tick), so none is lost or used twice.
void DrainRawMouse() noexcept {
    const int x = g_rawMouseX.exchange(0, std::memory_order_relaxed);
    const int y = g_rawMouseY.exchange(0, std::memory_order_relaxed);
    if (x == 0 && y == 0) {
        return;
    }
    ++g_mouseStats.nonzeroPolls;
    if (!mouse::Accumulate(g_pendingMouseCounts, x, y)) {
        ++g_mouseStats.overflows;
        return;
    }
    g_mouseStats.acquiredCounts += CountMagnitude({x, y});
}

gui_cursor::FrameResult ApplyGuiMousePreview() noexcept {
    GuiMouseContext context{};
    float width = 0.0F;
    float height = 0.0F;
    if (!ReadEligibleGuiMouseContext(context)) {
        return gui_cursor::FrameResult::noOwner;
    }
    if (!ReadMouseScreenSize(width, height)) {
        return gui_cursor::FrameResult::invalidInput;
    }
    ++g_guiCursorOwners[static_cast<std::size_t>(context.kind)];
    return g_guiCursorRuntime.Apply(
        context.owner, context.kind, context.player, UnshownMouseCounts(),
        context.sensitivity, width, height);
}

transform::Matrix CameraWorldMatrix(const camera::Pose& pose) noexcept {
    const float cp = std::cos(pose.pitch);
    const float sp = std::sin(pose.pitch);
    const float cy = std::cos(pose.yaw);
    const float sy = std::sin(pose.yaw);
    const float cr = std::cos(pose.roll);
    const float sr = std::sin(pose.roll);
    transform::Matrix result = transform::Identity();
    result.values[0] = cy * cr + sy * sp * sr;
    result.values[1] = -cy * sr + sy * sp * cr;
    result.values[2] = sy * cp;
    result.values[4] = cp * sr;
    result.values[5] = cp * cr;
    result.values[6] = -sp;
    result.values[8] = -sy * cr + cy * sp * sr;
    result.values[9] = sy * sr + cy * sp * cr;
    result.values[10] = cy * cp;
    result.values[3] = pose.position.x;
    result.values[7] = pose.position.y;
    result.values[11] = pose.position.z;
    return result;
}

bool BuildCameraPresentationCorrection(
    const camera::Pose& before, const camera::Pose& after,
    transform::Matrix& correction) noexcept {
    const transform::Matrix oldWorld = CameraWorldMatrix(before);
    const transform::Matrix newWorld = CameraWorldMatrix(after);
    transform::Matrix inverseOld{};
    return transform::InverseRigid(oldWorld, inverseOld) &&
           transform::Multiply(newWorld, inverseOld, correction) &&
           transform::IsRigid(correction);
}

bool ApplyMousePreview(const clock::Sample& phase,
                       transform::Matrix& handsCorrection) noexcept {
    handsCorrection = transform::Identity();
    MouseContext context{};
    float width = 0.0F;
    float height = 0.0F;
    mouse::AngularDelta pending{};
    if (ReadShownMouseContext(context) != MouseEligibility::eligible ||
        !ReadMouseScreenSize(width, height) ||
        !mouse::NormalLookAngles(UnshownMouseCounts(), context.sensitivity,
                                 context.lookSpeed, width, height,
                                 context.invertY,
                                 g_mouseAxisCorrectionEnabled, pending)) {
        ++g_mouseStats.previewUnavailable;
        return false;
    }
    mouse::AngularDelta residual{};
    if (g_deliveryBridgeValid) {
        const bool bridgeApplies = mouse::ResidualForSample(
            g_deliveryBridge, g_deliveryBridgeSerial,
            g_deliveryBridgeGeneration, phase, residual);
        if (!bridgeApplies) {
            residual = {};
        }
    }
    camera::Pose before{};
    camera::Pose after{};
    if (!g_cameraRuntime.ApplyAngularPreview(
            pending.pitch + residual.pitch, pending.yaw + residual.yaw,
            &before, &after)) {
        ++g_mouseStats.previewUnavailable;
        return false;
    }
    ++g_mouseStats.previewApplied;
    if (!BuildCameraPresentationCorrection(before, after, handsCorrection)) {
        ++g_mouseStats.handsCorrectionFailed;
        return false;
    }
    ++g_mouseStats.handsCorrectionBuilt;
    return true;
}

const wchar_t* EventName(const EventKind kind) noexcept {
    switch (kind) {
    case EventKind::FixedUpdate:
        return L"update";
    case EventKind::RenderList:
        return L"render-list";
    case EventKind::OnDraw:
        return L"draw";
    case EventKind::SceneRender:
        return L"render";
    case EventKind::PhysicsStep:
        return L"physics";
    case EventKind::Swap:
        return L"swap";
    case EventKind::PostSwap:
        return L"post-swap";
    }
    return L"unknown";
}

void Record(const EventKind kind) noexcept {
    const std::uint64_t sequence =
        g_sequence.fetch_add(1, std::memory_order_relaxed) + 1;
    const std::uint32_t index =
        g_sampleCursor.fetch_add(1, std::memory_order_relaxed);
    if (index >= kSampleCapacity) {
        return;
    }
    EventSample& sample = g_samples[index];
    sample.threadId.store(GetCurrentThreadId(), std::memory_order_relaxed);
    sample.kind.store(static_cast<std::uint8_t>(kind), std::memory_order_relaxed);
    sample.sequence.store(sequence, std::memory_order_release);
}

std::uint64_t Take(std::atomic<std::uint64_t>& counter) noexcept {
    return counter.exchange(0, std::memory_order_relaxed);
}

void AddWorldBatch(const world::BatchResult& batch) noexcept {
    g_worldStats.captured += batch.captured;
    g_worldStats.reset += batch.reset;
    g_worldStats.invalid += batch.invalid;
    g_worldStats.ready += batch.ready;
    g_worldStats.pairMiss += batch.pairMiss;
    g_worldStats.applyFailed += batch.applyFailed;
    g_worldStats.restoreFailed += batch.restoreFailed;
}

void AddHandsBatch(const hands::BatchResult& batch) noexcept {
    g_handsStats.captured += batch.captured;
    g_handsStats.reset += batch.reset;
    g_handsStats.invalid += batch.invalid;
    g_handsStats.ready += batch.ready;
    g_handsStats.pairMiss += batch.pairMiss;
    g_handsStats.applyFailed += batch.applyFailed;
    g_handsStats.restoreFailed += batch.restoreFailed;
}

void AddMeshRefresh(const mesh::RefreshResult& refresh) noexcept {
    g_meshStats.refreshed += refresh.refreshed;
    g_meshStats.invalid += refresh.invalid;
}

void AddPoseBatch(const pose::BatchResult& batch) noexcept {
    g_poseStats.targets += batch.targets;
    g_poseStats.applied += batch.applied;
    g_poseStats.regenerated += batch.regenerated;
    g_poseStats.clockWait += batch.clockWait;
    g_poseStats.pairMissing += batch.pairMissing;
    g_poseStats.stationarySkipped += batch.stationarySkipped;
    g_poseStats.invalid += batch.invalid;
    g_poseStats.restoreFailed += batch.restoreFailed;
    g_poseStats.ragdollApplied += batch.ragdollApplied;
    g_poseStats.sleepingReskins += batch.sleepingReskins;
}

void AddEntityRootBatch(const entity_root::BatchResult& batch) noexcept {
    g_entityRootStats.captured += batch.captured;
    g_entityRootStats.reset += batch.reset;
    g_entityRootStats.invalid += batch.invalid;
    g_entityRootStats.ready += batch.ready;
    g_entityRootStats.pairMiss += batch.pairMiss;
    g_entityRootStats.applyFailed += batch.applyFailed;
    g_entityRootStats.restoreFailed += batch.restoreFailed;
}

void AddParticleBatch(const particle::BatchResult& batch) noexcept {
    g_particleStats.targets += batch.targets;
    g_particleStats.particles += batch.particles;
    g_particleStats.applied += batch.applied;
    g_particleStats.regenerated += batch.regenerated;
    g_particleStats.clockWait += batch.clockWait;
    g_particleStats.stationarySkipped += batch.stationarySkipped;
    g_particleStats.invalid += batch.invalid;
    g_particleStats.restoreFailed += batch.restoreFailed;
}

void Report(const ULONGLONG now, const ULONGLONG elapsed) {
    const std::uint64_t fixedUpdates = Take(g_counters.fixedUpdates);
    const std::uint64_t renderLists = Take(g_counters.renderLists);
    const std::uint64_t onDraws = Take(g_counters.onDraws);
    const std::uint64_t sceneRenders = Take(g_counters.sceneRenders);
    const std::uint64_t physicsSteps = Take(g_counters.physicsSteps);
    const std::uint64_t pollEventCalls = Take(g_counters.pollEventCalls);
    const std::uint64_t pollEventsReturned = Take(g_counters.pollEventsReturned);
    const std::uint64_t relativeMouseCalls = Take(g_counters.relativeMouseCalls);
    const std::uint64_t swaps = Take(g_counters.swaps);
    const std::uint64_t postSwaps = Take(g_counters.postSwaps);
    const double seconds = static_cast<double>(elapsed) / 1000.0;

    std::wostringstream summary;
    summary << std::fixed << std::setprecision(1)
            << L"Telemetry " << seconds << L"s: update=" << fixedUpdates
            << L" (" << (fixedUpdates / seconds) << L"/s), render-list="
            << renderLists << L", draw=" << onDraws << L", render="
            << sceneRenders << L", swap=" << swaps << L" ("
            << (swaps / seconds) << L"/s), post-swap=" << postSwaps
            << L", physics=" << physicsSteps << L", poll=" << pollEventCalls
            << L" (events=" << pollEventsReturned << L"), relative-mouse="
            << relativeMouseCalls;
    logger::Write(summary.str());

    const cadence::Snapshot cadence = g_swapCadence.TakeSnapshot();
    std::wostringstream timing;
    timing << std::fixed << std::setprecision(3)
           << L"Timing: swap-ms mean=" << cadence.meanMilliseconds
           << L", p50=" << cadence.p50Milliseconds
           << L", p95=" << cadence.p95Milliseconds
           << L", p99=" << cadence.p99Milliseconds
           << L", max=" << cadence.maxMilliseconds
           << L", samples=" << cadence.samples
           << L", long-gaps=" << cadence.longGaps;
    if (g_updateStepSamples != 0) {
        timing << L", update-step-ms="
               << (g_updateStepSum * 1000.0 /
                   static_cast<double>(g_updateStepSamples));
    }
    if (g_renderFrameTimeSamples != 0) {
        timing << L", render-dt-ms mean="
               << (g_renderFrameTimeSum * 1000.0 /
                   static_cast<double>(g_renderFrameTimeSamples))
               << L" min=" << (g_renderFrameTimeMin * 1000.0F)
               << L" max=" << (g_renderFrameTimeMax * 1000.0F);
    }
    if (g_physicsStepSamples != 0) {
        timing << L", physics-step-ms="
               << (g_physicsStepSum * 1000.0 /
                   static_cast<double>(g_physicsStepSamples));
    }
    logger::Write(timing.str());

    std::wostringstream phase;
    phase << std::fixed << std::setprecision(4)
          << L"Presentation phase: valid=" << g_phaseStats.interpolated
          << L", unavailable=" << g_phaseStats.unavailable
          << L", invalid-timer=" << g_phaseStats.invalidTimer
          << L", resets=" << g_phaseStats.resets
          << L", timer-resets=" << g_phaseStats.timerResets
          << L", monotonic-violations=" << g_phaseStats.monotonicViolations;
    if (g_phaseStats.interpolated != 0) {
        phase << L", alpha mean="
              << (g_phaseStats.alphaSum /
                  static_cast<double>(g_phaseStats.interpolated))
              << L" min=" << g_phaseStats.alphaMin
              << L" max=" << g_phaseStats.alphaMax;
    }
    phase << L", last-reset="
          << clock::ResetReasonName(g_phaseStats.lastResetReason);
    logger::Write(phase.str());
    if (g_cameraInterpolationEnabled) {
        std::wostringstream cameraSummary;
        cameraSummary << L"Camera interpolation:";
        for (std::size_t index = 0; index < g_cameraResults.size(); ++index) {
            if (g_cameraResults[index] == 0) {
                continue;
            }
            cameraSummary << L" "
                          << camera::FrameResultName(
                                 static_cast<camera::FrameResult>(index))
                          << L"=" << g_cameraResults[index];
        }
        logger::Write(cameraSummary.str());
    }
    if (g_interactionCursorInterpolationEnabled) {
        std::wostringstream cursorSummary;
        cursorSummary << L"Interaction cursor interpolation:";
        for (std::size_t index = 0;
             index < g_interactionCursorResults.size(); ++index) {
            if (g_interactionCursorResults[index] == 0) {
                continue;
            }
            cursorSummary
                << L" "
                << interaction_cursor::FrameResultName(
                       static_cast<interaction_cursor::FrameResult>(index))
                << L"=" << g_interactionCursorResults[index];
        }
        logger::Write(cursorSummary.str());
    }
    if (g_guiMouseOverlayEnabled) {
        std::wostringstream cursorSummary;
        cursorSummary << L"GUI cursor overlay:";
        for (std::size_t index = 0; index < g_guiCursorResults.size(); ++index) {
            if (g_guiCursorResults[index] == 0) {
                continue;
            }
            cursorSummary
                << L" "
                << gui_cursor::FrameResultName(
                       static_cast<gui_cursor::FrameResult>(index))
                << L"=" << g_guiCursorResults[index];
        }
        cursorSummary << L", owners main-menu=" << g_guiCursorOwners[0]
                      << L" death=" << g_guiCursorOwners[1]
                      << L" numerical=" << g_guiCursorOwners[2]
                      << L" notebook=" << g_guiCursorOwners[3]
                      << L" inventory=" << g_guiCursorOwners[4];
        logger::Write(cursorSummary.str());
    }
    if (g_worldRootInterpolationEnabled) {
        std::wostringstream worldSummary;
        worldSummary << L"World-root interpolation: staged=" << g_worldStaged
                     << L", captured=" << g_worldStats.captured
                     << L", ready=" << g_worldStats.ready
                     << L", history-reset=" << g_worldStats.reset
                     << L", pair-miss=" << g_worldStats.pairMiss
                     << L", invalid=" << g_worldStats.invalid
                     << L", apply-failed=" << g_worldStats.applyFailed
                     << L", restore-failed=" << g_worldStats.restoreFailed
                     << L", notify-invalid=" << g_worldNotifyInvalid
                     << L", capacity=" << g_worldCapacity
                     << L", destroyed=" << g_worldForgotten
                     << L", meshes-collected=" << g_meshCollected
                     << L", mesh-duplicates=" << g_meshDuplicates
                     << L", mesh-refreshed=" << g_meshStats.refreshed
                     << L", mesh-invalid=" << g_meshStats.invalid
                     << L", mesh-capacity=" << g_meshCapacity;
        logger::Write(worldSummary.str());
    }
    if (g_handsRootInterpolationEnabled) {
        std::wostringstream handsSummary;
        handsSummary << L"Hands-root interpolation: staged=" << g_handsStaged
                     << L", captured=" << g_handsStats.captured
                     << L", ready=" << g_handsStats.ready
                     << L", history-reset=" << g_handsStats.reset
                     << L", pair-miss=" << g_handsStats.pairMiss
                     << L", invalid=" << g_handsStats.invalid
                     << L", apply-failed=" << g_handsStats.applyFailed
                     << L", restore-failed=" << g_handsStats.restoreFailed
                     << L", ignored=" << g_handsIgnored
                     << L", notify-invalid=" << g_handsNotifyInvalid
                     << L", capacity=" << g_handsCapacity;
        logger::Write(handsSummary.str());
    }
    if (PoseInterpolationEnabled()) {
        std::wostringstream poseSummary;
        poseSummary << L"Pose interpolation: captured=" << g_poseCaptured
                    << L", unchanged=" << g_poseUnchanged
                    << L", ignored=" << g_poseIgnored
                    << L", history-reset=" << g_poseHistoryReset
                    << L", targets=" << g_poseStats.targets
                    << L", applied=" << g_poseStats.applied
                    << L", regenerated=" << g_poseStats.regenerated
                    << L", clock-wait=" << g_poseStats.clockWait
                    << L", pair-miss=" << g_poseStats.pairMissing
                    << L", stationary-skipped="
                    << g_poseStats.stationarySkipped
                    << L", invalid=" << (g_poseInvalid + g_poseStats.invalid)
                    << L", restore-failed=" << g_poseStats.restoreFailed
                    << L", capacity=" << g_poseCapacity
                    << L", submeshes=" << g_poseSubMeshes
                    << L", submesh-duplicates=" << g_poseSubMeshDuplicates
                    << L", submesh-invalid=" << g_poseSubMeshInvalid
                    << L", submesh-capacity=" << g_poseSubMeshCapacity
                    << L", ragdoll-applied=" << g_poseStats.ragdollApplied
                    << L", sleeping-reskins=" << g_poseStats.sleepingReskins;
        logger::Write(poseSummary.str());
    }
    if (g_worldPoseInterpolationEnabled) {
        std::wostringstream rootSummary;
        rootSummary << L"Gameplay mesh-root interpolation: staged="
                    << g_entityRootStaged
                    << L", captured=" << g_entityRootStats.captured
                    << L", ready=" << g_entityRootStats.ready
                    << L", history-reset=" << g_entityRootStats.reset
                    << L", pair-miss=" << g_entityRootStats.pairMiss
                    << L", invalid=" << g_entityRootStats.invalid
                    << L", apply-failed=" << g_entityRootStats.applyFailed
                    << L", restore-failed="
                    << g_entityRootStats.restoreFailed
                    << L", ignored=" << g_entityRootIgnored
                    << L", notify-invalid=" << g_entityRootNotifyInvalid
                    << L", capacity=" << g_entityRootCapacity;
        logger::Write(rootSummary.str());
    }
    if (g_particleInterpolationEnabled) {
        std::wostringstream particleSummary;
        particleSummary << L"Particle interpolation: collected="
                        << g_particleCollected
                        << L", duplicates=" << g_particleDuplicates
                        << L", line-skipped=" << g_particleLinesSkipped
                        << L", beam-skipped=" << g_particleBeamsSkipped
                        << L", targets=" << g_particleStats.targets
                        << L", particles=" << g_particleStats.particles
                        << L", applied=" << g_particleStats.applied
                        << L", regenerated=" << g_particleStats.regenerated
                        << L", clock-wait=" << g_particleStats.clockWait
                        << L", stationary-skipped="
                        << g_particleStats.stationarySkipped
                        << L", invalid="
                        << (g_particleInvalid + g_particleStats.invalid)
                        << L", restore-failed="
                        << g_particleStats.restoreFailed
                        << L", capacity=" << g_particleCapacity;
        logger::Write(particleSummary.str());
    }
    if (g_imageTrailTimingEnabled) {
        std::wostringstream trailSummary;
        trailSummary << L"Image-trail timing: calls="
                     << g_imageTrailStats.calls
                     << L", inactive=" << g_imageTrailStats.inactive
                     << L", first-pass=" << g_imageTrailStats.firstPass
                     << L", applied=" << g_imageTrailStats.applied
                     << L", invalid=" << g_imageTrailStats.invalid
                     << L", reentrant=" << g_imageTrailStats.reentrant
                     << L", restored=" << g_imageTrailStats.restored
                     << L", restore-failed="
                     << g_imageTrailStats.restoreFailed;
        if (g_imageTrailStats.applied != 0) {
            const double applied =
                static_cast<double>(g_imageTrailStats.applied);
            trailSummary << std::fixed << std::setprecision(4)
                         << L", dt-ms mean="
                         << (g_imageTrailStats.frameTimeSum * 1000.0 /
                             applied)
                         << L", stock mean="
                         << (g_imageTrailStats.stockAmountSum / applied)
                         << L", corrected mean="
                         << (g_imageTrailStats.correctedAmountSum / applied);
        }
        logger::Write(trailSummary.str());
    }
    if (g_motionBlurTimingEnabled) {
        std::wostringstream blurSummary;
        blurSummary << L"Motion-blur timing: calls="
                    << g_motionBlurStats.calls
                    << L", inactive=" << g_motionBlurStats.inactive
                    << L", unavailable=" << g_motionBlurStats.unavailable
                    << L", first-pass=" << g_motionBlurStats.firstPass
                    << L", applied=" << g_motionBlurStats.applied
                    << L", invalid=" << g_motionBlurStats.invalid
                    << L", reentrant=" << g_motionBlurStats.reentrant
                    << L", restored=" << g_motionBlurStats.restored
                    << L", restore-failed="
                    << g_motionBlurStats.restoreFailed;
        if (g_motionBlurStats.applied != 0) {
            const double applied =
                static_cast<double>(g_motionBlurStats.applied);
            blurSummary << std::fixed << std::setprecision(4)
                        << L", dt-ms mean="
                        << (g_motionBlurStats.frameTimeSum * 1000.0 /
                            applied)
                        << L", stock mean="
                        << (g_motionBlurStats.stockScaleSum / applied)
                        << L", corrected mean="
                        << (g_motionBlurStats.correctedScaleSum / applied);
        }
        logger::Write(blurSummary.str());
    }
    if (g_mouseOverlayEnabled || g_mouseAxisCorrectionEnabled ||
        g_guiMouseOverlayEnabled) {
        std::wostringstream mouseSummary;
        mouseSummary << L"Mouse overlay: mouse-updates="
                     << g_mouseStats.mouseSdlUpdates
                     << L", button-updates="
                     << g_mouseStats.buttonHandlerUpdates
                     << L", presentation-polls="
                     << g_mouseStats.presentationPolls
                     << L", nonzero-polls=" << g_mouseStats.nonzeroPolls
                     << L", acquired-counts=" << g_mouseStats.acquiredCounts
                     << L", deferred-fresh-counts="
                     << g_mouseStats.deferredFreshCounts
                     << L", fixed-deliveries="
                     << g_mouseStats.fixedDeliveries
                     << L", delivered-counts="
                     << g_mouseStats.deliveredCounts
                     << L", pending-x=" << g_pendingMouseCounts.x
                     << L", pending-y=" << g_pendingMouseCounts.y
                     << L", immediate-fallbacks="
                     << g_mouseStats.immediateFallbacks
                     << L", ineligible-frames="
                     << g_mouseStats.ineligibleFrames
                     << L", preview-applied="
                     << g_mouseStats.previewApplied
                     << L", preview-unavailable="
                     << g_mouseStats.previewUnavailable
                     << L", hands-correction-built="
                     << g_mouseStats.handsCorrectionBuilt
                     << L", hands-correction-applied="
                     << g_mouseStats.handsCorrectionApplied
                     << L", hands-correction-failed="
                     << g_mouseStats.handsCorrectionFailed
                     << L", overflows=" << g_mouseStats.overflows
                     << L", yaw-corrections="
                     << g_mouseStats.yawCorrections
                     << L", yaw-scale-unavailable="
                     << g_mouseStats.yawScaleUnavailable;
        if (g_mouseStats.yawCorrections != 0) {
            mouseSummary << std::fixed << std::setprecision(4)
                         << L", yaw-scale-mean="
                         << (g_mouseStats.yawScaleSum /
                             static_cast<double>(
                                 g_mouseStats.yawCorrections));
        }
        logger::Write(mouseSummary.str());

        std::wostringstream eligibilitySummary;
        eligibilitySummary
            << L"Mouse eligibility rejects: overlay-disabled="
            << g_mouseStats.eligibilityRejects[0]
            << L", no-button-handler=" << g_mouseStats.eligibilityRejects[1]
            << L", no-mouse-object=" << g_mouseStats.eligibilityRejects[2]
            << L", button-state=" << g_mouseStats.eligibilityRejects[3]
            << L", no-init=" << g_mouseStats.eligibilityRejects[4]
            << L", ui-owned=" << g_mouseStats.eligibilityRejects[5]
            << L", haptics=" << g_mouseStats.eligibilityRejects[6]
            << L", no-player=" << g_mouseStats.eligibilityRejects[7]
            << L", inactive-player=" << g_mouseStats.eligibilityRejects[8]
            << L", dead-player=" << g_mouseStats.eligibilityRejects[9]
            << L", player-state=" << g_mouseStats.eligibilityRejects[10]
            << L", no-camera=" << g_mouseStats.eligibilityRejects[11]
            << L", invalid-scale=" << g_mouseStats.eligibilityRejects[12];
        logger::Write(eligibilitySummary.str());
    }
    if (g_overheadStats.frames != 0 && g_qpcFrequency > 0) {
        const double toMilliseconds =
            1000.0 / static_cast<double>(g_qpcFrequency);
        const double frames = static_cast<double>(g_overheadStats.frames);
        const auto write = [&](std::wostringstream& stream,
                               const wchar_t* const name,
                               const OverheadStat& stat) {
            stream << name << L" mean="
                   << (static_cast<double>(stat.sum) * toMilliseconds / frames)
                   << L" max="
                   << (static_cast<double>(stat.max) * toMilliseconds);
        };
        std::wostringstream overheadSummary;
        overheadSummary << std::fixed << std::setprecision(4)
                        << L"Plugin render overhead ms: ";
        write(overheadSummary, L"total", g_overheadStats.total);
        write(overheadSummary, L", prepare", g_overheadStats.prepare);
        write(overheadSummary, L", finish", g_overheadStats.finish);
        write(overheadSummary, L", world-roots", g_overheadStats.world);
        write(overheadSummary, L", particles", g_overheadStats.particles);
        write(overheadSummary, L", pose", g_overheadStats.pose);
        write(overheadSummary, L", mesh-cache", g_overheadStats.meshCache);
        overheadSummary << L", frames=" << g_overheadStats.frames;
        logger::Write(overheadSummary.str());

        const auto writeCalls = [&](std::wostringstream& stream,
                                    const wchar_t* const name,
                                    const OverheadStat& stat,
                                    const std::uint64_t calls) {
            stream << name << L" mean="
                   << (calls == 0 ? 0.0
                                  : static_cast<double>(stat.sum) *
                                        toMilliseconds /
                                        static_cast<double>(calls))
                   << L" max="
                   << (static_cast<double>(stat.max) * toMilliseconds);
        };
        std::wostringstream callSummary;
        callSummary << std::fixed << std::setprecision(4)
                    << L"Engine call ms (including hooks): ";
        writeCalls(callSummary, L"fixed-update", g_overheadStats.fixedUpdate,
                   g_overheadStats.fixedUpdates);
        writeCalls(callSummary, L", render-list", g_overheadStats.renderList,
                   g_overheadStats.renderLists);
        writeCalls(callSummary, L", scene-render",
                   g_overheadStats.sceneRender, g_overheadStats.frames);
        logger::Write(callSummary.str());
    }
    if (g_renderThreadInstalled) {
        logger::Write(render_thread::ReportLine() + query_watch::ReportPart());
    }
    if (raw_mouse::Installed()) {
        logger::Write(raw_mouse::ReportLine());
    }
    if (g_concurrent) {
        const ConcurrentStats& stats = g_concurrentStats;
        std::wostringstream line;
        line << std::fixed << std::setprecision(2) << L"Ticks beside frames: " << stats.beside
             << L" (with the world lock " << stats.locked << L"), handed over=" << stats.handedOver
             << L" (published by the main thread " << stats.forced << L"), ready after due ms mean="
             << (stats.handedOver != 0 ? stats.latenessSum / static_cast<double>(stats.handedOver)
                                       : 0.0)
             << L" max=" << stats.latenessMax << L", frames shown late by ms="
             << g_presentDelayMs.load(std::memory_order_relaxed) << L", frames waiting for a tick="
             << stats.lateFrames << L" of " << stats.frames << L", lock taken for: load="
             << stats.conflicts[0] << L" unload=" << stats.conflicts[1] << L" draw-scene="
             << stats.conflicts[2] << L" container=" << stats.conflicts[3] << L" timer="
             << stats.conflicts[4];
        logger::Write(line.str());
        g_concurrentStats = {};
    }
    if (render_state::Enabled()) {
        logger::Write(render_state::ReportLine());
    }
    g_overheadStats = {};
    g_updateStepSum = 0.0;
    g_renderFrameTimeSum = 0.0;
    g_renderFrameTimeMin = 0.0F;
    g_renderFrameTimeMax = 0.0F;
    g_updateStepSamples = 0;
    g_renderFrameTimeSamples = 0;
    g_physicsStepSum = 0.0;
    g_physicsStepSamples = 0;
    g_phaseStats = {};
    g_cameraResults.fill(0);
    g_interactionCursorResults.fill(0);
    g_guiCursorResults.fill(0);
    g_guiCursorOwners.fill(0);
    g_worldStats = {};
    g_worldStaged = 0;
    g_worldNotifyInvalid = 0;
    g_worldCapacity = 0;
    g_worldForgotten = 0;
    g_meshStats = {};
    g_meshCollected = 0;
    g_meshDuplicates = 0;
    g_meshCapacity = 0;
    g_handsStats = {};
    g_handsStaged = 0;
    g_handsIgnored = 0;
    g_handsNotifyInvalid = 0;
    g_handsCapacity = 0;
    g_poseStats = {};
    g_poseCaptured = 0;
    g_poseUnchanged = 0;
    g_poseIgnored = 0;
    g_poseHistoryReset = 0;
    g_poseInvalid = 0;
    g_poseCapacity = 0;
    g_poseSubMeshes = 0;
    g_poseSubMeshDuplicates = 0;
    g_poseSubMeshInvalid = 0;
    g_poseSubMeshCapacity = 0;
    g_entityRootStats = {};
    g_entityRootStaged = 0;
    g_entityRootIgnored = 0;
    g_entityRootNotifyInvalid = 0;
    g_entityRootCapacity = 0;
    g_particleStats = {};
    g_particleCollected = 0;
    g_particleDuplicates = 0;
    g_particleLinesSkipped = 0;
    g_particleBeamsSkipped = 0;
    g_particleInvalid = 0;
    g_particleCapacity = 0;
    g_imageTrailStats = {};
    g_motionBlurStats = {};
    g_mouseStats = {};

    const std::uint32_t sampleCount =
        g_sampleCursor.exchange(0, std::memory_order_acq_rel);
    const std::size_t available =
        sampleCount < kSampleCapacity ? sampleCount : kSampleCapacity;
    std::wostringstream trace;
    trace << L"Sequence sample (first " << available << L"): ";
    for (std::size_t index = 0; index < available; ++index) {
        EventSample& sample = g_samples[index];
        const std::uint64_t sequence =
            sample.sequence.load(std::memory_order_acquire);
        const auto kind = static_cast<EventKind>(
            sample.kind.load(std::memory_order_relaxed));
        if (index != 0) {
            trace << L", ";
        }
        trace << sequence << L":" << EventName(kind) << L"@"
              << sample.threadId.load(std::memory_order_relaxed);
        sample.sequence.store(0, std::memory_order_relaxed);
    }
    logger::Write(trace.str());
    g_lastReportMs.store(now, std::memory_order_relaxed);
}

void MaybeReport() {
    const ULONGLONG now = GetTickCount64();
    const ULONGLONG previous = g_lastReportMs.load(std::memory_order_relaxed);
    const ULONGLONG elapsed = now - previous;
    if (elapsed >= g_reportIntervalMs) {
        Report(now, elapsed);
    }
}

void __fastcall GameRunDetour(void* self, void*) {
    constexpr std::size_t kLimitFpsOffset = 0x28;
    auto* const limitFps = reinterpret_cast<bool*>(
        static_cast<std::uint8_t*>(self) + kLimitFpsOffset);
    const bool original = *limitFps;
    if (g_renderUnlockEnabled) {
        *limitFps = false;
        logger::Write(L"Render unlock active: cGame::mbLimitFPS forced false for this run.");
    }
    g_game = self;
    session::OnGameRunBegin(self);
    render_thread::OnGameRunBegin(self);
    g_gameRun(self);
    if (raw_mouse::Installed()) {
        logger::Write(L"At the end of the run. " + raw_mouse::ReportLine());
    }
    render_thread::OnGameRunEnd();
    session::OnGameRunEnd();
    frame_capture::Stop();
    frame_trace::Stop();
    *limitFps = original;
}

// Main thread: the rest of the tick runs with the world lock.
void EscalateWorld(const render_state::Conflict conflict) noexcept {
    if (!g_concurrent || !render_thread::OnMainThread() || !render_thread::LoopActive() ||
        (render_thread::MainHoldsWorld() &&
         (!g_tickBeside || g_publishNow || conflict == render_state::Conflict::load))) {
        return;
    }
    // A load only must not overlap a frame; frames may go on with the state
    // they have once it is done. Everything else changes what that refers to.
    g_publishNow = g_publishNow || conflict != render_state::Conflict::load;
    ++g_concurrentStats.conflicts[static_cast<std::size_t>(conflict)];
    render_thread::MainAcquireWorld();
}

void __fastcall LogicTimerResetDetour(void* self, void*) {
    EscalateWorld(render_state::Conflict::timer);
    g_commitOutstanding = false;
    g_logicTimerReset(self);
    g_logicTimer = self;
    g_tickSerial = 0;
    g_presentationClock.Reset(clock::ResetReason::explicitDiscontinuity);
    g_hasLastPhase = false;
    g_drawPhaseReady = false;
    g_cameraRuntime.Reset();
    g_interactionCursorRuntime.Reset();
    g_guiCursorRuntime.Reset();
    g_handsRuntime.Reset();
    g_worldRuntime.Reset();
    g_entityRootRuntime.Reset();
    g_poseRuntime.Reset();
    g_particleRuntime.Reset();
    g_meshCache.Reset();
    g_lastMotionBlurWallTime = 0.0;
    g_pendingMouseCounts = {};
    g_deliveredMouseCounts = {};
    g_inFlightMouseCounts = {};
    g_deliveryAwaitingButtonHandler = false;
    g_deliveryCandidate = {};
    g_deliveryCandidateReady = false;
    g_deliveryBridge = {};
    g_deliveryBridgeValid = false;
    ++g_phaseStats.timerResets;
    g_phaseStats.lastResetReason = clock::ResetReason::explicitDiscontinuity;
}

// What frames know of the last finished tick: the clock's pair, the histories
// they interpolate, the mouse. Runs on the main thread at the end of the tick
// or, in a tick beside frames, while the tick is published.
void CommitTick() noexcept {
    if (!g_commitOutstanding) {
        return;
    }
    g_commitOutstanding = false;
    g_shownTickSerial = g_tickSerial;
    g_shownSessionTick = session::CurrentTick();
    const clock::PublishResult published =
        g_presentationClock.Publish(g_tickSerial, WallTimeSeconds());
    if (g_cameraInterpolationEnabled) {
        const camera::FrameResult captured = g_cameraRuntime.CaptureCompletedTick(
            g_tickSerial, g_presentationClock.Generation());
        ++g_cameraResults[static_cast<std::size_t>(captured)];
    }
    if (g_interactionCursorInterpolationEnabled) {
        const interaction_cursor::FrameResult captured =
            g_interactionCursorRuntime.CaptureCompletedTick(
                CurrentPlayer(), g_tickSerial,
                g_presentationClock.Generation());
        ++g_interactionCursorResults[static_cast<std::size_t>(captured)];
    }
    if (g_mouseOverlayEnabled && g_deliveryCandidateReady) {
        g_deliveryBridge = g_deliveryCandidate;
        g_deliveryBridgeSerial = g_tickSerial;
        g_deliveryBridgeGeneration = g_presentationClock.Generation();
        g_deliveryBridgeValid = true;
        g_deliveryCandidate = {};
        g_deliveryCandidateReady = false;
    }
    if (g_worldRootInterpolationEnabled) {
        AddWorldBatch(g_worldRuntime.CommitCompletedTick(
            g_tickSerial, g_presentationClock.Generation()));
    }
    if (g_handsRootInterpolationEnabled) {
        AddHandsBatch(g_handsRuntime.CommitCompletedTick(
            g_tickSerial, g_presentationClock.Generation()));
    }
    if (g_worldPoseInterpolationEnabled) {
        AddEntityRootBatch(g_entityRootRuntime.CommitCompletedTick(
            g_tickSerial, g_presentationClock.Generation()));
    }
    if (published.resetReason != clock::ResetReason::none) {
        ++g_phaseStats.resets;
        g_phaseStats.lastResetReason = published.resetReason;
        g_hasLastPhase = false;
    }
    if (g_concurrent) {
        g_shownMouseEligibility = ReadEligibleMouseContext(g_shownMouse);
        AcquireSRWLockExclusive(&g_mouseLock);
        g_inFlightMouseCounts = {};
        ReleaseSRWLockExclusive(&g_mouseLock);
    }
}

// Frames show the last finished tick from now on: on the main thread while
// it holds the world (or draws itself), or on the render thread for a tick
// handed over.
void PublishTick() noexcept {
    render_state::PublishRenderList();
    if (g_concurrent) {
        constexpr std::ptrdiff_t kSceneCamera = 0x64;
        void* camera = nullptr;
        (void)memory::TryReadAt(g_loopScene, kSceneCamera, camera);
        render_state::PublishCamera(camera);
    }
    CommitTick();
}

void SetShownTime(const double dueMs, const double stepMs) noexcept {
    g_shownDueMs = dueMs;
    g_shownStepMs = stepMs;
}

// Main thread: the last tick was due a step before the timer's next one.
void ShowTimerTime() noexcept {
    double next = 0.0;
    double step = 0.0;
    if (ReadLogicTimer(next, step)) {
        SetShownTime(next - step, step);
    }
}

// Main thread, while no frame draws: publishes a tick handed over that no
// frame has shown yet. False when there is none.
bool PublishHandedOver() noexcept {
    if (!g_tickReady.load(std::memory_order_acquire)) {
        return false;
    }
    PublishTick();
    SetShownTime(g_readyDueMs, g_readyStepMs);
    g_tickReady.store(false, std::memory_order_release);
    return true;
}

// Render thread, under the world lock, before a frame: the next state, once
// the shown time has come to the end of the pair frames show now.
void TakeHandedOverTick() noexcept {
    if (!g_tickReady.load(std::memory_order_acquire)) {
        return;
    }
    const double now = FineNowMs() - g_presentDelayMs.load(std::memory_order_relaxed);
    if (now < g_readyDueMs && g_readyDueMs - now < g_readyStepMs) {
        return;
    }
    render_thread::WaitWorldFence();  // placed before the tick was ready
    (void)PublishHandedOver();
}

// Main thread, before a tick: everything older is published, and the world is
// the main thread's unless the tick can run beside the frames.
void BeginTickWorld() noexcept {
    g_tickBeside = false;
    g_publishNow = false;
    g_handOver = false;
    if (!render_thread::LoopActive()) {
        (void)PublishHandedOver();
        CommitTick();
        return;
    }
    bool mayRunBeside = g_concurrent && !render_thread::MainHoldsWorld();
    if (g_tickReady.load(std::memory_order_acquire)) {
        render_thread::MainAcquireWorld();
        g_concurrentStats.forced += PublishHandedOver() ? 1U : 0U;
    } else if (g_commitOutstanding) {
        // A second tick in a row: no list shows the first one.
        render_thread::MainAcquireWorld();
        CommitTick();
        mayRunBeside = false;
    }
    if (mayRunBeside && render_state::FramesUseCopiesOnly()) {
        render_state::FlushDeferredDeletes();
        render_thread::MainReleaseWorld();
        g_publishNow = false;  // what the deletions asked for is over
        g_tickBeside = true;
        ++g_concurrentStats.beside;
    } else {
        render_thread::MainAcquireWorld();
        ++g_concurrentStats.locked;
    }
}

void __fastcall UpdaterUpdateDetour(void* self, void*, const float step) {
    g_loopUpdater = self;
    g_drawPhaseReady = false;
    g_counters.fixedUpdates.fetch_add(1, std::memory_order_relaxed);
    g_updateStepSum += step;
    ++g_updateStepSamples;
    Record(EventKind::FixedUpdate);
    BeginTickWorld();
    render_state::SetDeferredDeletesActive(render_thread::LoopActive());
    session::OnTickBegin(g_buttonHandler);
    render_thread::StressMove();
    frame_trace::Begin(frame_trace::Part::tick);
    g_insideUpdaterUpdate = true;
    const std::int64_t updateBegin = OverheadNow();
    g_updaterUpdate(self, step);
    const std::int64_t updateEnd = OverheadNow();
    session::OnTickEnd();
    frame_trace::End(frame_trace::Part::tick);
    frame_trace::NoteTick();
    if (updateBegin != 0 && updateEnd != 0) {
        g_overheadStats.fixedUpdate.Add(updateEnd - updateBegin);
        ++g_overheadStats.fixedUpdates;
    }
    g_insideUpdaterUpdate = false;
    ++g_tickSerial;
    g_commitOutstanding = true;
    if (!g_tickBeside || g_publishNow || !render_thread::LoopActive()) {
        CommitTick();
    }
}

void UpdaterOnDrawBody(void* self);

// Main thread, right after the render list (Phase 5), where the game calls
// it: OnDraw for the frames until the next list, when the game is in play.
bool BuildGuiQueue(void* updater) noexcept {
    if (!render_state::GuiEnabled()) {
        return false;
    }
    constexpr std::size_t kPlayerPointer = 0x2F4;
    render_state::GuiCursor cursor{};
    cursor.x = ReadObject<float>(CurrentPlayer(), kPlayerPointer);
    cursor.y = ReadObject<float>(CurrentPlayer(), kPlayerPointer + sizeof(float));
    GuiMouseContext context{};
    if (ReadEligibleGuiMouseContext(context)) {
        cursor.mouse = true;
        cursor.sensitivity = context.sensitivity;
    }
    return render_state::BuildGui(
        updater,
        [](void* self) {
            g_counters.onDraws.fetch_add(1, std::memory_order_relaxed);
            Record(EventKind::OnDraw);
            frame_trace::Begin(frame_trace::Part::onDraw);
            g_updaterOnDraw(self);
            frame_trace::End(frame_trace::Part::onDraw);
        },
        cursor);
}

// Frame thread: the pointer's way from where the tick queued it to where this
// frame shows it (mouse counts not yet delivered, or between two ticks).
void PresentGuiPointer(const clock::Sample& phase) noexcept {
    const render_state::GuiCursor* const cursor = render_state::FrontGuiCursor();
    if (cursor == nullptr) {
        return;
    }
    float x = cursor->x;
    float y = cursor->y;
    if (cursor->mouse && g_guiMouseOverlayEnabled) {
        PollGuiPresentationMouse();
        float width = 0.0F;
        float height = 0.0F;
        mouse::CursorDelta delta{};
        if (ReadMouseScreenSize(width, height) &&
            mouse::GuiCursorDelta(UnshownMouseCounts(), cursor->sensitivity, width, height,
                                  delta)) {
            x = std::clamp(x + delta.x, 0.0F, 800.0F);
            y = std::clamp(y + delta.y, 0.0F, 600.0F);
        }
    } else if (g_interactionCursorInterpolationEnabled) {
        interaction_cursor::Position presented{};
        if (g_interactionCursorRuntime.Present(phase, {x, y}, presented)) {
            x = presented.x;
            y = presented.y;
        }
    }
    render_state::SetGuiPointerShift(x - cursor->x, y - cursor->y);
}

void __fastcall UpdaterOnDrawDetour(void* self, void*) {
    g_loopUpdater = self;
    if (render_thread::LoopActive()) {
        return;  // the render thread runs OnDraw for each of its frames
    }
    if (render_state::FrontGuiCursor() != nullptr) {
        return;  // in play: queued with the render list, drawn from copies
    }
    UpdaterOnDrawBody(self);
}

void UpdaterOnDrawBody(void* self) {
    g_counters.onDraws.fetch_add(1, std::memory_order_relaxed);
    Record(EventKind::OnDraw);
    bool cursorApplied = false;
    bool guiCursorApplied = false;
    if (g_interactionCursorInterpolationEnabled) {
        g_drawPhase = EvaluatePresentationPhase(g_drawPhaseTimerValid);
        g_drawPhaseReady = true;
        const interaction_cursor::FrameResult result =
            g_interactionCursorRuntime.Apply(CurrentPlayer(), g_drawPhase);
        ++g_interactionCursorResults[static_cast<std::size_t>(result)];
        cursorApplied =
            result == interaction_cursor::FrameResult::applied;
    }
    if (g_guiMouseOverlayEnabled) {
        PollGuiPresentationMouse();
        const gui_cursor::FrameResult result = ApplyGuiMousePreview();
        ++g_guiCursorResults[static_cast<std::size_t>(result)];
        guiCursorApplied = result == gui_cursor::FrameResult::applied;
    }
    frame_trace::Begin(frame_trace::Part::onDraw);
    g_updaterOnDraw(self);
    frame_trace::End(frame_trace::Part::onDraw);
    if (guiCursorApplied) {
        const gui_cursor::FrameResult restored = g_guiCursorRuntime.Restore();
        ++g_guiCursorResults[static_cast<std::size_t>(restored)];
        if (restored == gui_cursor::FrameResult::restoreFailed) {
            g_guiMouseOverlayEnabled = false;
            logger::Write(
                L"ERROR: GUI cursor restoration failed; GUI cursor overlay "
                L"has been disabled for the rest of this process.");
        }
    }
    if (cursorApplied) {
        const interaction_cursor::FrameResult restored =
            g_interactionCursorRuntime.Restore();
        ++g_interactionCursorResults[static_cast<std::size_t>(restored)];
        if (restored == interaction_cursor::FrameResult::restoreFailed) {
            g_interactionCursorInterpolationEnabled = false;
            logger::Write(
                L"ERROR: interaction cursor restoration failed; interaction "
                L"cursor interpolation has been disabled for the rest of this process.");
        }
    }
}

void __fastcall UpdaterOnPostBufferSwapDetour(void* self, void*) {
    g_counters.postSwaps.fetch_add(1, std::memory_order_relaxed);
    Record(EventKind::PostSwap);
    g_updaterOnPostBufferSwap(self);
}

void __fastcall MouseSdlUpdateDetour(void* self, void*) {
    ++g_mouseStats.mouseSdlUpdates;
    g_mouseSdlObject = self;
    g_insideMouseSdlUpdate = true;
    g_mouseSdlUpdate(self);
    g_insideMouseSdlUpdate = false;
}

void __fastcall ButtonHandlerUpdateDetour(void* self, void*,
                                          const float step) {
    ++g_mouseStats.buttonHandlerUpdates;
    g_buttonHandler = self;
    MouseContext before{};
    const bool capture = g_deliveryAwaitingButtonHandler &&
                         CountMagnitude(g_deliveredMouseCounts) != 0 &&
                         ReadEligibleMouseContext(before) ==
                             MouseEligibility::eligible;
    constexpr std::size_t kCameraPitch = 0x20;
    constexpr std::size_t kCameraYaw = 0x24;
    const float pitchBefore =
        capture ? ReadObject<float>(before.camera, kCameraPitch) : 0.0F;
    const float yawBefore =
        capture ? ReadObject<float>(before.camera, kCameraYaw) : 0.0F;

    const bool previousCorrectionArmed = g_mouseAxisCorrectionArmed;
    const float previousYawScale = g_mouseYawScale;
    g_mouseAxisCorrectionArmed = false;
    g_mouseYawScale = 1.0F;
    if (g_mouseAxisCorrectionEnabled) {
        MouseContext correctionContext{};
        float width = 0.0F;
        float height = 0.0F;
        float scale = 1.0F;
        if (ReadEligibleMouseContext(correctionContext) ==
                MouseEligibility::eligible &&
            ReadMouseScreenSize(width, height) &&
            mouse::AxisEqualizationScale(width, height, scale)) {
            g_mouseAxisCorrectionArmed = true;
            g_mouseYawScale = scale;
        } else {
            ++g_mouseStats.yawScaleUnavailable;
        }
    }
    g_buttonHandlerUpdate(self, step);
    g_mouseAxisCorrectionArmed = previousCorrectionArmed;
    g_mouseYawScale = previousYawScale;
    MouseContext after{};
    if (capture &&
        ReadEligibleMouseContext(after) == MouseEligibility::eligible &&
        after.player == before.player && after.camera == before.camera) {
        const float pitchAfter = ReadObject<float>(after.camera, kCameraPitch);
        const float yawAfter = ReadObject<float>(after.camera, kCameraYaw);
        if (std::isfinite(pitchBefore) && std::isfinite(yawBefore) &&
            std::isfinite(pitchAfter) && std::isfinite(yawAfter)) {
            g_deliveryCandidate = {pitchAfter - pitchBefore,
                                   yawAfter - yawBefore};
            g_deliveryCandidateReady = true;
        }
    }
    g_deliveryAwaitingButtonHandler = false;
    g_deliveredMouseCounts = {};
}

void __fastcall PlayerAddYawDetour(void* self, void*, const float amount) {
    float corrected = amount;
    // A swing may start in this same update: then the hammer reads the
    // movement, and gets it unchanged.
    if (g_mouseAxisCorrectionArmed &&
        melee_look::Read(self) != melee_look::Look::swinging) {
        const double scaled = static_cast<double>(amount) *
                              static_cast<double>(g_mouseYawScale);
        if (std::isfinite(scaled) &&
            scaled >= -std::numeric_limits<float>::max() &&
            scaled <= std::numeric_limits<float>::max()) {
            corrected = static_cast<float>(scaled);
            ++g_mouseStats.yawCorrections;
            g_mouseStats.yawScaleSum += g_mouseYawScale;
        } else {
            ++g_mouseStats.yawScaleUnavailable;
        }
    }
    g_playerAddYaw(self, corrected);
}

void __fastcall SceneUpdateRenderListDetour(void* self, void*,
                                            float frameTime) {
    if (render_thread::LoopActive()) {
        frameTime = g_lastRenderFrameTime;  // the main loop runs once per tick
    }
    g_counters.renderLists.fetch_add(1, std::memory_order_relaxed);
    Record(EventKind::RenderList);
    if (g_worldRootInterpolationEnabled || g_handsRootInterpolationEnabled) {
        g_meshCache.BeginCollection();
    }
    if (PoseInterpolationEnabled()) {
        g_poseRuntime.BeginCollection(g_tickSerial,
                                      g_presentationClock.Generation());
    }
    if (g_particleInterpolationEnabled) {
        g_particleRuntime.BeginCollection();
    }
    const std::int64_t renderListBegin = OverheadNow();
    frame_trace::Begin(frame_trace::Part::renderList);
    render_state::SetGameInit(ReadObject<void*>(g_buttonHandler, 0x2C));
    render_state::BeginRenderList(g_tickSerial);
    if (!render_state::UpdateRenderList(self, frameTime)) {
        g_sceneUpdateRenderList(self, frameTime);
    }
    render_state::FinishRenderList();
    frame_trace::End(frame_trace::Part::renderList);
    const std::int64_t renderListEnd = OverheadNow();
    if (renderListBegin != 0 && renderListEnd != 0) {
        g_overheadStats.renderList.Add(renderListEnd - renderListBegin);
        ++g_overheadStats.renderLists;
    }
    if (g_particleInterpolationEnabled) {
        g_particleRuntime.EndCollection();
    }
    if (PoseInterpolationEnabled()) {
        g_poseRuntime.EndCollection();
    }
    if (g_worldRootInterpolationEnabled || g_handsRootInterpolationEnabled) {
        g_meshCache.EndCollection();
    }
    (void)BuildGuiQueue(g_loopUpdater);
    g_loopScene = self;
    if (g_tickBeside && g_commitOutstanding && render_thread::LoopActive() &&
        !g_publishNow && ReadLogicTimer(g_readyDueMs, g_readyStepMs)) {
        g_readyDueMs -= g_readyStepMs;
        g_handOver = true;  // from cScene::Render's detour, where the thread idles
        return;
    }
    if (g_tickBeside) {
        EscalateWorld(render_state::Conflict::timer);
    }
    PublishTick();
    if (g_concurrent) {
        ShowTimerTime();
    }
    render_state::FlushDeferredDeletes();
}

void SceneRenderBody(void* self, void* updater, float frameTime);

struct SceneRenderArgs {
    void* self;
    void* updater;
    float frameTime;
};

void SceneRenderOnRenderThread(void* context) {
    const auto* args = static_cast<const SceneRenderArgs*>(context);
    SceneRenderBody(args->self, args->updater, args->frameTime);
}

// Main thread with the loop on: leave the world to the render thread until the
// next tick is due (cLogicTimer +0x00, the next due time in SDL milliseconds;
// WantUpdate runs a tick once SDL_GetTicks passes it), pumping input.
void WaitForNextTick() noexcept {
    if (g_handOver) {
        g_handOver = false;
        const double lateness = FineNowMs() - g_readyDueMs;
        g_presentDelayMs.store(static_cast<float>(g_delayControl.Note(lateness)),
                               std::memory_order_relaxed);
        ++g_concurrentStats.handedOver;
        g_concurrentStats.latenessSum += lateness;
        g_concurrentStats.latenessMax = (std::max)(g_concurrentStats.latenessMax, lateness);
        render_thread::PlaceWorldFence();
        g_tickReady.store(true, std::memory_order_release);
    }
    render_thread::MainReleaseWorld();
    for (;;) {
        if (g_concurrent && !g_tickReady.load(std::memory_order_acquire)) {
            // Frames no longer draw what the last tick deleted. Deleting may
            // have asked for the world (a resource nobody uses any more).
            render_state::FlushDeferredDeletes();
            render_thread::MainReleaseWorld();
        }
        std::uint8_t done = 0;
        double due = 0.0;
        if ((memory::TryReadAt(g_game, 0x00, done) && done != 0) || g_logicTimer == nullptr ||
            g_sdlGetTicks == nullptr || !render_thread::LoopActive()) {
            break;
        }
        std::memcpy(&due, g_logicTimer, sizeof(due));
        const double now = static_cast<double>(g_sdlGetTicks());
        if (now > due) {
            break;
        }
        AcquireRawMouse();
        const DWORD timeout = due - now >= 1.0 ? 1 : 0;
        MsgWaitForMultipleObjectsEx(0, nullptr, timeout, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
    }
    AcquireRawMouse();
}

void RenderLoopFrame();
void RenderLoopPresent();

void __fastcall SceneRenderDetour(void* self, void*, void* updater,
                                  const float frameTime) {
    g_loopScene = self;
    g_loopUpdater = updater;
    if (render_thread::LoopActive()) {
        WaitForNextTick();
        return;
    }
    if (g_handOver) {  // the loop stopped in between: nobody to hand over to
        g_handOver = false;
        PublishTick();
        SetShownTime(g_readyDueMs, g_readyStepMs);
        render_state::FlushDeferredDeletes();
    }
    render_thread::BeforeSceneRender();
    if (render_thread::Active() && render_thread::LoopConfigured() &&
        g_loopRenderer != nullptr) {
        render_thread::SetFrameFunction(&RenderLoopFrame, &RenderLoopPresent);
        render_thread::SetLoopStoppedCallback([] {
            (void)PublishHandedOver();
            render_state::SetDeferredDeletesActive(false);
        });
        render_thread::MainAcquireWorld();
        if (render_thread::StartLoop()) {
            logger::Write(L"Render thread: frame loop started (Phase 3).");
            WaitForNextTick();
            return;
        }
        render_thread::MainReleaseWorld();
    }
    frame_trace::Begin(frame_trace::Part::scene);
    SceneRenderArgs args{self, updater, frameTime};
    bool handedOver = false;
    if (render_thread::Active()) {
        if (g_mouseOverlayEnabled) {
            PollPresentationMouse();
            g_presentationMousePolled = true;
        }
        handedOver = render_thread::RunOnRenderThread(&SceneRenderOnRenderThread, &args);
    }
    if (!handedOver) {
        render_thread::EnterInlineRenderCall();
        SceneRenderBody(self, updater, frameTime);
        render_thread::LeaveInlineRenderCall();
    }
    g_presentationMousePolled = false;
    frame_trace::End(frame_trace::Part::scene);
}

void __fastcall FetchOcclusionQueriesDetour(void* self, void*) {
    g_loopRenderer = self;
    if (render_thread::LoopActive()) {
        return;  // the render thread fetches after each of its frames
    }
    struct Args {
        void* self;
    } args{self};
    if (render_thread::RunOnRenderThread(
            [](void* context) {
                g_fetchOcclusionQueries(static_cast<Args*>(context)->self, nullptr);
            },
            &args)) {
        return;
    }
    render_thread::EnterInlineRenderCall();
    g_fetchOcclusionQueries(self, nullptr);
    render_thread::LeaveInlineRenderCall();
}

// Render thread, under the world lock: one frame as cGame::Run draws it.
void RenderLoopFrame() {
    TakeHandedOverTick();
    LARGE_INTEGER counter{};
    QueryPerformanceCounter(&counter);
    float frameTime = g_lastRenderFrameTime;
    if (g_lastLoopFrame != 0 && g_qpcFrequency > 0) {
        frameTime = static_cast<float>(static_cast<double>(counter.QuadPart - g_lastLoopFrame) /
                                       static_cast<double>(g_qpcFrequency));
        frameTime = (std::min)((std::max)(frameTime, 0.0F), 0.25F);
    }
    g_lastLoopFrame = counter.QuadPart;
    g_lastRenderFrameTime = frameTime;
    if (render_state::FrontGuiCursor() == nullptr) {
        UpdaterOnDrawBody(g_loopUpdater);
    }
    frame_trace::Begin(frame_trace::Part::scene);
    SceneRenderBody(g_loopScene, g_loopUpdater, frameTime);
    frame_trace::End(frame_trace::Part::scene);
    // The query objects belong to the list just drawn, so they are read under
    // the lock: before the swap, which needs nothing of the world.
    g_fetchOcclusionQueries(g_loopRenderer, nullptr);
}

void RenderLoopPresent() { render_thread::SwapOnThisThread(); }

void SceneRenderBody(void* self, void* updater, const float frameTime) {
    // With the matrix arena (render-thread plan, Phase 4) the render list reads
    // copies, so the 1.x appliers that write live objects (world, entity and
    // hands roots, mesh caches) stand down; the arena interpolates instead.
    const bool arena = render_state::Enabled();
    const bool worldRoot = g_worldRootInterpolationEnabled && !arena;
    const bool handsRoot = g_handsRootInterpolationEnabled && !arena;
    const bool refreshMeshCaches = worldRoot || handsRoot;
    const bool poseEnabled = PoseInterpolationEnabled() && !render_state::SkinningEnabled();
    const bool entityRootEnabled = g_worldPoseInterpolationEnabled && !arena;
    g_counters.sceneRenders.fetch_add(1, std::memory_order_relaxed);
    g_renderFrameTimeSum += frameTime;
    if (g_renderFrameTimeSamples == 0) {
        g_renderFrameTimeMin = frameTime;
        g_renderFrameTimeMax = frameTime;
    } else {
        g_renderFrameTimeMin = (std::min)(g_renderFrameTimeMin, frameTime);
        g_renderFrameTimeMax = (std::max)(g_renderFrameTimeMax, frameTime);
    }
    ++g_renderFrameTimeSamples;

    bool timerPhaseValid = false;
    clock::Sample phase{};
    if (g_drawPhaseReady) {
        phase = g_drawPhase;
        timerPhaseValid = g_drawPhaseTimerValid;
        g_drawPhaseReady = false;
    } else {
        phase = EvaluatePresentationPhase(timerPhaseValid);
    }
    // A capture frame shows the last completed session tick exactly.
    if (frame_capture::BeginFrame(g_shownSessionTick) &&
        phase.kind == clock::SampleKind::interpolated) {
        phase.alpha = 1.0;
    }
    if (!timerPhaseValid) {
        ++g_phaseStats.invalidTimer;
    }
    render_state::BeginFrame(phase);
    frame_trace::NoteShownTime(
        phase.kind == clock::SampleKind::interpolated
            ? phase.targetTimeSeconds
            : std::numeric_limits<double>::quiet_NaN());
    if (phase.kind == clock::SampleKind::interpolated) {
        if (g_phaseStats.interpolated == 0) {
            g_phaseStats.alphaMin = phase.alpha;
            g_phaseStats.alphaMax = phase.alpha;
        } else {
            g_phaseStats.alphaMin = (std::min)(g_phaseStats.alphaMin, phase.alpha);
            g_phaseStats.alphaMax = (std::max)(g_phaseStats.alphaMax, phase.alpha);
        }
        ++g_phaseStats.interpolated;
        g_phaseStats.alphaSum += phase.alpha;
        if (g_hasLastPhase &&
            phase.generation == g_lastPhaseGeneration &&
            phase.newerSerial == g_lastPhaseNewerSerial &&
            phase.alpha + 1.0e-6 < g_lastAlpha) {
            ++g_phaseStats.monotonicViolations;
        }
        g_hasLastPhase = true;
        g_lastPhaseGeneration = phase.generation;
        g_lastPhaseNewerSerial = phase.newerSerial;
        g_lastAlpha = phase.alpha;
    } else if (phase.kind == clock::SampleKind::reset) {
        ++g_phaseStats.resets;
        g_phaseStats.lastResetReason = phase.resetReason;
        g_hasLastPhase = false;
    } else {
        ++g_phaseStats.unavailable;
    }
    const std::int64_t prepareBegin = OverheadNow();
    std::int64_t worldTicks = 0;
    std::int64_t particleTicks = 0;
    std::int64_t poseTicks = 0;
    std::int64_t meshCacheTicks = 0;
    bool cameraApplied = false;
    transform::Matrix mouseHandsCorrection = transform::Identity();
    bool mouseHandsCorrectionReady = false;
    // Phase 4: the frame draws with a render-owned copy of the camera, and the
    // camera runtime writes the interpolated pose into it, not the live one.
    void* cameraProxy = nullptr;
    if (render_state::CameraProxyEnabled()) {
        void* liveCamera = nullptr;
        if (memory::TryReadAt(self, 0x64, liveCamera)) {
            cameraProxy = render_state::RefreshCameraProxy(liveCamera);
        }
    }
    g_cameraRuntime.SetWriteTarget(cameraProxy);
    if (g_cameraInterpolationEnabled) {
        const camera::FrameResult result =
            g_cameraRuntime.Apply(self, g_shownTickSerial, phase);
        ++g_cameraResults[static_cast<std::size_t>(result)];
        cameraApplied = result == camera::FrameResult::applied;
    }
    if (g_mouseOverlayEnabled && cameraApplied) {
        if (!g_presentationMousePolled) {
            PollPresentationMouse();
        }
        mouseHandsCorrectionReady =
            ApplyMousePreview(phase, mouseHandsCorrection);
    }
    if (worldRoot) {
        const std::int64_t begin = OverheadNow();
        AddWorldBatch(g_worldRuntime.BeginRender(phase));
        worldTicks += OverheadNow() - begin;
    }
    if (entityRootEnabled) {
        AddEntityRootBatch(g_entityRootRuntime.BeginRender(phase));
    }
    if (handsRoot) {
        if (!g_handsRuntime.SetPresentationCorrection(
                mouseHandsCorrectionReady ? &mouseHandsCorrection : nullptr)) {
            ++g_mouseStats.handsCorrectionFailed;
            mouseHandsCorrectionReady = false;
        }
        const hands::BatchResult handsBatch =
            g_handsRuntime.BeginRender(phase);
        AddHandsBatch(handsBatch);
        if (mouseHandsCorrectionReady && handsBatch.ready != 0) {
            ++g_mouseStats.handsCorrectionApplied;
        }
    }
    if (refreshMeshCaches) {
        const std::int64_t begin = OverheadNow();
        AddMeshRefresh(g_meshCache.Refresh());
        meshCacheTicks += OverheadNow() - begin;
    }
    if (arena && mouseHandsCorrectionReady && g_handsRootInterpolationEnabled) {
        render_state::CorrectHands(mouseHandsCorrection);
        ++g_mouseStats.handsCorrectionApplied;
    }
    if (render_state::SkinningEnabled()) {
        const std::int64_t begin = OverheadNow();
        render_state::PresentSkinning(cameraProxy, phase, frameTime,
                                      {g_handsPoseInterpolationEnabled,
                                       g_worldPoseInterpolationEnabled,
                                       g_ragdollPoseInterpolationEnabled});
        poseTicks += OverheadNow() - begin;
    }
    if (render_state::EffectsEnabled()) {
        const std::int64_t begin = OverheadNow();
        render_state::PresentEffects(cameraProxy, phase, frameTime,
                                     g_particleInterpolationEnabled);
        particleTicks += OverheadNow() - begin;
    } else if (g_particleInterpolationEnabled) {
        const std::int64_t begin = OverheadNow();
        const particle::BatchResult particles =
            g_particleRuntime.Present(phase);
        particleTicks += OverheadNow() - begin;
        AddParticleBatch(particles);
        if (particles.restoreFailed != 0) {
            g_particleInterpolationEnabled = false;
            logger::Write(
                L"ERROR: particle position restoration failed; particle "
                L"interpolation has been disabled for the rest of this process.");
        }
    }
    if (poseEnabled) {
        const std::int64_t begin = OverheadNow();
        AddPoseBatch(g_poseRuntime.BeginRender(phase));
        poseTicks += OverheadNow() - begin;
    }
    PresentGuiPointer(phase);
    Record(EventKind::SceneRender);
    const std::int64_t prepareEnd = OverheadNow();
    if (cameraProxy == nullptr ||
        !render_state::RenderScene(self, updater, frameTime, cameraProxy)) {
        render_state::QueueGuiForGame();
        g_sceneRender(self, updater, frameTime);
    }
    const std::int64_t finishBegin = OverheadNow();
    if (poseEnabled) {
        const pose::BatchResult ended = g_poseRuntime.EndRender();
        poseTicks += OverheadNow() - finishBegin;
        AddPoseBatch(ended);
        if (ended.restoreFailed != 0) {
            g_handsPoseInterpolationEnabled = false;
            g_worldPoseInterpolationEnabled = false;
            g_ragdollPoseInterpolationEnabled = false;
            logger::Write(
                L"ERROR: skeletal pose restoration failed; all pose "
                L"interpolation has been disabled for the rest of this process.");
        }
    }
    if (handsRoot) {
        const hands::BatchResult ended = g_handsRuntime.EndRender();
        AddHandsBatch(ended);
        if (ended.restoreFailed != 0) {
            g_handsRootInterpolationEnabled = false;
            logger::Write(
                L"ERROR: hands-root restoration failed; hands-root "
                L"interpolation has been disabled for the rest of this process.");
        }
    }
    if (entityRootEnabled) {
        const entity_root::BatchResult ended =
            g_entityRootRuntime.EndRender();
        AddEntityRootBatch(ended);
        if (ended.restoreFailed != 0) {
            g_worldPoseInterpolationEnabled = false;
            logger::Write(
                L"ERROR: gameplay mesh-root restoration failed; world-pose "
                L"interpolation has been disabled for the rest of this process.");
        }
    }
    if (worldRoot) {
        const std::int64_t begin = OverheadNow();
        const world::BatchResult ended = g_worldRuntime.EndRender();
        worldTicks += OverheadNow() - begin;
        AddWorldBatch(ended);
        if (ended.restoreFailed != 0) {
            g_worldRootInterpolationEnabled = false;
            logger::Write(
                L"ERROR: world-root restoration failed; world-root "
                L"interpolation has been disabled for the rest of this process.");
        }
    }
    if (refreshMeshCaches) {
        const std::int64_t begin = OverheadNow();
        AddMeshRefresh(g_meshCache.Refresh());
        meshCacheTicks += OverheadNow() - begin;
    }
    if (cameraApplied) {
        const camera::FrameResult restored = g_cameraRuntime.Restore();
        ++g_cameraResults[static_cast<std::size_t>(restored)];
        if (restored == camera::FrameResult::restoreFailed) {
            g_cameraInterpolationEnabled = false;
            logger::Write(
                L"ERROR: camera restoration failed; camera interpolation "
                L"has been disabled for the rest of this process.");
        }
    }
    const std::int64_t finishEnd = OverheadNow();
    if (prepareBegin != 0 && finishEnd != 0) {
        const std::int64_t prepare = prepareEnd - prepareBegin;
        const std::int64_t finish = finishEnd - finishBegin;
        g_overheadStats.prepare.Add(prepare);
        g_overheadStats.finish.Add(finish);
        g_overheadStats.total.Add(prepare + finish);
        g_overheadStats.world.Add(worldTicks);
        g_overheadStats.particles.Add(particleTicks);
        g_overheadStats.pose.Add(poseTicks);
        g_overheadStats.meshCache.Add(meshCacheTicks);
        g_overheadStats.sceneRender.Add(finishBegin - prepareEnd);
        ++g_overheadStats.frames;
    }
    render_state::EndFrame();
}

void __cdecl SdlGlSwapBuffersDetour() {
    g_counters.swaps.fetch_add(1, std::memory_order_relaxed);
    Record(EventKind::Swap);
    session::WaitFrameCap();
    frame_trace::Begin(frame_trace::Part::swap);
    frame_capture::BeforeSwap();
    g_sdlGlSwapBuffers();
    frame_capture::AfterSwap();
    frame_trace::End(frame_trace::Part::swap);
    frame_trace::NoteSession(g_shownSessionTick, session::Markers());
    frame_trace::EndFrame();
    LARGE_INTEGER counter{};
    if (g_qpcFrequency > 0 && QueryPerformanceCounter(&counter)) {
        g_swapCadence.RecordQpc(counter.QuadPart, g_qpcFrequency);
    }
    if (g_telemetryEnabled) {
        MaybeReport();
    }
}

void __cdecl NewtonUpdateDetour(void* world, const float step) {
    g_counters.physicsSteps.fetch_add(1, std::memory_order_relaxed);
    g_physicsStepSum += step;
    ++g_physicsStepSamples;
    Record(EventKind::PhysicsStep);
    g_insideNewtonUpdate = true;
    g_newtonUpdate(world, step);
    g_insideNewtonUpdate = false;
}

void __fastcall NodeSetMatrixDetour(void* self, void*,
                                    const transform::Matrix& matrix,
                                    const bool updateChildren) {
    g_nodeSetMatrix(self, matrix, updateChildren);
    if (!g_worldRootInterpolationEnabled || !g_insideNewtonUpdate) {
        return;
    }
    const world::NotifyResult result = g_worldRuntime.NotifyNodeMoved(
        self, matrix, g_tickSerial + 1U);
    switch (result) {
    case world::NotifyResult::staged:
        ++g_worldStaged;
        break;
    case world::NotifyResult::invalid:
        ++g_worldNotifyInvalid;
        break;
    case world::NotifyResult::capacityExhausted:
        ++g_worldCapacity;
        break;
    }
}

void __fastcall NodeDestructorDetour(void* self, void*) {
    // Runs before the node is torn down. Without this, a body destroyed in
    // the tick it last moved (an item being picked up) left a slot that the
    // next render wrote through.
    if (g_worldRuntime.Forget(self)) {
        ++g_worldForgotten;
    }
    g_nodeDestructor(self);
}

void __fastcall PlayerHandsUpdateDetour(void* self, void*, const float step) {
    g_insidePlayerHandsUpdate = true;
    g_currentPlayerHands = self;
    g_playerHandsUpdate(self, step);
    g_currentPlayerHands = nullptr;
    g_insidePlayerHandsUpdate = false;
}

void __fastcall EntitySetMatrixDetour(void* self, void*,
                                      const transform::Matrix& matrix) {
    g_entitySetMatrix(self, matrix);
    if (g_insidePlayerHandsUpdate && render_state::Enabled()) {
        render_state::MarkHandsEntity(self, g_tickSerial + 1U);
    }
    if (g_handsPoseInterpolationEnabled && g_insidePlayerHandsUpdate) {
        g_poseRuntime.MarkHandsMesh(self, g_tickSerial + 1U);
    }
    if (g_worldPoseInterpolationEnabled && g_insideUpdaterUpdate &&
        !g_insidePlayerHandsUpdate) {
        const entity_root::NotifyResult result =
            g_entityRootRuntime.NotifyMoved(self, matrix,
                                            g_tickSerial + 1U);
        switch (result) {
        case entity_root::NotifyResult::staged:
            ++g_entityRootStaged;
            break;
        case entity_root::NotifyResult::ignored:
            ++g_entityRootIgnored;
            break;
        case entity_root::NotifyResult::invalid:
            ++g_entityRootNotifyInvalid;
            break;
        case entity_root::NotifyResult::capacityExhausted:
            ++g_entityRootCapacity;
            break;
        }
    }
    if (!g_handsRootInterpolationEnabled || !g_insidePlayerHandsUpdate) {
        return;
    }
    const hands::NotifyResult result = g_handsRuntime.NotifyRootMoved(
        g_currentPlayerHands, self, matrix, g_tickSerial + 1U);
    switch (result) {
    case hands::NotifyResult::staged:
        ++g_handsStaged;
        break;
    case hands::NotifyResult::ignored:
        ++g_handsIgnored;
        break;
    case hands::NotifyResult::invalid:
        ++g_handsNotifyInvalid;
        break;
    case hands::NotifyResult::capacityExhausted:
        ++g_handsCapacity;
        break;
    }
}

transform::Matrix* __fastcall MeshGetModelMatrixDetour(void* self, void*,
                                                       void* camera) {
    transform::Matrix* const result = g_meshGetModelMatrix(self, camera);
    if (!g_worldRootInterpolationEnabled && !g_handsRootInterpolationEnabled) {
        return result;
    }
    switch (g_meshCache.Observe(self)) {
    case mesh::ObserveResult::added:
        ++g_meshCollected;
        break;
    case mesh::ObserveResult::duplicate:
        ++g_meshDuplicates;
        break;
    case mesh::ObserveResult::capacityExhausted:
        ++g_meshCapacity;
        break;
    case mesh::ObserveResult::inactive:
        break;
    }
    return result;
}

void __fastcall MeshUpdateGraphicsDetour(void* self, void*, void* camera,
                                         const float frameTime,
                                         void* renderList) {
    {
        static bool logged = false;
        if (!logged) {
            logged = true;
            wchar_t text[128];
            swprintf_s(text, L"Census: MeshUpdateGraphics called from 0x%08X", static_cast<unsigned>(
                reinterpret_cast<std::uintptr_t>(_ReturnAddress())));
            logger::Write(text);
        }
    }
    const std::int64_t begin = frame_trace::Now();
    g_meshUpdateGraphics(self, camera, frameTime, renderList);
    frame_trace::AddTicks(frame_trace::Part::renderListGraphics, frame_trace::Now() - begin);
    switch (g_poseRuntime.ObserveMesh(self)) {
    case pose::ObserveMeshResult::captured:
        ++g_poseCaptured;
        break;
    case pose::ObserveMeshResult::unchanged:
        ++g_poseUnchanged;
        break;
    case pose::ObserveMeshResult::ignored:
        ++g_poseIgnored;
        break;
    case pose::ObserveMeshResult::historyReset:
        ++g_poseHistoryReset;
        break;
    case pose::ObserveMeshResult::invalid:
        ++g_poseInvalid;
        break;
    case pose::ObserveMeshResult::capacityExhausted:
        ++g_poseCapacity;
        break;
    }
}

void __fastcall SubMeshUpdateGraphicsDetour(void* self, void*, void* camera,
                                            const float frameTime,
                                            void* renderList) {
    if (render_state::CaptureSkinned(self)) {
        return;  // frames skin it, from the copy made here
    }
    {
        static bool logged = false;
        if (!logged) {
            logged = true;
            wchar_t text[128];
            swprintf_s(text, L"Census: SubMeshUpdateGraphics called from 0x%08X", static_cast<unsigned>(
                reinterpret_cast<std::uintptr_t>(_ReturnAddress())));
            logger::Write(text);
        }
    }
    const std::int64_t begin = frame_trace::Now();
    g_subMeshUpdateGraphics(self, camera, frameTime, renderList);
    frame_trace::AddTicks(frame_trace::Part::renderListGraphics, frame_trace::Now() - begin);
    switch (g_poseRuntime.ObserveSubMesh(self, camera, frameTime,
                                        renderList)) {
    case pose::ObserveSubMeshResult::added:
        ++g_poseSubMeshes;
        break;
    case pose::ObserveSubMeshResult::duplicate:
        ++g_poseSubMeshDuplicates;
        break;
    case pose::ObserveSubMeshResult::ignored:
        break;
    case pose::ObserveSubMeshResult::invalid:
        ++g_poseSubMeshInvalid;
        break;
    case pose::ObserveSubMeshResult::capacityExhausted:
        ++g_poseSubMeshCapacity;
        break;
    }
}

void __fastcall ParticleUpdateGraphicsDetour(void* self, void*, void* camera,
                                             const float frameTime,
                                             void* renderList) {
    if (render_state::EffectsEnabled()) {
        return;  // frames build the vertices, from the copy made with the list
    }
    {
        static bool logged = false;
        if (!logged) {
            logged = true;
            wchar_t text[128];
            swprintf_s(text, L"Census: ParticleUpdateGraphics called from 0x%08X", static_cast<unsigned>(
                reinterpret_cast<std::uintptr_t>(_ReturnAddress())));
            logger::Write(text);
        }
    }
    const std::int64_t begin = frame_trace::Now();
    g_particleUpdateGraphics(self, camera, frameTime, renderList);
    frame_trace::AddTicks(frame_trace::Part::renderListGraphics, frame_trace::Now() - begin);
    if (!g_particleInterpolationEnabled) {
        return;
    }
    switch (g_particleRuntime.Observe(self, camera, frameTime, renderList)) {
    case particle::ObserveResult::added:
        ++g_particleCollected;
        break;
    case particle::ObserveResult::duplicate:
        ++g_particleDuplicates;
        break;
    case particle::ObserveResult::ignoredLine:
        ++g_particleLinesSkipped;
        break;
    case particle::ObserveResult::ignoredBeam:
        ++g_particleBeamsSkipped;
        break;
    case particle::ObserveResult::invalid:
        ++g_particleInvalid;
        break;
    case particle::ObserveResult::capacityExhausted:
        ++g_particleCapacity;
        break;
    }
}

void __fastcall ImageTrailRenderDetour(void* self, void*) {
    if (!g_imageTrailTimingEnabled) {
        g_imageTrailRender(self);
        return;
    }

    ++g_imageTrailStats.calls;
    const double now = WallTimeSeconds();
    const float elapsed = g_lastImageTrailWallTime > 0.0 &&
                                  now > g_lastImageTrailWallTime
                              ? static_cast<float>(
                                    now - g_lastImageTrailWallTime)
                              : 0.0F;
    g_lastImageTrailWallTime = now;

    const image_trail::BeginResult begin =
        g_imageTrailRuntime.Begin(self, elapsed);
    switch (begin.kind) {
    case image_trail::BeginKind::inactive:
        ++g_imageTrailStats.inactive;
        break;
    case image_trail::BeginKind::firstPass:
        ++g_imageTrailStats.firstPass;
        break;
    case image_trail::BeginKind::applied:
        ++g_imageTrailStats.applied;
        g_imageTrailStats.frameTimeSum += elapsed;
        g_imageTrailStats.stockAmountSum += begin.stockAmount;
        g_imageTrailStats.correctedAmountSum += begin.correctedAmount;
        break;
    case image_trail::BeginKind::invalid:
        ++g_imageTrailStats.invalid;
        break;
    case image_trail::BeginKind::reentrant:
        ++g_imageTrailStats.reentrant;
        break;
    }

    g_imageTrailRender(self);
    if (begin.kind != image_trail::BeginKind::applied) {
        return;
    }
    const image_trail::EndKind ended = g_imageTrailRuntime.End();
    if (ended == image_trail::EndKind::restored) {
        ++g_imageTrailStats.restored;
        return;
    }
    ++g_imageTrailStats.restoreFailed;
    g_imageTrailTimingEnabled = false;
    logger::Write(
        L"ERROR: image-trail amount restoration failed; image-trail timing "
        L"has been disabled for the rest of this process.");
}

void __fastcall MotionBlurRenderDetour(void* self, void*) {
    if (!g_motionBlurTimingEnabled) {
        g_motionBlurRender(self);
        return;
    }

    ++g_motionBlurStats.calls;
    const double now = WallTimeSeconds();
    const float elapsed = g_lastMotionBlurWallTime > 0.0 &&
                                  now > g_lastMotionBlurWallTime
                              ? static_cast<float>(
                                    now - g_lastMotionBlurWallTime)
                              : 0.0F;
    g_lastMotionBlurWallTime = now;

    const motion_blur::BeginResult begin =
        g_motionBlurRuntime.Begin(self, elapsed);
    switch (begin.kind) {
    case motion_blur::BeginKind::inactive:
        ++g_motionBlurStats.inactive;
        break;
    case motion_blur::BeginKind::unavailable:
        ++g_motionBlurStats.unavailable;
        break;
    case motion_blur::BeginKind::firstPass:
        ++g_motionBlurStats.firstPass;
        break;
    case motion_blur::BeginKind::applied:
        ++g_motionBlurStats.applied;
        g_motionBlurStats.frameTimeSum += elapsed;
        g_motionBlurStats.stockScaleSum += begin.stockScale;
        g_motionBlurStats.correctedScaleSum += begin.correctedScale;
        break;
    case motion_blur::BeginKind::invalid:
        ++g_motionBlurStats.invalid;
        break;
    case motion_blur::BeginKind::reentrant:
        ++g_motionBlurStats.reentrant;
        break;
    }

    g_motionBlurRender(self);
    if (begin.kind != motion_blur::BeginKind::applied) {
        return;
    }
    const motion_blur::EndKind ended = g_motionBlurRuntime.End();
    if (ended == motion_blur::EndKind::restored) {
        ++g_motionBlurStats.restored;
        return;
    }
    ++g_motionBlurStats.restoreFailed;
    g_motionBlurTimingEnabled = false;
    logger::Write(
        L"ERROR: motion-blur scale restoration failed; motion-blur timing "
        L"has been disabled for the rest of this process.");
}

int __cdecl SdlPollEventDetour(void* event) {
    int sessionResult = 0;
    if (session::PollEvent(event, g_sdlPollEvent, sessionResult)) {
        return sessionResult;
    }
    const int result = g_sdlPollEvent(event);
    g_counters.pollEventCalls.fetch_add(1, std::memory_order_relaxed);
    if (result != 0) {
        g_counters.pollEventsReturned.fetch_add(1, std::memory_order_relaxed);
    }
    return result;
}

std::uint8_t RelativeMouseStateBody(int* x, int* y) {
    int freshX = 0;
    int freshY = 0;
    const std::uint8_t buttons =
        ReadRelativeMouse(&freshX, &freshY);
    if ((!g_mouseOverlayEnabled && !g_guiMouseOverlayEnabled) ||
        !g_insideUpdaterUpdate ||
        !g_insideMouseSdlUpdate) {
        if (x != nullptr) {
            *x = freshX;
        }
        if (y != nullptr) {
            *y = freshY;
        }
        return buttons;
    }

    MouseContext context{};
    if (ReadEligibleMouseContext(context) == MouseEligibility::eligible) {
        int deliveredX = 0;
        int deliveredY = 0;
        if (!mouse::CombineForDelivery(g_pendingMouseCounts, 0, 0,
                                       deliveredX, deliveredY)) {
            ++g_mouseStats.overflows;
            deliveredX = freshX;
            deliveredY = freshY;
        } else {
            g_deliveredMouseCounts = g_pendingMouseCounts;
            g_pendingMouseCounts = {};
            if (!mouse::Accumulate(g_pendingMouseCounts, freshX, freshY)) {
                ++g_mouseStats.overflows;
                g_pendingMouseCounts = {};
                int combinedX = freshX;
                int combinedY = freshY;
                if (mouse::CombineForDelivery(g_deliveredMouseCounts, freshX,
                                              freshY, combinedX, combinedY)) {
                    deliveredX = combinedX;
                    deliveredY = combinedY;
                    g_deliveredMouseCounts = {};
                }
            } else {
                g_mouseStats.deferredFreshCounts += CountMagnitude({freshX, freshY});
            }
        }
        const std::uint64_t delivered =
            CountMagnitude(g_deliveredMouseCounts);
        if (delivered != 0) {
            ++g_mouseStats.fixedDeliveries;
            g_mouseStats.deliveredCounts += delivered;
            g_deliveryAwaitingButtonHandler = true;
        }
        if (x != nullptr) {
            *x = deliveredX;
        }
        if (y != nullptr) {
            *y = deliveredY;
        }
        return buttons;
    }

    GuiMouseContext guiContext{};
    if (ReadEligibleGuiMouseContext(guiContext)) {
        int deliveredX = freshX;
        int deliveredY = freshY;
        if (mouse::CombineForDelivery(g_pendingMouseCounts, freshX, freshY,
                                      deliveredX, deliveredY)) {
            if (CountMagnitude(g_pendingMouseCounts) != 0) {
                ++g_mouseStats.immediateFallbacks;
            }
            g_pendingMouseCounts = {};
        } else {
            ++g_mouseStats.overflows;
        }
        const std::uint64_t delivered =
            CountMagnitude({deliveredX, deliveredY});
        if (delivered != 0) {
            ++g_mouseStats.fixedDeliveries;
            g_mouseStats.deliveredCounts += delivered;
        }
        g_deliveryAwaitingButtonHandler = false;
        g_deliveredMouseCounts = {};
        g_deliveryCandidateReady = false;
        g_deliveryBridgeValid = false;
        if (x != nullptr) {
            *x = deliveredX;
        }
        if (y != nullptr) {
            *y = deliveredY;
        }
        return buttons;
    }

    int deliveredX = freshX;
    int deliveredY = freshY;
    if (mouse::CombineForDelivery(g_pendingMouseCounts, freshX, freshY,
                                  deliveredX, deliveredY)) {
        if (CountMagnitude(g_pendingMouseCounts) != 0) {
            ++g_mouseStats.immediateFallbacks;
            g_mouseStats.deliveredCounts += CountMagnitude({deliveredX, deliveredY});
        }
        g_pendingMouseCounts = {};
    } else {
        ++g_mouseStats.overflows;
    }
    g_deliveryAwaitingButtonHandler = false;
    g_deliveredMouseCounts = {};
    g_deliveryCandidateReady = false;
    g_deliveryBridgeValid = false;
    if (x != nullptr) {
        *x = deliveredX;
    }
    if (y != nullptr) {
        *y = deliveredY;
    }
    return buttons;
}

std::uint8_t __cdecl SdlGetRelativeMouseStateDetour(int* x, int* y) {
    g_counters.relativeMouseCalls.fetch_add(1, std::memory_order_relaxed);
    AcquireSRWLockExclusive(&g_mouseLock);
    if (render_thread::LoopActive()) {
        DrainRawMouse();
    }
    int outX = 0;
    int outY = 0;
    std::uint8_t buttons = 0;
    if (session::ReplayRelativeMouse(g_sdlGetRelativeMouseState, outX, outY,
                                     buttons)) {
        // Playback: the game gets the recorded counts; live movement only
        // drives the visual preview, never a tick.
        g_pendingMouseCounts = {};
        g_deliveredMouseCounts = {};
        g_deliveryAwaitingButtonHandler = false;
    } else {
        buttons = RelativeMouseStateBody(&outX, &outY);
        if (g_tickBeside && g_insideUpdaterUpdate) {
            (void)mouse::Accumulate(g_inFlightMouseCounts, outX, outY);
        }
        session::RecordRelativeMouse(outX, outY, buttons);
    }
    ReleaseSRWLockExclusive(&g_mouseLock);
    if (x != nullptr) {
        *x = outX;
    }
    if (y != nullptr) {
        *y = outY;
    }
    return buttons;
}

std::wstring HookError(const wchar_t* operation, const MH_STATUS status) {
    const char* text = MH_StatusToString(status);
    std::wstring wide;
    if (text != nullptr) {
        while (*text != '\0') {
            wide.push_back(static_cast<unsigned char>(*text));
            ++text;
        }
    }
    return std::wstring(operation) + L" failed: " + wide;
}

void RollBack() noexcept {
    g_interactionCursorRuntime.Reset();
    g_guiCursorRuntime.Reset();
    g_particleRuntime.Reset();
    g_imageTrailRuntime.Reset();
    g_motionBlurRuntime.Reset();
    g_pendingMouseCounts = {};
    g_deliveryBridgeValid = false;
    g_drawPhaseReady = false;
    MH_DisableHook(MH_ALL_HOOKS);
    MH_Uninitialize();
    g_installed = false;
}

template <typename Target, typename Detour>
bool CreateHook(void* target, Detour detour, Target& original,
                const wchar_t* name, std::wstring& error) {
    const MH_STATUS status = MH_CreateHook(
        target, reinterpret_cast<void*>(detour),
        reinterpret_cast<void**>(&original));
    if (status != MH_OK) {
        error = HookError(name, status);
        return false;
    }
    return true;
}

} // namespace

bool Install(const target::Mapping& mapping, const int reportIntervalSeconds,
             const bool telemetryEnabled, const bool renderUnlockEnabled,
             const bool cameraInterpolationEnabled,
             const bool handsRootInterpolationEnabled,
             const bool worldRootInterpolationEnabled,
             const bool handsPoseInterpolationEnabled,
             const bool worldPoseInterpolationEnabled,
             const bool ragdollPoseInterpolationEnabled,
             const bool particleInterpolationEnabled,
             const bool imageTrailTimingEnabled,
             const bool motionBlurTimingEnabled,
             const bool mouseOverlayEnabled,
             const bool mouseAxisCorrectionEnabled,
             const bool interactionCursorInterpolationEnabled,
             const bool guiMouseOverlayEnabled,
             const bool sessionActive,
             const bool traceActive,
             void* const fetchOcclusionQueries,
             void* const renderListAdd,
             const bool concurrent, const double presentDelayMs,
             std::wstring& error) noexcept {
    if (g_installed) {
        error = L"Telemetry hooks are already installed";
        return false;
    }
    const MH_STATUS initializeStatus = MH_Initialize();
    if (initializeStatus != MH_OK) {
        error = HookError(L"MH_Initialize", initializeStatus);
        return false;
    }

    g_renderThreadInstalled = false;
    g_concurrent = concurrent && render_state::ConfigureConcurrent(true, &EscalateWorld);
    g_delayControl.Configure(presentDelayMs);
    g_presentDelayMs.store(static_cast<float>(g_delayControl.DelayMs()), std::memory_order_relaxed);
    if (concurrent) {
        logger::Write(g_concurrent
                          ? L"Ticks run beside the frames in play (Phase 7)."
                          : L"Ticks beside the frames need the loop and every render-state copy; off.");
    }
    g_telemetryEnabled = telemetryEnabled;
    g_renderUnlockEnabled = renderUnlockEnabled;
    g_cameraInterpolationEnabled = cameraInterpolationEnabled;
    g_handsRootInterpolationEnabled = handsRootInterpolationEnabled;
    g_worldRootInterpolationEnabled = worldRootInterpolationEnabled;
    g_handsPoseInterpolationEnabled = handsPoseInterpolationEnabled;
    g_worldPoseInterpolationEnabled = worldPoseInterpolationEnabled;
    g_ragdollPoseInterpolationEnabled = ragdollPoseInterpolationEnabled;
    g_particleInterpolationEnabled = particleInterpolationEnabled;
    g_imageTrailTimingEnabled = imageTrailTimingEnabled;
    g_motionBlurTimingEnabled = motionBlurTimingEnabled;
    g_mouseOverlayEnabled =
        mouseOverlayEnabled && cameraInterpolationEnabled;
    g_mouseAxisCorrectionEnabled = mouseAxisCorrectionEnabled;
    if ((g_mouseOverlayEnabled || g_mouseAxisCorrectionEnabled) &&
        !melee_look::Configure()) {
        logger::Write(L"Hammer: this game's weapon code differs; the mouse "
                      L"overlay and axis correction stay off while it is held.");
    }
    g_interactionCursorInterpolationEnabled =
        interactionCursorInterpolationEnabled;
    g_guiMouseOverlayEnabled = guiMouseOverlayEnabled;
    g_sessionActive = sessionActive;
    g_traceActive = traceActive;
    g_cameraRuntime.Configure({mapping.cameraSetPosition, mapping.cameraSetPitch,
                               mapping.cameraSetYaw, mapping.cameraSetRoll});
    bool created = true;
    const bool renderThread = fetchOcclusionQueries != nullptr;
    if (renderUnlockEnabled || sessionActive || traceActive || renderThread) {
        created = CreateHook(mapping.gameRun, &GameRunDetour, g_gameRun,
                             L"cGame::Run", error);
    }
    const bool timingNeeded = telemetryEnabled || cameraInterpolationEnabled ||
                              handsRootInterpolationEnabled ||
                              worldRootInterpolationEnabled ||
                              PoseInterpolationEnabled() ||
                              particleInterpolationEnabled ||
                              g_mouseOverlayEnabled ||
                              g_interactionCursorInterpolationEnabled ||
                              g_guiMouseOverlayEnabled || sessionActive ||
                              traceActive || renderThread;
    if (created && timingNeeded) {
        created =
            CreateHook(mapping.logicTimerReset, &LogicTimerResetDetour,
                       g_logicTimerReset, L"cLogicTimer::Reset", error) &&
            CreateHook(mapping.updaterUpdate, &UpdaterUpdateDetour,
                       g_updaterUpdate, L"cUpdater::Update", error) &&
            CreateHook(mapping.sceneRender, &SceneRenderDetour, g_sceneRender,
                       L"cScene::Render", error);
    }
    if (created &&
        (telemetryEnabled || g_interactionCursorInterpolationEnabled ||
         g_guiMouseOverlayEnabled || traceActive || renderThread)) {
        created = CreateHook(mapping.updaterOnDraw, &UpdaterOnDrawDetour,
                             g_updaterOnDraw, L"cUpdater::OnDraw", error);
    }
    if (created && renderListAdd != nullptr) {
        created = CreateHook(renderListAdd, &RenderListAddDetour, g_renderListAdd,
                             L"cRenderList::Add", error) &&
                  CreateHook(mapping.renderableGetInvModelMatrix,
                             render_state::InvModelMatrixDetour(),
                             g_invModelMatrixTrampoline,
                             L"iRenderable::GetInvModelMatrix", error);
        if (created) {
            render_state::SetInvModelMatrixOriginal(g_invModelMatrixTrampoline);
        }
        if (created && render_state::LightsEnabled()) {
            for (const render_state::Hook& hook : render_state::LightHooks()) {
                created = created &&
                          CreateHook(hook.target, hook.detour, *hook.original, hook.name, error);
            }
        }
        if (created && render_state::EffectsEnabled()) {
            const render_state::Hook hook = render_state::EffectHook();
            created = CreateHook(hook.target, hook.detour, *hook.original, hook.name, error);
        }
        if (created && g_concurrent) {
            for (const render_state::Hook& hook : render_state::ConcurrentHooks()) {
                created = created &&
                          CreateHook(hook.target, hook.detour, *hook.original, hook.name, error);
            }
        }
        if (created && render_state::GuiEnabled()) {
            for (const render_state::Hook& hook : render_state::GuiHooks()) {
                created = created &&
                          CreateHook(hook.target, hook.detour, *hook.original, hook.name, error);
            }
        }
    }
    if (created && renderThread) {
        created = CreateHook(fetchOcclusionQueries, &FetchOcclusionQueriesDetour,
                             g_fetchOcclusionQueries,
                             L"cRenderer3D::FetchOcclusionQueries", error);
        if (created) {
            const query_watch::Hook hook = query_watch::FetchHook();
            created = CreateHook(hook.target, hook.detour, *hook.original,
                                 L"cOcclusionQueryOGL::FetchResults", error);
        }
        g_renderThreadInstalled = created;
    }
    if (created && telemetryEnabled) {
        created = CreateHook(mapping.updaterOnPostBufferSwap,
                             &UpdaterOnPostBufferSwapDetour,
                             g_updaterOnPostBufferSwap,
                             L"cUpdater::OnPostBufferSwap", error);
    }
    if (created && (telemetryEnabled || traceActive)) {
        created = CreateHook(mapping.sdlGlSwapBuffers, &SdlGlSwapBuffersDetour,
                             g_sdlGlSwapBuffers, L"SDL_GL_SwapBuffers", error);
    }
    if (created && (telemetryEnabled || sessionActive)) {
        created = CreateHook(mapping.sdlPollEvent, &SdlPollEventDetour,
                             g_sdlPollEvent, L"SDL_PollEvent", error);
    }
    if (created && (telemetryEnabled || g_mouseOverlayEnabled ||
                    g_guiMouseOverlayEnabled || sessionActive || raw_mouse::Installed())) {
        created = CreateHook(mapping.sdlGetRelativeMouseState,
                             &SdlGetRelativeMouseStateDetour,
                             g_sdlGetRelativeMouseState,
                             L"SDL_GetRelativeMouseState", error);
    }
    if (created &&
        (g_mouseOverlayEnabled || g_mouseAxisCorrectionEnabled ||
         g_interactionCursorInterpolationEnabled ||
         g_guiMouseOverlayEnabled || sessionActive)) {
        created =
            CreateHook(mapping.mouseSdlUpdate, &MouseSdlUpdateDetour,
                       g_mouseSdlUpdate, L"cMouseSDL::Update", error) &&
            CreateHook(mapping.buttonHandlerUpdate,
                       &ButtonHandlerUpdateDetour, g_buttonHandlerUpdate,
                       L"cButtonHandler::Update", error);
    }
    if (created && g_mouseAxisCorrectionEnabled) {
        created = CreateHook(mapping.playerAddYaw, &PlayerAddYawDetour,
                             g_playerAddYaw, L"cPlayer::AddYaw", error);
    }
    if (created && (telemetryEnabled || handsRootInterpolationEnabled ||
                    worldRootInterpolationEnabled ||
                    PoseInterpolationEnabled() ||
                    particleInterpolationEnabled || traceActive ||
                    renderListAdd != nullptr)) {
        created = CreateHook(mapping.sceneUpdateRenderList,
                             &SceneUpdateRenderListDetour,
                             g_sceneUpdateRenderList,
                             L"cScene::UpdateRenderList", error);
    }
    if (created && (telemetryEnabled || worldRootInterpolationEnabled)) {
        created = CreateHook(mapping.newtonUpdate, &NewtonUpdateDetour,
                             g_newtonUpdate, L"NewtonUpdate", error);
    }
    if (created && worldRootInterpolationEnabled) {
        created =
            CreateHook(mapping.nodeSetMatrix, &NodeSetMatrixDetour,
                       g_nodeSetMatrix, L"cNode3D::SetMatrix", error) &&
            CreateHook(mapping.nodeDestructor, &NodeDestructorDetour,
                       g_nodeDestructor, L"cNode3D::~cNode3D", error);
    }
    if (created &&
        (handsRootInterpolationEnabled || handsPoseInterpolationEnabled ||
         worldPoseInterpolationEnabled)) {
        created =
            CreateHook(mapping.playerHandsUpdate, &PlayerHandsUpdateDetour,
                       g_playerHandsUpdate, L"cPlayerHands::Update", error) &&
            CreateHook(mapping.entitySetMatrix, &EntitySetMatrixDetour,
                       g_entitySetMatrix, L"iEntity3D::SetMatrix", error);
    }
    if (created &&
        (worldRootInterpolationEnabled || handsRootInterpolationEnabled)) {
        created = CreateHook(mapping.meshGetModelMatrix,
                             &MeshGetModelMatrixDetour,
                             g_meshGetModelMatrix,
                             L"cMeshEntity::GetModelMatrix", error);
    }
    if (created && PoseInterpolationEnabled() && !render_state::SkinningEnabled()) {
        created = CreateHook(mapping.meshUpdateGraphics,
                             &MeshUpdateGraphicsDetour, g_meshUpdateGraphics,
                             L"cMeshEntity::UpdateGraphics", error);
    }
    if (created && (PoseInterpolationEnabled() || render_state::SkinningEnabled())) {
        created = CreateHook(
            render_state::SkinningEnabled() ? render_state::SubMeshUpdateGraphicsTarget()
                                            : mapping.subMeshUpdateGraphics,
            &SubMeshUpdateGraphicsDetour, g_subMeshUpdateGraphics,
            L"cSubMeshEntity::UpdateGraphics", error);
        render_state::SetSubMeshUpdateGraphics(
            reinterpret_cast<void*>(g_subMeshUpdateGraphics));
    }
    if (created && (particleInterpolationEnabled || render_state::EffectsEnabled())) {
        created = CreateHook(
            render_state::EffectsEnabled() ? render_state::EmitterUpdateGraphicsTarget()
                                           : mapping.particleEmitterUpdateGraphics,
            &ParticleUpdateGraphicsDetour, g_particleUpdateGraphics,
            L"iParticleEmitter3D::UpdateGraphics", error);
        render_state::SetEmitterUpdateGraphics(
            reinterpret_cast<void*>(g_particleUpdateGraphics));
    }
    if (created && imageTrailTimingEnabled) {
        created = CreateHook(
            mapping.rendererPostEffectsRenderImageTrail,
            &ImageTrailRenderDetour, g_imageTrailRender,
            L"cRendererPostEffects::RenderImageTrail", error);
    }
    if (created && motionBlurTimingEnabled) {
        created = CreateHook(
            mapping.rendererPostEffectsRenderMotionBlur,
            &MotionBlurRenderDetour, g_motionBlurRender,
            L"cRendererPostEffects::RenderMotionBlur", error);
    }
    if (!created) {
        RollBack();
        return false;
    }
    if (worldRootInterpolationEnabled) {
        g_worldRuntime.Configure(reinterpret_cast<void*>(g_nodeSetMatrix));
    }
    if (handsRootInterpolationEnabled) {
        g_handsRuntime.Configure(reinterpret_cast<void*>(g_entitySetMatrix),
                                 mapping.meshGetModelMatrix);
    }
    if (worldPoseInterpolationEnabled) {
        g_entityRootRuntime.Configure(
            reinterpret_cast<void*>(g_entitySetMatrix),
            mapping.meshGetModelMatrix);
    }
    if (worldRootInterpolationEnabled || handsRootInterpolationEnabled) {
        g_meshCache.Configure(
            reinterpret_cast<void*>(g_meshGetModelMatrix),
            mapping.meshGetModelMatrix,
            mapping.renderableGetInvModelMatrix);
    }
    if (PoseInterpolationEnabled()) {
        g_poseRuntime.Configure(
            {reinterpret_cast<void*>(g_subMeshUpdateGraphics),
             mapping.meshUpdateGraphics,
             mapping.subMeshUpdateGraphics},
            {handsPoseInterpolationEnabled, worldPoseInterpolationEnabled,
             ragdollPoseInterpolationEnabled});
    }
    if (particleInterpolationEnabled) {
        g_particleRuntime.Configure(
            {reinterpret_cast<void*>(g_particleUpdateGraphics),
             mapping.particleEmitterUpdateGraphics});
    }

    g_reportIntervalMs = static_cast<DWORD>(reportIntervalSeconds) * 1000U;
    LARGE_INTEGER frequency{};
    if (QueryPerformanceFrequency(&frequency)) {
        g_qpcFrequency = frequency.QuadPart;
    }
    g_sdlGetTicks = reinterpret_cast<SdlGetTicksFn>(mapping.sdlGetTicks);
    g_sdlPumpEvents = reinterpret_cast<SdlPumpEventsFn>(mapping.sdlPumpEvents);
    g_lastReportMs.store(GetTickCount64(), std::memory_order_relaxed);
    const MH_STATUS enableStatus = MH_QueueEnableHook(MH_ALL_HOOKS);
    if (enableStatus != MH_OK) {
        error = HookError(L"MH_QueueEnableHook", enableStatus);
        RollBack();
        return false;
    }
    const MH_STATUS applyStatus = MH_ApplyQueued();
    if (applyStatus != MH_OK) {
        error = HookError(L"MH_ApplyQueued", applyStatus);
        RollBack();
        return false;
    }
    g_installed = true;
    return true;
}

void Shutdown() noexcept {
    if (g_installed) {
        RollBack();
    }
}

} // namespace pofps::telemetry
