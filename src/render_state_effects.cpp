// Copies of particle emitters, billboards and beams (render-thread plan,
// Phase 4).
//
// These classes face the camera, so a frame cannot use a matrix stored with
// the list: the transparent pass asks each object for its model matrix and
// material, computed from live fields, and an emitter's vertices are written
// in the space of the camera that draws them. With the list, the main thread
// makes a byte copy of each such object (world matrix and bounding volume
// evaluated first), an emitter's live particles and the halos' occlusion
// queries. Before drawing, a frame moves the copies between the last two
// ticks, rebuilds the emitters' vertices from the copied particles and its own
// camera, and fills in the arena slots the getters answer from. The engine's
// own emitter UpdateGraphics no longer runs on the main thread, so only frames
// write these vertex buffers.
//
// A halo's brightness is the visible share of its source, counted by the
// occlusion queries of the last frame. The engine computes it when the list is
// built; here each frame does, right before it draws, and the main thread only
// adds the queries to the list.

#include "render_state.h"
#include "render_state_internal.h"

#include "guarded_memory.h"
#include "logger.h"
#include "matrix_arena.h"

#include <Windows.h>

#include <array>
#include <cmath>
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

// iRenderable vtables and allocation sizes (push <size>; call operator new in
// the emitter data's Create, cWorld3D::CreateBillboard and CreateBeam).
constexpr std::uintptr_t kEmitterVtable = 0x64FB38;
constexpr std::uintptr_t kBillboardVtable = 0x64A830;
constexpr std::uintptr_t kBeamVtable = 0x64C6C0;
constexpr std::uintptr_t kEmitterSize = 0x5296CC;
constexpr std::uintptr_t kEmitterUpdateGraphics = 0x540EA0;
constexpr std::uintptr_t kEmitterModelMatrix = 0x540B00;
constexpr std::uintptr_t kBillboardUpdateGraphics = 0x4EFD40;
constexpr std::uintptr_t kBillboardModelMatrix = 0x4F0BE0;
constexpr std::uintptr_t kBeamUpdateGraphics = 0x505CE0;
constexpr std::uintptr_t kBeamModelMatrix = 0x505F10;
constexpr std::uintptr_t kUpdateWorldTransform = 0x4A6650;
constexpr std::uintptr_t kGetEntityParent = 0x4A6640;
constexpr std::array<std::uint8_t, 7> kGetEntityParentCode = {0x8B, 0x81, 0x30, 0x03, 0x00, 0x00, 0xC3};
constexpr std::uintptr_t kSetHaloAlpha = 0x4EFBE0;
constexpr std::array<std::uint8_t, 13> kSetHaloAlphaCode = {
    0xD9, 0x44, 0x24, 0x04, 0x56, 0x8B, 0xF1, 0xD9, 0x86, 0xB4, 0x04, 0x00, 0x00};
constexpr std::uintptr_t kAddOcclusionQuery = 0x5022A0;
constexpr std::array<std::uint8_t, 19> kAddOcclusionQueryCode = {
    0x83, 0xEC, 0x08, 0x8D, 0x44, 0x24, 0x0C, 0x50, 0x8D, 0x54,
    0x24, 0x04, 0x52, 0x81, 0xC1, 0x90, 0x00, 0x00, 0x00};
constexpr std::size_t kEmitterBytes = 0x520;
constexpr std::size_t kBillboardBytes = 0x4B8;
constexpr std::size_t kBeamBytes = 0x4AC;
constexpr std::size_t kVertexBufferSlot = 14;
constexpr std::size_t kModelMatrixSlot = 18;
constexpr std::size_t kSampleCountSlot = 4;  // iOcclusionQuery
constexpr std::size_t kUpdateGraphicsSlot = 20;

