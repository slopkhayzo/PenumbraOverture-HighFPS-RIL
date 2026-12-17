// The tick beside the frames (render-thread plan, Phase 7): what the main
// thread does in a tick that frames cannot run beside.
//
// Frames draw from what was published last, and what that still refers to of
// the game is deleted late (deferred deletes). Left are resources (textures,
// vertex buffers, materials and programs come and go through their managers)
// and the calls that change what is drawn at all. Each asks for the world
// lock, and the tick keeps it until its result is published.

#include "render_state.h"
#include "render_state_internal.h"

#include "logger.h"

#include <intrin.h>
#include <Windows.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <sstream>

namespace pofps::render_state {
namespace {

// iResourceManager (two arguments; null: the caller loads the file now).
constexpr std::uintptr_t kFindLoadedResource = 0x500410;
constexpr std::uintptr_t kRemoveResource = 0x500B50;
// cScene::SetDrawScene(bool) clears the list frames draw.
constexpr std::uintptr_t kSetDrawScene = 0x4C7A60;
// cUpdater::SetContainer(std::string): the game in play, or a menu.
constexpr std::uintptr_t kSetContainer = 0x4C0460;

// cSoundManager's lookup, CreateSoundData and Destroy: sounds come and go all
// the time and no frame knows of them.
constexpr std::uintptr_t kSoundsBegin = 0x51C620;
constexpr std::uintptr_t kCreateSoundData = 0x51C790;
constexpr std::uintptr_t kSoundsEnd = 0x51C990;

struct Code {
    std::uintptr_t address;
    std::array<std::uint8_t, 12> bytes;
};
constexpr std::array<Code, 5> kCode = {{
    {kFindLoadedResource,
     {0x64, 0xA1, 0x00, 0x00, 0x00, 0x00, 0x6A, 0xFF, 0x68, 0xE9, 0x33, 0x61}},
    {kRemoveResource, {0x6A, 0xFF, 0x68, 0xE9, 0x33, 0x61, 0x00, 0x64, 0xA1, 0x00, 0x00, 0x00}},
    {kSetDrawScene, {0x8A, 0x44, 0x24, 0x04, 0x88, 0x41, 0x40, 0x8B, 0x49, 0x20, 0x8B, 0x51}},
    {kCreateSoundData, {0x6A, 0xFF, 0x68, 0xAB, 0x61, 0x61, 0x00, 0x64, 0xA1, 0x00, 0x00, 0x00}},
    {kSetContainer, {0x6A, 0xFF, 0x68, 0x59, 0xE4, 0x60, 0x00, 0x64, 0xA1, 0x00, 0x00, 0x00}},
}};

struct GameString {  // std::string (VC7.1), moved as it is
    std::array<std::uint32_t, 7> words;
};
static_assert(sizeof(GameString) == 28);

using FindFn = void*(__fastcall*)(void* self, void*, const void* name, void* path);
using RemoveFn = void(__fastcall*)(void* self, void*, void* resource);
using SetDrawSceneFn = void(__fastcall*)(void* self, void*, bool draw);
using SetContainerFn = void(__fastcall*)(void* self, void*, GameString name);

FindFn g_find = nullptr;
RemoveFn g_remove = nullptr;
SetDrawSceneFn g_setDrawScene = nullptr;
SetContainerFn g_setContainer = nullptr;
EscalateFn g_escalate = nullptr;
bool g_concurrent = false;

bool ForSound(const void* caller) noexcept {
    const auto address = reinterpret_cast<std::uintptr_t>(caller);
    return address >= kSoundsBegin && address < kSoundsEnd;
}

void Escalate(const Conflict conflict) noexcept {
    if (g_escalate != nullptr) {
        g_escalate(conflict);
    }
}

void* __fastcall FindDetour(void* self, void*, const void* name, void* path) {
    void* const found = g_find(self, nullptr, name, path);
    if (found == nullptr && !ForSound(_ReturnAddress())) {
        Escalate(Conflict::load);
    }
    return found;
}

void __fastcall RemoveDetour(void* self, void*, void* resource) {
    if (!ForSound(_ReturnAddress())) {
        Escalate(Conflict::unload);
    }
    g_remove(self, nullptr, resource);
}

void __fastcall SetDrawSceneDetour(void* self, void*, const bool draw) {
    Escalate(Conflict::drawScene);
    g_setDrawScene(self, nullptr, draw);
}

void __fastcall SetContainerDetour(void* self, void*, const GameString name) {
    Escalate(Conflict::container);
    g_setContainer(self, nullptr, name);
}

} // namespace

bool ConcurrentAvailable() noexcept {
    if (!ListsEnabled() || !CameraProxyEnabled() ||
        !LightsEnabled() || !EffectsEnabled() || !SkinningEnabled() || !GuiEnabled() ||
        !detail::DeferralConfigured()) {
        return false;
    }
    for (const Code& code : kCode) {
        if (std::memcmp(reinterpret_cast<const void*>(code.address), code.bytes.data(),
                        code.bytes.size()) != 0) {
            logger::Write(L"Render state: the resource manager's or updater's code differs from this build's.");
            return false;
        }
    }
    return true;
}

void ConfigureNothing() noexcept {
    (void)ConfigureConcurrent(false, nullptr);
    (void)ConfigureGui(false);
    (void)ConfigureSkinning(false);
    (void)ConfigureEffects(false);
    (void)ConfigureLights(false);
    (void)ConfigureLists(false);
    (void)ConfigureCamera(false, nullptr);
    ConfigureDeferredDeletes(false);
    Configure(false);
}

bool ConfigureConcurrent(const bool enabled, const EscalateFn escalate) noexcept {
    g_concurrent = false;
    if (!enabled || escalate == nullptr || !ConcurrentAvailable()) {
        return false;
    }
    g_escalate = escalate;
    g_concurrent = true;
    return true;
}

bool ConcurrentConfigured() noexcept { return g_concurrent; }

bool FramesUseCopiesOnly() noexcept {
    return g_concurrent && detail::GuiPublished() && detail::ListPublished();
}

std::array<Hook, 4> ConcurrentHooks() noexcept {
    return {{
        {reinterpret_cast<void*>(kFindLoadedResource), reinterpret_cast<void*>(&FindDetour),
         reinterpret_cast<void**>(&g_find), L"iResourceManager::FindLoadedResource"},
        {reinterpret_cast<void*>(kRemoveResource), reinterpret_cast<void*>(&RemoveDetour),
         reinterpret_cast<void**>(&g_remove), L"iResourceManager::RemoveResource"},
        {reinterpret_cast<void*>(kSetDrawScene), reinterpret_cast<void*>(&SetDrawSceneDetour),
         reinterpret_cast<void**>(&g_setDrawScene), L"cScene::SetDrawScene"},
        {reinterpret_cast<void*>(kSetContainer), reinterpret_cast<void*>(&SetContainerDetour),
         reinterpret_cast<void**>(&g_setContainer), L"cUpdater::SetContainer"},
    }};
}

} // namespace pofps::render_state
