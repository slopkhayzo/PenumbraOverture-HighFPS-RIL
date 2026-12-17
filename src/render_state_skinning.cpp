// Skinning in the frame (render-thread plan, Phase 4).
//
// The engine skins a visible animated mesh when the render list is built:
// cMeshEntity::UpdateGraphics computes its bone matrices, and
// cSubMeshEntity::UpdateGraphics writes the skinned vertices, uploads them and
// rebuilds the triangles its shadows use. The main thread keeps the first part;
// instead of the second it copies the bone matrices and the two objects. Frames
// run the engine's skinning on the copies, with bone matrices interpolated
// between the last two ticks, so only frames write the skinned geometry.

#include "render_state.h"
#include "render_state_internal.h"

#include "guarded_memory.h"
#include "pose_interpolation.h"

#include <Windows.h>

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
constexpr std::uintptr_t kSubMeshVtable = 0x64A3A8;
constexpr std::uintptr_t kMeshVtable = 0x649870;
constexpr std::uintptr_t kSubMeshUpdateGraphics = 0x4E6CA0;
constexpr std::uintptr_t kMeshUpdateGraphics = 0x4DACC0;
constexpr std::size_t kUpdateGraphicsSlot = 20;
// push <size>; call operator new, where the two are made.
constexpr std::uintptr_t kSubMeshSize = 0x4DDCB0;
constexpr std::uintptr_t kMeshSize = 0x4A33BA;
constexpr std::size_t kSubMeshBytes = 0x42C;
constexpr std::size_t kMeshBytes = 0x518;
// cSubMeshEntity.
constexpr std::ptrdiff_t kOwner = 0x3FC;
constexpr std::ptrdiff_t kDynamicBuffer = 0x40C;
// cMeshEntity.
constexpr std::ptrdiff_t kBonesBegin = 0x46C;
constexpr std::ptrdiff_t kBonesEnd = 0x470;
constexpr std::ptrdiff_t kBonesCapacity = 0x474;
constexpr std::ptrdiff_t kSkeletonPhysics = 0x478;
constexpr std::ptrdiff_t kSkeletonPhysicsSleeping = 0x484;

struct Mesh {
    alignas(4) std::array<std::uint8_t, kMeshBytes> bytes{};
    void* live = nullptr;
    bool hands = false;
    bool ragdoll = false;
    bool unchanged = false;  // the same pose as a tick earlier
    std::uint64_t shownFrame = 0;
    pose::Pose raw{};
    pose::Pose shown{};
};

struct SubMesh {
    alignas(4) std::array<std::uint8_t, kSubMeshBytes> bytes{};
    void* live = nullptr;
    Mesh* mesh = nullptr;
    bool settled = false;  // the vertex buffer holds exactly the raw pose
};

struct SkinSet {
    std::vector<std::unique_ptr<Mesh>> meshes;  // never shrink; addresses stay
    std::vector<std::unique_ptr<SubMesh>> subMeshes;
    std::size_t meshCount = 0;
    std::size_t subMeshCount = 0;
    std::uint64_t serial = 0;
    std::uint64_t olderSerial = 0;
    bool carried = false;
};

using UpdateGraphicsFn = void(__fastcall*)(void* self, void*, void* camera, float frameTime,
                                           void* renderList);

bool g_skinning = false;
UpdateGraphicsFn g_updateGraphics = nullptr;
std::array<SkinSet, 3> g_sets{};  // shown, the one before it, being built
int g_front = -1;
int g_previous = -1;
int g_back = -1;
std::uint64_t g_frame = 0;

struct Counters {
    std::uint64_t lists = 0;
    std::uint64_t meshes = 0;
    std::uint64_t subMeshes = 0;
    std::uint64_t left = 0;  // sub-meshes left to the engine
    std::uint64_t frames = 0;
    std::uint64_t mismatchFrames = 0;
    std::uint64_t skinned = 0;
    std::uint64_t snapped = 0;  // a pose shown as the tick left it, though it changed
    std::int64_t frameTicks = 0;
};
Counters g_counters{};

std::int64_t Now() noexcept {
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    return now.QuadPart;
}

bool SizeMatches(const std::uintptr_t address, const std::uint32_t size) {
    std::array<std::uint8_t, 5> code{};
    std::uint32_t value = 0;
    if (!memory::TryCopy(code.data(), reinterpret_cast<const void*>(address), code.size())) {
        return false;
    }
    std::memcpy(&value, code.data() + 1, sizeof(value));
    return code[0] == 0x68 && value == size;
}

bool VtableMatches(const std::uintptr_t vtable, const std::uintptr_t updateGraphics) {
    std::uintptr_t entry = 0;
    return memory::TryReadAt(reinterpret_cast<const void*>(vtable), kUpdateGraphicsSlot * 4, entry) &&
           entry == updateGraphics;
}