// iEntity3D.
constexpr std::ptrdiff_t kWorldMatrix = 0x74;
constexpr std::ptrdiff_t kTransformDirty = 0x2E6;
constexpr std::ptrdiff_t kTransformCount = 0x2EC;
constexpr std::size_t kEntityBytes = 0x2F0;
// iParticleEmitter3D, from its iRenderable part (0xA0 into the object).
constexpr std::size_t kEmitterRenderable = 0xA0;
constexpr std::ptrdiff_t kParticlesBegin = -0x68;
constexpr std::ptrdiff_t kParticlesEnd = -0x64;
constexpr std::ptrdiff_t kParticleCount = -0x5C;
constexpr std::ptrdiff_t kGraphicsDirty = -0x04;
constexpr std::ptrdiff_t kParentSystem = 0x43C;
constexpr std::ptrdiff_t kDrawType = 0x450;
constexpr std::ptrdiff_t kCoordinates = 0x454;  // 1: the parent system's space
constexpr std::ptrdiff_t kEmitterType = 0x460;
constexpr std::int32_t kBeamEmitter = 1;        // UpdateGraphics does nothing
// cParticle: what UpdateGraphics reads lies in its first 0xA8 bytes.
constexpr std::size_t kParticleBytes = 0xA8;
// cBillboard.
constexpr std::ptrdiff_t kHaloSourceBuffer = 0x40C;
constexpr std::ptrdiff_t kLastRenderCount = 0x468;
constexpr std::ptrdiff_t kIsHalo = 0x46C;
constexpr std::ptrdiff_t kHaloSourceIsParent = 0x47C;
constexpr std::ptrdiff_t kHaloAlpha = 0x4B4;
constexpr std::ptrdiff_t kQuery = 0x480;
constexpr std::ptrdiff_t kMaxQuery = 0x490;
// cRenderList: heads of its sets (the size follows).
constexpr std::ptrdiff_t kListObjects = 0x88;
constexpr std::ptrdiff_t kListQueries = 0x94;
constexpr std::ptrdiff_t kListRenderCount = 0x2D4;

enum class Kind : std::uint8_t { emitter, billboard, beam };

struct Vector3 {
    float x, y, z;
};
struct Particle {
    Vector3 position;
    Vector3 lastPosition;
    std::array<std::uint8_t, kParticleBytes - 2 * sizeof(Vector3)> rest;
};
static_assert(sizeof(Particle) == kParticleBytes);

struct Proxy {
    alignas(4) std::array<std::uint8_t, kEmitterBytes> bytes{};  // first: aligned as the object
    alignas(4) std::array<std::uint8_t, kEntityBytes> parent{};  // a stand-in cParticleSystem3D
    void* live = nullptr;  // the iRenderable
    Kind kind = Kind::billboard;
    arena::Slot* slot = nullptr;
    std::uint32_t used = 0;  // particles
    bool halo = false;
    bool carried = false;  // `queried` was taken over from the tick before
    bool queried = false;  // a frame has drawn the halo's queries
    transform::Matrix parentMatrix{};
    std::vector<Particle> particles;
    std::vector<std::array<Vector3, 2>> raw;  // position, last position
    std::vector<void*> pointers;

    [[nodiscard]] void* Renderable() noexcept {
        return bytes.data() + (kind == Kind::emitter ? kEmitterRenderable : 0);
    }
};

struct Query {  // cOcclusionQueryObject
    void* query;
    void* vertexBuffer;
    transform::Matrix* matrix;
    std::uint8_t depthTest;
    std::uint8_t pad[3];
};
static_assert(sizeof(Query) == 0x10);

struct EffectSet {
    std::vector<std::unique_ptr<Proxy>> proxies;  // never shrinks; addresses stay
    std::size_t count = 0;
    std::vector<Query> queries;
    std::uint64_t serial = 0;
    std::uint64_t olderSerial = 0;
};

using ThisFn = void(__fastcall*)(void* self, void*);
using UpdateGraphicsFn = void(__fastcall*)(void* self, void*, void* camera, float frameTime,
                                           void* renderList);

using GetFn = void*(__fastcall*)(void* self, void*);
using GetMatrixFn = transform::Matrix*(__fastcall*)(void* self, void*, void* camera);
using SetHaloAlphaFn = void(__fastcall*)(void* billboard, void*, float alpha);
using GetSampleCountFn = std::uint32_t(__fastcall*)(void* query, void*);
using AddQueryFn = void(__fastcall*)(void* list, void*, Query* query);

bool g_effects = false;
UpdateGraphicsFn g_billboardUpdateGraphics = nullptr;
UpdateGraphicsFn g_updateGraphics = nullptr;
std::array<EffectSet, 3> g_sets{};  // drawn, the one before it, being built
int g_front = -1;
int g_back = -1;
int g_last = -1;  // the set the renderer's list refers to, drawn or not
int g_previous = -1;  // the one before it: frames interpolate from it

