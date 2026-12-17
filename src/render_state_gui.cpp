// The GUI queue and the item glow (render-thread plan, Phase 5).
//
// The game queues its 2D drawing in cUpdater::OnDraw, which walks game state:
// in play it now runs once per tick on the main thread. What it left in the
// graphics drawer's set is copied and the set emptied; each frame puts the
// copies into a stand-in drawer of its own and has the engine draw that, with
// what hangs at the pointer moved to the frame's pointer position.
//
// The glow on items (cMapHandler::RenderItemEffect, inside the scene render)
// walks the map's item list. With the render list the main thread notes the
// glowing items; frames run the same engine code on a stand-in map handler
// that holds only them, drawn with the frame's camera and matrices.
//
// This covers the game's play state only (the updater container that holds the
// map handler). Menus, intro and loading screens draw as they did before, with
// the world lock held.

#include "render_state.h"
#include "render_state_internal.h"

#include "guarded_memory.h"
#include "logger.h"
#include "matrix_arena.h"

#include <Windows.h>
#include <intrin.h>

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

// cGraphicsDrawer.
constexpr std::uintptr_t kDrawSized = 0x4CE1A0;   // DrawGfxObject(object, pos, size, color, flips, angle)
constexpr std::uintptr_t kDrawPlain = 0x4CE270;   // DrawGfxObject(object, pos)
constexpr std::uintptr_t kDestroyObject = 0x4CDE80;
constexpr std::uintptr_t kDrawAll = 0x4CD4F0;
constexpr std::uintptr_t kSetInsert = 0x4CE000;
constexpr std::uintptr_t kSetEraseTree = 0x4CC9A0;
constexpr std::uintptr_t kSetNewNode = 0x4CCA80;
// cMapHandler::RenderItemEffect, iEntity3D::GetWorldMatrix,
// cCamera3D::GetViewMatrix.
constexpr std::uintptr_t kRenderItemEffect = 0x471A20;
constexpr std::uintptr_t kGetWorldMatrix = 0x4A6740;
constexpr std::uintptr_t kGetViewMatrix = 0x4E41C0;
constexpr std::uintptr_t kMapHandlerVtable = 0x644D78;
constexpr std::uintptr_t kMeshEntityVtable = 0x649870;

struct Code {
    std::uintptr_t address;
    std::array<std::uint8_t, 10> bytes;
};
constexpr std::array<Code, 10> kCode = {{
    {kDrawSized, {0x83, 0xEC, 0x3C, 0x56, 0x8B, 0x74, 0x24, 0x44, 0x8A, 0x46}},
    {kDrawPlain, {0x83, 0xEC, 0x3C, 0x56, 0x8B, 0x74, 0x24, 0x44, 0x8A, 0x46}},
    {kDestroyObject, {0x8B, 0x44, 0x24, 0x04, 0x50, 0x83, 0xC1, 0x18, 0x51, 0xE8}},
    {kDrawAll, {0x81, 0xEC, 0x6C, 0x01, 0x00, 0x00, 0x53, 0x55, 0x56, 0x57}},
    {kSetInsert, {0x51, 0x53, 0x8B, 0x5C, 0x24, 0x10, 0x55, 0x56, 0x57, 0x8B}},
    {kSetEraseTree, {0x53, 0x56, 0x57, 0x8B, 0x7C, 0x24, 0x10, 0x8A, 0x47, 0x41}},
    {kSetNewNode, {0x6A, 0x44, 0xE8, 0xE1, 0x6D, 0x0F, 0x00, 0x83, 0xC4, 0x04}},
    {kRenderItemEffect, {0x6A, 0xFF, 0x68, 0xB5, 0x62, 0x60, 0x00, 0x64, 0xA1, 0x00}},
    {kGetWorldMatrix, {0x56, 0x8B, 0xF1, 0xE8, 0x08, 0xFF, 0xFF, 0xFF, 0x8D, 0x46}},
    {kGetViewMatrix, {0x81, 0xEC, 0x8C, 0x00, 0x00, 0x00, 0x53, 0x55, 0x8B, 0xE9}},
}};

