#pragma once

// Shared between the render_state_*.cpp files only.

#include "matrix_arena.h"
#include "presentation_clock.h"

#include <cstddef>
#include <cstdint>
#include <string>

namespace pofps::render_state::detail {

template <typename T>
T& At(void* base, const std::ptrdiff_t offset) {
    return *reinterpret_cast<T*>(static_cast<std::uint8_t*>(base) + offset);
}

// A node of the game's std::set (VC7.1): the head node has isNil set, its
// left is the first node and its parent the root.
struct SetNode {
    SetNode* left;
    SetNode* parent;
    SetNode* right;
    void* value;
    std::uint8_t color;
    std::uint8_t isNil;
    std::uint8_t pad[2];
};
static_assert(sizeof(SetNode) == 0x14);

inline SetNode* Next(SetNode* node) noexcept {
    if (node->right->isNil == 0) {
        node = node->right;
        while (node->left->isNil == 0) {
            node = node->left;
        }
        return node;
    }
    SetNode* parent = node->parent;
    while (parent->isNil == 0 && node == parent->right) {
        node = parent;
        parent = parent->parent;
    }
    return parent;
}

[[nodiscard]] bool OnFrameThread() noexcept;
// The main thread, while the render list is built.
[[nodiscard]] bool OnListThread() noexcept;
// The player's hands (or what they hold) in the tick the list is built for.
[[nodiscard]] bool IsHandsEntity(const void* entity) noexcept;
// Main thread, while the render list is built: the tick it is built for.
[[nodiscard]] std::uint64_t ListTickSerial() noexcept;
// Main thread: the object's bounding volume (an iRenderable), with everything
// its getters compute lazily computed.
void* EvaluateBoundingVolume(void* renderable) noexcept;

// Main thread while the render list is built: makes the arena hold what a
// frame reads of a shadow caster that may not be in the list itself (model
// matrix, its inverse, bounding volume).
void CaptureCaster(void* renderable) noexcept;

// Main thread while the render list is built: the object's slot in the arena
// being built, with its world matrix (GetModelMatrix(NULL)) and inverse. Null
// when its class is not routed or the arena is full.
[[nodiscard]] arena::Slot* CaptureWorldMatrix(void* renderable) noexcept;
// Whether a matrix lies in the arena being built.
[[nodiscard]] bool InBackArena(const void* matrix) noexcept;
// The class's own GetModelMatrix, for an object or a byte copy of one.
[[nodiscard]] transform::Matrix* OriginalModelMatrix(void* renderable, void* camera) noexcept;

// Whether deletions wait for the next published list (main thread).
[[nodiscard]] bool DeferringDeletes() noexcept;
[[nodiscard]] bool DeferralConfigured() noexcept;

} // namespace pofps::render_state::detail

namespace pofps::render_state {
[[nodiscard]] bool BoundingVolumeCodeMatches() noexcept;
}

namespace pofps::render_state::detail {

// The two lists (render_state_lists.cpp): the frames' renderer gets the list
// built last.
void PublishLists() noexcept;
[[nodiscard]] bool ListPublished() noexcept;  // the last publish brought a list
// Main thread, once the list is built: copies of the bounding volumes of
// everything in it that can move.
void BuildBounds() noexcept;

// Light proxies (render_state_lights.cpp).
void BuildLights(void* list) noexcept;        // main thread, after Compile
void PublishLights() noexcept;                // main thread, with the list
void BeginLightFrame(const clock::Sample& sample) noexcept;  // frame thread
[[nodiscard]] std::wstring LightsReport();

// Copies of particle emitters, billboards and beams (render_state_effects.cpp).
void BuildEffects(void* list) noexcept;       // main thread, after Compile
void PublishEffects() noexcept;               // main thread, with the list
[[nodiscard]] std::wstring EffectsReport();

// Skinning on the frame side (render_state_skinning.cpp).
void BeginSkinning() noexcept;                // main thread, before the list is built
void PublishSkinning() noexcept;              // main thread, with the list
[[nodiscard]] std::wstring SkinningReport();

// The GUI queue and the item glow (render_state_gui.cpp).
void BuildGlow() noexcept;                    // main thread, after Compile
void PublishGlow() noexcept;                  // with the list
void PublishGui() noexcept;                   // with the list
void FlushDestroyedGui() noexcept;            // main thread, after that
void DropGui() noexcept;                      // main thread: back to OnDraw in frames
[[nodiscard]] bool GuiPublished() noexcept;
// Frame thread: cUpdater::OnPostSceneDraw and cGraphicsDrawer::DrawAll in play.
void DrawPostScene(void* lowLevel, void* camera) noexcept;
void DrawGui() noexcept;
[[nodiscard]] std::wstring GuiReport();

} // namespace pofps::render_state::detail