struct Counters {
    std::uint64_t lists = 0;
    std::uint64_t emitters = 0;
    std::uint64_t others = 0;
    std::uint64_t particles = 0;
    std::uint64_t queries = 0;
    std::uint64_t queriesLive = 0;  // query matrices that still lead to a live object
    std::uint64_t skipped = 0;      // objects left to the engine
    std::uint64_t frames = 0;
    std::uint64_t mismatchFrames = 0;
    std::int64_t buildTicks = 0;
    std::int64_t frameTicks = 0;
};
Counters g_counters{};

std::int64_t Now() noexcept {
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    return now.QuadPart;
}

bool VtableMatches(const std::uintptr_t vtable, const std::uintptr_t modelMatrix,
                   const std::uintptr_t updateGraphics) {
    std::uintptr_t first = 0;
    std::uintptr_t second = 0;
    return memory::TryReadAt(reinterpret_cast<const void*>(vtable), kModelMatrixSlot * 4, first) &&
           memory::TryReadAt(reinterpret_cast<const void*>(vtable), kUpdateGraphicsSlot * 4, second) &&
           first == modelMatrix && second == updateGraphics;
}

Proxy* FindIn(const int set, const void* live) noexcept {
    if (set < 0) {
        return nullptr;
    }
    EffectSet& effects = g_sets[static_cast<std::size_t>(set)];
    for (std::size_t i = 0; i < effects.count; ++i) {
        if (effects.proxies[i]->live == live) {
            return effects.proxies[i].get();
        }
    }
    return nullptr;
}

bool CaptureEmitter(Proxy& proxy, void* live) {
    auto** const begin = At<void**>(live, kParticlesBegin);
    auto** const end = At<void**>(live, kParticlesEnd);
    const std::uint32_t count = At<std::uint32_t>(live, kParticleCount);
    if (begin == nullptr || end < begin || count > static_cast<std::size_t>(end - begin)) {
        return false;
    }
    void* const copy = proxy.Renderable();
    proxy.used = count;
    if (proxy.particles.size() < count) {
        proxy.particles.resize(count);
        proxy.raw.resize(count);
        proxy.pointers.resize(count);
    }
    for (std::uint32_t i = 0; i < count; ++i) {
        std::memcpy(&proxy.particles[i], begin[i], kParticleBytes);
        proxy.raw[i] = {proxy.particles[i].position, proxy.particles[i].lastPosition};
        proxy.pointers[i] = &proxy.particles[i];
    }
    At<void**>(copy, kParticlesBegin) = proxy.pointers.data();
    At<void**>(copy, kParticlesEnd) = proxy.pointers.data() + count;

    if (void* const system = At<void*>(live, kParentSystem)) {
        reinterpret_cast<ThisFn>(kUpdateWorldTransform)(system, nullptr);
        proxy.parentMatrix = At<transform::Matrix>(system, kWorldMatrix);
        At<transform::Matrix>(proxy.parent.data(), kWorldMatrix) = proxy.parentMatrix;
        At<std::uint8_t>(proxy.parent.data(), kTransformDirty) = 0;
        At<void*>(copy, kParentSystem) = proxy.parent.data();
    }
    return true;
}

void MoveParticles(Proxy& proxy, const float alpha) noexcept {
    for (std::uint32_t i = 0; i < proxy.used; ++i) {
        const auto& [position, last] = proxy.raw[i];
        // The step of the last tick; a line emitter's streak (position to
        // last position) keeps its length and moves as a whole.
        const Vector3 back = {(position.x - last.x) * (1.0F - alpha),
                              (position.y - last.y) * (1.0F - alpha),
                              (position.z - last.z) * (1.0F - alpha)};
        Particle& particle = proxy.particles[i];
        if (alpha < 1.0F && std::isfinite(back.x + back.y + back.z)) {
            particle.position = {position.x - back.x, position.y - back.y, position.z - back.z};
            particle.lastPosition = {last.x - back.x, last.y - back.y, last.z - back.z};
        } else {
            particle.position = position;
            particle.lastPosition = last;
        }
    }
}

template <std::size_t N>
bool Matches(const std::uintptr_t address, const std::array<std::uint8_t, N>& expected) {
    std::array<std::uint8_t, N> live{};
    return memory::TryCopy(live.data(), reinterpret_cast<const void*>(address), N) &&
           live == expected;
}

template <typename Fn>
Fn Virtual(void* object, const std::size_t slot) noexcept {
    return reinterpret_cast<Fn>((*static_cast<void***>(object))[slot]);
}