// The calls that draw at the pointer: the crosshair or carried item in
// cPlayer::OnDraw, the dragged item in cInventory::OnDraw.
constexpr std::array<std::uintptr_t, 4> kPointerReturns = {0x48421F, 0x48429A, 0x4842D9, 0x453126};
// This one also draws the fixed centre cross (crosshair state "none").
constexpr std::uintptr_t kCrosshairReturn = 0x4843D7;
constexpr std::ptrdiff_t kPlayerCrosshairState = 0x2F0;
constexpr std::int32_t kCrosshairNone = 10;

// cInit, cUpdater (a std::map node's value: a std::list), cMapHandler, cGameItem.
constexpr std::ptrdiff_t kInitFlashItems = 0x114;
constexpr std::ptrdiff_t kInitMapHandler = 0x184;
constexpr std::ptrdiff_t kInitPlayer = 0x18C;
constexpr std::ptrdiff_t kUpdaterCurrent = 0x2C;
constexpr std::ptrdiff_t kHandlerInit = 0x28;
constexpr std::ptrdiff_t kHandlerScene = 0x2C;
constexpr std::ptrdiff_t kHandlerItems = 0x148;
constexpr std::ptrdiff_t kItemActive = 0x08;
constexpr std::ptrdiff_t kItemMesh = 0x184;
constexpr std::ptrdiff_t kItemFlash = 0x230;
constexpr std::ptrdiff_t kSceneCamera = 0x64;
constexpr std::ptrdiff_t kWorldMatrix = 0x74;
constexpr std::size_t kMeshBytes = 0x518;
constexpr std::size_t kMaximumItems = 4096;
// cLowLevelGraphicsSDL vtable.
constexpr std::size_t kSetMatrixSlot = 0x6C / 4;
constexpr std::size_t kSetTextureSlot = 0xDC / 4;
constexpr std::size_t kSetBlendActiveSlot = 0xF0 / 4;

struct DrawNode {  // a node of the drawer's std::multiset (VC7.1)
    DrawNode* left;
    DrawNode* parent;
    DrawNode* right;
    struct Value {
        void* object;
        float x, y, z;
        std::array<std::uint8_t, 0x24> rest;  // size, color, flips, angle
    } value;
    std::uint8_t color;
    std::uint8_t isNil;
};
static_assert(offsetof(DrawNode, value) == 0x0C && offsetof(DrawNode, isNil) == 0x41);
struct DrawSet {
    std::uint32_t allocator;
    DrawNode* head;
    std::uint32_t size;
};
struct Drawer {
    void* lowLevel;
    void* materials;
    void* resources;
    DrawSet queue;
    std::array<std::uint8_t, 0x18> rest;
};
static_assert(offsetof(Drawer, queue) == 0x0C && sizeof(Drawer) == 0x30);

struct ListNode {  // std::list
    ListNode* next;
    ListNode* previous;
    void* value;
};

using DrawSizedFn = void(__fastcall*)(Drawer* self, void*, void* object, const float* position,
                                      const float* size, const float* color, bool flipH, bool flipV,
                                      float angle);
using DrawPlainFn = void(__fastcall*)(Drawer* self, void*, void* object, const float* position);
using DestroyObjectFn = void(__fastcall*)(Drawer* self, void*, void* object);
using NoArgFn = void(__fastcall*)(void* self, void*);
using InsertFn = void(__fastcall*)(DrawSet* set, void*, void* result, const DrawNode::Value* value);
using EraseTreeFn = void(__fastcall*)(DrawSet* set, void*, DrawNode* root);
using NewNodeFn = DrawNode*(__fastcall*)(DrawSet* set, void*);
using GetMatrixFn = transform::Matrix*(__fastcall*)(void* self, void*);
using SetMatrixFn = void(__fastcall*)(void* self, void*, int type, const transform::Matrix* matrix);
using SetTextureFn = void(__fastcall*)(void* self, void*, unsigned int unit, void* texture);
using SetFlagFn = void(__fastcall*)(void* self, void*, bool active);

DrawSizedFn g_drawSized = nullptr;
DrawPlainFn g_drawPlain = nullptr;
DestroyObjectFn g_destroyObject = nullptr;

