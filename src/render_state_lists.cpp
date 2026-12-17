// Two render lists (render-thread plan, Phase 4).
//
// The main thread builds the next list into the back list with the plugin's
// copy of cRenderer3D::UpdateRenderList (the engine's calls, read out of its
// verified code), which never touches the renderer's mpRenderList; publishing
// swaps the back list in for frames. The second list is made the way
// cGraphics makes the first (operator new 0x2F0, cRenderList's constructor).

#include "render_state.h"
#include "render_state_internal.h"

#include "guarded_memory.h"
#include "logger.h"

#include <Windows.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace pofps::render_state {
namespace {

constexpr std::uintptr_t kImageBase = 0x00400000;

// cRenderer3D::UpdateRenderList (RVA 0xF6D20), whole body.
constexpr std::uintptr_t kUpdateRenderListRva = 0xF6D20;
constexpr std::array<std::uint8_t, 188> kUpdateRenderList = {
    0x83, 0xEC, 0x0C, 0x56, 0x8B, 0xF1, 0x8B, 0x8E, 0x48, 0x03, 0x00, 0x00,
    0x57, 0xE8, 0x2E, 0xB4, 0x00, 0x00, 0x8B, 0x86, 0x48, 0x03, 0x00, 0x00,
    0x8B, 0x4C, 0x24, 0x20, 0x8B, 0x7C, 0x24, 0x1C, 0x89, 0x88, 0xDC, 0x02,
    0x00, 0x00, 0x8B, 0x96, 0x48, 0x03, 0x00, 0x00, 0x8B, 0xCF, 0x89, 0xBA,
    0xE8, 0x02, 0x00, 0x00, 0xE8, 0xA7, 0xD8, 0xFE, 0xFF, 0x89, 0x46, 0x58,
    0x8A, 0x46, 0x60, 0x84, 0xC0, 0x74, 0x4B, 0x8A, 0x46, 0x61, 0x84, 0xC0,
    0x74, 0x44, 0xD9, 0x46, 0x68, 0x53, 0xDC, 0xC0, 0x8D, 0x44, 0x24, 0x0C,
    0xD9, 0x47, 0x14, 0x8D, 0x9E, 0x04, 0x01, 0x00, 0x00, 0xD8, 0x4F, 0x10,
    0x50, 0x8B, 0xCB, 0xD8, 0x0D, 0x14, 0xDE, 0x63, 0x00, 0xD9, 0xFF, 0xD9,
    0xC9, 0xD9, 0xC9, 0xDE, 0xF9, 0xD9, 0x54, 0x24, 0x10, 0xD9, 0x54, 0x24,
    0x14, 0xD9, 0x5C, 0x24, 0x18, 0xE8, 0x6E, 0xDE, 0xFB, 0xFF, 0x83, 0xC7,
    0x04, 0x57, 0x8B, 0xCB, 0xE8, 0x23, 0xDE, 0xFB, 0xFF, 0x5B, 0x8B, 0x4C,
    0x24, 0x18, 0xE8, 0xD9, 0xA7, 0xFA, 0xFF, 0x8B, 0x8E, 0x48, 0x03, 0x00,
    0x00, 0x8B, 0x10, 0x51, 0x8B, 0x4E, 0x58, 0x51, 0x8B, 0xC8, 0xFF, 0x52,
    0x08, 0x8B, 0x8E, 0x48, 0x03, 0x00, 0x00, 0xE8, 0xDC, 0xC6, 0x00, 0x00,
    0x5F, 0x5E, 0x83, 0xC4, 0x0C, 0xC2, 0x0C, 0x00,
};

// cGraphics' initialization where it makes the render list (RVA 0xBD5D7):
// push 0x2F0; call operator new; ...; push esi; mov ecx,eax; call cRenderList.
constexpr std::uintptr_t kMakeListRva = 0xBD5D7;
constexpr std::array<std::uint8_t, 55> kMakeList = {
    0x68, 0xF0, 0x02, 0x00, 0x00, 0x89, 0xAC, 0x24, 0x8C, 0x00, 0x00, 0x00,
    0x89, 0x46, 0x14, 0xE8, 0x7D, 0x62, 0x10, 0x00, 0x83, 0xC4, 0x04, 0x89,
    0x44, 0x24, 0x0C, 0x85, 0xC0, 0xC7, 0x84, 0x24, 0x88, 0x00, 0x00, 0x00,
    0x07, 0x00, 0x00, 0x00, 0x74, 0x0A, 0x56, 0x8B, 0xC8, 0xE8, 0x87, 0x55,
    0x04, 0x00, 0xEB, 0x02, 0x33, 0xC0, 0x6A,
};
constexpr std::size_t kListSize = 0x2F0;

// Offsets (see the plan's Phase 4 notes).
constexpr std::ptrdiff_t kSceneGraphics = 0x20;
constexpr std::ptrdiff_t kSceneDrawScene = 0x40;
constexpr std::ptrdiff_t kSceneWorld = 0x50;
constexpr std::ptrdiff_t kSceneCamera = 0x64;
constexpr std::ptrdiff_t kGraphicsRenderer = 0x18;
constexpr std::ptrdiff_t kGraphicsPostEffects = 0x1C;
constexpr std::ptrdiff_t kRendererRenderList = 0x348;
constexpr std::ptrdiff_t kRendererFogActive = 0x60;
constexpr std::ptrdiff_t kRendererFogCulling = 0x61;
constexpr std::ptrdiff_t kRendererFogEnd = 0x68;
constexpr std::ptrdiff_t kRendererFogBv = 0x104;
constexpr std::ptrdiff_t kPostEffectsRenderList = 0x14;
constexpr std::ptrdiff_t kListRenderCount = 0x2D4;
constexpr std::ptrdiff_t kListFrameTime = 0x2DC;
constexpr std::ptrdiff_t kListCamera = 0x2E8;
constexpr std::ptrdiff_t kCameraPosition = 0x04;
constexpr std::ptrdiff_t kCameraFov = 0x10;
constexpr std::ptrdiff_t kCameraAspect = 0x14;

using ThisFn = void(__fastcall*)(void* self, void*);
using GetFrustumFn = void*(__fastcall*)(void* camera, void*);
using SetVectorFn = void(__fastcall*)(void* bv, void*, const float* vector);
using GetContainerFn = void*(__fastcall*)(void* world, void*);
using GetVisibleFn = void(__fastcall*)(void* container, void*, void* frustum, void* list);
using NewFn = void*(__cdecl*)(std::size_t size);
using ListCtorFn = void*(__fastcall*)(void* list, void*, void* graphics);
using GetTypeFn = int(__fastcall*)(void* camera, void*);

struct Calls {
    ThisFn clear = nullptr;
    GetFrustumFn getFrustum = nullptr;
    SetVectorFn setSize = nullptr;
    SetVectorFn setPosition = nullptr;
    GetContainerFn getContainer = nullptr;
    ThisFn compile = nullptr;
    NewFn gameNew = nullptr;
    ListCtorFn listCtor = nullptr;
};

bool g_listsEnabled = false;
Calls g_calls{};
void* g_listA = nullptr;  // the game's own list
void* g_listB = nullptr;  // the plugin's
std::uint64_t g_builds = 0;
// The list built last, until it is published.
struct Pending {
    void* renderer = nullptr;
    void* postEffects = nullptr;
    void* list = nullptr;
};
Pending g_pending{};
bool g_published = false;

void* Target(const std::uint8_t* code, const std::size_t offset) {
    std::int32_t rel = 0;
    std::memcpy(&rel, code + offset + 1, sizeof(rel));
    return const_cast<std::uint8_t*>(code + offset + 5 + rel);
}

template <std::size_t N>
bool Matches(const std::uintptr_t rva, const std::array<std::uint8_t, N>& expected) {
    std::array<std::uint8_t, N> live{};
    return memory::TryCopy(live.data(), reinterpret_cast<const void*>(kImageBase + rva), N) &&
           live == expected;
}

template <typename T>
T& At(void* base, const std::ptrdiff_t offset) {
    return *reinterpret_cast<T*>(static_cast<std::uint8_t*>(base) + offset);
}

} // namespace