// Main thread, from cRenderList::Add: only what the list needs of a halo, its
// two occlusion queries over the source's geometry.
void __fastcall BillboardUpdateGraphicsDetour(void* self, void*, void* camera,
                                              const float frameTime, void* list) {
    if (!g_effects) {
        g_billboardUpdateGraphics(self, nullptr, camera, frameTime, list);
        return;
    }
    if (At<std::uint8_t>(self, kIsHalo) == 0) {
        return;
    }
    At<std::int32_t>(self, kLastRenderCount) = At<std::int32_t>(list, kListRenderCount);
    void* buffer = nullptr;
    transform::Matrix* matrix = nullptr;
    if (At<std::uint8_t>(self, kHaloSourceIsParent) != 0) {
        void* const parent = reinterpret_cast<GetFn>(kGetEntityParent)(self, nullptr);
        buffer = parent != nullptr ? Virtual<GetFn>(parent, kVertexBufferSlot)(parent, nullptr) : nullptr;
        if (buffer == nullptr) {
            return;  // the engine logs an error here and adds no query either
        }
        matrix = Virtual<GetMatrixFn>(parent, kModelMatrixSlot)(parent, nullptr, camera);
    } else {
        reinterpret_cast<ThisFn>(kUpdateWorldTransform)(self, nullptr);
        buffer = At<void*>(self, kHaloSourceBuffer);
        matrix = &At<transform::Matrix>(self, kWorldMatrix);
    }
    for (const std::ptrdiff_t offset : {kQuery, kMaxQuery}) {
        Query& query = At<Query>(self, offset);
        query.vertexBuffer = buffer;
        query.matrix = matrix;
        query.depthTest = offset == kQuery ? 1 : 0;
        reinterpret_cast<AddQueryFn>(kAddOcclusionQuery)(list, nullptr, &query);
    }
}

// Frame thread: the halo's alpha from the last frame's queries, uploaded with
// its colour every frame (the tick uploads colours too).
void UpdateHalo(Proxy& proxy, const bool olderValid) noexcept {
    if (!proxy.carried) {
        proxy.carried = true;
        const Proxy* const older = olderValid ? FindIn(g_previous, proxy.live) : nullptr;
        proxy.queried = older != nullptr && older->queried;
    }
    void* const copy = proxy.Renderable();
    float alpha = 0.0F;
    if (proxy.queried) {
        void* const query = At<Query>(copy, kQuery).query;
        void* const maximum = At<Query>(copy, kMaxQuery).query;
        const std::uint32_t samples = Virtual<GetSampleCountFn>(query, kSampleCountSlot)(query, nullptr);
        const std::uint32_t all = Virtual<GetSampleCountFn>(maximum, kSampleCountSlot)(maximum, nullptr);
        if (all > 0) {
            alpha = static_cast<float>(samples) / static_cast<float>(all);
        }
    }
    proxy.queried = true;  // this frame draws them
    At<float>(copy, kHaloAlpha) = -1.0F;  // the setter skips an unchanged alpha
    reinterpret_cast<SetHaloAlphaFn>(kSetHaloAlpha)(copy, nullptr, alpha);
    At<float>(proxy.live, kHaloAlpha) = alpha;  // for the tick's own colour uploads
}

} // namespace

bool ConfigureEffects(const bool enabled) noexcept {
    std::array<std::uint8_t, 5> size{};
    constexpr std::array<std::uint8_t, 5> kSize = {0x68, 0x20, 0x05, 0x00, 0x00};
    g_effects = enabled && reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr)) == kImageBase &&
                BoundingVolumeCodeMatches() &&
                memory::TryCopy(size.data(), reinterpret_cast<const void*>(kEmitterSize), size.size()) &&
                size == kSize && VtableMatches(kEmitterVtable, kEmitterModelMatrix, kEmitterUpdateGraphics) &&
                VtableMatches(kBillboardVtable, kBillboardModelMatrix, kBillboardUpdateGraphics) &&
                VtableMatches(kBeamVtable, kBeamModelMatrix, kBeamUpdateGraphics) &&
                Matches(kGetEntityParent, kGetEntityParentCode) &&
                Matches(kSetHaloAlpha, kSetHaloAlphaCode) &&
                Matches(kAddOcclusionQuery, kAddOcclusionQueryCode);
    return g_effects;
}

