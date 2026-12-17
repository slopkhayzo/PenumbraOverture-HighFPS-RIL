#include "query_watch.h"

#include "guarded_memory.h"
#include "logger.h"

#include <Windows.h>

#include <GL/gl.h>

#include <array>
#include <atomic>
#include <cstdint>

namespace pofps::query_watch {
namespace {

// cOcclusionQueryOGL: +0x04 the last sample count, +0x08 the query's name.
constexpr std::uintptr_t kImageBase = 0x00400000;
constexpr std::uintptr_t kFetchResults = 0x5729D0;
constexpr std::ptrdiff_t kName = 0x08;
// The game's pointers to glGenQueriesARB (the constructor calls it through
// this one); the code below is checked up to the second call.
constexpr std::uintptr_t kGenQueries = 0x695D58;
constexpr std::uintptr_t kConstructorCall = 0x572991;
constexpr std::array<std::uint8_t, 32> kFetchCode = {
    0x51, 0x56, 0x8D, 0x44, 0x24, 0x04, 0x50, 0x8B, 0xF1, 0x8B, 0x4E, 0x08, 0x68, 0x67, 0x88, 0x00,
    0x00, 0x51, 0xC7, 0x44, 0x24, 0x10, 0x00, 0x00, 0x00, 0x00, 0xFF, 0x15, 0x6C, 0x5D, 0x69, 0x00};
constexpr std::array<std::uint8_t, 6> kConstructorCode = {0xFF, 0x15, 0x58, 0x5D, 0x69, 0x00};

constexpr int kLimitMs = 250;
// After one loss others may follow in the same frame; they cost less.
constexpr int kNextLimitMs = 30;
constexpr int kNextWindowMs = 2000;

using FetchFn = bool(__fastcall*)(void* self, void*);
using GenQueriesFn = void(__stdcall*)(GLsizei count, GLuint* names);

FetchFn g_fetch = nullptr;
int g_testLoseEvery = 0;

// Queries are fetched on one thread at a time: whichever draws.
void* g_waitingFor = nullptr;
std::int64_t g_waitBegin = 0;
std::int64_t g_lastLoss = 0;
std::int64_t g_frequency = 0;
int g_untilTestLoss = 0;
bool g_testLoss = false;
std::atomic<std::uint32_t> g_losses{0};

std::int64_t Now() noexcept {
    LARGE_INTEGER counter{};
    QueryPerformanceCounter(&counter);
    return counter.QuadPart;
}

std::int64_t Ticks(const int milliseconds) noexcept { return g_frequency * milliseconds / 1000; }

void Renew(void* query) noexcept {
    GenQueriesFn generate = nullptr;
    if (!memory::TryCopy(&generate, reinterpret_cast<const void*>(kGenQueries), sizeof(generate)) ||
        generate == nullptr) {
        return;
    }
    // The old name is left alone: deleting it could wait for the same result.
    GLuint name = 0;
    generate(1, &name);
    if (name != 0) {
        *reinterpret_cast<GLuint*>(static_cast<std::uint8_t*>(query) + kName) = name;
    }
}

bool __fastcall FetchDetour(void* self, void*) {
    if (g_waitingFor != self && g_testLoseEvery > 0 && --g_untilTestLoss <= 0) {
        g_untilTestLoss = g_testLoseEvery;
        g_testLoss = true;
    }
    if (!g_testLoss && g_fetch(self, nullptr)) {
        g_waitingFor = nullptr;
        return true;
    }
    const std::int64_t now = Now();
    if (g_waitingFor != self) {
        g_waitingFor = self;
        g_waitBegin = now;
        return false;
    }
    const bool again = g_lastLoss != 0 && now - g_lastLoss < Ticks(kNextWindowMs);
    if (now - g_waitBegin < Ticks(again ? kNextLimitMs : kLimitMs)) {
        return false;
    }
    g_waitingFor = nullptr;
    g_testLoss = false;
    g_lastLoss = now;
    const std::uint32_t count = g_losses.fetch_add(1, std::memory_order_relaxed) + 1;
    if (count <= 5) {
        logger::Write(L"Occlusion query without a result (number " + std::to_wstring(count) +
                      L" in this run); its last result stays and it gets a new name.");
    }
    Renew(self);
    return true;
}

} // namespace

bool Configure(const int testLoseEvery) noexcept {
    std::array<std::uint8_t, kFetchCode.size()> fetch{};
    std::array<std::uint8_t, kConstructorCode.size()> constructor{};
    LARGE_INTEGER frequency{};
    if (reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr)) != kImageBase ||
        !memory::TryCopy(fetch.data(), reinterpret_cast<const void*>(kFetchResults), fetch.size()) ||
        !memory::TryCopy(constructor.data(), reinterpret_cast<const void*>(kConstructorCall),
                         constructor.size()) ||
        fetch != kFetchCode || constructor != kConstructorCode ||
        !QueryPerformanceFrequency(&frequency)) {
        return false;
    }
    g_frequency = frequency.QuadPart;
    g_testLoseEvery = testLoseEvery;
    g_untilTestLoss = testLoseEvery;
    return true;
}

Hook FetchHook() noexcept {
    return {reinterpret_cast<void*>(kFetchResults), reinterpret_cast<void*>(&FetchDetour),
            reinterpret_cast<void**>(&g_fetch)};
}

std::wstring ReportPart() {
    const std::uint32_t losses = g_losses.load(std::memory_order_relaxed);
    return losses == 0 ? std::wstring{} : L", occlusion queries lost=" + std::to_wstring(losses);
}

} // namespace pofps::query_watch
