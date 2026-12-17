#include "render_state.h"
#include "render_state_internal.h"

#include "logger.h"
#include "matrix_arena.h"

#include <Windows.h>

#include <array>
#include <atomic>
#include <cstring>
#include <memory>
#include <sstream>
#include <vector>

namespace pofps::render_state {
namespace {

constexpr std::size_t kGetBoundingVolumeSlot = 9;  // iEntity3D vtable +0x24
constexpr std::size_t kGetMaterialSlot = 13;     // iRenderable vtable +0x34
constexpr std::size_t kGetModelMatrixSlot = 18;  // iRenderable vtable +0x48
// iEntity's virtual destructor: the four iSaveObject methods come first
// (SaveToSaveData, LoadFromSaveData, CreateSaveData, SaveDataSetup; its own
// destructor is not virtual).
constexpr std::size_t kDeletingDestructorSlot = 4;
constexpr std::size_t kMaximumVtables = 64;

using GetModelMatrixFn = transform::Matrix*(__fastcall*)(void* self, void*, void* camera);
using GetBoundingVolumeFn = void*(__fastcall*)(void* self, void*);
using GetMaterialFn = void*(__fastcall*)(void* self, void*);
using UpdateSizeFn = void(__fastcall*)(void* bounds, void*);
using GetInvModelMatrixFn = transform::Matrix*(__fastcall*)(void* self, void*);
using DeletingDestructorFn = void*(__fastcall*)(void* self, void*, unsigned int flags);

struct PatchedVtable {
    void** vtable = nullptr;
    GetModelMatrixFn original = nullptr;
    GetBoundingVolumeFn originalBounds = nullptr;
    GetMaterialFn originalMaterial = nullptr;
    std::atomic<std::uint32_t> misses{0};  // frames that read the live object
};

// A render-owned copy of a cBoundingVolume (0x230 bytes; the size update run
// first, so its getters only read). GetShadowVolume fills the copy's own point
// vector (VC7.1: allocator, first, last, end), which never needs to grow: at
// most 6 silhouette edges of 4 points.
constexpr std::size_t kBoundsBytes = 0x230;
constexpr std::size_t kBoundsPoints = 0x218;
constexpr std::uintptr_t kUpdateSize = 0x4B4C80;  // cBoundingVolume::UpdateSize
constexpr std::array<std::uint8_t, 17> kUpdateSizeCode = {
    0x81, 0xEC, 0xB8, 0x00, 0x00, 0x00, 0x56, 0x8B, 0xF1,
    0x8A, 0x86, 0xB5, 0x00, 0x00, 0x00, 0x84, 0xC0};
struct BoundsCopy {
    alignas(16) std::array<std::uint8_t, kBoundsBytes> bytes{};
    std::array<float, 48 * 3> points{};
};
struct BoundsPool {
    std::vector<std::unique_ptr<BoundsCopy>> items;  // never shrinks; addresses stay
    std::size_t used = 0;
};
std::array<BoundsPool, 3> g_bounds{};  // one per arena

// Deferred deletion (render-thread plan, Phase 6): a renderable deleted on the
// main thread while frames may still draw it from the front list waits until
// the next serial point.
struct DeferredDelete {
    void* object = nullptr;
    DeletingDestructorFn destroy = nullptr;
    unsigned int flags = 0;
};
// A vtable whose deleting destructor leads to DeferringDelete: the class's
// iRenderable vtable and, where iRenderable is not the first base (lights and
// particle emitters), the primary vtable `delete` goes through.
struct PatchedDeleter {
    void** vtable = nullptr;
    DeletingDestructorFn original = nullptr;
};
std::array<PatchedDeleter, kMaximumVtables * 2> g_deleters{};
std::size_t g_deleterCount = 0;       // main thread
std::uint32_t g_undeferrable = 0;     // classes whose destructor was not recognized
constexpr std::size_t kMaximumDeferred = 4096;
std::array<DeferredDelete, kMaximumDeferred> g_deferred{};
std::size_t g_deferredCount = 0;
bool g_deferConfigured = false;
std::atomic<bool> g_deferActive{false};
bool g_flushing = false;
DWORD g_mainThread = 0;
std::uint64_t g_deferredTotal = 0;
std::uint64_t g_deferredOverflow = 0;

bool g_enabled = false;
arena::Store g_store;
std::array<PatchedVtable, kMaximumVtables> g_vtables{};
std::atomic<std::size_t> g_vtableCount{0};
GetInvModelMatrixFn g_invOriginal = nullptr;

DWORD g_buildThread = 0;   // main thread while the render list is built
std::uint64_t g_listSerial = 0;
DWORD g_frameThread = 0;   // the thread drawing a frame (frames never overlap)

// Entities cPlayerHands::Update placed, with the tick they were placed in.
struct HandsMark {
    const void* entity = nullptr;
    std::uint64_t serial = 0;
};
std::array<HandsMark, 16> g_hands{};

struct Counters {
    std::uint64_t handsCorrected = 0;
    std::uint64_t frames = 0;
    std::uint64_t interpolated = 0;
    std::uint64_t unchanged = 0;
    std::uint64_t snapped = 0;
    std::uint64_t mismatchFrames = 0;
    std::uint64_t frameHits = 0;
    std::uint64_t frameMisses = 0;
    std::uint64_t frameStatic = 0;  // the game answers NULL (static meshes)
    std::uint64_t boundsHits = 0;
    std::uint64_t boundsLive = 0;    // of an object that can move
    std::uint64_t boundsStatic = 0;
    std::uint64_t slots = 0;
    std::uint64_t lists = 0;
    std::uint32_t overflows = 0;
};
Counters g_counters{};

void* __fastcall DeferringDelete(void* self, void*, const unsigned int flags) {
    void** vtable = *static_cast<void***>(self);
    DeletingDestructorFn original = nullptr;
    for (std::size_t i = 0; i < g_deleterCount; ++i) {
        if (g_deleters[i].vtable == vtable) {
            original = g_deleters[i].original;
            break;
        }
    }
    if (original == nullptr) {
        return self;  // cannot happen: only patched vtables lead here
    }
    if (g_deferActive.load(std::memory_order_acquire) && !g_flushing &&
        GetCurrentThreadId() == g_mainThread) {
        if (g_deferredCount < kMaximumDeferred) {
            g_deferred[g_deferredCount++] = {self, original, flags};
            ++g_deferredTotal;
            return self;
        }
        ++g_deferredOverflow;  // falls through: deleted now
    }
    return original(self, nullptr, flags);
}

// The compiler's scalar deleting destructor:
//   push esi; mov esi,ecx; call ~T; test byte [esp+8],1; je +9; push esi;
//   call operator delete; add esp,4; mov eax,esi; pop esi; ret 4
bool IsDeletingDestructor(const unsigned char* code) noexcept {
    constexpr unsigned char head[] = {0x56, 0x8B, 0xF1, 0xE8};
    constexpr unsigned char middle[] = {0xF6, 0x44, 0x24, 0x08, 0x01, 0x74, 0x09, 0x56, 0xE8};
    constexpr unsigned char tail[] = {0x83, 0xC4, 0x04, 0x8B, 0xC6, 0x5E, 0xC2, 0x04, 0x00};
    return std::memcmp(code, head, sizeof(head)) == 0 &&
           std::memcmp(code + 8, middle, sizeof(middle)) == 0 &&
           std::memcmp(code + 21, tail, sizeof(tail)) == 0;
}

bool PatchDeleterSlot(void** vtable, const std::size_t slot) noexcept {
    void* const original = vtable[slot];
    if (original == reinterpret_cast<void*>(&DeferringDelete)) {
        return true;
    }
    DWORD old = 0;
    if (g_deleterCount >= g_deleters.size() ||
        !VirtualProtect(&vtable[slot], sizeof(void*), PAGE_READWRITE, &old)) {
        return false;
    }
    g_deleters[g_deleterCount++] = {vtable, reinterpret_cast<DeletingDestructorFn>(original)};
    vtable[slot] = reinterpret_cast<void*>(&DeferringDelete);
    VirtualProtect(&vtable[slot], sizeof(void*), old, &old);
    return true;
}

// Routes every way the main thread can delete the object's class through
// DeferringDelete. False (nothing patched) when the code is not what the
// compiler makes for a deleting destructor.
bool PatchDeleters(void* object) noexcept {
    void** const vtable = *static_cast<void***>(object);
    const auto* code = static_cast<const unsigned char*>(vtable[kDeletingDestructorSlot]);
    if (IsDeletingDestructor(code)) {
        return PatchDeleterSlot(vtable, kDeletingDestructorSlot);
    }
    // sub ecx,<offset of iRenderable in the class>; jmp <deleting destructor>
    if (code[0] != 0x81 || code[1] != 0xE9 || code[6] != 0xE9) {
        return false;
    }
    std::uint32_t offset = 0;
    std::int32_t jump = 0;
    std::memcpy(&offset, code + 2, sizeof(offset));
    std::memcpy(&jump, code + 7, sizeof(jump));
    const unsigned char* target = code + 11 + jump;
    if (offset == 0 || offset > 0x1000 || !IsDeletingDestructor(target)) {
        return false;
    }
    void** const primary = *reinterpret_cast<void***>(static_cast<unsigned char*>(object) - offset);
    constexpr std::size_t kPrimarySearch = 16;
    for (std::size_t slot = 0; slot < kPrimarySearch; ++slot) {
        if (primary[slot] == target && !PatchDeleterSlot(primary, slot)) {
            return false;
        }
    }
    // Without an entry there (lights: iLight's destructor is not virtual),
    // every virtual delete goes through the iRenderable part's thunk.
    return PatchDeleterSlot(vtable, kDeletingDestructorSlot);
}

PatchedVtable* EntryFor(void* self) noexcept {
    void** vtable = *static_cast<void***>(self);
    const std::size_t count = g_vtableCount.load(std::memory_order_acquire);
    for (std::size_t i = 0; i < count; ++i) {
        if (g_vtables[i].vtable == vtable) {
            return &g_vtables[i];
        }
    }
    return nullptr;
}

void* __fastcall ArenaGetBoundingVolume(void* self, void*) {
    const PatchedVtable* entry = EntryFor(self);
    if (entry == nullptr) {
        return nullptr;  // cannot happen: only patched vtables lead here
    }
    if (GetCurrentThreadId() == g_frameThread) {
        arena::Arena* front = g_store.Front();
        const arena::Slot* slot = front != nullptr ? front->Find(self) : nullptr;
        if (slot != nullptr && slot->bounds != nullptr) {
            ++g_counters.boundsHits;
            return slot->bounds;
        }
        // Static objects: their volumes were computed long ago.
        ++(slot != nullptr ? g_counters.boundsLive : g_counters.boundsStatic);
    }
    return entry->originalBounds(self, nullptr);
}

// An emitter's material follows its animation frame, which the tick changes:
// frames ask the copy.
void* __fastcall ArenaGetMaterial(void* self, void*) {
    const PatchedVtable* entry = EntryFor(self);
    if (entry == nullptr) {
        return nullptr;  // cannot happen: only patched vtables lead here
    }
    if (GetCurrentThreadId() == g_frameThread) {
        arena::Arena* front = g_store.Front();
        const arena::Slot* slot = front != nullptr ? front->Find(self) : nullptr;
        if (slot != nullptr && slot->proxy != nullptr) {
            return entry->originalMaterial(slot->proxy, nullptr);
        }
    }
    return entry->originalMaterial(self, nullptr);
}

transform::Matrix* __fastcall ArenaGetModelMatrix(void* self, void*, void* camera) {
    PatchedVtable* const entry = EntryFor(self);
    if (entry == nullptr) {
        return nullptr;  // cannot happen: only patched vtables lead here
    }
    const GetModelMatrixFn original = entry->original;
    const DWORD thread = GetCurrentThreadId();
    if (thread == g_buildThread) {
        transform::Matrix* live = original(self, nullptr, camera);
        arena::Arena* back = g_store.Back();
        arena::Slot* slot = live != nullptr && back != nullptr ? back->FindOrAdd(self) : nullptr;
        if (slot == nullptr) {
            return live;
        }
        if (camera != nullptr) {
            slot->rawModel = slot->model = *live;
            slot->hasModel = true;
            return &slot->model;
        }
        slot->rawNull = slot->modelNull = *live;
        slot->hasNull = true;
        return &slot->modelNull;
    }
    if (thread == g_frameThread) {
        arena::Arena* front = g_store.Front();
        arena::Slot* slot = front != nullptr ? front->Find(self) : nullptr;
        if (slot != nullptr && camera != nullptr && slot->hasModel) {
            ++g_counters.frameHits;
            return &slot->model;
        }
        if (slot != nullptr && camera == nullptr && slot->hasNull) {
            ++g_counters.frameHits;
            return &slot->modelNull;
        }
        transform::Matrix* const live = original(self, nullptr, camera);
        ++(live == nullptr ? g_counters.frameStatic : g_counters.frameMisses);
        if (live != nullptr) {
            entry->misses.fetch_add(1, std::memory_order_relaxed);
        }
        return live;
    }
    return original(self, nullptr, camera);
}

transform::Matrix* __fastcall ArenaGetInvModelMatrix(void* self, void*) {
    const DWORD thread = GetCurrentThreadId();
    if (g_enabled && thread == g_buildThread) {
        transform::Matrix* live = g_invOriginal(self, nullptr);
        arena::Arena* back = g_store.Back();
        arena::Slot* slot = live != nullptr && back != nullptr ? back->FindOrAdd(self) : nullptr;
        if (slot == nullptr) {
            return live;
        }
        slot->rawInverse = slot->inverse = *live;
        slot->hasInverse = true;
        return &slot->inverse;
    }
    if (g_enabled && thread == g_frameThread) {
        arena::Arena* front = g_store.Front();
        arena::Slot* slot = front != nullptr ? front->Find(self) : nullptr;
        if (slot != nullptr && slot->hasInverse) {
            ++g_counters.frameHits;
            return &slot->inverse;
        }
        transform::Matrix* const live = g_invOriginal(self, nullptr);
        ++(live == nullptr ? g_counters.frameStatic : g_counters.frameMisses);
        return live;
    }
    return g_invOriginal(self, nullptr);
}

bool IsHands(const void* entity) noexcept {
    for (const HandsMark& mark : g_hands) {
        if (mark.entity == entity && mark.serial == g_listSerial && entity != nullptr) {
            return true;
        }
    }
    return false;
}

// Marks the slots of the player's hands: the entities placed by the hands'
// update, their sub-meshes and what is attached to them.
void MarkHandsSlots(arena::Arena& back) noexcept {
    constexpr std::uintptr_t kSubMeshVtable = 0x64A3A8;
    constexpr std::ptrdiff_t kSubMeshOwner = 0x3FC;
    constexpr std::ptrdiff_t kEntityParent = 0x330;
    bool any = false;
    for (const HandsMark& mark : g_hands) {
        any = any || (mark.entity != nullptr && mark.serial == g_listSerial);
    }
    if (!any) {
        return;
    }
    for (std::size_t i = 0; i < back.Size(); ++i) {
        arena::Slot& slot = back.At(i);
        void* entity = const_cast<void*>(slot.object);
        for (int level = 0; entity != nullptr && level < 4 && !slot.hands; ++level) {
            slot.hands = IsHands(entity);
            const bool subMesh = detail::At<std::uintptr_t>(entity, 0) == kSubMeshVtable;
            entity = detail::At<void*>(entity, subMesh ? kSubMeshOwner : kEntityParent);
        }
    }
}

bool PatchVtable(void* object) noexcept {
    void** const vtable = *static_cast<void***>(object);
    const std::size_t count = g_vtableCount.load(std::memory_order_relaxed);
    if (count >= kMaximumVtables) {
        return false;
    }
    void* original = vtable[kGetModelMatrixSlot];
    if (original == reinterpret_cast<void*>(&ArenaGetModelMatrix)) {
        return true;
    }
    g_vtables[count].vtable = vtable;
    g_vtables[count].original = reinterpret_cast<GetModelMatrixFn>(original);
    g_vtables[count].originalBounds =
        reinterpret_cast<GetBoundingVolumeFn>(vtable[kGetBoundingVolumeSlot]);
    g_vtables[count].originalMaterial = reinterpret_cast<GetMaterialFn>(vtable[kGetMaterialSlot]);
    g_vtableCount.store(count + 1, std::memory_order_release);
    DWORD old = 0;
    if (!VirtualProtect(vtable, (kGetModelMatrixSlot + 1) * sizeof(void*), PAGE_READWRITE, &old)) {
        return false;
    }
    vtable[kGetModelMatrixSlot] = reinterpret_cast<void*>(&ArenaGetModelMatrix);
    if (EffectsEnabled()) {
        vtable[kGetMaterialSlot] = reinterpret_cast<void*>(&ArenaGetMaterial);
    }
    if (LightsEnabled() || EffectsEnabled()) {
        vtable[kGetBoundingVolumeSlot] = reinterpret_cast<void*>(&ArenaGetBoundingVolume);
    }
    VirtualProtect(vtable, (kGetModelMatrixSlot + 1) * sizeof(void*), old, &old);
    if (g_deferConfigured && !PatchDeleters(object)) {
        ++g_undeferrable;
        logger::Write(L"Render state: a class's deleting destructor was not recognized; its deletions are not deferred.");
    }
    wchar_t text[128];
    swprintf_s(text, L"Render state: GetModelMatrix of vtable 0x%08X routed through the arena (%u classes).",
               static_cast<unsigned>(reinterpret_cast<std::uintptr_t>(vtable)),
               static_cast<unsigned>(count + 1));
    logger::Write(text);
    return true;
}

} // namespace

void Configure(const bool enabled) noexcept { g_enabled = enabled; }

void MarkHandsEntity(const void* entity, const std::uint64_t tickSerial) noexcept {
    HandsMark* oldest = &g_hands[0];
    for (HandsMark& mark : g_hands) {
        if (mark.entity == entity) {
            mark.serial = tickSerial;
            return;
        }
        if (mark.serial < oldest->serial) {
            oldest = &mark;
        }
    }
    *oldest = {entity, tickSerial};
}

void CorrectHands(const transform::Matrix& correction) noexcept {
    arena::Arena* const front = Enabled() ? g_store.Front() : nullptr;
    if (front == nullptr) {
        return;
    }
    for (std::size_t i = 0; i < front->Size(); ++i) {
        arena::Slot& slot = front->At(i);
        if (!slot.hands) {
            continue;
        }
        transform::Matrix moved{};
        if (slot.hasModel && transform::Multiply(correction, slot.model, moved) &&
            transform::IsRigid(moved)) {
            slot.model = moved;
            ++g_counters.handsCorrected;
        }
        if (slot.hasNull && transform::Multiply(correction, slot.modelNull, moved) &&
            transform::IsRigid(moved)) {
            slot.modelNull = moved;
        }
        if (slot.hasInverse) {
            (void)transform::InverseRigid(slot.hasNull ? slot.modelNull : slot.model, slot.inverse);
        }
    }
}

bool Enabled() noexcept { return g_enabled && g_invOriginal != nullptr; }

void SetInvModelMatrixOriginal(void* trampoline) noexcept {
    g_invOriginal = reinterpret_cast<GetInvModelMatrixFn>(trampoline);
}

void* InvModelMatrixDetour() noexcept { return reinterpret_cast<void*>(&ArenaGetInvModelMatrix); }

void OnRenderListAdd(void* object) noexcept {
    if (!Enabled() || object == nullptr) {
        return;
    }
    void** vtable = *static_cast<void***>(object);
    const std::size_t count = g_vtableCount.load(std::memory_order_relaxed);
    for (std::size_t i = 0; i < count; ++i) {
        if (g_vtables[i].vtable == vtable) {
            return;
        }
    }
    if (!PatchVtable(object)) {
        logger::Write(L"Render state: a renderable class could not be routed through the arena.");
    }
}

void ConfigureDeferredDeletes(const bool enabled) noexcept { g_deferConfigured = enabled; }

void SetDeferredDeletesActive(const bool active) noexcept {
    if (!g_deferConfigured) {
        return;
    }
    g_mainThread = GetCurrentThreadId();
    g_deferActive.store(active, std::memory_order_release);
    if (!active) {
        detail::DropGui();
        FlushDeferredDeletes();
    }
}

void FlushDeferredDeletes() noexcept {
    detail::FlushDestroyedGui();
    if (g_deferredCount == 0 || g_flushing) {
        return;
    }
    g_flushing = true;
    // Deleting one object may delete others (a mesh its sub-meshes): those
    // run at once (g_flushing).
    for (std::size_t i = 0; i < g_deferredCount; ++i) {
        g_deferred[i].destroy(g_deferred[i].object, nullptr, g_deferred[i].flags);
    }
    g_deferredCount = 0;
    g_flushing = false;
}

void BeginRenderList(const std::uint64_t tickSerial) noexcept {
    if (!Enabled()) {
        return;
    }
    g_store.BeginBuild(tickSerial);
    g_bounds[static_cast<std::size_t>(g_store.BackIndex())].used = 0;
    g_listSerial = tickSerial;
    g_buildThread = GetCurrentThreadId();
    detail::BeginSkinning();
}

void FinishRenderList() noexcept {
    if (!Enabled()) {
        return;
    }
    g_buildThread = 0;
    if (arena::Arena* back = g_store.Back()) {
        g_counters.slots += back->Size();
        g_counters.overflows += back->Overflows();
        MarkHandsSlots(*back);
    }
}

void PublishRenderList() noexcept {
    detail::PublishLists();
    detail::PublishGui();
    if (!Enabled()) {
        return;
    }
    g_store.Publish();
    detail::PublishLights();
    detail::PublishEffects();
    detail::PublishSkinning();
    detail::PublishGlow();
    ++g_counters.lists;
}

void BeginFrame(const clock::Sample& sample) noexcept {
    if (!Enabled()) {
        return;
    }
    g_frameThread = GetCurrentThreadId();
    const arena::FrameResult result = g_store.Interpolate(sample);
    detail::BeginLightFrame(sample);
    ++g_counters.frames;
    g_counters.interpolated += result.interpolated;
    g_counters.unchanged += result.unchanged;
    g_counters.snapped += result.snapped;
    if (!result.serialsMatch) {
        ++g_counters.mismatchFrames;
    }
}

void EndFrame() noexcept { g_frameThread = 0; }

namespace detail {

bool DeferringDeletes() noexcept {
    return g_deferActive.load(std::memory_order_acquire) && GetCurrentThreadId() == g_mainThread;
}

bool DeferralConfigured() noexcept { return g_deferConfigured; }

bool OnListThread() noexcept { return GetCurrentThreadId() == g_buildThread; }

bool IsHandsEntity(const void* entity) noexcept { return IsHands(entity); }

bool OnFrameThread() noexcept { return GetCurrentThreadId() == g_frameThread; }

std::uint64_t ListTickSerial() noexcept { return g_listSerial; }

void* EvaluateBoundingVolume(void* renderable) noexcept {
    // Off the frame thread the patched getter is the class's own.
    void** const vtable = *static_cast<void***>(renderable);
    void* const bounds =
        reinterpret_cast<GetBoundingVolumeFn>(vtable[kGetBoundingVolumeSlot])(renderable, nullptr);
    if (bounds != nullptr) {
        reinterpret_cast<UpdateSizeFn>(kUpdateSize)(bounds, nullptr);
    }
    return bounds;
}

arena::Slot* CaptureWorldMatrix(void* renderable) noexcept {
    arena::Arena* const back = g_store.Back();
    if (back == nullptr || EntryFor(renderable) == nullptr) {
        return nullptr;
    }
    // The getters store what they return (this is the list-building thread).
    (void)ArenaGetModelMatrix(renderable, nullptr, nullptr);
    (void)ArenaGetInvModelMatrix(renderable, nullptr);
    arena::Slot* const slot = back->Find(renderable);
    return slot != nullptr && slot->hasNull ? slot : nullptr;
}

bool InBackArena(const void* matrix) noexcept {
    const arena::Arena* const back = g_store.Back();
    return back != nullptr && back->Contains(matrix);
}

transform::Matrix* OriginalModelMatrix(void* renderable, void* camera) noexcept {
    const PatchedVtable* const entry = EntryFor(renderable);
    return entry != nullptr ? entry->original(renderable, nullptr, camera) : nullptr;
}

void CaptureCaster(void* renderable) noexcept {
    arena::Arena* const back = g_store.Back();
    if (back == nullptr || renderable == nullptr) {
        return;
    }
    OnRenderListAdd(renderable);  // routes its class, if no list had one yet
    void** const vtable = *static_cast<void***>(renderable);
    if (vtable[kGetModelMatrixSlot] != reinterpret_cast<void*>(&ArenaGetModelMatrix)) {
        return;
    }
    arena::Slot* slot = back->FindOrAdd(renderable);
    if (slot == nullptr) {
        return;
    }
    if (slot->bounds != nullptr) {
        return;  // another light's caster already
    }
    // The getters store what they return (this is the list-building thread).
    (void)ArenaGetModelMatrix(renderable, nullptr, nullptr);
    (void)ArenaGetInvModelMatrix(renderable, nullptr);
    const void* const live = EvaluateBoundingVolume(renderable);
    if (live == nullptr) {
        return;
    }
    BoundsPool& pool = g_bounds[static_cast<std::size_t>(g_store.BackIndex())];
    if (pool.used == pool.items.size()) {
        pool.items.push_back(std::make_unique<BoundsCopy>());
    }
    BoundsCopy& copy = *pool.items[pool.used++];
    std::memcpy(copy.bytes.data(), live, kBoundsBytes);
    const std::array<void*, 3> vector = {copy.points.data(), copy.points.data(),
                                         copy.points.data() + copy.points.size()};
    std::memcpy(copy.bytes.data() + kBoundsPoints + 4, vector.data(), sizeof(vector));
    slot->bounds = copy.bytes.data();
}

void BuildBounds() noexcept {
    arena::Arena* const back = LightsEnabled() || EffectsEnabled() ? g_store.Back() : nullptr;
    if (back == nullptr) {
        return;
    }
    const std::size_t count = back->Size();  // what is added meanwhile has bounds
    for (std::size_t i = 0; i < count; ++i) {
        CaptureCaster(const_cast<void*>(back->At(i).object));
    }
}

} // namespace detail

bool BoundingVolumeCodeMatches() noexcept {
    return std::memcmp(reinterpret_cast<const void*>(kUpdateSize), kUpdateSizeCode.data(),
                       kUpdateSizeCode.size()) == 0;
}

std::wstring ReportLine() {
    std::wostringstream line;
    line << L"Render state: arena lists=" << g_counters.lists << L" (mean "
         << (g_counters.lists ? g_counters.slots / g_counters.lists : 0) << L" slots, overflows "
         << g_counters.overflows << L"), frames=" << g_counters.frames
         << L" (serial mismatch " << g_counters.mismatchFrames << L"), per frame interpolated/unchanged/snapped="
         << (g_counters.frames ? g_counters.interpolated / g_counters.frames : 0) << L"/"
         << (g_counters.frames ? g_counters.unchanged / g_counters.frames : 0) << L"/"
         << (g_counters.frames ? g_counters.snapped / g_counters.frames : 0)
         << L", frame getter hits=" << g_counters.frameHits << L" misses=" << g_counters.frameMisses
         << L" static=" << g_counters.frameStatic << L", deferred deletes=" << g_deferredTotal
         << L" (overflow " << g_deferredOverflow << L", unrecognized classes " << g_undeferrable << L")";
    line << L", bounds copies/static/live=" << g_counters.boundsHits << L"/" << g_counters.boundsStatic << L"/"
         << g_counters.boundsLive
         << L", live matrices by class:";
    for (std::size_t i = 0; i < g_vtableCount.load(std::memory_order_acquire); ++i) {
        if (const std::uint32_t misses = g_vtables[i].misses.exchange(0)) {
            line << L" " << std::hex << reinterpret_cast<std::uintptr_t>(g_vtables[i].vtable)
                 << std::dec << L"x" << misses;
        }
    }
    line << detail::LightsReport() << detail::EffectsReport() << detail::SkinningReport()
         << detail::GuiReport()
         << L"; hands slots moved by the mouse preview=" << g_counters.handsCorrected;
    g_deferredTotal = 0;
    g_counters = {};
    return line.str();
}

} // namespace pofps::render_state