bool EffectsEnabled() noexcept { return g_effects; }

Hook EffectHook() noexcept {
    return {reinterpret_cast<void*>(kBillboardUpdateGraphics),
            reinterpret_cast<void*>(&BillboardUpdateGraphicsDetour),
            reinterpret_cast<void**>(&g_billboardUpdateGraphics), L"cBillboard::UpdateGraphics"};
}

void* EmitterUpdateGraphicsTarget() noexcept {
    return reinterpret_cast<void*>(kEmitterUpdateGraphics);
}

void SetEmitterUpdateGraphics(void* trampoline) noexcept {
    g_updateGraphics = reinterpret_cast<UpdateGraphicsFn>(trampoline);
}

void PresentEffects(void* camera, const clock::Sample& sample, const float frameTime,
                    const bool moveParticles) noexcept {
    if (!g_effects || g_front < 0 || camera == nullptr || g_updateGraphics == nullptr) {
        return;
    }
    const std::int64_t begin = Now();
    EffectSet& set = g_sets[static_cast<std::size_t>(g_front)];
    const bool pair = sample.kind == clock::SampleKind::interpolated &&
                      sample.newerSerial == set.serial && sample.olderSerial == set.olderSerial;
    ++g_counters.frames;
    if (!pair) {
        ++g_counters.mismatchFrames;
    }
    const float alpha = pair ? static_cast<float>(sample.alpha) : 1.0F;
    const bool olderValid = g_previous >= 0 && set.olderSerial != 0 &&
                            g_sets[static_cast<std::size_t>(g_previous)].serial == set.olderSerial;
    for (std::size_t i = 0; i < set.count; ++i) {
        Proxy& proxy = *set.proxies[i];
        void* const copy = proxy.Renderable();
        if (proxy.kind != Kind::beam) {  // a beam is drawn from its ends, kept as the tick left them
            // The arena interpolated the world matrix for this frame.
            At<transform::Matrix>(copy, kWorldMatrix) = proxy.slot->modelNull;
            ++At<std::int32_t>(copy, kTransformCount);
        }
        if (proxy.kind == Kind::emitter) {
            transform::Matrix parent = proxy.parentMatrix;
            if (pair && olderValid) {
                if (const Proxy* const older = FindIn(g_previous, proxy.live);
                    older != nullptr && older->kind == Kind::emitter) {
                    (void)arena::InterpolateModel(older->parentMatrix, proxy.parentMatrix,
                                                  sample.alpha, parent);
                }
            }
            At<transform::Matrix>(proxy.parent.data(), kWorldMatrix) = parent;
            MoveParticles(proxy, moveParticles ? alpha : 1.0F);
            // Every frame: the vertices are in the space of its camera.
            At<std::uint8_t>(copy, kGraphicsDirty) = 1;
            g_updateGraphics(copy, nullptr, camera, frameTime, nullptr);
        }
        if (proxy.halo) {
            UpdateHalo(proxy, olderValid);
        }
        if (const transform::Matrix* const model = OriginalModelMatrix(copy, camera)) {
            proxy.slot->model = proxy.slot->rawModel = *model;
            proxy.slot->hasModel = true;
        }
    }
    g_counters.frameTicks += Now() - begin;
}