struct Entry {
    DrawNode::Value value{};
    bool pointer = false;
};
struct Queue {
    std::vector<Entry> entries;
    GuiCursor cursor{};
    Drawer drawer{};  // the game's, for the stand-in (its set is not used)
};
struct Mark {
    void* object;
    float x, y, z;
};
struct Destroyed {
    Drawer* drawer;
    void* object;
};

bool g_enabled = false;
std::array<Queue, 2> g_queues{};
int g_front = -1;              // -1: frames run OnDraw themselves
int g_next = -1;               // what PublishGui makes the front
DWORD g_collectThread = 0;     // the main thread, while OnDraw fills the queue
void* g_player = nullptr;
Drawer* g_drawer = nullptr;    // the game's
std::vector<Mark> g_marks;
std::vector<Destroyed> g_destroyed;
Drawer g_standIn{};
float g_shiftX = 0.0F;
float g_shiftY = 0.0F;

struct GlowItem {
    alignas(4) std::array<std::uint8_t, kMeshBytes> mesh{};
    float flash = 0.0F;
    arena::Slot* slot = nullptr;  // null: drawn where the tick left it
};
struct GlowSet {
    std::vector<std::unique_ptr<GlowItem>> items;  // never shrinks
    std::size_t used = 0;
};
std::array<GlowSet, 2> g_glow{};
int g_glowFront = -1;
bool g_glowBuilt = false;
void* g_init = nullptr;

struct Counters {
    std::uint64_t builds = 0;
    std::uint64_t entries = 0;
    std::uint64_t pointers = 0;
    std::uint64_t replays = 0;
    std::uint64_t shifted = 0;
    std::uint64_t destroyed = 0;
    std::uint64_t glowItems = 0;
    std::uint64_t glowLists = 0;
    std::uint64_t glowTickMatrices = 0;
};
Counters g_counters{};

DrawNode* NextNode(DrawNode* node) noexcept {
    if (node->right->isNil == 0) {
        node = node->right;
        while (node->left->isNil == 0) {
            node = node->left;
        }
        return node;
    }
    DrawNode* parent = node->parent;
    while (parent->isNil == 0 && node == parent->right) {
        node = parent;
        parent = parent->parent;
    }
    return parent;
}

void ClearSet(DrawSet& set) noexcept {
    // As cGraphicsDrawer::DrawAll ends.
    DrawNode* const head = set.head;
    reinterpret_cast<EraseTreeFn>(kSetEraseTree)(&set, nullptr, head->parent);
    head->parent = head;
    set.size = 0;
    head->left = head;
    head->right = head;
}

void NoteDraw(Drawer* drawer, void* object, const float* position, const void* caller) noexcept {
    if (GetCurrentThreadId() != g_collectThread) {
        return;
    }
    g_drawer = drawer;
    const auto address = reinterpret_cast<std::uintptr_t>(caller);
    bool atPointer = false;
    for (const std::uintptr_t candidate : kPointerReturns) {
        atPointer = atPointer || candidate == address;
    }
    if (address == kCrosshairReturn && g_player != nullptr) {
        atPointer = At<std::int32_t>(g_player, kPlayerCrosshairState) != kCrosshairNone;
    }
    if (atPointer) {
        g_marks.push_back({object, position[0], position[1], position[2]});
    }
}

void __fastcall DrawSizedDetour(Drawer* self, void*, void* object, const float* position,
                                const float* size, const float* color, const bool flipH,
                                const bool flipV, const float angle) {
    NoteDraw(self, object, position, _ReturnAddress());
    g_drawSized(self, nullptr, object, position, size, color, flipH, flipV, angle);
}

void __fastcall DrawPlainDetour(Drawer* self, void*, void* object, const float* position) {
    NoteDraw(self, object, position, _ReturnAddress());
    g_drawPlain(self, nullptr, object, position);
}

void __fastcall DestroyObjectDetour(Drawer* self, void*, void* object) {
    if (object != nullptr && DeferringDeletes()) {
        g_destroyed.push_back({self, object});  // the published queue may draw it
        ++g_counters.destroyed;
        return;
    }
    g_destroyObject(self, nullptr, object);
}