Mesh* FindMesh(SkinSet& set, const void* live) noexcept {
    for (std::size_t i = 0; i < set.meshCount; ++i) {
        if (set.meshes[i]->live == live) {
            return set.meshes[i].get();
        }
    }
    return nullptr;
}

// The candidate is the tick before the set only if its serial says so.
SkinSet* Older(const int set, const int candidate) noexcept {
    const std::uint64_t serial = g_sets[static_cast<std::size_t>(set)].olderSerial;
    if (candidate < 0 || serial == 0) {
        return nullptr;
    }
    SkinSet& other = g_sets[static_cast<std::size_t>(candidate)];
    return other.serial == serial ? &other : nullptr;
}

Mesh* CaptureMesh(SkinSet& set, void* live) {
    auto* const begin = At<transform::Matrix*>(live, kBonesBegin);
    auto* const end = At<transform::Matrix*>(live, kBonesEnd);
    if (begin == nullptr || end <= begin ||
        static_cast<std::size_t>(end - begin) > pose::kMaximumBones) {
        return nullptr;
    }
    if (set.meshCount == set.meshes.size()) {
        set.meshes.push_back(std::make_unique<Mesh>());
    }
    Mesh& mesh = *set.meshes[set.meshCount++];
    const auto count = static_cast<std::size_t>(end - begin);
    mesh.live = live;
    mesh.hands = IsHandsEntity(live);
    mesh.ragdoll = At<std::uint8_t>(live, kSkeletonPhysics) != 0;
    mesh.shownFrame = 0;
    mesh.raw.boneCount = count;
    std::memcpy(mesh.raw.bones.data(), begin, count * sizeof(transform::Matrix));
    mesh.shown.boneCount = count;
    std::memcpy(mesh.bytes.data(), live, kMeshBytes);
    At<transform::Matrix*>(mesh.bytes.data(), kBonesBegin) = mesh.shown.bones.data();
    At<transform::Matrix*>(mesh.bytes.data(), kBonesEnd) = mesh.shown.bones.data() + count;
    At<transform::Matrix*>(mesh.bytes.data(), kBonesCapacity) = mesh.shown.bones.data() + count;
    // Frames decide themselves when nothing is left to skin.
    At<std::uint8_t>(mesh.bytes.data(), kSkeletonPhysicsSleeping) = 0;
    SkinSet* const older = Older(g_back, g_front);
    const Mesh* const before = older != nullptr ? FindMesh(*older, live) : nullptr;
    mesh.unchanged = before != nullptr && before->raw.boneCount == count &&
                     std::memcmp(before->raw.bones.data(), mesh.raw.bones.data(),
                                 count * sizeof(transform::Matrix)) == 0;
    return &mesh;
}

} // namespace

bool ConfigureSkinning(const bool enabled) noexcept {
    g_skinning = enabled &&
                 reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr)) == kImageBase &&
                 SizeMatches(kSubMeshSize, kSubMeshBytes) && SizeMatches(kMeshSize, kMeshBytes) &&
                 VtableMatches(kSubMeshVtable, kSubMeshUpdateGraphics) &&
                 VtableMatches(kMeshVtable, kMeshUpdateGraphics);
    return g_skinning;
}

bool SkinningEnabled() noexcept { return g_skinning; }

void* SubMeshUpdateGraphicsTarget() noexcept {
    return reinterpret_cast<void*>(kSubMeshUpdateGraphics);
}

void SetSubMeshUpdateGraphics(void* trampoline) noexcept {
    g_updateGraphics = reinterpret_cast<UpdateGraphicsFn>(trampoline);
}

bool CaptureSkinned(void* subMesh) noexcept {
    if (!g_skinning || g_back < 0 || !OnListThread()) {
        return false;
    }
    if (At<void*>(subMesh, kDynamicBuffer) == nullptr) {
        return true;  // not skinned: the engine's function does nothing
    }
    SkinSet& set = g_sets[static_cast<std::size_t>(g_back)];
    void* const owner = At<void*>(subMesh, kOwner);
    Mesh* mesh = owner != nullptr ? FindMesh(set, owner) : nullptr;
    if (mesh == nullptr && owner != nullptr) {
        mesh = CaptureMesh(set, owner);
    }
    if (mesh == nullptr) {
        ++g_counters.left;
        return false;
    }
    if (set.subMeshCount == set.subMeshes.size()) {
        set.subMeshes.push_back(std::make_unique<SubMesh>());
    }
    SubMesh& copy = *set.subMeshes[set.subMeshCount++];
    copy.live = subMesh;
    copy.mesh = mesh;
    copy.settled = false;
    std::memcpy(copy.bytes.data(), subMesh, kSubMeshBytes);
    At<void*>(copy.bytes.data(), kOwner) = mesh->bytes.data();
    return true;
}

