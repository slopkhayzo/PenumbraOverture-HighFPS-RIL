// The camera proxy and the frame's scene render (render-thread plan, Phase 4).

#include "render_state.h"
#include "render_state_internal.h"

#include "guarded_memory.h"
#include "logger.h"

#include <Windows.h>

#include <array>
#include <cstdint>
#include <cstring>

namespace pofps::render_state {
namespace {

// cCamera3D (Camera3D.h order, offsets checked by the camera runtime): plain
// fields from +0x04 (position) to the embedded cNode3D at +0x184; the update
// flags mbInfFarPlane, mbViewUpdated, mbProjectionUpdated, mbMoveUpdated at
// +0x8D0..+0x8D3 (cCamera3D::SetRoll writes +0x8D1 and +0x8D3).
constexpr std::size_t kCameraSize = 0x8D4;
constexpr std::size_t kCameraPlainBegin = 0x04;
// Up to the previous view (+0x104) and projection (+0x144): motion blur keeps
// those in the camera it drew with, which is the proxy. They are the frames'
// own and must survive the next copy.
constexpr std::size_t kCameraPlainEnd = 0x104;
constexpr std::size_t kCameraFlagsBegin = 0x8D0;

// cScene: +0x20 cGraphics, +0x40 mbDrawScene, +0x50 cWorld3D, +0x64 active
// camera (GetType at vtable +0xC: 0 = 2D). cGraphics +0x18 cRenderer3D, +0x1C
// cRendererPostEffects. cRenderer3D +0x348 mpRenderList; cRenderList +0x2E8
// mpCamera (post effects take the camera from the list).
constexpr std::ptrdiff_t kSceneGraphics = 0x20;
constexpr std::ptrdiff_t kSceneDrawScene = 0x40;
constexpr std::ptrdiff_t kSceneWorld = 0x50;
constexpr std::ptrdiff_t kSceneCamera = 0x64;
constexpr std::ptrdiff_t kGraphicsRenderer = 0x18;
constexpr std::ptrdiff_t kGraphicsPostEffects = 0x1C;
constexpr std::ptrdiff_t kRendererRenderList = 0x348;
constexpr std::ptrdiff_t kRenderListCamera = 0x2E8;

// cScene::Render from +0x10 to its end (+0xA3): everything after the
// prologue another hook may have replaced. The calls are read out of it.
constexpr std::array<std::uint8_t, 147> kSceneRenderBody = {
    0x74, 0x6B, 0x8B, 0xC8, 0x8B, 0x01, 0xFF, 0x50, 0x0C, 0x85, 0xC0, 0x75,
    0x2C, 0x8B, 0x4E, 0x54, 0x85, 0xC9, 0x8B, 0x7E, 0x64, 0x74, 0x06, 0x57,
    0xE8, 0x23, 0x5E, 0x05, 0x00, 0x8B, 0x4E, 0x54, 0x51, 0xE8, 0x5A, 0x1B,
    0x0B, 0x00, 0x8B, 0x4E, 0x20, 0x50, 0x57, 0xE8, 0xB0, 0x9D, 0x06, 0x00,
    0x8B, 0xC8, 0xE8, 0xF9, 0xF1, 0x04, 0x00, 0xEB, 0x1C, 0x8B, 0x46, 0x50,
    0x85, 0xC0, 0x74, 0x15, 0x8B, 0x4C, 0x24, 0x10, 0x8B, 0x56, 0x64, 0x51,
    0x52, 0x50, 0x8B, 0x46, 0x20, 0x8B, 0x48, 0x18, 0xE8, 0x7B, 0x14, 0x03,
    0x00, 0x8B, 0x7C, 0x24, 0x0C, 0x8B, 0xCF, 0xE8, 0x10, 0x85, 0xFF, 0xFF,
    0x8B, 0x4E, 0x20, 0x8B, 0x49, 0x1C, 0xE8, 0x95, 0x4A, 0x03, 0x00, 0xEB,
    0x0B, 0x8B, 0x7C, 0x24, 0x0C, 0x8B, 0xCF, 0xE8, 0xF8, 0x84, 0xFF, 0xFF,
    0x8B, 0x4E, 0x20, 0xE8, 0xF0, 0x46, 0xFF, 0xFF, 0x8B, 0xC8, 0xE8, 0xD9,
    0x59, 0x00, 0x00, 0x8B, 0xCF, 0xE8, 0x32, 0x85, 0xFF, 0xFF, 0x5F, 0x5E,
    0xC2, 0x08, 0x00,
};

using RenderWorldFn = void(__fastcall*)(void* renderer, void*, void* world, void* camera,
                                        float frameTime);
using UpdaterCallFn = void(__fastcall*)(void* updater, void*);
using NoArgFn = void(__fastcall*)(void* self, void*);
using GetDrawerFn = void*(__fastcall*)(void* graphics, void*);
using GetTypeFn = int(__fastcall*)(void* camera, void*);

struct SceneCalls {
    RenderWorldFn renderWorld = nullptr;           // cRenderer3D::RenderWorld
    UpdaterCallFn onPostSceneDraw = nullptr;       // cUpdater::OnPostSceneDraw
    NoArgFn postEffectsRender = nullptr;           // cRendererPostEffects::Render
    GetDrawerFn getDrawer = nullptr;               // cGraphics::GetDrawer
    NoArgFn drawAll = nullptr;                     // cGraphicsDrawer::DrawAll
    UpdaterCallFn onPostGuiDraw = nullptr;         // cUpdater::OnPostGUIDraw
};

bool g_cameraEnabled = false;
SceneCalls g_calls{};
std::uint8_t* g_proxy = nullptr;
void* g_proxySource = nullptr;
std::array<std::uint8_t, kCameraSize> g_snapshot{};
void* g_snapshotSource = nullptr;  // null: the proxy follows the live camera

void* CallTarget(const std::uint8_t* function, const std::size_t offset) {
    std::int32_t rel = 0;
    std::memcpy(&rel, function + offset + 1, sizeof(rel));
    return const_cast<std::uint8_t*>(function + offset + 5 + rel);
}

} // namespace

bool ConfigureCamera(const bool enabled, void* sceneRender) noexcept {
    g_cameraEnabled = false;
    if (!enabled || sceneRender == nullptr) {
        return false;
    }
    const auto* code = static_cast<const std::uint8_t*>(sceneRender);
    std::array<std::uint8_t, kSceneRenderBody.size()> live{};
    if (!memory::TryCopy(live.data(), code + 0x10, live.size()) || live != kSceneRenderBody) {
        logger::Write(L"Render state: cScene::Render differs from this build's; camera proxy off.");
        return false;
    }
    g_calls.renderWorld = reinterpret_cast<RenderWorldFn>(CallTarget(code, 0x60));
    g_calls.onPostSceneDraw = reinterpret_cast<UpdaterCallFn>(CallTarget(code, 0x6B));
    g_calls.postEffectsRender = reinterpret_cast<NoArgFn>(CallTarget(code, 0x76));
    g_calls.getDrawer = reinterpret_cast<GetDrawerFn>(CallTarget(code, 0x8B));
    g_calls.drawAll = reinterpret_cast<NoArgFn>(CallTarget(code, 0x92));
    g_calls.onPostGuiDraw = reinterpret_cast<UpdaterCallFn>(CallTarget(code, 0x99));
    g_proxy = static_cast<std::uint8_t*>(
        VirtualAlloc(nullptr, kCameraSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    g_cameraEnabled = g_proxy != nullptr;
    return g_cameraEnabled;
}

bool CameraProxyEnabled() noexcept { return g_cameraEnabled; }

void* RefreshCameraProxy(void* liveCamera) noexcept {
    if (!g_cameraEnabled || liveCamera == nullptr) {
        return nullptr;
    }
    const auto* live = liveCamera == g_snapshotSource ? g_snapshot.data()
                                                      : static_cast<const std::uint8_t*>(liveCamera);
    if (liveCamera != g_proxySource) {
        // A new camera: the whole object once (vtable, node, frustum). The
        // proxy never calls anything that uses its node, which shares the
        // live camera's lists; the frustum update writes only plain fields.
        if (!memory::TryCopy(g_proxy, live, kCameraSize)) {
            g_proxySource = nullptr;
            return nullptr;
        }
        g_proxySource = liveCamera;
        return g_proxy;
    }
    if (!memory::TryCopy(g_proxy + kCameraPlainBegin, live + kCameraPlainBegin,
                         kCameraPlainEnd - kCameraPlainBegin) ||
        !memory::TryCopy(g_proxy + kCameraFlagsBegin, live + kCameraFlagsBegin,
                         kCameraSize - kCameraFlagsBegin)) {
        return nullptr;
    }
    return g_proxy;
}

void PublishCamera(void* liveCamera) noexcept {
    g_snapshotSource = liveCamera != nullptr &&
                               memory::TryCopy(g_snapshot.data(), liveCamera, g_snapshot.size())
                           ? liveCamera
                           : nullptr;
}

bool RenderScene(void* scene, void* updater, const float frameTime, void* proxy) noexcept {
    if (!g_cameraEnabled || proxy == nullptr || scene == nullptr) {
        return false;
    }
    std::uint8_t drawScene = 0;
    void* camera = nullptr;
    void* world = nullptr;
    void* graphics = nullptr;
    void* renderer = nullptr;
    void* postEffects = nullptr;
    void* list = nullptr;
    void** cameraVtable = nullptr;
    if (!memory::TryReadAt(scene, kSceneDrawScene, drawScene) || drawScene == 0 ||
        !memory::TryReadAt(scene, kSceneCamera, camera) || camera == nullptr ||
        !memory::TryReadAt(camera, 0, cameraVtable) || cameraVtable == nullptr ||
        !memory::TryReadAt(scene, kSceneWorld, world) ||
        !memory::TryReadAt(scene, kSceneGraphics, graphics) || graphics == nullptr ||
        !memory::TryReadAt(graphics, kGraphicsRenderer, renderer) || renderer == nullptr ||
        !memory::TryReadAt(graphics, kGraphicsPostEffects, postEffects) ||
        !memory::TryReadAt(renderer, kRendererRenderList, list) || list == nullptr) {
        return false;
    }
    const auto getType = reinterpret_cast<GetTypeFn>(cameraVtable[3]);
    if (getType(camera, nullptr) == 0) {
        return false;  // a 2D scene
    }
    auto* listCamera = reinterpret_cast<void**>(static_cast<std::uint8_t*>(list) + kRenderListCamera);
    void* const savedListCamera = *listCamera;
    *listCamera = proxy;
    SetFrameFrustum(scene, proxy);
    if (world != nullptr) {
        g_calls.renderWorld(renderer, nullptr, world, proxy, frameTime);
    }
    // Game code in OnPostSceneDraw takes the camera from the scene (the item
    // highlight, the player's matrix setup): it sees the proxy for that call.
    // In play the same is drawn from published data (Phase 5).
    const bool play = detail::GuiPublished();
    void* lowLevel = nullptr;
    if (play && memory::TryReadAt(graphics, 0, lowLevel) && lowLevel != nullptr) {
        detail::DrawPostScene(lowLevel, proxy);
    } else {
        auto* sceneCamera =
            reinterpret_cast<void**>(static_cast<std::uint8_t*>(scene) + kSceneCamera);
        *sceneCamera = proxy;
        g_calls.onPostSceneDraw(updater, nullptr);
        *sceneCamera = camera;
    }
    if (postEffects != nullptr) {
        g_calls.postEffectsRender(postEffects, nullptr);
    }
    if (play) {
        detail::DrawGui();  // OnPostGUIDraw does nothing in this game (no cGui sets)
    } else {
        if (void* drawer = g_calls.getDrawer(graphics, nullptr)) {
            g_calls.drawAll(drawer, nullptr);
        }
        g_calls.onPostGuiDraw(updater, nullptr);
    }
    *listCamera = savedListCamera;
    return true;
}

} // namespace pofps::render_state
