// Light proxies (render-thread plan, Phase 4).
//
// A frame reaches a light in two places: cRenderer3D::RenderLight calls
// iLight3D::BeginDraw on each light of the list (clip rectangle, stencil
// shadows of its caster sets), and the light pass's vertex-program state
// (iRenderState::SetVtxProgMode) hands its light to the render settings, from
// where position, colour, radius and the spot light's view projection are
// read. Both are sent to a copy of the light made with the list: its plain
// fields (world matrix and bounding volume evaluated first, on the main
// thread), and its shadow caster sets rebuilt as flat arrays of tree nodes.
// What the copy's getters still compute lazily (a spot light's matrices),
// they compute in the copy. Frames move the copy between the last two ticks'
// world matrices.

#include "render_state.h"
#include "render_state_internal.h"

#include "guarded_memory.h"
#include "logger.h"
#include "matrix_arena.h"

#include <Windows.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <sstream>
#include <vector>

namespace pofps::render_state {
namespace {

using namespace detail;

constexpr std::uintptr_t kImageBase = 0x00400000;

// Functions and code this relies on, checked byte for byte.
constexpr std::uintptr_t kBeginDraw = 0x50DE80;
constexpr std::array<std::uint8_t, 16> kBeginDrawCode = {
    0x6A, 0xFF, 0x68, 0xA2, 0x45, 0x61, 0x00, 0x64, 0xA1, 0x00, 0x00, 0x00, 0x00, 0x50, 0x64, 0x89};
constexpr std::uintptr_t kSetVtxProgMode = 0x536BA0;
constexpr std::array<std::uint8_t, 16> kSetVtxProgModeCode = {
    0x64, 0xA1, 0x00, 0x00, 0x00, 0x00, 0x6A, 0xFF, 0x68, 0x7B, 0x7C, 0x61, 0x00, 0x50, 0x64, 0x89};
// push <size>; call operator new, in cWorld3D::CreateLightPoint / Spot.
constexpr std::uintptr_t kPointSize = 0x4A34AE;
constexpr std::array<std::uint8_t, 5> kPointSizeCode = {0x68, 0xB4, 0x05, 0x00, 0x00};
constexpr std::uintptr_t kSpotSize = 0x4A359E;
constexpr std::array<std::uint8_t, 5> kSpotSizeCode = {0x68, 0x98, 0x06, 0x00, 0x00};
// BeginDraw's loops: mov ecx,[ebp+0x59C] (dynamic casters' head) and
// mov ecx,[ebp+0x590] (static casters' head).
constexpr std::uintptr_t kDynamicLoop = 0x50E09B;
constexpr std::array<std::uint8_t, 6> kDynamicLoopCode = {0x8B, 0x8D, 0x9C, 0x05, 0x00, 0x00};
constexpr std::uintptr_t kStaticLoop = 0x50E0D2;
constexpr std::array<std::uint8_t, 6> kStaticLoopCode = {0x8B, 0x8D, 0x90, 0x05, 0x00, 0x00};
// iEntity3D::GetWorldMatrix's lazy update and its update count.
constexpr std::uintptr_t kUpdateWorldTransform = 0x4A6650;
constexpr std::array<std::uint8_t, 12> kUpdateWorldTransformCode = {
    0x83, 0xEC, 0x40, 0x57, 0x8B, 0xF9, 0x8A, 0x87, 0xE6, 0x02, 0x00, 0x00};
// cBoundingVolume::GetShadowVolume works in a file-level array of faces that
// both threads may use: a lock.
constexpr std::uintptr_t kGetShadowVolume = 0x4B5C40;
constexpr std::array<std::uint8_t, 22> kGetShadowVolumeCode = {
    0x81, 0xEC, 0x50, 0x01, 0x00, 0x00, 0x53, 0x55, 0x56, 0x8B, 0xB4,
    0x24, 0x60, 0x01, 0x00, 0x00, 0x57, 0x8B, 0xF9, 0x57, 0x56, 0xE8};
constexpr std::uintptr_t kGetUpdateCount = 0x4A6630;
constexpr std::array<std::uint8_t, 7> kGetUpdateCountCode = {
    0x8B, 0x81, 0xEC, 0x02, 0x00, 0x00, 0xC3};
// iRenderable vtables (at light +0x12C) of the two light classes.
constexpr std::uintptr_t kPointVtable = 0x64D510;
constexpr std::uintptr_t kSpotVtable = 0x64C5A0;

constexpr std::size_t kPointBytes = 0x5B4;
constexpr std::size_t kSpotBytes = 0x698;
constexpr std::ptrdiff_t kCastShadows = 0x34;
constexpr std::ptrdiff_t kEntity = 0x12C;         // iEntity3D in a light
constexpr std::ptrdiff_t kWorldMatrix = kEntity + 0x74;
constexpr std::ptrdiff_t kBounds = kEntity + 0xB4;
constexpr std::ptrdiff_t kWorldUpdateCount = kEntity + 0x2EC;
constexpr std::ptrdiff_t kStaticHead = 0x590;
constexpr std::ptrdiff_t kDynamicHead = 0x59C;
// cBoundingVolume (its lazy size update run): world maximum and minimum.
constexpr std::ptrdiff_t kBvWorldMax = 0x80;
constexpr std::ptrdiff_t kBvWorldMin = 0x8C;
constexpr std::ptrdiff_t kListLightsHead = 0x04;
constexpr std::ptrdiff_t kStateLight = 0x2C;      // iRenderState

struct Proxy {
    void* live = nullptr;
    bool moves = false;
    transform::Matrix older{};
    transform::Matrix newer{};
    std::array<float, 3> worldMax{};  // of this tick alone
    std::array<float, 3> worldMin{};
    alignas(16) std::array<std::uint8_t, kSpotBytes> bytes{};
};

struct LightSet {
    std::vector<std::unique_ptr<Proxy>> proxies;  // never shrinks; addresses stay
    std::size_t count = 0;
    std::vector<SetNode> nodes;
    std::uint64_t serial = 0;
    std::uint64_t olderSerial = 0;
};

using ThisFn = void(__fastcall*)(void* self, void*);
using BeginDrawFn = bool(__fastcall*)(void* light, void*, void* settings, void* lowLevel);
using SetVtxProgModeFn = void(__fastcall*)(void* state, void*, void* settings);

using GetShadowVolumeFn = void*(__fastcall*)(void* bounds, void*, const float* lightPosition,
                                             float range, bool force);

bool g_lights = false;
GetShadowVolumeFn g_getShadowVolume = nullptr;
SRWLOCK g_facesLock = SRWLOCK_INIT;
std::array<LightSet, 2> g_sets{};
int g_front = -1;
int g_back = -1;
BeginDrawFn g_beginDraw = nullptr;
SetVtxProgModeFn g_setVtxProgMode = nullptr;

struct Counters {
    std::uint64_t lists = 0;
    std::uint64_t lights = 0;
    std::uint64_t casters = 0;
    std::uint64_t draws = 0;
    std::uint64_t drawMisses = 0;
    std::uint64_t stateMisses = 0;
    std::uint64_t unknown = 0;
    std::uint64_t moved = 0;
    std::uint64_t mismatchFrames = 0;
    std::int64_t buildTicks = 0;
};
Counters g_counters{};

template <std::size_t N>
bool Matches(const std::uintptr_t address, const std::array<std::uint8_t, N>& expected) {
    std::array<std::uint8_t, N> live{};
    return memory::TryCopy(live.data(), reinterpret_cast<const void*>(address), N) &&
           live == expected;
}

// Rebuilds a caster set as a chain (each node the right child of the one
// before) that the game's iterator walks in the same order. Returns the new
// head. Space for size + 1 nodes was reserved.
SetNode* CopySet(SetNode* const liveHead, std::vector<SetNode>& nodes, const bool capture) {
    const std::size_t headIndex = nodes.size();
    nodes.push_back({});
    SetNode* const head = &nodes[headIndex];
    head->color = 1;
    head->isNil = 1;
    SetNode* last = head;
    for (SetNode* node = liveHead->left; node != liveHead; node = Next(node)) {
        if (nodes.size() == nodes.capacity()) {
            break;  // cannot happen: the capacity was counted
        }
        nodes.push_back({head, last, head, node->value, 1, 0, {}});
        SetNode* const copy = &nodes.back();
        if (last != head) {
            last->right = copy;
        }
        last = copy;
        if (capture) {
            detail::CaptureCaster(node->value);
        }
    }
    const bool empty = last == head;
    head->left = empty ? head : &nodes[headIndex + 1];
    head->parent = head->left;
    head->right = last;
    return head;
}

std::size_t SetSize(void* light, const std::ptrdiff_t head) {
    return At<std::uint32_t>(light, head + 4);
}

Proxy* FindIn(const int set, const void* live) noexcept {
    if (set < 0) {
        return nullptr;
    }
    LightSet& lights = g_sets[static_cast<std::size_t>(set)];
    for (std::size_t i = 0; i < lights.count; ++i) {
        if (lights.proxies[i]->live == live) {
            return lights.proxies[i].get();
        }
    }
    return nullptr;
}

bool IsFrontProxy(const void* light) noexcept {
    if (g_front < 0) {
        return false;
    }
    const LightSet& lights = g_sets[static_cast<std::size_t>(g_front)];
    for (std::size_t i = 0; i < lights.count; ++i) {
        if (lights.proxies[i]->bytes.data() == light) {
            return true;
        }
    }
    return false;
}

bool __fastcall BeginDrawDetour(void* light, void*, void* settings, void* lowLevel) {
    if (g_lights && detail::OnFrameThread()) {
        if (Proxy* proxy = FindIn(g_front, light)) {
            ++g_counters.draws;
            return g_beginDraw(proxy->bytes.data(), nullptr, settings, lowLevel);
        }
        ++g_counters.drawMisses;
    }
    return g_beginDraw(light, nullptr, settings, lowLevel);
}

void* __fastcall GetShadowVolumeDetour(void* bounds, void*, const float* lightPosition,
                                       const float range, const bool force) {
    AcquireSRWLockExclusive(&g_facesLock);
    void* const volume = g_getShadowVolume(bounds, nullptr, lightPosition, range, force);
    ReleaseSRWLockExclusive(&g_facesLock);
    return volume;
}

void __fastcall SetVtxProgModeDetour(void* state, void*, void* settings) {
    if (g_lights && detail::OnFrameThread()) {
        // The front list belongs to the frames: its states keep the proxy.
        void*& light = At<void*>(state, kStateLight);
        if (light != nullptr && !IsFrontProxy(light)) {
            if (Proxy* proxy = FindIn(g_front, light)) {
                light = proxy->bytes.data();
            } else {
                ++g_counters.stateMisses;
            }
        }
    }
    g_setVtxProgMode(state, nullptr, settings);
}

} // namespace

bool ConfigureLights(const bool enabled) noexcept {
    g_lights = enabled && reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr)) == kImageBase &&
               BoundingVolumeCodeMatches() && Matches(kBeginDraw, kBeginDrawCode) && Matches(kSetVtxProgMode, kSetVtxProgModeCode) &&
               Matches(kPointSize, kPointSizeCode) && Matches(kSpotSize, kSpotSizeCode) &&
               Matches(kDynamicLoop, kDynamicLoopCode) && Matches(kStaticLoop, kStaticLoopCode) &&
               Matches(kUpdateWorldTransform, kUpdateWorldTransformCode) &&
               Matches(kGetUpdateCount, kGetUpdateCountCode) &&
               Matches(kGetShadowVolume, kGetShadowVolumeCode);
    return g_lights;
}

