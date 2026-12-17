#include "target_mapping.h"

#include "pattern_scan.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>

namespace pofps::target {
namespace {

struct Signature {
    std::span<const std::uint8_t> bytes;
    const wchar_t* name;
};

constexpr std::array<std::uint8_t, 40> kGameRun = {
    0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF8, 0x6A, 0xFF,
    0x68, 0x09, 0xBC, 0x60, 0x00, 0x64, 0xA1, 0x00,
    0x00, 0x00, 0x00, 0x50, 0x64, 0x89, 0x25, 0x00,
    0x00, 0x00, 0x00, 0x83, 0xEC, 0x3C, 0x53, 0x55,
    0x56, 0x57, 0x68, 0x70, 0x74, 0x64, 0x00, 0x8B,
};
constexpr std::array<std::uint8_t, 32> kLogicTimerReset = {
    0x51, 0x56, 0x8B, 0xF1, 0xE8, 0x07, 0xC5, 0xFA,
    0xFF, 0x85, 0xC0, 0x89, 0x44, 0x24, 0x04, 0xDB,
    0x44, 0x24, 0x04, 0x7D, 0x06, 0xDC, 0x05, 0xD8,
    0x74, 0x64, 0x00, 0xDD, 0x1E, 0x5E, 0x59, 0xC3,
};
constexpr std::array<std::uint8_t, 40> kLogicTimerEndUpdateLoop = {
    0x51, 0x56, 0x8B, 0xF1, 0x8B, 0x46, 0x14, 0x3B,
    0x46, 0x10, 0x7E, 0x19, 0xE8, 0xDF, 0xC4, 0xFA,
    0xFF, 0x85, 0xC0, 0x89, 0x44, 0x24, 0x04, 0xDB,
    0x44, 0x24, 0x04, 0x7D, 0x06, 0xDC, 0x05, 0xD8,
    0x74, 0x64, 0x00, 0xDD, 0x1E, 0xC7, 0x46, 0x14,
};
constexpr std::array<std::uint8_t, 10> kLogicTimerGetStepSize = {
    0xDD, 0x41, 0x08, 0xD8, 0x0D, 0x20, 0xDE, 0x63, 0x00, 0xC3,
};
constexpr std::array<std::uint8_t, 40> kLogicTimerWantUpdate = {
    0x51, 0x56, 0x8B, 0xF1, 0x8B, 0x56, 0x14, 0x8B,
    0x4E, 0x10, 0x42, 0x8B, 0xC2, 0x3B, 0xC1, 0x89,
    0x56, 0x14, 0x7F, 0x2C, 0xE8, 0x47, 0xC4, 0xFA,
    0xFF, 0x85, 0xC0, 0x89, 0x44, 0x24, 0x04, 0xDB,
    0x44, 0x24, 0x04, 0x7D, 0x06, 0xDC, 0x05, 0xD8,
};
constexpr std::array<std::uint8_t, 40> kUpdaterUpdate = {
    0x53, 0x8B, 0x5C, 0x24, 0x08, 0x56, 0x57, 0x8B,
    0xF9, 0x8B, 0x47, 0x34, 0x8B, 0x30, 0x3B, 0xF0,
    0x74, 0x10, 0x8B, 0x4E, 0x08, 0x8B, 0x01, 0x53,
    0xFF, 0x50, 0x14, 0x8B, 0x36, 0x3B, 0x77, 0x34,
    0x75, 0xF0, 0x8B, 0x7F, 0x2C, 0x85, 0xFF, 0x74,
};
constexpr std::array<std::uint8_t, 32> kUpdaterOnDraw = {
    0x56, 0x57, 0x8B, 0xF9, 0x8B, 0x47, 0x34, 0x8B,
    0x30, 0x3B, 0xF0, 0x74, 0x11, 0x8D, 0x49, 0x00,
    0x8B, 0x4E, 0x08, 0x8B, 0x01, 0xFF, 0x10, 0x8B,
    0x36, 0x3B, 0x77, 0x34, 0x75, 0xF2, 0x8B, 0x47,
};
constexpr std::array<std::uint8_t, 32> kUpdaterOnPostBufferSwap = {
    0x56, 0x57, 0x8B, 0xF9, 0x8B, 0x47, 0x34, 0x8B,
    0x30, 0x3B, 0xF0, 0x74, 0x12, 0x8D, 0x49, 0x00,
    0x8B, 0x4E, 0x08, 0x8B, 0x01, 0xFF, 0x50, 0x0C,
    0x8B, 0x36, 0x3B, 0x77, 0x34, 0x75, 0xF1, 0x8B,
};
constexpr std::array<std::uint8_t, 32> kSceneUpdateRenderList = {
    0x56, 0x8B, 0xF1, 0x8A, 0x46, 0x40, 0x84, 0xC0,
    0x74, 0x2F, 0x8B, 0x46, 0x64, 0x85, 0xC0, 0x74,
    0x28, 0x8B, 0xC8, 0x8B, 0x01, 0xFF, 0x50, 0x0C,
    0x83, 0xF8, 0x01, 0x75, 0x1C, 0x8B, 0x46, 0x50,
};
constexpr std::array<std::uint8_t, 32> kSceneRender = {
    0x56, 0x8B, 0xF1, 0x8A, 0x46, 0x40, 0x84, 0xC0,
    0x57, 0x74, 0x72, 0x8B, 0x46, 0x64, 0x85, 0xC0,
    0x74, 0x6B, 0x8B, 0xC8, 0x8B, 0x01, 0xFF, 0x50,
    0x0C, 0x85, 0xC0, 0x75, 0x2C, 0x8B, 0x4E, 0x54,
};
constexpr std::array<std::uint8_t, 32> kCameraSetPosition = {
    0x8B, 0x54, 0x24, 0x04, 0x56, 0x8B, 0x32, 0x8D,
    0x41, 0x04, 0x89, 0x30, 0x8B, 0x72, 0x04, 0x89,
    0x70, 0x04, 0x8B, 0x52, 0x08, 0x89, 0x50, 0x08,
    0xC6, 0x81, 0xD1, 0x08, 0x00, 0x00, 0x01, 0x5E,
};
constexpr std::array<std::uint8_t, 32> kCameraSetPitch = {
    0xD9, 0x05, 0xC0, 0xD9, 0x63, 0x00, 0x8B, 0x44,
    0x24, 0x04, 0xD9, 0x41, 0x2C, 0x89, 0x41, 0x20,
    0xDA, 0xE9, 0xDF, 0xE0, 0xF6, 0xC4, 0x44, 0x7A,
    0x12, 0xD9, 0x05, 0xC0, 0xD9, 0x63, 0x00, 0xD9,
};
constexpr std::array<std::uint8_t, 32> kCameraSetYaw = {
    0xD9, 0x05, 0xC0, 0xD9, 0x63, 0x00, 0x8B, 0x44,
    0x24, 0x04, 0xD9, 0x41, 0x34, 0x89, 0x41, 0x24,
    0xDA, 0xE9, 0xDF, 0xE0, 0xF6, 0xC4, 0x44, 0x7A,
    0x12, 0xD9, 0x05, 0xC0, 0xD9, 0x63, 0x00, 0xD9,
};
constexpr std::array<std::uint8_t, 22> kCameraSetRoll = {
    0x8B, 0x44, 0x24, 0x04, 0x89, 0x41, 0x28, 0xB0,
    0x01, 0x88, 0x81, 0xD1, 0x08, 0x00, 0x00, 0x88,
    0x81, 0xD3, 0x08, 0x00, 0x00, 0xC2,
};
constexpr std::array<std::uint8_t, 30> kNodeSetMatrix = {
    0x56, 0x8B, 0x74, 0x24, 0x08, 0x8B, 0xC1, 0x57,
    0x8D, 0x78, 0x68, 0xB9, 0x10, 0x00, 0x00, 0x00,
    0xF3, 0xA5, 0x8A, 0x4C, 0x24, 0x10, 0x84, 0xC9,
    0x5F, 0x5E, 0x74, 0x0A, 0x8B, 0xC8,
};
// cNode3D::~cNode3D, including its own vtable store. Every cNode3D-derived
// object passes through it when destroyed.
constexpr std::array<std::uint8_t, 35> kNodeDestructor = {
    0x6A, 0xFF, 0x68, 0xB0, 0x0A, 0x61, 0x00, 0x64,
    0xA1, 0x00, 0x00, 0x00, 0x00, 0x50, 0x64, 0x89,
    0x25, 0x00, 0x00, 0x00, 0x00, 0x51, 0x56, 0x8B,
    0xF1, 0x89, 0x74, 0x24, 0x04, 0xC7, 0x06, 0x4C,
    0xA1, 0x64, 0x00,
};
constexpr std::array<std::uint8_t, 32> kPlayerHandsUpdate = {
    0x81, 0xEC, 0xA0, 0x02, 0x00, 0x00, 0x53, 0x55,
    0x56, 0x57, 0x8B, 0xE9, 0xE8, 0x1F, 0xF4, 0xFF,
    0xFF, 0x8B, 0x45, 0x20, 0x8B, 0x88, 0x8C, 0x01,
    0x00, 0x00, 0x8B, 0xB1, 0xE8, 0x01, 0x00, 0x00,
};
constexpr std::array<std::uint8_t, 35> kEntitySetMatrix = {
    0x56, 0x8B, 0x74, 0x24, 0x08, 0x57, 0x8B, 0xC1,
    0x8D, 0x78, 0x34, 0xB9, 0x10, 0x00, 0x00, 0x00,
    0xF3, 0xA5, 0x5F, 0x5E, 0xC7, 0x44, 0x24, 0x04,
    0x01, 0x00, 0x00, 0x00, 0x8B, 0xC8, 0xE9, 0x1D,
    0xFE, 0xFF, 0xFF,
};
constexpr std::array<std::uint8_t, 31> kMeshGetModelMatrix = {
    0x56, 0x57, 0x8B, 0xF9, 0xE8, 0xE7, 0xC9, 0xFC,
    0xFF, 0x8B, 0xF0, 0x8D, 0x87, 0xD0, 0x04, 0x00,
    0x00, 0xB9, 0x10, 0x00, 0x00, 0x00, 0x8B, 0xF8,
    0xF3, 0xA5, 0x5F, 0x5E, 0xC2, 0x04, 0x00,
};
constexpr std::array<std::uint8_t, 40> kMeshUpdateGraphics = {
    0x81, 0xEC, 0x8C, 0x00, 0x00, 0x00, 0x53, 0x55,
    0x8B, 0xE9, 0x8B, 0x8D, 0xB4, 0x04, 0x00, 0x00,
    0x56, 0xE8, 0x3A, 0xC9, 0x00, 0x00, 0x8B, 0xF0,
    0x33, 0xDB, 0x3B, 0xF3, 0x89, 0x74, 0x24, 0x10,
    0x0F, 0x84, 0xA1, 0x00, 0x00, 0x00, 0x8B, 0xCD,
};
constexpr std::array<std::uint8_t, 40> kSubMeshUpdateGraphics = {
    0x83, 0xEC, 0x24, 0x55, 0x8B, 0xE9, 0x8B, 0x85,
    0x0C, 0x04, 0x00, 0x00, 0x85, 0xC0, 0x89, 0x6C,
    0x24, 0x04, 0x0F, 0x84, 0xDA, 0x04, 0x00, 0x00,
    0x8B, 0x85, 0xFC, 0x03, 0x00, 0x00, 0x8A, 0x88,
    0x84, 0x04, 0x00, 0x00, 0x84, 0xC9, 0x74, 0x0E,
};
constexpr std::array<std::uint8_t, 40> kParticleEmitterUpdateGraphics = {
    0x8B, 0x44, 0x24, 0x04, 0x81, 0xEC, 0xB0, 0x01,
    0x00, 0x00, 0x85, 0xC0, 0x56, 0x8B, 0xF1, 0x0F,
    0x84, 0x77, 0x13, 0x00, 0x00, 0x8A, 0x46, 0xFC,
    0x84, 0xC0, 0x0F, 0x84, 0x6C, 0x13, 0x00, 0x00,
    0x8B, 0x8E, 0xFC, 0x03, 0x00, 0x00, 0x8B, 0x01,
};
constexpr std::array<std::uint8_t, 40> kRenderableGetInvModelMatrix = {
    0x83, 0xEC, 0x40, 0x53, 0x56, 0x8B, 0xD9, 0x8B,
    0x03, 0x6A, 0x00, 0xFF, 0x50, 0x48, 0x8B, 0xF0,
    0x85, 0xF6, 0x75, 0x06, 0x5E, 0x5B, 0x83, 0xC4,
    0x40, 0xC3, 0x8B, 0x13, 0x8B, 0xCB, 0xFF, 0x52,
    0x54, 0x39, 0x83, 0xCC, 0x03, 0x00, 0x00, 0x74,
};
constexpr std::array<std::uint8_t, 41> kRendererPostEffectsRenderMotionBlur = {
    0x64, 0xA1, 0x00, 0x00, 0x00, 0x00, 0x6A, 0xFF,
    0x68, 0x08, 0x2E, 0x61, 0x00, 0x50, 0x64, 0x89,
    0x25, 0x00, 0x00, 0x00, 0x00, 0x81, 0xEC, 0x90,
    0x02, 0x00, 0x00, 0x55, 0x8B, 0xE9, 0x8A, 0x45,
    0x7C, 0x84, 0xC0, 0x0F, 0x84, 0xB7, 0x05, 0x00,
    0x00,
};
constexpr std::array<std::uint8_t, 40> kRendererPostEffectsRenderImageTrail = {
    0x64, 0xA1, 0x00, 0x00, 0x00, 0x00, 0x6A, 0xFF,
    0x68, 0x28, 0x2E, 0x61, 0x00, 0x50, 0x64, 0x89,
    0x25, 0x00, 0x00, 0x00, 0x00, 0x81, 0xEC, 0x8C,
    0x00, 0x00, 0x00, 0x53, 0x56, 0x8B, 0xF1, 0x8A,
    0x46, 0x28, 0x33, 0xDB, 0x3A, 0xC3, 0x0F, 0x84,
};
constexpr std::array<std::uint8_t, 40> kButtonHandlerUpdate = {
    0x6A, 0xFF, 0x68, 0x36, 0x8B, 0x5F, 0x00, 0x64,
    0xA1, 0x00, 0x00, 0x00, 0x00, 0x50, 0x64, 0x89,
    0x25, 0x00, 0x00, 0x00, 0x00, 0x81, 0xEC, 0x88,
    0x00, 0x00, 0x00, 0xA1, 0x28, 0x8B, 0x69, 0x00,
    0x53, 0x55, 0x56, 0x57, 0x83, 0xEC, 0x1C, 0x8B,
};
constexpr std::array<std::uint8_t, 40> kMouseSdlUpdate = {
    0x83, 0xEC, 0x24, 0x56, 0x8B, 0xF1, 0x8B, 0x4E,
    0x64, 0x8B, 0x01, 0x57, 0x8D, 0x54, 0x24, 0x14,
    0x52, 0xFF, 0x50, 0x14, 0x8B, 0x4E, 0x64, 0x8B,
    0x01, 0x8D, 0x54, 0x24, 0x1C, 0x52, 0xFF, 0x50,
    0x18, 0x8B, 0x46, 0x60, 0xC6, 0x46, 0x68, 0x00,
};
constexpr std::array<std::uint8_t, 40> kPlayerAddYaw = {
    0x56, 0x8B, 0xF1, 0x8B, 0x8E, 0xD0, 0x02, 0x00,
    0x00, 0x8B, 0x86, 0xC8, 0x02, 0x00, 0x00, 0x8D,
    0x04, 0x81, 0x8B, 0x08, 0x8B, 0x44, 0x24, 0x08,
    0x8B, 0x11, 0x50, 0xFF, 0x52, 0x4C, 0x84, 0xC0,
    0x74, 0x30, 0xD9, 0x44, 0x24, 0x08, 0x51, 0xD8,
};
constexpr std::array<std::uint8_t, 40> kPlayerAddPitch = {
    0x56, 0x8B, 0xF1, 0x8B, 0x8E, 0xD0, 0x02, 0x00,
    0x00, 0x8B, 0x86, 0xC8, 0x02, 0x00, 0x00, 0x8D,
    0x04, 0x81, 0x8B, 0x08, 0x8B, 0x44, 0x24, 0x08,
    0x8B, 0x11, 0x50, 0xFF, 0x52, 0x50, 0x84, 0xC0,
    0x74, 0x39, 0x8B, 0x4E, 0x74, 0x8B, 0x91, 0x88,
};

// Test sessions (render-thread plan, Phase 0). cMainMenu::SetActive through
// its `cmp byte ptr [esi+0xC0], al` (mbActive); the main menu's Continue button
// calls it with false (cInit +0x1D8) and then LoadGameFromFile (cInit +0x19C).
constexpr std::array<std::uint8_t, 40> kMainMenuSetActive = {
    0x6A, 0xFF, 0x64, 0xA1, 0x00, 0x00, 0x00, 0x00,
    0x68, 0xF7, 0x5D, 0x60, 0x00, 0x50, 0x8A, 0x44,
    0x24, 0x10, 0x64, 0x89, 0x25, 0x00, 0x00, 0x00,
    0x00, 0x83, 0xEC, 0x48, 0x53, 0x55, 0x56, 0x8B,
    0xF1, 0x38, 0x86, 0xC0, 0x00, 0x00, 0x00, 0x57,
};
// cSaveHandler::LoadGameFromFile(const tWString&), through its first call
// argument (DrawLoadingScreen's empty name).
constexpr std::array<std::uint8_t, 40> kSaveHandlerLoadGameFromFile = {
    0x6A, 0xFF, 0x68, 0x1B, 0x8C, 0x60, 0x00, 0x64,
    0xA1, 0x00, 0x00, 0x00, 0x00, 0x50, 0x64, 0x89,
    0x25, 0x00, 0x00, 0x00, 0x00, 0x83, 0xEC, 0x60,
    0xA1, 0x28, 0x8B, 0x69, 0x00, 0x53, 0x55, 0x56,
    0x57, 0x8B, 0xF1, 0x68, 0xD8, 0xD9, 0x63, 0x00,
};

// cRenderer3D::FetchOcclusionQueries, through `mov ecx,[edi+0x348]` (the
// renderer's mpRenderList). cGame::Run calls it right after SwapBuffers.
constexpr std::array<std::uint8_t, 32> kRendererFetchOcclusionQueries = {
    0x83, 0xEC, 0x0C, 0x57, 0x8B, 0xF9, 0x8A, 0x47,
    0x0C, 0x84, 0xC0, 0x74, 0x0D, 0x68, 0x24, 0xB2,
    0x64, 0x00, 0xE8, 0x99, 0x49, 0xFC, 0xFF, 0x83,
    0xC4, 0x04, 0x8B, 0x8F, 0x48, 0x03, 0x00, 0x00,
};

// cRenderList::Add(iRenderable*), through IsVisible (+0x1C) and mpGraphics
// (+0x2EC): every object the render list update draws passes through it.
constexpr std::array<std::uint8_t, 40> kRenderListAdd = {
    0x83, 0xEC, 0x20, 0x53, 0x8B, 0x5C, 0x24, 0x28,
    0x8B, 0x03, 0x55, 0x8B, 0xE9, 0x8B, 0xCB, 0xFF,
    0x50, 0x1C, 0x84, 0xC0, 0x75, 0x08, 0x5D, 0x5B,
    0x83, 0xC4, 0x20, 0xC2, 0x04, 0x00, 0x8B, 0x8D,
    0xEC, 0x02, 0x00, 0x00, 0x56, 0x8B, 0x71, 0x18,
};

bool RangeIsInImage(const std::size_t imageSize, const std::size_t offset,
                    const std::size_t size) noexcept {
    return offset <= imageSize && size <= imageSize - offset;
}

bool ResolveSignature(const std::uint8_t* imageBase,
                      const IMAGE_SECTION_HEADER& text,
                      const Signature& signature, void*& result,
                      std::wstring& error) noexcept {
    const auto textBytes = std::span<const std::uint8_t>(
        imageBase + text.VirtualAddress, text.Misc.VirtualSize);
    const pattern::UniqueMatch match = pattern::FindUnique(textBytes, signature.bytes);
    if (match.count != 1) {
        error = std::wstring(signature.name) + L": expected one signature match, found " +
                std::to_wstring(match.count);
        return false;
    }
    result = const_cast<std::uint8_t*>(textBytes.data() + match.offset);
    return true;
}

bool ResolveImport(const std::uint8_t* imageBase, const IMAGE_NT_HEADERS32& nt,
                   const char* importedName, const wchar_t* diagnosticName,
                   void*& result, std::wstring& error) noexcept {
    const std::size_t imageSize = nt.OptionalHeader.SizeOfImage;
    const IMAGE_DATA_DIRECTORY imports =
        nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!RangeIsInImage(imageSize, imports.VirtualAddress, imports.Size) ||
        imports.Size < sizeof(IMAGE_IMPORT_DESCRIPTOR)) {
        error = L"Executable import directory is invalid";
        return false;
    }