bool ConfigureLists(const bool enabled) noexcept {
    g_listsEnabled = false;
    if (!enabled) {
        return false;
    }
    if (reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr)) != kImageBase ||
        !Matches(kUpdateRenderListRva, kUpdateRenderList) || !Matches(kMakeListRva, kMakeList)) {
        logger::Write(L"Render state: cRenderer3D::UpdateRenderList or the render list's "
                      L"construction differ from this build's; two lists off.");
        return false;
    }
    const auto* update = reinterpret_cast<const std::uint8_t*>(kImageBase + kUpdateRenderListRva);
    const auto* make = reinterpret_cast<const std::uint8_t*>(kImageBase + kMakeListRva);
    g_calls.clear = reinterpret_cast<ThisFn>(Target(update, 0x0D));
    g_calls.getFrustum = reinterpret_cast<GetFrustumFn>(Target(update, 0x34));
    g_calls.setSize = reinterpret_cast<SetVectorFn>(Target(update, 0x7D));
    g_calls.setPosition = reinterpret_cast<SetVectorFn>(Target(update, 0x88));
    g_calls.getContainer = reinterpret_cast<GetContainerFn>(Target(update, 0x92));
    g_calls.compile = reinterpret_cast<ThisFn>(Target(update, 0xAF));
    g_calls.gameNew = reinterpret_cast<NewFn>(Target(make, 0x0F));
    g_calls.listCtor = reinterpret_cast<ListCtorFn>(Target(make, 0x2D));
    g_listsEnabled = true;
    return true;
}

bool ListsEnabled() noexcept { return g_listsEnabled; }