bool InPlay(void* updater, void* init) noexcept {
    void* handler = nullptr;
    void* container = nullptr;
    ListNode* head = nullptr;
    std::uintptr_t vtable = 0;
    if (updater == nullptr || init == nullptr ||
        !memory::TryReadAt(init, kInitMapHandler, handler) || handler == nullptr ||
        !memory::TryReadAt(handler, 0, vtable) || vtable != kMapHandlerVtable ||
        !memory::TryReadAt(updater, kUpdaterCurrent, container) || container == nullptr ||
        !memory::TryReadAt(container, 4, head) || head == nullptr) {
        return false;
    }
    for (ListNode* node = head->next; node != head; node = node->next) {
        if (node->value == handler) {
            return true;
        }
    }
    return false;
}

bool MakeStandIn() noexcept {
    if (g_standIn.queue.head != nullptr) {
        return true;
    }
    DrawNode* const head = reinterpret_cast<NewNodeFn>(kSetNewNode)(&g_standIn.queue, nullptr);
    if (head == nullptr) {
        return false;
    }
    head->isNil = 1;
    head->left = head->parent = head->right = head;
    g_standIn.queue.head = head;
    g_standIn.queue.size = 0;
    return true;
}

void InsertQueue(DrawSet& set, const Queue& queue) noexcept {
    const auto insert = reinterpret_cast<InsertFn>(kSetInsert);
    for (const Entry& entry : queue.entries) {
        DrawNode::Value value = entry.value;
        if (entry.pointer) {
            value.x += g_shiftX;
            value.y += g_shiftY;
        }
        std::array<void*, 2> result{};
        insert(&set, nullptr, result.data(), &value);
    }
}

} // namespace

bool ConfigureGui(const bool enabled) noexcept {
    g_enabled = false;
    if (!enabled || !ListsEnabled() || !CameraProxyEnabled()) {
        return false;
    }
    for (const Code& code : kCode) {
        if (std::memcmp(reinterpret_cast<const void*>(code.address), code.bytes.data(),
                        code.bytes.size()) != 0) {
            logger::Write(L"Render state: the GUI drawer's code differs from this build's.");
            return false;
        }
    }
    g_enabled = true;
    return true;
}

bool GuiEnabled() noexcept { return g_enabled; }

std::array<Hook, 3> GuiHooks() noexcept {
    return {{
        {reinterpret_cast<void*>(kDrawSized), reinterpret_cast<void*>(&DrawSizedDetour),
         reinterpret_cast<void**>(&g_drawSized), L"cGraphicsDrawer::DrawGfxObject (sized)"},
        {reinterpret_cast<void*>(kDrawPlain), reinterpret_cast<void*>(&DrawPlainDetour),
         reinterpret_cast<void**>(&g_drawPlain), L"cGraphicsDrawer::DrawGfxObject"},
        {reinterpret_cast<void*>(kDestroyObject), reinterpret_cast<void*>(&DestroyObjectDetour),
         reinterpret_cast<void**>(&g_destroyObject), L"cGraphicsDrawer::DestroyGfxObject"},
    }};
}

void SetGameInit(void* init) noexcept { g_init = init; }

bool BuildGui(void* updater, const UpdaterDrawFn onDraw, const GuiCursor& cursor) noexcept {
    if (!g_enabled || !InPlay(updater, g_init) || !MakeStandIn()) {
        g_next = -1;
        return false;
    }
    const int back = g_front == 0 ? 1 : 0;
    Queue& queue = g_queues[static_cast<std::size_t>(back)];
    queue.entries.clear();
    queue.cursor = cursor;
    g_marks.clear();
    g_player = nullptr;
    (void)memory::TryReadAt(g_init, kInitPlayer, g_player);
    g_collectThread = GetCurrentThreadId();
    onDraw(updater);
    g_collectThread = 0;
    if (g_drawer != nullptr) {
        DrawSet& set = g_drawer->queue;
        for (DrawNode* node = set.head->left; node != set.head; node = NextNode(node)) {
            Entry entry{node->value, false};
            for (const Mark& mark : g_marks) {
                entry.pointer = entry.pointer ||
                                (mark.object == entry.value.object && mark.x == entry.value.x &&
                                 mark.y == entry.value.y && mark.z == entry.value.z);
            }
            g_counters.pointers += entry.pointer ? 1U : 0U;
            queue.entries.push_back(entry);
        }
        ClearSet(set);
        queue.drawer = *g_drawer;
    }
    g_next = back;
    ++g_counters.builds;
    g_counters.entries += queue.entries.size();
    return true;
}