    const auto* descriptors = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(
        imageBase + imports.VirtualAddress);
    const std::size_t descriptorCount = imports.Size / sizeof(*descriptors);
    std::size_t matches = 0;
    for (std::size_t descriptorIndex = 0; descriptorIndex < descriptorCount;
         ++descriptorIndex) {
        const IMAGE_IMPORT_DESCRIPTOR& descriptor = descriptors[descriptorIndex];
        if (descriptor.Name == 0 && descriptor.FirstThunk == 0) {
            break;
        }
        if (descriptor.OriginalFirstThunk == 0 || descriptor.FirstThunk == 0) {
            continue;
        }
        for (std::size_t index = 0; index < 4096; ++index) {
            const std::size_t nameOffset = descriptor.OriginalFirstThunk +
                index * sizeof(IMAGE_THUNK_DATA32);
            const std::size_t iatOffset = descriptor.FirstThunk +
                index * sizeof(IMAGE_THUNK_DATA32);
            if (!RangeIsInImage(imageSize, nameOffset, sizeof(IMAGE_THUNK_DATA32)) ||
                !RangeIsInImage(imageSize, iatOffset, sizeof(IMAGE_THUNK_DATA32))) {
                error = std::wstring(diagnosticName) + L": import thunk is outside image";
                return false;
            }
            const auto* nameThunk = reinterpret_cast<const IMAGE_THUNK_DATA32*>(
                imageBase + nameOffset);
            const auto* iatThunk = reinterpret_cast<const IMAGE_THUNK_DATA32*>(
                imageBase + iatOffset);
            if (nameThunk->u1.AddressOfData == 0) {
                break;
            }
            if (IMAGE_SNAP_BY_ORDINAL32(nameThunk->u1.Ordinal)) {
                continue;
            }
            const std::size_t importOffset = nameThunk->u1.AddressOfData;
            if (!RangeIsInImage(imageSize, importOffset,
                                sizeof(IMAGE_IMPORT_BY_NAME))) {
                error = std::wstring(diagnosticName) + L": import name is outside image";
                return false;
            }
            const auto* import = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(
                imageBase + importOffset);
            const char* name = reinterpret_cast<const char*>(import->Name);
            const std::size_t stringOffset =
                static_cast<std::size_t>(reinterpret_cast<const std::uint8_t*>(name) -
                                         imageBase);
            if (std::memchr(name, '\0', imageSize - stringOffset) == nullptr) {
                error = std::wstring(diagnosticName) + L": import name is unterminated";
                return false;
            }
            if (std::strcmp(name, importedName) == 0) {
                result = reinterpret_cast<void*>(
                    static_cast<std::uintptr_t>(iatThunk->u1.Function));
                ++matches;
            }
        }
    }
    if (matches != 1 || result == nullptr) {
        error = std::wstring(diagnosticName) + L": expected one import, found " +
                std::to_wstring(matches);
        return false;
    }
    return true;
}

} // namespace

