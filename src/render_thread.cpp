#include "render_thread.h"

#include "config.h"
#include "guard_thunks.h"
#include "guarded_memory.h"
#include "logger.h"

#include <Windows.h>

#include <GL/gl.h>

#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>

namespace pofps::render_thread {
namespace {

// cGame +0x38 cGraphics; cGraphics +0x00 the low-level graphics object
// (cGraphics::GetLowLevel is `mov eax,[ecx]; ret`). Its vtable has the
// iLowLevelGraphics methods in slots 0..95; cGame::Run calls SwapBuffers
// through +0x17C (slot 95), the interface's last method.
constexpr std::ptrdiff_t kGameGraphics = 0x38;
constexpr std::size_t kSlotCount = 96;
constexpr std::size_t kSwapBuffersSlot = 95;
constexpr std::size_t kCreateOcclusionQuerySlot = 32;
constexpr std::size_t kDestroyOcclusionQuerySlot = 33;

// Slots the main thread may call while the render thread owns the context
// (research/analysis/lowlevel-main-slots.txt; each called every frame or tick
// in play): getters that touch no GL state, and factories of objects that GL
// contexts share (textures, vertex buffers, programs), which the upload
// context creates. 2 GetCaps (a switch over cached capabilities),
// 5 GetScreenSize, 6 GetVirtualSize (plain fields), 19 CreateTexture,
// 22 CreateGpuProgram, 63 CreateVertexBuffer (VBO or vertex array).
// Occlusion queries are not shared between contexts: their slots are handed
// to the render thread instead, as is SwapBuffers.
constexpr std::array<std::size_t, 6> kPassSlots = {2, 5, 6, 19, 22, 63};

enum Owner : int { kMain = 0, kRender = 1 };

enum class RequestType { call, makeCurrent, release, quit };

struct Request {
    RequestType type = RequestType::call;
    Call call = nullptr;
    void* context = nullptr;
    void* sync = nullptr;
    BOOL result = FALSE;
};

using GLsync = void*;
using FenceSyncFn = GLsync(__stdcall*)(unsigned int condition, unsigned int flags);
using WaitSyncFn = void(__stdcall*)(GLsync sync, unsigned int flags,
                                    unsigned long long timeout);
using DeleteSyncFn = void(__stdcall*)(GLsync sync);
constexpr unsigned int kSyncGpuCommandsComplete = 0x9117;
constexpr unsigned long long kTimeoutIgnored = 0xFFFFFFFFFFFFFFFFULL;

Settings g_settings{};
void* g_game = nullptr;
DWORD g_mainThreadId = 0;
std::atomic<int> g_owner{kMain};
bool g_disabled = false;
bool g_patched = false;
int g_cleanFrames = 0;
int g_inlineRenderCalls = 0;

HDC g_dc = nullptr;
HGLRC g_gameContext = nullptr;
HGLRC g_uploadContext = nullptr;
FenceSyncFn g_fenceSync = nullptr;
WaitSyncFn g_waitSync = nullptr;
DeleteSyncFn g_deleteSync = nullptr;

HANDLE g_thread = nullptr;
HANDLE g_postEvent = nullptr;
HANDLE g_doneEvent = nullptr;
Request g_request{};
std::atomic<std::uint32_t> g_posted{0};
std::atomic<std::uint32_t> g_done{0};
std::int64_t g_frequency = 0;

// Phase 3: the render thread's own frame loop and the world lock.
std::atomic<bool> g_loop{false};
std::atomic<bool> g_mainWantsWorld{false};
SRWLOCK g_world = SRWLOCK_INIT;
bool g_mainHoldsWorld = false;
// The main thread's GL work (tick and render list, on the upload context)
// must be complete before the render thread's next frame reads it: a fence
// placed when the main thread releases the world, waited for (on the GPU)
// by the next frame.
std::atomic<void*> g_worldFence{nullptr};
FrameFn g_frame = nullptr;
FrameFn g_present = nullptr;
void (*g_loopStopped)() = nullptr;

void** g_vtable = nullptr;
std::array<void*, kSlotCount> g_original{};

// Counters (main thread), reported and reset by ReportLine.
struct Counters {
    std::uint64_t handovers = 0;
    std::int64_t handoverTicks = 0;
    std::uint64_t toRender = 0;
    std::uint64_t toMain = 0;
    std::uint64_t worldTaken = 0;  // by the main thread
    std::int64_t worldWait = 0;
    std::int64_t worldWaitMax = 0;
    std::array<std::uint32_t, kSlotCount> outsideCalls{};
};
Counters g_counters{};
std::array<bool, kSlotCount> g_slotLogged{};
std::uint64_t g_totalToMain = 0;

std::int64_t Now() noexcept {
    LARGE_INTEGER counter{};
    QueryPerformanceCounter(&counter);
    return counter.QuadPart;
}

std::int64_t MicrosecondsToTicks(const int microseconds) noexcept {
    return g_frequency * microseconds / 1000000;
}

std::uintptr_t ImageRva(const std::uint32_t address) noexcept {
    const auto base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
    return address >= base ? address - base : address;
}

// --- hand-over ------------------------------------------------------------

// Runs the posted request, if any. Render thread only.
bool ServiceRequest(std::uint32_t& seen) {
    if (g_posted.load(std::memory_order_acquire) == seen) {
        return false;
    }
    seen = g_posted.load(std::memory_order_acquire);
    Request& request = g_request;
    bool quit = false;
    switch (request.type) {
    case RequestType::call:
        if (request.sync != nullptr) {
            g_waitSync(static_cast<GLsync>(request.sync), 0, kTimeoutIgnored);
            g_deleteSync(static_cast<GLsync>(request.sync));
        }
        request.call(request.context);
        break;
    case RequestType::makeCurrent:
        request.result = wglMakeCurrent(g_dc, g_gameContext);
        break;
    case RequestType::release:
        glFlush();
        request.result = wglMakeCurrent(nullptr, nullptr);
        break;
    case RequestType::quit:
        quit = true;
        break;
    }
    g_done.store(seen, std::memory_order_release);
    SetEvent(g_doneEvent);
    return quit;
}

DWORD WINAPI RenderThreadMain(void*) {
    std::uint32_t seen = 0;
    for (;;) {
        // The frame loop (Phase 3): frames back to back while the loop is on,
        // each under the world lock, requests served between frames. The
        // lock is only ever tried, never waited for, so a request the main
        // thread posts while it holds the lock is always served.
        while (g_loop.load(std::memory_order_acquire)) {
            if (g_posted.load(std::memory_order_acquire) != seen) {
                if (ServiceRequest(seen)) {
                    return 0;
                }
                continue;
            }
            if (g_mainWantsWorld.load(std::memory_order_acquire) ||
                !TryAcquireSRWLockExclusive(&g_world)) {
                YieldProcessor();
                SwitchToThread();
                continue;
            }
            WaitWorldFence();
            const bool draw = g_loop.load(std::memory_order_acquire);
            if (draw) {
                g_frame();
            }
            ReleaseSRWLockExclusive(&g_world);
            if (draw) {
                g_present();
            }
        }
        const std::int64_t spinEnd = Now() + MicrosecondsToTicks(g_settings.renderSpinMicroseconds);
        while (g_posted.load(std::memory_order_acquire) == seen &&
               !g_loop.load(std::memory_order_acquire) && Now() < spinEnd) {
            YieldProcessor();
        }
        if (g_posted.load(std::memory_order_acquire) == seen) {
            if (!g_loop.load(std::memory_order_acquire)) {
                WaitForSingleObject(g_postEvent, 1);
            }
            continue;
        }
        if (ServiceRequest(seen)) {
            return 0;
        }
    }
}

// Main thread: hand one request over and wait for it. While waiting, sent
// window messages are still dispatched (a driver or SDL may send some).
void Post(const Request& request) {
    g_request = request;
    const std::uint32_t ticket = g_posted.load(std::memory_order_relaxed) + 1;
    g_posted.store(ticket, std::memory_order_release);
    SetEvent(g_postEvent);
    const std::int64_t spinEnd = Now() + MicrosecondsToTicks(g_settings.mainSpinMicroseconds);
    while (g_done.load(std::memory_order_acquire) != ticket && Now() < spinEnd) {
        YieldProcessor();
    }
    while (g_done.load(std::memory_order_acquire) != ticket) {
        const DWORD wait = MsgWaitForMultipleObjectsEx(1, &g_doneEvent, INFINITE,
                                                       QS_SENDMESSAGE, 0);
        if (wait == WAIT_OBJECT_0 + 1) {
            MSG message{};
            PeekMessageW(&message, nullptr, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
        }
    }
}

bool StartThread() {
    if (g_thread != nullptr) {
        return true;
    }
    g_postEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_doneEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (g_postEvent == nullptr || g_doneEvent == nullptr) {
        return false;
    }
    g_thread = CreateThread(nullptr, 0, RenderThreadMain, nullptr, 0, nullptr);
    if (g_thread == nullptr) {
        return false;
    }
    SetThreadPriority(g_thread, GetThreadPriority(GetCurrentThread()));
    return true;
}

void Disable(const std::wstring& reason) {
    g_disabled = true;
    logger::Write(L"Render thread disabled: " + reason);
}

// --- moving the context -------------------------------------------------

void MoveToRender() {
    const HDC dc = wglGetCurrentDC();
    const HGLRC game = wglGetCurrentContext();
    if (dc == nullptr || game == nullptr) {
        return;  // no context on the main thread right now; try next frame
    }
    if (!StartThread()) {
        Disable(L"the render thread could not be started");
        return;
    }
    if (g_uploadContext == nullptr) {
        const HGLRC upload = wglCreateContext(dc);
        if (upload == nullptr) {
            Disable(L"wglCreateContext failed for the upload context");
            return;
        }
        wglMakeCurrent(nullptr, nullptr);
        if (!wglShareLists(game, upload)) {
            const DWORD error = GetLastError();
            wglMakeCurrent(dc, game);
            wglDeleteContext(upload);
            Disable(L"wglShareLists failed (error " + std::to_wstring(error) + L")");
            return;
        }
        g_uploadContext = upload;
    } else {
        wglMakeCurrent(nullptr, nullptr);
    }
    g_dc = dc;
    g_gameContext = game;
    Request request{};
    request.type = RequestType::makeCurrent;
    Post(request);
    if (!g_request.result) {
        wglMakeCurrent(dc, game);
        Disable(L"the render thread could not make the game's context current");
        return;
    }
    if (!wglMakeCurrent(dc, g_uploadContext)) {
        Request back{};
        back.type = RequestType::release;
        Post(back);
        wglMakeCurrent(dc, game);
        Disable(L"the upload context could not be made current");
        return;
    }
    if (g_fenceSync == nullptr) {
        g_fenceSync = reinterpret_cast<FenceSyncFn>(wglGetProcAddress("glFenceSync"));
        g_waitSync = reinterpret_cast<WaitSyncFn>(wglGetProcAddress("glWaitSync"));
        g_deleteSync = reinterpret_cast<DeleteSyncFn>(wglGetProcAddress("glDeleteSync"));
        if (g_fenceSync == nullptr || g_waitSync == nullptr || g_deleteSync == nullptr) {
            g_fenceSync = nullptr;
            logger::Write(L"Render thread: no GL_ARB_sync; uploads are finished with glFinish.");
        }
    }
    g_owner.store(kRender, std::memory_order_release);
    ++g_counters.toRender;
    if (g_counters.toRender == 1 && g_totalToMain == 0) {
        logger::Write(L"Render thread: the game's GL context moved to the render thread.");
    }
}

void MoveToMain() {
    // The frame loop stops first; the release is served after the frame in
    // flight (if any).
    const bool wasLooping = g_loop.exchange(false, std::memory_order_acq_rel);
    Request request{};
    request.type = RequestType::release;
    Post(request);
    wglMakeCurrent(g_dc, g_gameContext);
    g_owner.store(kMain, std::memory_order_release);
    ++g_counters.toMain;
    ++g_totalToMain;
    if (wasLooping && g_loopStopped != nullptr) {
        g_loopStopped();
    }
}

// --- guards -------------------------------------------------------------

std::array<bool, kSlotCount> g_pass{};

void OnGuard(const std::uint32_t slot, const std::uint32_t caller) {
    if (g_pass[slot] || GetCurrentThreadId() != g_mainThreadId ||
        g_inlineRenderCalls != 0) {
        return;
    }
    ++g_counters.outsideCalls[slot];
    g_cleanFrames = 0;
    if (!g_slotLogged[slot]) {
        g_slotLogged[slot] = true;
        wchar_t text[200];
        swprintf_s(text,
                   L"Render thread: main thread calls low-level graphics slot %u "
                   L"(+0x%03X) outside the render, from RVA 0x%06X%s",
                   slot, slot * 4, static_cast<unsigned>(ImageRva(caller)),
                   g_owner.load(std::memory_order_relaxed) == kRender
                       ? L"; the context moves back (serial)"
                       : L"");
        logger::Write(text);
    }
    if (g_owner.load(std::memory_order_relaxed) == kRender) {
        MoveToMain();
    }
}

using SwapBuffersFn = void(__fastcall*)(void* self, void*);

struct SwapContext {
    void* self;
};

void CallSwapBuffers(void* context) {
    reinterpret_cast<SwapBuffersFn>(g_original[kSwapBuffersSlot])(
        static_cast<SwapContext*>(context)->self, nullptr);
}

void __fastcall SwapBuffersSlot(void* self, void*) {
    if (GetCurrentThreadId() == g_mainThreadId && g_loop.load(std::memory_order_acquire)) {
        return;  // the render thread presents its own frames
    }
    SwapContext context{self};
    if (GetCurrentThreadId() == g_mainThreadId && RunOnRenderThread(&CallSwapBuffers, &context)) {
        return;
    }
    ++g_inlineRenderCalls;
    CallSwapBuffers(&context);
    --g_inlineRenderCalls;
}

using CreateQueryFn = void*(__fastcall*)(void* self, void*);
using DestroyQueryFn = void(__fastcall*)(void* self, void*, void* query);

struct QueryContext {
    void* self;
    void* query;
};

void CallCreateQuery(void* context) {
    auto* c = static_cast<QueryContext*>(context);
    c->query = reinterpret_cast<CreateQueryFn>(g_original[kCreateOcclusionQuerySlot])(c->self, nullptr);
}

void CallDestroyQuery(void* context) {
    auto* c = static_cast<QueryContext*>(context);
    reinterpret_cast<DestroyQueryFn>(g_original[kDestroyOcclusionQuerySlot])(c->self, nullptr, c->query);
}

void* __fastcall CreateOcclusionQuerySlot(void* self, void*) {
    QueryContext context{self, nullptr};
    if (!(GetCurrentThreadId() == g_mainThreadId && RunOnRenderThread(&CallCreateQuery, &context))) {
        CallCreateQuery(&context);
    }
    return context.query;
}

void __fastcall DestroyOcclusionQuerySlot(void* self, void*, void* query) {
    QueryContext context{self, query};
    if (!(GetCurrentThreadId() == g_mainThreadId && RunOnRenderThread(&CallDestroyQuery, &context))) {
        CallDestroyQuery(&context);
    }
}

bool IsExecutable(const void* address) {
    MEMORY_BASIC_INFORMATION info{};
    return VirtualQuery(address, &info, sizeof(info)) == sizeof(info) &&
           (info.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                            PAGE_EXECUTE_WRITECOPY)) != 0;
}

bool PatchGuards() {
    void* graphics = nullptr;
    void* lowLevel = nullptr;
    void** vtable = nullptr;
    if (!memory::TryReadAt(g_game, kGameGraphics, graphics) ||
        !memory::TryReadAt(graphics, 0, lowLevel) ||
        !memory::TryReadAt(lowLevel, 0, vtable) || vtable == nullptr) {
        Disable(L"the low-level graphics object was not found");
        return false;
    }
    for (std::size_t slot = 0; slot < kSlotCount; ++slot) {
        void* entry = nullptr;
        if (!memory::TryReadAt(vtable, static_cast<std::ptrdiff_t>(slot * 4), entry) ||
            !IsExecutable(entry)) {
            Disable(L"low-level graphics vtable slot " + std::to_wstring(slot) +
                    L" is not code");
            return false;
        }
        g_original[slot] = entry;
    }
    std::array<void*, kSlotCount> replacement{};
    if (!guard::Build(g_original.data(), kSlotCount, &OnGuard, replacement.data())) {
        Disable(L"the guard thunks could not be built");
        return false;
    }
    replacement[kSwapBuffersSlot] = reinterpret_cast<void*>(&SwapBuffersSlot);
    replacement[kCreateOcclusionQuerySlot] = reinterpret_cast<void*>(&CreateOcclusionQuerySlot);
    replacement[kDestroyOcclusionQuerySlot] = reinterpret_cast<void*>(&DestroyOcclusionQuerySlot);
    for (const std::size_t slot : kPassSlots) {
        g_pass[slot] = true;
    }
    DWORD old = 0;
    if (!VirtualProtect(vtable, kSlotCount * 4, PAGE_READWRITE, &old)) {
        Disable(L"the vtable could not be made writable");
        return false;
    }
    std::memcpy(vtable, replacement.data(), kSlotCount * 4);
    VirtualProtect(vtable, kSlotCount * 4, old, &old);
    g_vtable = vtable;
    wchar_t text[128];
    swprintf_s(text, L"Render thread: %u low-level graphics slots guarded (vtable RVA 0x%06X).",
               static_cast<unsigned>(kSlotCount),
               static_cast<unsigned>(ImageRva(static_cast<std::uint32_t>(
                   reinterpret_cast<std::uintptr_t>(vtable)))));
    logger::Write(text);
    return true;
}

std::wstring ReadIni(const std::wstring& ini, const wchar_t* key, const wchar_t* fallback) {
    std::array<wchar_t, 64> buffer{};
    const DWORD length = GetPrivateProfileStringW(L"RenderThread", key, fallback, buffer.data(),
                                                  static_cast<DWORD>(buffer.size()), ini.c_str());
    return std::wstring(buffer.data(), length);
}

} // namespace

Settings LoadSettings(const std::wstring& ini) {
    Settings s{};
    s.enabled = ReadBool(ini, L"RenderThread", L"Enabled", false);
    const auto part = [&](const wchar_t* key) {
        return ReadBool(ini, L"RenderThread", key, s.enabled);
    };
    s.loop = part(L"Loop");
    s.concurrent = part(L"Concurrent");
    s.arena = part(L"Arena");
    s.deferDeletes = part(L"DeferDeletes");
    s.cameraProxy = part(L"CameraProxy");
    s.twoLists = part(L"TwoLists");
    s.lights = part(L"Lights");
    s.effects = part(L"Effects");
    s.skinning = part(L"Skinning");
    s.gui = part(L"Gui");
    s.stressMoves = static_cast<int>(
        GetPrivateProfileIntW(L"RenderThread", L"StressMoves", 0, ini.c_str()));
    s.testLostQueries = static_cast<int>(
        GetPrivateProfileIntW(L"RenderThread", L"TestLostQueries", 0, ini.c_str()));
    s.presentDelayMs = _wtof(ReadIni(ini, L"PresentDelay", L"-1").c_str());
    s.activateFrames = static_cast<int>(
        GetPrivateProfileIntW(L"RenderThread", L"ActivateFrames", 60, ini.c_str()));
    s.mainSpinMicroseconds = static_cast<int>(
        GetPrivateProfileIntW(L"RenderThread", L"MainSpinMicroseconds", 50, ini.c_str()));
    s.renderSpinMicroseconds = static_cast<int>(
        GetPrivateProfileIntW(L"RenderThread", L"RenderSpinMicroseconds", 300, ini.c_str()));
    return s;
}

void Configure(const Settings& settings) noexcept {
    g_settings = settings;
    LARGE_INTEGER frequency{};
    QueryPerformanceFrequency(&frequency);
    g_frequency = frequency.QuadPart;
}

bool Enabled() noexcept { return g_settings.enabled && !g_disabled; }

void OnGameRunBegin(void* game) noexcept {
    g_game = game;
    g_mainThreadId = GetCurrentThreadId();
}

void OnGameRunEnd() noexcept {
    if (g_owner.load(std::memory_order_relaxed) == kRender) {
        MoveToMain();
        logger::Write(L"Render thread: the context is back on the main thread for shutdown.");
    }
    if (g_thread != nullptr) {
        Request request{};
        request.type = RequestType::quit;
        Post(request);
        WaitForSingleObject(g_thread, 1000);
        CloseHandle(g_thread);
        g_thread = nullptr;
    }
    g_disabled = true;
}

void BeforeSceneRender() noexcept {
    if (!Enabled() || g_game == nullptr || GetCurrentThreadId() != g_mainThreadId) {
        return;
    }
    if (!g_patched) {
        g_patched = true;
        if (!PatchGuards()) {
            return;
        }
    }
    if (g_owner.load(std::memory_order_relaxed) == kMain &&
        ++g_cleanFrames >= g_settings.activateFrames) {
        MoveToRender();
    }
}

bool Active() noexcept { return g_owner.load(std::memory_order_acquire) == kRender; }

bool RunOnRenderThread(const Call call, void* context) noexcept {
    if (g_owner.load(std::memory_order_acquire) != kRender) {
        return false;
    }
    const std::int64_t begin = Now();
    Request request{};
    request.call = call;
    request.context = context;
    if (g_fenceSync != nullptr) {
        request.sync = g_fenceSync(kSyncGpuCommandsComplete, 0);
        glFlush();
    } else {
        glFinish();
    }
    Post(request);
    ++g_counters.handovers;
    g_counters.handoverTicks += Now() - begin;
    return true;
}

void SetFrameFunction(const FrameFn frame, const FrameFn present) noexcept {
    g_frame = frame;
    g_present = present;
}

bool StartLoop() noexcept {
    if (g_frame == nullptr || g_present == nullptr || g_owner.load(std::memory_order_acquire) != kRender) {
        return false;
    }
    g_loop.store(true, std::memory_order_release);
    SetEvent(g_postEvent);
    return true;
}

bool LoopActive() noexcept { return g_loop.load(std::memory_order_acquire); }

bool LoopConfigured() noexcept { return g_settings.loop && Enabled(); }

void SetLoopStoppedCallback(void (*callback)()) noexcept { g_loopStopped = callback; }

void MainAcquireWorld() noexcept {
    if (g_mainHoldsWorld) {
        return;
    }
    const std::int64_t begin = Now();
    g_mainWantsWorld.store(true, std::memory_order_release);
    AcquireSRWLockExclusive(&g_world);
    g_mainWantsWorld.store(false, std::memory_order_release);
    g_mainHoldsWorld = true;
    const std::int64_t waited = Now() - begin;
    ++g_counters.worldTaken;
    g_counters.worldWait += waited;
    g_counters.worldWaitMax = waited > g_counters.worldWaitMax ? waited : g_counters.worldWaitMax;
}

void MainReleaseWorld() noexcept {
    if (!g_mainHoldsWorld) {
        return;
    }
    PlaceWorldFence();
    g_mainHoldsWorld = false;
    ReleaseSRWLockExclusive(&g_world);
}

bool MainHoldsWorld() noexcept { return g_mainHoldsWorld; }

bool OnMainThread() noexcept { return GetCurrentThreadId() == g_mainThreadId; }

void StressMove() noexcept {
    static int ticks = 0;
    if (g_settings.stressMoves <= 0 || g_owner.load(std::memory_order_relaxed) != kRender ||
        ++ticks < g_settings.stressMoves) {
        return;
    }
    ticks = 0;
    MoveToMain();
    g_cleanFrames = g_settings.activateFrames - 2;  // and back after two frames
}

void PlaceWorldFence() noexcept {
    if (g_owner.load(std::memory_order_relaxed) != kRender) {
        return;
    }
    if (g_fenceSync == nullptr) {
        glFinish();
        return;
    }
    void* const fence = g_fenceSync(kSyncGpuCommandsComplete, 0);
    glFlush();
    if (void* old = g_worldFence.exchange(fence, std::memory_order_acq_rel)) {
        g_deleteSync(static_cast<GLsync>(old));  // never waited for: a newer one covers it
    }
}

void WaitWorldFence() noexcept {
    if (void* fence = g_worldFence.exchange(nullptr, std::memory_order_acq_rel)) {
        g_waitSync(static_cast<GLsync>(fence), 0, kTimeoutIgnored);
        g_deleteSync(static_cast<GLsync>(fence));
    }
}

void SwapOnThisThread() noexcept {
    void* graphics = nullptr;
    void* lowLevel = nullptr;
    if (memory::TryReadAt(g_game, kGameGraphics, graphics) &&
        memory::TryReadAt(graphics, 0, lowLevel) && g_original[kSwapBuffersSlot] != nullptr) {
        reinterpret_cast<SwapBuffersFn>(g_original[kSwapBuffersSlot])(lowLevel, nullptr);
    }
}

void EnterInlineRenderCall() noexcept { ++g_inlineRenderCalls; }
void LeaveInlineRenderCall() noexcept { --g_inlineRenderCalls; }

std::wstring ReportLine() {
    std::wostringstream line;
    line << L"Render thread: owner=" << (Active() ? L"render" : L"main")
         << L", handovers=" << g_counters.handovers;
    if (g_counters.handovers != 0 && g_frequency > 0) {
        line << L" (mean " << std::fixed;
        line.precision(1);
        line << (static_cast<double>(g_counters.handoverTicks) * 1.0e6 /
                 static_cast<double>(g_frequency) / static_cast<double>(g_counters.handovers))
             << L" us incl. the call)";
    }
    line << L", moves to render=" << g_counters.toRender << L", to main=" << g_counters.toMain
         << L", world taken=" << g_counters.worldTaken << L" (wait ms "
         << (g_counters.worldTaken != 0 && g_frequency > 0
                 ? static_cast<double>(g_counters.worldWait) * 1.0e3 /
                       static_cast<double>(g_frequency) / static_cast<double>(g_counters.worldTaken)
                 : 0.0)
         << L", max "
         << (g_frequency > 0 ? static_cast<double>(g_counters.worldWaitMax) * 1.0e3 /
                                   static_cast<double>(g_frequency)
                             : 0.0)
         << L")"
         << L", main-thread slot calls outside the render:";
    bool any = false;
    for (std::size_t slot = 0; slot < kSlotCount; ++slot) {
        if (g_counters.outsideCalls[slot] != 0) {
            line << L" " << slot << L"x" << g_counters.outsideCalls[slot];
            any = true;
        }
    }
    if (!any) {
        line << L" none";
    }
    if (g_disabled && g_settings.enabled) {
        line << L" [disabled]";
    }
    g_counters = {};
    return line.str();
}

} // namespace pofps::render_thread