namespace detail {

void BuildEffects(void* list) noexcept {
    if (!g_effects) {
        return;
    }
    const std::int64_t begin = Now();
    g_back = 0;
    while (g_back == g_last || g_back == g_previous) {
        ++g_back;
    }
    EffectSet& set = g_sets[static_cast<std::size_t>(g_back)];
    set.count = 0;
    set.serial = ListTickSerial();
    set.olderSerial = g_front >= 0 ? g_sets[static_cast<std::size_t>(g_front)].serial : 0;

    auto* const objects = At<SetNode*>(list, kListObjects);
    for (SetNode* node = objects->left; node != objects; node = Next(node)) {
        void* const live = node->value;
        const auto vtable = At<std::uintptr_t>(live, 0);
        Kind kind = Kind::billboard;
        std::size_t bytes = kBillboardBytes;
        if (vtable == kEmitterVtable) {
            kind = Kind::emitter;
            bytes = kEmitterBytes;
        } else if (vtable == kBeamVtable) {
            kind = Kind::beam;
            bytes = kBeamBytes;
        } else if (vtable != kBillboardVtable) {
            continue;
        }
        arena::Slot* const slot = CaptureWorldMatrix(live);
        if (slot == nullptr) {
            ++g_counters.skipped;
            continue;
        }
        void* const bounds = EvaluateBoundingVolume(live);
        if (set.count == set.proxies.size()) {
            set.proxies.push_back(std::make_unique<Proxy>());
        }
        Proxy& proxy = *set.proxies[set.count];
        proxy.live = live;
        proxy.kind = kind;
        proxy.slot = slot;
        proxy.used = 0;
        proxy.halo = kind == Kind::billboard && At<std::uint8_t>(live, kIsHalo) != 0;
        proxy.carried = false;
        proxy.queried = false;
        const std::size_t offset = kind == Kind::emitter ? kEmitterRenderable : 0;
        std::memcpy(proxy.bytes.data(), static_cast<std::uint8_t*>(live) - offset, bytes);
        if (kind == Kind::emitter && !CaptureEmitter(proxy, live)) {
            ++g_counters.skipped;
            continue;
        }
        void* const copy = proxy.Renderable();
        slot->proxy = copy;
        slot->bounds = static_cast<std::uint8_t*>(copy) +
                       (static_cast<std::uint8_t*>(bounds) - static_cast<std::uint8_t*>(live));
        ++set.count;
        ++(kind == Kind::emitter ? g_counters.emitters : g_counters.others);
        g_counters.particles += proxy.used;
    }

    // The halos' occlusion queries: the objects in the list are fields of live
    // billboards, rewritten when the next list is built.
    auto* const queries = At<SetNode*>(list, kListQueries);
    set.queries.clear();
    set.queries.reserve(At<std::uint32_t>(list, kListQueries + 4));  // addresses stay
    for (SetNode* node = queries->left; node != queries; node = Next(node)) {
        if (set.queries.size() == set.queries.capacity()) {
            break;  // cannot happen: the size was read
        }
        auto* const live = static_cast<std::uint8_t*>(node->value);
        Query query{};
        std::memcpy(&query, live, sizeof(query));
        for (std::size_t i = 0; i < set.count; ++i) {
            const Proxy& proxy = *set.proxies[i];
            auto* const billboard = static_cast<std::uint8_t*>(proxy.live);
            if (proxy.kind == Kind::billboard &&
                (live == billboard + kQuery || live == billboard + kMaxQuery)) {
                if (query.matrix == reinterpret_cast<transform::Matrix*>(billboard + kWorldMatrix)) {
                    query.matrix = &proxy.slot->modelNull;
                }
                break;
            }
        }
        if (query.matrix != nullptr && !InBackArena(query.matrix)) {
            ++g_counters.queriesLive;
        }
        set.queries.push_back(query);
        node->value = &set.queries.back();
    }
    ++g_counters.lists;
    g_counters.queries += set.queries.size();
    g_counters.buildTicks += Now() - begin;
}

void PublishEffects() noexcept {
    if (!g_effects) {
        return;
    }
    // Without a new list (no scene to draw) the arena published is empty, and
    // the old copies' slots are no longer the front arena's.
    g_front = g_back;
    if (g_back >= 0) {
        g_previous = g_last;
        g_last = g_back;
    }
    g_back = -1;
}

std::wstring EffectsReport() {
    if (!g_effects) {
        return {};
    }
    LARGE_INTEGER frequency{};
    QueryPerformanceFrequency(&frequency);
    const auto micros = [&](const std::int64_t ticks, const std::uint64_t count) {
        return count == 0 ? 0.0
                          : static_cast<double>(ticks) * 1.0e6 /
                                static_cast<double>(frequency.QuadPart) / static_cast<double>(count);
    };
    const std::uint64_t lists = g_counters.lists ? g_counters.lists : 1;
    std::wostringstream line;
    line << L"; effects per list: emitters=" << g_counters.emitters / lists << L" particles="
         << g_counters.particles / lists << L" billboards and beams=" << g_counters.others / lists
         << L" queries=" << g_counters.queries / lists << L" (live matrices "
         << g_counters.queriesLive << L"), left to the engine=" << g_counters.skipped
         << L", build us=" << micros(g_counters.buildTicks, g_counters.lists) << L", per frame us="
         << micros(g_counters.frameTicks, g_counters.frames) << L", serial mismatch="
         << g_counters.mismatchFrames;
    g_counters = {};
    return line.str();
}

} // namespace detail
} // namespace pofps::render_state