const GuiCursor* FrontGuiCursor() noexcept {
    return g_front < 0 ? nullptr : &g_queues[static_cast<std::size_t>(g_front)].cursor;
}

void SetGuiPointerShift(const float x, const float y) noexcept {
    g_shiftX = x;
    g_shiftY = y;
    g_counters.shifted += x != 0.0F || y != 0.0F ? 1U : 0U;
}

void QueueGuiForGame() noexcept {
    if (g_front >= 0 && g_drawer != nullptr) {
        InsertQueue(g_drawer->queue, g_queues[static_cast<std::size_t>(g_front)]);
    }
}

namespace detail {

bool GuiPublished() noexcept { return g_front >= 0; }

void PublishGui() noexcept {
    g_front = g_next;
    if (g_front < 0) {
        return;
    }
    const Drawer& drawer = g_queues[static_cast<std::size_t>(g_front)].drawer;
    if (drawer.lowLevel != nullptr) {
        DrawNode* const head = g_standIn.queue.head;
        g_standIn = drawer;
        g_standIn.queue = {drawer.queue.allocator, head, 0};
    }
}

void DropGui() noexcept { g_front = g_next = -1; }

void FlushDestroyedGui() noexcept {
    for (const Destroyed& entry : g_destroyed) {
        g_destroyObject(entry.drawer, nullptr, entry.object);
    }
    g_destroyed.clear();
}

void DrawGui() noexcept {
    if (g_front < 0 || g_drawer == nullptr) {
        return;
    }
    InsertQueue(g_standIn.queue, g_queues[static_cast<std::size_t>(g_front)]);
    reinterpret_cast<NoArgFn>(kDrawAll)(&g_standIn, nullptr);  // empties the set
    ++g_counters.replays;
}

void BuildGlow() noexcept {
    if (!g_enabled) {
        return;
    }
    const int back = g_glowFront == 0 ? 1 : 0;
    GlowSet& set = g_glow[static_cast<std::size_t>(back)];
    set.used = 0;
    g_glowBuilt = true;
    ++g_counters.glowLists;
    void* handler = nullptr;
    std::uintptr_t vtable = 0;
    std::uint8_t flashItems = 0;
    ListNode* head = nullptr;
    if (g_init == nullptr || !memory::TryReadAt(g_init, kInitFlashItems, flashItems) ||
        flashItems == 0 || !memory::TryReadAt(g_init, kInitMapHandler, handler) ||
        handler == nullptr || !memory::TryReadAt(handler, 0, vtable) ||
        vtable != kMapHandlerVtable || !memory::TryReadAt(handler, kHandlerItems, head) ||
        head == nullptr) {
        return;
    }
    std::size_t walked = 0;
    for (ListNode* node = head->next; node != head && walked < kMaximumItems;
         node = node->next, ++walked) {
        void* const item = node->value;
        const float flash = At<float>(item, kItemFlash);
        void* const mesh = At<void*>(item, kItemMesh);
        if (At<std::uint8_t>(item, kItemActive) == 0 || !(flash > 0.0F) || mesh == nullptr ||
            At<std::uintptr_t>(mesh, 0) != kMeshEntityVtable) {
            continue;
        }
        if (set.used == set.items.size()) {
            set.items.push_back(std::make_unique<GlowItem>());
        }
        GlowItem& glow = *set.items[set.used++];
        glow.flash = flash;
        const transform::Matrix world =
            *reinterpret_cast<GetMatrixFn>(kGetWorldMatrix)(mesh, nullptr);
        OnRenderListAdd(mesh);  // routes its class, if no list had one yet
        glow.slot = CaptureWorldMatrix(mesh);
        if (glow.slot != nullptr &&
            std::memcmp(&glow.slot->rawNull, &world, sizeof(world)) != 0) {
            glow.slot = nullptr;
        }
        g_counters.glowTickMatrices += glow.slot == nullptr ? 1U : 0U;
        std::memcpy(glow.mesh.data(), mesh, kMeshBytes);
        ++g_counters.glowItems;
    }
}

void PublishGlow() noexcept {
    g_glowFront = g_glowBuilt ? (g_glowFront == 0 ? 1 : 0) : -1;
    g_glowBuilt = false;
}

void DrawPostScene(void* lowLevel, void* camera) noexcept {
    // cPlayer::OnPostSceneDraw leaves this state, cMapHandler's draws the glow
    // and sets the matrix again.
    auto** const vtable = *static_cast<void***>(lowLevel);
    const auto setMatrix = reinterpret_cast<SetMatrixFn>(vtable[kSetMatrixSlot]);
    const auto getView = reinterpret_cast<GetMatrixFn>(kGetViewMatrix);
    setMatrix(lowLevel, nullptr, 0, getView(camera, nullptr));
    reinterpret_cast<SetTextureFn>(vtable[kSetTextureSlot])(lowLevel, nullptr, 0, nullptr);
    reinterpret_cast<SetFlagFn>(vtable[kSetBlendActiveSlot])(lowLevel, nullptr, false);
    if (g_glowFront < 0 || g_glow[static_cast<std::size_t>(g_glowFront)].used == 0) {
        return;
    }
    GlowSet& set = g_glow[static_cast<std::size_t>(g_glowFront)];
    struct Item {
        alignas(4) std::array<std::uint8_t, kItemFlash + 4> bytes{};
        ListNode node{};
    };
    static std::vector<Item> items;
    items.resize(set.used);
    ListNode head{&head, &head, nullptr};
    for (std::size_t i = 0; i < set.used; ++i) {
        GlowItem& glow = *set.items[i];
        if (glow.slot != nullptr) {
            std::memcpy(glow.mesh.data() + kWorldMatrix, &glow.slot->modelNull,
                        sizeof(transform::Matrix));
        }
        Item& item = items[i];
        At<std::uint8_t>(item.bytes.data(), kItemActive) = 1;
        At<void*>(item.bytes.data(), kItemMesh) = glow.mesh.data();
        At<float>(item.bytes.data(), kItemFlash) = glow.flash;
        item.node = {&head, head.previous, item.bytes.data()};
        head.previous->next = &item.node;
        head.previous = &item.node;
    }
    alignas(4) std::array<std::uint8_t, kSceneCamera + 4> scene{};
    At<void*>(scene.data(), kSceneCamera) = camera;
    alignas(4) std::array<std::uint8_t, kHandlerItems + 4> handler{};
    At<void*>(handler.data(), kHandlerInit) = g_init;
    At<void*>(handler.data(), kHandlerScene) = scene.data();
    At<ListNode*>(handler.data(), kHandlerItems) = &head;
    reinterpret_cast<NoArgFn>(kRenderItemEffect)(handler.data(), nullptr);
    setMatrix(lowLevel, nullptr, 0, getView(camera, nullptr));
}

std::wstring GuiReport() {
    if (!g_enabled) {
        return {};
    }
    std::wostringstream line;
    line << L"; GUI queues=" << g_counters.builds << L" (mean "
         << (g_counters.builds ? g_counters.entries / g_counters.builds : 0)
         << L" entries, at the pointer " << g_counters.pointers << L"), drawn by frames="
         << g_counters.replays << L" (pointer moved " << g_counters.shifted
         << L"), deferred object deletes=" << g_counters.destroyed << L"; glow lists="
         << g_counters.glowLists << L" items=" << g_counters.glowItems
         << L" (not interpolated " << g_counters.glowTickMatrices << L")";
    g_counters = {};
    return line.str();
}

} // namespace detail
} // namespace pofps::render_state