void PresentSkinning(void* camera, const clock::Sample& sample, const float frameTime,
                     const SkinningKinds& interpolate) noexcept {
    if (!g_skinning || g_front < 0 || g_updateGraphics == nullptr) {
        return;
    }
    const std::int64_t begin = Now();
    SkinSet& set = g_sets[static_cast<std::size_t>(g_front)];
    SkinSet* const older = Older(g_front, g_previous);
    const bool pair = older != nullptr && sample.kind == clock::SampleKind::interpolated &&
                      sample.newerSerial == set.serial && sample.olderSerial == set.olderSerial;
    ++g_counters.frames;
    ++g_frame;
    if (!pair) {
        ++g_counters.mismatchFrames;
    }
    if (!set.carried) {
        set.carried = true;
        for (std::size_t i = 0; older != nullptr && i < set.subMeshCount; ++i) {
            SubMesh& now = *set.subMeshes[i];
            for (std::size_t j = 0; now.mesh->unchanged && j < older->subMeshCount; ++j) {
                if (older->subMeshes[j]->live == now.live) {
                    now.settled = older->subMeshes[j]->settled;
                    break;
                }
            }
        }
    }
    for (std::size_t i = 0; i < set.subMeshCount; ++i) {
        SubMesh& subMesh = *set.subMeshes[i];
        Mesh& mesh = *subMesh.mesh;
        if (mesh.unchanged && subMesh.settled) {
            continue;
        }
        bool exact = mesh.unchanged;
        if (mesh.shownFrame != g_frame) {
            mesh.shownFrame = g_frame;
            const bool wanted = mesh.hands ? interpolate.hands
                                           : (mesh.ragdoll ? interpolate.ragdoll : interpolate.world);
            const Mesh* const before = pair && wanted && !mesh.unchanged ? FindMesh(*older, mesh.live) : nullptr;
            if (before == nullptr || before->raw.boneCount != mesh.raw.boneCount ||
                pose::IsDiscontinuous(before->raw, mesh.raw, 1) ||
                !pose::Interpolate(before->raw, mesh.raw, sample.alpha, mesh.shown)) {
                mesh.shown = mesh.raw;
                exact = true;
                if (!mesh.unchanged) {
                    ++g_counters.snapped;
                }
            }
        }
        g_updateGraphics(subMesh.bytes.data(), nullptr, camera, frameTime, nullptr);
        subMesh.settled = exact && mesh.unchanged;
        ++g_counters.skinned;
    }
    g_counters.frameTicks += Now() - begin;
}

namespace detail {

void BeginSkinning() noexcept {
    if (!g_skinning) {
        return;
    }
    const int last = g_front;
    g_back = 0;
    while (g_back == last || g_back == g_previous) {
        ++g_back;
    }
    SkinSet& set = g_sets[static_cast<std::size_t>(g_back)];
    set.meshCount = 0;
    set.subMeshCount = 0;
    set.carried = false;
    set.serial = ListTickSerial();
    set.olderSerial = last >= 0 ? g_sets[static_cast<std::size_t>(last)].serial : 0;
}

void PublishSkinning() noexcept {
    if (!g_skinning || g_back < 0) {
        return;
    }
    const SkinSet& set = g_sets[static_cast<std::size_t>(g_back)];
    ++g_counters.lists;
    g_counters.meshes += set.meshCount;
    g_counters.subMeshes += set.subMeshCount;
    g_previous = g_front;
    g_front = g_back;
    g_back = -1;
}

std::wstring SkinningReport() {
    if (!g_skinning) {
        return {};
    }
    LARGE_INTEGER frequency{};
    QueryPerformanceFrequency(&frequency);
    const double lists = g_counters.lists ? static_cast<double>(g_counters.lists) : 1.0;
    const double frames = g_counters.frames ? static_cast<double>(g_counters.frames) : 1.0;
    std::wostringstream line;
    line << L"; skinning per list: meshes=" << static_cast<double>(g_counters.meshes) / lists
         << L" sub-meshes=" << static_cast<double>(g_counters.subMeshes) / lists
         << L" (left to the engine " << g_counters.left << L"), per frame: skinned="
         << static_cast<double>(g_counters.skinned) / frames << L" us="
         << static_cast<double>(g_counters.frameTicks) * 1.0e6 /
                static_cast<double>(frequency.QuadPart) / frames
         << L", poses snapped=" << g_counters.snapped << L", serial mismatch="
         << g_counters.mismatchFrames;
    g_counters = {};
    return line.str();
}

} // namespace detail
} // namespace pofps::render_state