bool LightsEnabled() noexcept { return g_lights; }

std::array<Hook, 3> LightHooks() noexcept {
    return {{{reinterpret_cast<void*>(kBeginDraw), reinterpret_cast<void*>(&BeginDrawDetour),
              reinterpret_cast<void**>(&g_beginDraw), L"iLight3D::BeginDraw"},
             {reinterpret_cast<void*>(kSetVtxProgMode),
              reinterpret_cast<void*>(&SetVtxProgModeDetour),
              reinterpret_cast<void**>(&g_setVtxProgMode), L"iRenderState::SetVtxProgMode"},
             {reinterpret_cast<void*>(kGetShadowVolume),
              reinterpret_cast<void*>(&GetShadowVolumeDetour),
              reinterpret_cast<void**>(&g_getShadowVolume), L"cBoundingVolume::GetShadowVolume"}}};
}

namespace detail {

void BuildLights(void* list) noexcept {
    if (!g_lights) {
        return;
    }
    LARGE_INTEGER begin{};
    QueryPerformanceCounter(&begin);
    g_back = g_front == 0 ? 1 : 0;
    LightSet& set = g_sets[static_cast<std::size_t>(g_back)];
    set.count = 0;
    set.nodes.clear();
    set.serial = ListTickSerial();
    set.olderSerial = g_front >= 0 ? g_sets[static_cast<std::size_t>(g_front)].serial : 0;

    auto* const head = At<SetNode*>(list, kListLightsHead);
    std::size_t nodeCount = 0;
    for (SetNode* node = head->left; node != head; node = Next(node)) {
        nodeCount += SetSize(node->value, kStaticHead) + SetSize(node->value, kDynamicHead) + 2;
    }
    if (set.nodes.capacity() < nodeCount) {
        set.nodes.reserve(nodeCount + nodeCount / 2);  // nodes never move while the set is used
    }
    for (SetNode* node = head->left; node != head; node = Next(node)) {
        void* const light = node->value;
        void* const entity = static_cast<std::uint8_t*>(light) + kEntity;
        void** const vtable = At<void**>(entity, 0);
        std::size_t bytes = 0;
        if (reinterpret_cast<std::uintptr_t>(vtable) == kPointVtable) {
            bytes = kPointBytes;
        } else if (reinterpret_cast<std::uintptr_t>(vtable) == kSpotVtable) {
            bytes = kSpotBytes;
        } else {
            ++g_counters.unknown;
            continue;
        }
        if (set.count == set.proxies.size()) {
            set.proxies.push_back(std::make_unique<Proxy>());
        }
        Proxy& proxy = *set.proxies[set.count++];
        // Evaluate what the getters compute lazily from other live objects.
        reinterpret_cast<ThisFn>(kUpdateWorldTransform)(entity, nullptr);
        EvaluateBoundingVolume(entity);
        std::memcpy(proxy.bytes.data(), light, bytes);
        void* const copy = proxy.bytes.data();
        proxy.live = light;
        proxy.newer = At<transform::Matrix>(copy, kWorldMatrix);
        proxy.moves = false;
        for (std::size_t axis = 0; axis < 3; ++axis) {
            const auto offset = static_cast<std::ptrdiff_t>(axis * 4);
            proxy.worldMax[axis] = At<float>(copy, kBounds + kBvWorldMax + offset);
            proxy.worldMin[axis] = At<float>(copy, kBounds + kBvWorldMin + offset);
        }
        if (Proxy* const older = FindIn(g_front, light)) {
            proxy.older = older->newer;
            proxy.moves = !transform::NearlyEqual(proxy.older, proxy.newer, 0.0F);
            if (proxy.moves) {
                // The clip rectangle covers the light at any point between
                // the two ticks.
                for (std::size_t axis = 0; axis < 3; ++axis) {
                    const auto offset = static_cast<std::ptrdiff_t>(axis * 4);
                    At<float>(copy, kBounds + kBvWorldMax + offset) =
                        (std::max)(proxy.worldMax[axis], older->worldMax[axis]);
                    At<float>(copy, kBounds + kBvWorldMin + offset) =
                        (std::min)(proxy.worldMin[axis], older->worldMin[axis]);
                }
            }
        }
        const bool shadows = At<std::uint8_t>(light, kCastShadows) != 0;
        if (shadows) {
            At<SetNode*>(copy, kStaticHead) = CopySet(At<SetNode*>(light, kStaticHead), set.nodes, false);
            At<SetNode*>(copy, kDynamicHead) = CopySet(At<SetNode*>(light, kDynamicHead), set.nodes, true);
        }
    }
    LARGE_INTEGER end{};
    QueryPerformanceCounter(&end);
    ++g_counters.lists;
    g_counters.lights += set.count;
    g_counters.casters += set.nodes.size();
    g_counters.buildTicks += end.QuadPart - begin.QuadPart;
}

void PublishLights() noexcept {
    if (g_lights && g_back >= 0) {
        g_front = g_back;
        g_back = -1;
    }
}

void BeginLightFrame(const clock::Sample& sample) noexcept {
    if (!g_lights || g_front < 0) {
        return;
    }
    LightSet& set = g_sets[static_cast<std::size_t>(g_front)];
    const bool pair = sample.kind == clock::SampleKind::interpolated &&
                      sample.newerSerial == set.serial && sample.olderSerial == set.olderSerial;
    if (!pair) {
        ++g_counters.mismatchFrames;
    }
    for (std::size_t i = 0; i < set.count; ++i) {
        Proxy& proxy = *set.proxies[i];
        if (!proxy.moves) {
            continue;
        }
        transform::Matrix shown = proxy.newer;
        if (pair) {
            (void)arena::InterpolateModel(proxy.older, proxy.newer, sample.alpha, shown);
        }
        void* const copy = proxy.bytes.data();
        At<transform::Matrix>(copy, kWorldMatrix) = shown;
        ++At<std::int32_t>(copy, kWorldUpdateCount);  // a spot light's matrices follow
        ++g_counters.moved;
    }
}

std::wstring LightsReport() {
    if (!g_lights) {
        return {};
    }
    LARGE_INTEGER frequency{};
    QueryPerformanceFrequency(&frequency);
    std::wostringstream line;
    const std::uint64_t lists = g_counters.lists ? g_counters.lists : 1;
    line << L"; light proxies per list=" << g_counters.lights / lists << L" caster nodes="
         << g_counters.casters / lists << L" build us="
         << g_counters.buildTicks * 1000000 / frequency.QuadPart / static_cast<std::int64_t>(lists)
         << L", draws=" << g_counters.draws << L" (live " << g_counters.drawMisses
         << L"), states live=" << g_counters.stateMisses << L", unknown lights="
         << g_counters.unknown << L", moved=" << g_counters.moved << L", serial mismatch="
         << g_counters.mismatchFrames;
    g_counters = {};
    return line.str();
}

} // namespace detail
} // namespace pofps::render_state
