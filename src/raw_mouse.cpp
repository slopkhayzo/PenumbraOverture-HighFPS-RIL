#include "raw_mouse.h"

#include "logger.h"
#include "pattern_scan.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <span>
#include <sstream>
#include <string_view>

namespace pofps::raw_mouse {
namespace {

// The relative-mode branch of SDL 1.2.11's WM_MOUSEMOVE handling (windib
// WinMessage), from the read of lParam to the push of the motion. This is the
// code with the double counting; the fix is only used with it. '?' marks
// absolute addresses.
constexpr std::uint8_t kMoveHandlerBytes[] = {
    0x8B, 0x74, 0x24, 0x70,              // mov esi, [esp+70] (lParam)
    0xA1, 0, 0, 0, 0,                    // mov eax, [mouse_relative]
    0x8B, 0xFE,                          // mov edi, esi
    0xC1, 0xEF, 0x10,                    // shr edi, 16
    0x85, 0xC0,                          // test eax, eax
    0x74, 0x5C,                          // je absolute
    0x8B, 0x85, 0x34, 0x01, 0x00, 0x00,  // mov eax, [ebp+134]
    0x8B, 0x40, 0x08,                    // mov eax, [eax+8]
    0x99,                                // cdq
    0x2B, 0xC2,                          // sub eax, edx
    0x8B, 0xC8,                          // mov ecx, eax
    0xD1, 0xF9,                          // sar ecx, 1
    0x89, 0x4C, 0x24, 0x10,              // mov [esp+10], ecx
    0x8B, 0x95, 0x34, 0x01, 0x00, 0x00,  // mov edx, [ebp+134]
    0x2B, 0xF1,                          // sub esi, ecx
    0x8B, 0x42, 0x0C,                    // mov eax, [edx+c]
    0x99,                                // cdq
    0x2B, 0xC2,                          // sub eax, edx
    0xD1, 0xF8,                          // sar eax, 1
    0x2B, 0xF8,                          // sub edi, eax
    0x89, 0x44, 0x24, 0x14,              // mov [esp+14], eax
    0x66, 0x85, 0xF6,                    // test si, si
    0x75, 0x05,                          // jne moved
    0x66, 0x85, 0xFF,                    // test di, di
    0x74, 0x3B,                          // je done
    0x8B, 0x0D, 0, 0, 0, 0,              // mov ecx, [SDL_Window]
    0x8D, 0x44, 0x24, 0x10,              // lea eax, [esp+10]
    0x50,                                // push eax
    0x51,                                // push ecx
    0xFF, 0x15, 0, 0, 0, 0,              // call [ClientToScreen]
    0x8B, 0x54, 0x24, 0x14,              // mov edx, [esp+14]
    0x8B, 0x44, 0x24, 0x10,              // mov eax, [esp+10]
    0x52,                                // push edx
    0x50,                                // push eax
    0xFF, 0x15, 0, 0, 0, 0,              // call [SetCursorPos]
    0x57,                                // push edi
    0x56,                                // push esi
    0x6A, 0x01,                          // push 1
};
constexpr char kMoveHandlerMask[] =
    "xxxx" "x????" "xx" "xxx" "xx" "xx"
    "xxxxxx" "xxx" "x" "xx" "xx" "xx" "xxxx"
    "xxxxxx" "xx" "xxx" "x" "xx" "xx" "xx" "xxxx"
    "xxx" "xx" "xxx" "xx"
    "xx????" "xxxx" "x" "x" "xx????"
    "xxxx" "xxxx" "x" "x" "xx????" "x" "x" "xx";
static_assert(sizeof(kMoveHandlerMask) - 1 == sizeof(kMoveHandlerBytes));
constexpr std::size_t kRelativeFlagOperand = 5;

constexpr wchar_t kWindowClass[] = L"PenumbraOverture.FPSFix.RawMouse";

const volatile int* g_mouseRelative = nullptr;
HWND g_window = nullptr;  // message-only, owned by the input thread
std::atomic<bool> g_installed{false};

// Input thread -> game thread.
SRWLOCK g_lock = SRWLOCK_INIT;
Accumulator g_motion{};
std::uint64_t g_reportsTotal = 0;  // under g_lock

// Input thread only.
double g_scale = 1.0;
ULONGLONG g_scaleTime = 0;
bool g_haveAbsolute = false;
POINT g_lastAbsolute{};

// Game thread only.
bool g_wasActive = false;
bool g_failed = false;
std::uint64_t g_reportsSeen = 0;
std::uint64_t g_sdlSinceReport = 0;  // SDL counts since the last raw report
int g_sdlReadsSinceReport = 0;       // reads with SDL motion since then
ULONGLONG g_checkTime = 0;
std::uint64_t g_givenCounts = 0;
std::uint64_t g_sdlCounts = 0;
std::uint64_t g_passedCounts = 0;

std::uint64_t Magnitude(const int x, const int y) noexcept {
    return static_cast<std::uint64_t>(std::abs(x)) + static_cast<std::uint64_t>(std::abs(y));
}

// Pointer speed, and the scaling Windows applies to the cursor coordinates of
// a program that is not DPI aware.
void RefreshScale() noexcept {
    const ULONGLONG now = GetTickCount64();
    if (g_scaleTime != 0 && now - g_scaleTime < 1000) {
        return;
    }
    g_scaleTime = now;
    int speed = 10;
    if (!SystemParametersInfoW(SPI_GETMOUSESPEED, 0, &speed, 0)) {
        speed = 10;
    }
    double scale = PointerSpeedScale(speed);
    if (const HDC screen = GetDC(nullptr); screen != nullptr) {
        const int logical = GetDeviceCaps(screen, HORZRES);
        const int physical = GetDeviceCaps(screen, DESKTOPHORZRES);
        ReleaseDC(nullptr, screen);
        if (logical > 0 && physical > 0) {
            scale *= static_cast<double>(logical) / physical;
        }
    }
    g_scale = scale;
}

bool GameInForeground() noexcept {
    const HWND window = GetForegroundWindow();
    DWORD process = 0;
    return window != nullptr && GetWindowThreadProcessId(window, &process) != 0 &&
           process == GetCurrentProcessId() && !IsIconic(window);
}

void OnRawInput(const LPARAM handle) noexcept {
    RAWINPUT input{};
    UINT size = sizeof(input);
    if (GetRawInputData(reinterpret_cast<HRAWINPUT>(handle), RID_INPUT, &input, &size,
                        sizeof(RAWINPUTHEADER)) == static_cast<UINT>(-1) ||
        input.header.dwType != RIM_TYPEMOUSE) {
        return;
    }
    if (!GameInForeground()) {
        g_haveAbsolute = false;
        return;
    }
    RefreshScale();
    const RAWMOUSE& mouse = input.data.mouse;
    long x = mouse.lLastX;
    long y = mouse.lLastY;
    double scale = g_scale;
    if ((mouse.usFlags & MOUSE_MOVE_ABSOLUTE) != 0) {
        // Remote desktops, virtual machines, tablets: 0 to 65535 across the
        // screen, not subject to pointer speed.
        const bool all = (mouse.usFlags & MOUSE_VIRTUAL_DESKTOP) != 0;
        const POINT position{
            MulDiv(x, GetSystemMetrics(all ? SM_CXVIRTUALSCREEN : SM_CXSCREEN), 65535),
            MulDiv(y, GetSystemMetrics(all ? SM_CYVIRTUALSCREEN : SM_CYSCREEN), 65535)};
        x = g_haveAbsolute ? position.x - g_lastAbsolute.x : 0;
        y = g_haveAbsolute ? position.y - g_lastAbsolute.y : 0;
        g_lastAbsolute = position;
        g_haveAbsolute = true;
        scale = 1.0;
    }
    if (x == 0 && y == 0) {
        return;
    }
    AcquireSRWLockExclusive(&g_lock);
    g_motion.Add(x * scale, y * scale);
    ++g_reportsTotal;
    ReleaseSRWLockExclusive(&g_lock);
}

LRESULT CALLBACK WindowProc(const HWND window, const UINT message, const WPARAM wParam,
                            const LPARAM lParam) {
    if (message == WM_INPUT) {
        OnRawInput(lParam);
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

struct Start {
    HANDLE ready = nullptr;
    HMODULE module = nullptr;
    DWORD error = 0;
    bool ok = false;
};

DWORD WINAPI InputThread(void* const parameter) {
    auto* const start = static_cast<Start*>(parameter);
    WNDCLASSEXW windowClass{};
    windowClass.cbSize = sizeof(windowClass);
    windowClass.lpfnWndProc = &WindowProc;
    windowClass.hInstance = start->module;
    windowClass.lpszClassName = kWindowClass;
    HWND window = nullptr;
    if (RegisterClassExW(&windowClass) != 0) {
        window = CreateWindowExW(0, kWindowClass, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr,
                                 start->module, nullptr);
    }
    // Input arrives here whichever window of the process has the focus; it
    // counts only while the game is in front.
    const RAWINPUTDEVICE device{0x01, 0x02, RIDEV_INPUTSINK, window};
    start->ok = window != nullptr && RegisterRawInputDevices(&device, 1, sizeof(device));
    start->error = start->ok ? 0 : GetLastError();
    if (start->ok) {
        g_window = window;
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    }
    SetEvent(start->ready);  // start is gone after this
    if (window == nullptr) {
        return 1;
    }
    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        DispatchMessageW(&message);
    }
    return 0;
}

// Another registration in the process (an overlay, say) would take raw input
// away from the thread.
bool StillRegistered() noexcept {
    RAWINPUTDEVICE devices[16]{};
    UINT count = 16;
    const UINT found = GetRegisteredRawInputDevices(devices, &count, sizeof(RAWINPUTDEVICE));
    if (found == static_cast<UINT>(-1)) {
        return true;  // cannot tell
    }
    for (UINT i = 0; i < found; ++i) {
        if (devices[i].usUsagePage == 0x01 && devices[i].usUsage == 0x02) {
            return devices[i].hwndTarget == g_window;
        }
    }
    return false;
}

void Fail(const std::wstring& reason) noexcept {
    g_failed = true;
    logger::Write(L"Raw mouse off for this run: " + reason + L"; SDL's motion is used.");
}

} // namespace

void Accumulator::Add(const double x, const double y) noexcept {
    x_ += x;
    y_ += y;
}

void Accumulator::Take(int& x, int& y) noexcept {
    // SDL's motion is 16 bit; a game read never needs more.
    constexpr double kMost = 16000.0;
    const double wholeX = std::clamp(std::trunc(x_), -kMost, kMost);
    const double wholeY = std::clamp(std::trunc(y_), -kMost, kMost);
    x_ -= wholeX;
    y_ -= wholeY;
    x = static_cast<int>(wholeX);
    y = static_cast<int>(wholeY);
}

void Accumulator::Clear() noexcept {
    x_ = 0.0;
    y_ = 0.0;
}

double PointerSpeedScale(const int speed) noexcept {
    if (speed <= 1) {
        return 1.0 / 32.0;
    }
    if (speed == 2) {
        return 1.0 / 16.0;
    }
    if (speed <= 10) {
        return (speed - 2) / 8.0;
    }
    return 1.0 + ((std::min)(speed, 20) - 10) / 4.0;
}

bool Install(const void* const sdlFunction, std::wstring& error) noexcept {
    if (g_installed.load()) {
        error = L"already installed";
        return false;
    }
    HMODULE sdl = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            static_cast<LPCWSTR>(sdlFunction), &sdl) ||
        sdl == nullptr) {
        error = L"SDL.dll not found";
        return false;
    }
    const auto* const base = reinterpret_cast<const std::uint8_t*>(sdl);
    const auto* const dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* const nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || nt->Signature != IMAGE_NT_SIGNATURE ||
        nt->FileHeader.NumberOfSections == 0) {
        error = L"SDL.dll has no PE header";
        return false;
    }
    const IMAGE_SECTION_HEADER* const section = IMAGE_FIRST_SECTION(nt);
    if ((section->Characteristics & IMAGE_SCN_MEM_EXECUTE) == 0) {
        error = L"SDL.dll's first section is not code";
        return false;
    }
    const std::span<const std::uint8_t> code(base + section->VirtualAddress,
                                             section->Misc.VirtualSize);
    const pattern::UniqueMatch match = pattern::FindUnique(
        code, kMoveHandlerBytes, std::string_view(kMoveHandlerMask, sizeof(kMoveHandlerMask) - 1));
    if (match.count != 1) {
        error = L"not the SDL 1.2 build this fix was written for";
        return false;
    }
    std::uint32_t flag = 0;
    std::memcpy(&flag, code.data() + match.offset + kRelativeFlagOperand, sizeof(flag));
    const auto image = reinterpret_cast<std::uintptr_t>(base);
    if (flag < image || flag >= image + nt->OptionalHeader.SizeOfImage) {
        error = L"SDL.dll's relative-mode flag is outside the module";
        return false;
    }
    g_mouseRelative = reinterpret_cast<const volatile int*>(static_cast<std::uintptr_t>(flag));

    Start start{};
    start.ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&WindowProc), &start.module);
    if (start.ready == nullptr) {
        error = L"CreateEvent failed";
        return false;
    }
    const HANDLE thread = CreateThread(nullptr, 0, &InputThread, &start, 0, nullptr);
    if (thread == nullptr) {
        CloseHandle(start.ready);
        error = L"the input thread could not be started";
        return false;
    }
    const bool started = WaitForSingleObject(start.ready, 5000) == WAIT_OBJECT_0;
    CloseHandle(thread);
    if (!started) {
        // The thread still owns start; leak the event rather than free it.
        error = L"the input thread did not start";
        return false;
    }
    CloseHandle(start.ready);
    if (!start.ok) {
        error = L"raw input registration failed (error " + std::to_wstring(start.error) + L")";
        return false;
    }
    g_installed.store(true);
    return true;
}