bool ResolveInitialLoopMapping(const HMODULE executable, Mapping& mapping,
                               std::wstring& error) noexcept {
    mapping = {};
    if (executable == nullptr) {
        error = L"Main executable module is unavailable";
        return false;
    }
    const auto* imageBase = reinterpret_cast<const std::uint8_t*>(executable);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(imageBase);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew < 0x40) {
        error = L"Invalid DOS header in main executable mapping";
        return false;
    }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(
        imageBase + static_cast<std::size_t>(dos->e_lfanew));
    if (nt->Signature != IMAGE_NT_SIGNATURE ||
        nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR32_MAGIC) {
        error = L"Invalid PE32 header in main executable mapping";
        return false;
    }
    // Compatibility is decided by the signatures and imports below, each of
    // which must resolve exactly once. The executable's hash, timestamp, and
    // size are support identifiers only and are deliberately not checked.

    const IMAGE_SECTION_HEADER* text = nullptr;
    const IMAGE_SECTION_HEADER* sections = IMAGE_FIRST_SECTION(nt);
    for (WORD index = 0; index < nt->FileHeader.NumberOfSections; ++index) {
        if (std::memcmp(sections[index].Name, ".text", 5) == 0) {
            text = &sections[index];
            break;
        }
    }
    if (text == nullptr || text->Misc.VirtualSize == 0 ||
        !RangeIsInImage(nt->OptionalHeader.SizeOfImage, text->VirtualAddress,
                        text->Misc.VirtualSize) ||
        (text->Characteristics & IMAGE_SCN_MEM_EXECUTE) == 0) {
        error = L"Executable .text section is invalid";
        return false;
    }

    const Signature signatures[] = {
        {kGameRun, L"cGame::Run"},
        {kLogicTimerReset, L"cLogicTimer::Reset"},
        {kLogicTimerEndUpdateLoop, L"cLogicTimer::EndUpdateLoop"},
        {kLogicTimerGetStepSize, L"cLogicTimer::GetStepSize"},
        {kLogicTimerWantUpdate, L"cLogicTimer::WantUpdate"},
        {kUpdaterUpdate, L"cUpdater::Update"},
        {kUpdaterOnDraw, L"cUpdater::OnDraw"},
        {kUpdaterOnPostBufferSwap, L"cUpdater::OnPostBufferSwap"},
        {kSceneUpdateRenderList, L"cScene::UpdateRenderList"},
        {kSceneRender, L"cScene::Render"},
        {kCameraSetPosition, L"cCamera3D::SetPosition"},
        {kCameraSetPitch, L"cCamera3D::SetPitch"},
        {kCameraSetYaw, L"cCamera3D::SetYaw"},
        {kCameraSetRoll, L"cCamera3D::SetRoll"},
        {kNodeSetMatrix, L"cNode3D::SetMatrix"},
        {kNodeDestructor, L"cNode3D::~cNode3D"},
        {kPlayerHandsUpdate, L"cPlayerHands::Update"},
        {kEntitySetMatrix, L"iEntity3D::SetMatrix"},
        {kMeshGetModelMatrix, L"cMeshEntity::GetModelMatrix"},
        {kMeshUpdateGraphics, L"cMeshEntity::UpdateGraphics"},
        {kSubMeshUpdateGraphics, L"cSubMeshEntity::UpdateGraphics"},
        {kParticleEmitterUpdateGraphics,
         L"iParticleEmitter3D::UpdateGraphics"},
        {kRenderableGetInvModelMatrix, L"iRenderable::GetInvModelMatrix"},
        {kRendererPostEffectsRenderMotionBlur,
         L"cRendererPostEffects::RenderMotionBlur"},
        {kRendererPostEffectsRenderImageTrail,
         L"cRendererPostEffects::RenderImageTrail"},
        {kButtonHandlerUpdate, L"cButtonHandler::Update"},
        {kMouseSdlUpdate, L"cMouseSDL::Update"},
        {kPlayerAddYaw, L"cPlayer::AddYaw"},
        {kPlayerAddPitch, L"cPlayer::AddPitch"},
    };
    void** outputs[] = {
        &mapping.gameRun,
        &mapping.logicTimerReset,
        &mapping.logicTimerEndUpdateLoop,
        &mapping.logicTimerGetStepSize,
        &mapping.logicTimerWantUpdate,
        &mapping.updaterUpdate,
        &mapping.updaterOnDraw,
        &mapping.updaterOnPostBufferSwap,
        &mapping.sceneUpdateRenderList,
        &mapping.sceneRender,
        &mapping.cameraSetPosition,
        &mapping.cameraSetPitch,
        &mapping.cameraSetYaw,
        &mapping.cameraSetRoll,
        &mapping.nodeSetMatrix,
        &mapping.nodeDestructor,
        &mapping.playerHandsUpdate,
        &mapping.entitySetMatrix,
        &mapping.meshGetModelMatrix,
        &mapping.meshUpdateGraphics,
        &mapping.subMeshUpdateGraphics,
        &mapping.particleEmitterUpdateGraphics,
        &mapping.renderableGetInvModelMatrix,
        &mapping.rendererPostEffectsRenderMotionBlur,
        &mapping.rendererPostEffectsRenderImageTrail,
        &mapping.buttonHandlerUpdate,
        &mapping.mouseSdlUpdate,
        &mapping.playerAddYaw,
        &mapping.playerAddPitch,
    };
    static_assert(std::size(signatures) == std::size(outputs));
    for (std::size_t index = 0; index < std::size(signatures); ++index) {
        if (!ResolveSignature(imageBase, *text, signatures[index], *outputs[index],
                              error)) {
            mapping = {};
            return false;
        }
    }

    if (!ResolveImport(imageBase, *nt, "SDL_GetTicks", L"SDL_GetTicks",
                       mapping.sdlGetTicks, error) ||
        !ResolveImport(imageBase, *nt, "SDL_GL_SwapBuffers",
                       L"SDL_GL_SwapBuffers", mapping.sdlGlSwapBuffers, error) ||
        !ResolveImport(imageBase, *nt, "SDL_PollEvent", L"SDL_PollEvent",
                       mapping.sdlPollEvent, error) ||
        !ResolveImport(imageBase, *nt, "SDL_GetRelativeMouseState",
                       L"SDL_GetRelativeMouseState",
                       mapping.sdlGetRelativeMouseState, error) ||
        !ResolveImport(imageBase, *nt, "SDL_PumpEvents", L"SDL_PumpEvents",
                       mapping.sdlPumpEvents, error) ||
        !ResolveImport(imageBase, *nt, "NewtonUpdate", L"NewtonUpdate",
                       mapping.newtonUpdate, error)) {
        mapping = {};
        return false;
    }
    return true;
}