bool UpdateRenderList(void* scene, const float frameTime) noexcept {
    if (!g_listsEnabled || scene == nullptr) {
        return false;
    }
    std::uint8_t drawScene = 0;
    void* camera = nullptr;
    void* world = nullptr;
    void* graphics = nullptr;
    void* renderer = nullptr;
    void* postEffects = nullptr;
    void* front = nullptr;
    void** cameraVtable = nullptr;
    if (!memory::TryReadAt(scene, kSceneDrawScene, drawScene) ||
        !memory::TryReadAt(scene, kSceneCamera, camera) ||
        !memory::TryReadAt(scene, kSceneWorld, world) ||
        !memory::TryReadAt(scene, kSceneGraphics, graphics) || graphics == nullptr ||
        !memory::TryReadAt(graphics, kGraphicsRenderer, renderer) || renderer == nullptr ||
        !memory::TryReadAt(graphics, kGraphicsPostEffects, postEffects) ||
        !memory::TryReadAt(renderer, kRendererRenderList, front) || front == nullptr) {
        return false;
    }
    if (drawScene == 0 || camera == nullptr || world == nullptr ||
        !memory::TryReadAt(camera, 0, cameraVtable) || cameraVtable == nullptr ||
        reinterpret_cast<GetTypeFn>(cameraVtable[3])(camera, nullptr) != 1) {
        return false;  // nothing to build (the original does nothing either)
    }
    if (g_listA == nullptr) {
        // First build: the game's list is the front one; make the second.
        void* list = g_calls.gameNew(kListSize);
        if (list == nullptr) {
            g_listsEnabled = false;
            return false;
        }
        g_calls.listCtor(list, nullptr, graphics);
        void* postList = nullptr;
        if (!memory::TryReadAt(postEffects, kPostEffectsRenderList, postList) || postList != front) {
            logger::Write(L"Render state: the post effects do not use the renderer's list; two lists off.");
            g_listsEnabled = false;
            return false;
        }
        g_listA = front;
        g_listB = list;
        logger::Write(L"Render state: a second render list was made; lists are built in the back one.");
    }
    void* back = front == g_listA ? g_listB : g_listA;
    // Render counts stay monotonic across the two lists: Clear moves the
    // count to the last count and increments it.
    At<std::int32_t>(back, kListRenderCount) = At<std::int32_t>(front, kListRenderCount);

    // cRenderer3D::UpdateRenderList with the back list. The renderer's
    // frustum in its render settings (+0x58) is left to the frame (shadows
    // read it); the fog volume (+0x104) only the list update reads.
    g_calls.clear(back, nullptr);
    At<float>(back, kListFrameTime) = frameTime;
    At<void*>(back, kListCamera) = camera;
    void* frustum = g_calls.getFrustum(camera, nullptr);
    if (At<std::uint8_t>(renderer, kRendererFogActive) != 0 &&
        At<std::uint8_t>(renderer, kRendererFogCulling) != 0) {
        const float fogEnd = At<float>(renderer, kRendererFogEnd);
        const float fov = At<float>(camera, kCameraFov);
        const float aspect = At<float>(camera, kCameraAspect);
        // As the original's x87 code: (end + end) / cos(aspect * fov * 0.5).
        const float corner = static_cast<float>(
            (static_cast<double>(fogEnd) * 2.0) /
            std::cos(static_cast<double>(aspect) * static_cast<double>(fov) * 0.5));
        const float size[3] = {corner, corner, corner};
        void* fogBv = static_cast<std::uint8_t*>(renderer) + kRendererFogBv;
        g_calls.setSize(fogBv, nullptr, size);
        g_calls.setPosition(fogBv, nullptr,
                            reinterpret_cast<const float*>(static_cast<std::uint8_t*>(camera) +
                                                           kCameraPosition));
    }
    void* container = g_calls.getContainer(world, nullptr);
    if (container != nullptr) {
        auto** vtable = *static_cast<void***>(container);
        reinterpret_cast<GetVisibleFn>(vtable[2])(container, nullptr, frustum, back);
    }
    g_calls.compile(back, nullptr);
    detail::BuildLights(back);
    detail::BuildEffects(back);
    detail::BuildGlow();
    detail::BuildBounds();
    g_pending = {renderer, postEffects, back};
    ++g_builds;
    return true;
}

namespace detail {

bool ListPublished() noexcept { return g_published; }

void PublishLists() noexcept {
    g_published = g_pending.list != nullptr;
    if (!g_published) {
        return;
    }
    // The frames' renderer and post effects draw the new list.
    At<void*>(g_pending.renderer, kRendererRenderList) = g_pending.list;
    At<void*>(g_pending.postEffects, kPostEffectsRenderList) = g_pending.list;
    g_pending = {};
}

} // namespace detail

void SetFrameFrustum(void* scene, void* camera) noexcept {
    // Shadows read the renderer's frustum (render settings +0x58): the frame
    // camera's, not the list update's.
    void* graphics = nullptr;
    void* renderer = nullptr;
    if (!g_listsEnabled || camera == nullptr || !memory::TryReadAt(scene, kSceneGraphics, graphics) ||
        !memory::TryReadAt(graphics, kGraphicsRenderer, renderer) || renderer == nullptr) {
        return;
    }
    At<void*>(renderer, 0x58) = g_calls.getFrustum(camera, nullptr);
}

} // namespace pofps::render_state