bool Installed() noexcept { return g_installed.load(std::memory_order_relaxed); }

std::uint8_t Read(const RelativeMouseFn original, int* const x, int* const y) noexcept {
    int sdlX = 0;
    int sdlY = 0;
    const std::uint8_t buttons = original(&sdlX, &sdlY);
    int outX = sdlX;
    int outY = sdlY;
    const bool active = g_installed.load(std::memory_order_relaxed) && !g_failed &&
                        *g_mouseRelative != 0 && GameInForeground();
    AcquireSRWLockExclusive(&g_lock);
    const std::uint64_t reports = g_reportsTotal;
    if (active && g_wasActive) {
        g_motion.Take(outX, outY);
    } else {
        g_motion.Clear();  // nothing from before becoming active
    }
    ReleaseSRWLockExclusive(&g_lock);
    g_wasActive = active;

    if (!active) {
        g_passedCounts += Magnitude(sdlX, sdlY);
    } else {
        g_givenCounts += Magnitude(outX, outY);
        g_sdlCounts += Magnitude(sdlX, sdlY);
        // SDL keeps seeing motion but no raw report arrives: raw input was
        // taken away. Give the game SDL's motion again rather than none. (A
        // single jump, as when SDL centres the cursor, is not enough.)
        if (reports != g_reportsSeen) {
            g_reportsSeen = reports;
            g_sdlSinceReport = 0;
            g_sdlReadsSinceReport = 0;
        } else if (sdlX != 0 || sdlY != 0) {
            g_sdlSinceReport += Magnitude(sdlX, sdlY);
            ++g_sdlReadsSinceReport;
            if (g_sdlSinceReport > 400 && g_sdlReadsSinceReport > 50) {
                Fail(L"no raw input while SDL saw motion");
                outX = sdlX;
                outY = sdlY;
            }
        }
        const ULONGLONG now = GetTickCount64();
        if (!g_failed && now - g_checkTime >= 1000) {
            g_checkTime = now;
            if (!StillRegistered()) {
                Fail(L"another raw input registration in the process");
            }
        }
    }
    if (x != nullptr) {
        *x = outX;
    }
    if (y != nullptr) {
        *y = outY;
    }
    return buttons;
}

std::wstring ReportLine() {
    std::wostringstream line;
    line << L"Raw mouse: " << (g_failed ? L"failed" : g_wasActive ? L"active" : L"waiting")
         << L", counts given=" << g_givenCounts << L", SDL's for the same time=" << g_sdlCounts;
    if (g_givenCounts > 0) {
        line << L" (" << std::fixed << std::setprecision(3)
             << static_cast<double>(g_sdlCounts) / static_cast<double>(g_givenCounts)
             << L" times)";
    }
    line << L", SDL's passed through=" << g_passedCounts;
    return line.str();
}

} // namespace pofps::raw_mouse