bool ResolveSessionMapping(const HMODULE executable, SessionMapping& mapping,
                           std::wstring& error) noexcept {
    mapping = {};
    if (executable == nullptr) {
        error = L"Main executable module is unavailable";
        return false;
    }
    const auto* imageBase = reinterpret_cast<const std::uint8_t*>(executable);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(imageBase);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(
        imageBase + static_cast<std::size_t>(dos->e_lfanew));
    const IMAGE_SECTION_HEADER* text = nullptr;
    const IMAGE_SECTION_HEADER* sections = IMAGE_FIRST_SECTION(nt);
    for (WORD index = 0; index < nt->FileHeader.NumberOfSections; ++index) {
        if (std::memcmp(sections[index].Name, ".text", 5) == 0) {
            text = &sections[index];
            break;
        }
    }
    if (text == nullptr) {
        error = L"Executable .text section is invalid";
        return false;
    }
    if (!ResolveSignature(imageBase, *text,
                          {kMainMenuSetActive, L"cMainMenu::SetActive"},
                          mapping.mainMenuSetActive, error) ||
        !ResolveSignature(imageBase, *text,
                          {kSaveHandlerLoadGameFromFile,
                           L"cSaveHandler::LoadGameFromFile"},
                          mapping.saveHandlerLoadGameFromFile, error)) {
        mapping = {};
        return false;
    }
    return true;
}

bool ResolveRenderThreadMapping(const HMODULE executable,
                                RenderThreadMapping& mapping,
                                std::wstring& error) noexcept {
    mapping = {};
    if (executable == nullptr) {
        error = L"Main executable module is unavailable";
        return false;
    }
    const auto* imageBase = reinterpret_cast<const std::uint8_t*>(executable);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(imageBase);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(
        imageBase + static_cast<std::size_t>(dos->e_lfanew));
    const IMAGE_SECTION_HEADER* sections = IMAGE_FIRST_SECTION(nt);
    for (WORD index = 0; index < nt->FileHeader.NumberOfSections; ++index) {
        if (std::memcmp(sections[index].Name, ".text", 5) == 0) {
            return ResolveSignature(imageBase, sections[index],
                                    {kRendererFetchOcclusionQueries,
                                     L"cRenderer3D::FetchOcclusionQueries"},
                                    mapping.fetchOcclusionQueries, error) &&
                   ResolveSignature(imageBase, sections[index],
                                    {kRenderListAdd, L"cRenderList::Add"},
                                    mapping.renderListAdd, error);
        }
    }
    error = L"Executable .text section is invalid";
    return false;
}

} // namespace pofps::target
