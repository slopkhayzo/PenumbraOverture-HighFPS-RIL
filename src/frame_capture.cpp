#include "frame_capture.h"

#include "logger.h"

#include <Windows.h>
#include <GL/gl.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <sstream>

namespace pofps::frame_capture {
namespace {

constexpr unsigned int kGlBgra = 0x80E1;
constexpr unsigned int kReadFramebuffer = 0x8CA8;
constexpr unsigned int kDrawFramebuffer = 0x8CA9;
constexpr unsigned int kFramebuffer = 0x8D40;
constexpr unsigned int kRenderbuffer = 0x8D41;
constexpr unsigned int kColorAttachment = 0x8CE0;
constexpr unsigned int kDepthStencilAttachment = 0x821A;
constexpr unsigned int kDepth24Stencil8 = 0x88F0;
constexpr unsigned int kFramebufferComplete = 0x8CD5;

// A window that is minimized (SDL 1.2 does that to a full-screen game when
// another window takes the focus) or covered owns no pixels: nothing can be
// read back and occlusion queries count nothing. In a capture session the
// game therefore draws into this framebuffer, copied to the window at each
// swap. Framebuffers belong to one context; the game's moves between threads.
struct Offscreen {
    using GenFn = void(__stdcall*)(int count, unsigned int* names);
    using BindFn = void(__stdcall*)(unsigned int target, unsigned int name);
    using StorageFn = void(__stdcall*)(unsigned int target, unsigned int format, int width,
                                       int height);
    using AttachFn = void(__stdcall*)(unsigned int target, unsigned int attachment,
                                      unsigned int bufferTarget, unsigned int name);
    using StatusFn = unsigned int(__stdcall*)(unsigned int target);
    using BlitFn = void(__stdcall*)(int, int, int, int, int, int, int, int, unsigned int mask,
                                    unsigned int filter);
    BindFn bind = nullptr;
    BlitFn blit = nullptr;
    unsigned int name = 0;
    HGLRC context = nullptr;
    int width = 0;
    int height = 0;
    bool failed = false;
};
Offscreen g_offscreen{};

template <typename Fn>
Fn GlFunction(const char* name) noexcept {
    return reinterpret_cast<Fn>(wglGetProcAddress(name));
}

// After a swap, so the picture just shown was the window's own.
void MakeOffscreen() noexcept {
    if (g_offscreen.name != 0 || g_offscreen.failed) {
        return;
    }
    GLint viewport[4]{};
    glGetIntegerv(GL_VIEWPORT, viewport);
    if (viewport[2] < 320 || viewport[3] < 200) {
        return;  // not the game's picture yet
    }
    g_offscreen.failed = true;
    const auto genFramebuffers = GlFunction<Offscreen::GenFn>("glGenFramebuffers");
    const auto genRenderbuffers = GlFunction<Offscreen::GenFn>("glGenRenderbuffers");
    const auto bindRenderbuffer = GlFunction<Offscreen::BindFn>("glBindRenderbuffer");
    const auto storage = GlFunction<Offscreen::StorageFn>("glRenderbufferStorage");
    const auto attach = GlFunction<Offscreen::AttachFn>("glFramebufferRenderbuffer");
    const auto status = GlFunction<Offscreen::StatusFn>("glCheckFramebufferStatus");
    g_offscreen.bind = GlFunction<Offscreen::BindFn>("glBindFramebuffer");
    g_offscreen.blit = GlFunction<Offscreen::BlitFn>("glBlitFramebuffer");
    if (genFramebuffers == nullptr || genRenderbuffers == nullptr || bindRenderbuffer == nullptr ||
        storage == nullptr || attach == nullptr || status == nullptr ||
        g_offscreen.bind == nullptr || g_offscreen.blit == nullptr) {
        logger::Write(L"Frame captures: no framebuffer objects; the window must stay visible.");
        return;
    }
    GLint alphaBits = 0;
    glGetIntegerv(GL_ALPHA_BITS, &alphaBits);
    std::array<unsigned int, 2> buffers{};
    unsigned int name = 0;
    genFramebuffers(1, &name);
    genRenderbuffers(static_cast<int>(buffers.size()), buffers.data());
    bindRenderbuffer(kRenderbuffer, buffers[0]);
    // As the window's: without alpha, screen copies (post effects) read 1.
    storage(kRenderbuffer, alphaBits > 0 ? GL_RGBA8 : GL_RGB8, viewport[2], viewport[3]);
    bindRenderbuffer(kRenderbuffer, buffers[1]);
    storage(kRenderbuffer, kDepth24Stencil8, viewport[2], viewport[3]);
    bindRenderbuffer(kRenderbuffer, 0);
    g_offscreen.bind(kFramebuffer, name);
    attach(kFramebuffer, kColorAttachment, kRenderbuffer, buffers[0]);
    attach(kFramebuffer, kDepthStencilAttachment, kRenderbuffer, buffers[1]);
    const bool complete = status(kFramebuffer) == kFramebufferComplete;
    g_offscreen.bind(kFramebuffer, 0);
    if (!complete) {
        logger::Write(L"Frame captures: the framebuffer is incomplete; the window must stay visible.");
        return;
    }
    g_offscreen.name = name;
    g_offscreen.width = viewport[2];
    g_offscreen.height = viewport[3];
    g_offscreen.context = wglGetCurrentContext();
    g_offscreen.failed = false;
    logger::Write(L"Frame captures: the game draws offscreen (" + std::to_wstring(viewport[2]) +
                  L"x" + std::to_wstring(viewport[3]) + L", " + (alphaBits > 0 ? L"RGBA" : L"RGB") +
                  L"), the window may be covered or minimized.");
}

[[nodiscard]] bool OffscreenHere() noexcept {
    return g_offscreen.name != 0 && wglGetCurrentContext() == g_offscreen.context;
}

Settings g_settings{};
bool g_enabled = false;
std::FILE* g_index = nullptr;
// The session tick whose state the pending capture frame shows, or -1.
std::atomic<std::int64_t> g_pending{-1};
std::int64_t g_lastCaptured = -1;
std::vector<std::uint8_t> g_pixels;

bool IsCaptureTick(const std::int64_t tick) {
    if (tick <= 0) {
        return false;
    }
    if (g_settings.every != 0 && tick % g_settings.every == 0) {
        return true;
    }
    return std::find(g_settings.images.begin(), g_settings.images.end(),
                     static_cast<std::uint32_t>(tick)) != g_settings.images.end();
}

std::uint64_t Fnv1a(const std::uint8_t* data, const std::size_t size) {
    std::uint64_t hash = 1469598103934665603ULL;
    for (std::size_t i = 0; i < size; ++i) {
        hash ^= data[i];
        hash *= 1099511628211ULL;
    }
    return hash;
}

void WriteBmp(const std::wstring& path, const int width, const int height) {
    std::FILE* file = nullptr;
    if (_wfopen_s(&file, path.c_str(), L"wb") != 0 || file == nullptr) {
        return;
    }
    const std::uint32_t imageSize = static_cast<std::uint32_t>(width * height * 4);
    BITMAPFILEHEADER header{};
    header.bfType = 0x4D42;
    header.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
    header.bfSize = header.bfOffBits + imageSize;
    BITMAPINFOHEADER info{};
    info.biSize = sizeof(info);
    info.biWidth = width;
    info.biHeight = height;  // bottom-up, as glReadPixels delivers it
    info.biPlanes = 1;
    info.biBitCount = 32;
    info.biCompression = BI_RGB;
    info.biSizeImage = imageSize;
    std::fwrite(&header, sizeof(header), 1, file);
    std::fwrite(&info, sizeof(info), 1, file);
    std::fwrite(g_pixels.data(), 1, imageSize, file);
    std::fclose(file);
}

std::vector<std::uint32_t> ParseList(const std::wstring& text) {
    std::vector<std::uint32_t> out;
    std::wstringstream stream(text);
    std::wstring item;
    while (std::getline(stream, item, L',')) {
        const unsigned long value = wcstoul(item.c_str(), nullptr, 10);
        if (value != 0) {
            out.push_back(static_cast<std::uint32_t>(value));
        }
    }
    return out;
}

} // namespace

Settings LoadSettings(const std::wstring& ini) {
    Settings s{};
    std::array<wchar_t, 2048> buffer{};
    DWORD length = GetPrivateProfileStringW(L"Session", L"CaptureDir", L"", buffer.data(),
                                            static_cast<DWORD>(buffer.size()), ini.c_str());
    s.directory.assign(buffer.data(), length);
    s.every = static_cast<std::uint32_t>(
        GetPrivateProfileIntW(L"Session", L"CaptureEvery", 0, ini.c_str()));
    length = GetPrivateProfileStringW(L"Session", L"CaptureImages", L"", buffer.data(),
                                      static_cast<DWORD>(buffer.size()), ini.c_str());
    s.images = ParseList(std::wstring(buffer.data(), length));
    return s;
}

void Configure(const Settings& settings) noexcept {
    g_settings = settings;
    g_enabled = !settings.directory.empty() && (settings.every != 0 || !settings.images.empty());
    if (!g_enabled) {
        return;
    }
    CreateDirectoryW(settings.directory.c_str(), nullptr);
    const std::wstring path = settings.directory + L"\\captures.csv";
    if (_wfopen_s(&g_index, path.c_str(), L"wb") != 0 || g_index == nullptr) {
        g_index = nullptr;
        g_enabled = false;
        return;
    }
    std::fputs("tick,width,height,hash,image,empty\n", g_index);
}

bool Enabled() noexcept { return g_enabled; }

bool BeginFrame(const std::int64_t completedTicks) noexcept {
    if (!g_enabled || completedTicks <= g_lastCaptured || !IsCaptureTick(completedTicks)) {
        return g_pending.load(std::memory_order_relaxed) >= 0;
    }
    g_lastCaptured = completedTicks;
    g_pending.store(completedTicks, std::memory_order_relaxed);
    // Render-side randomness (the noise filter's grain) comes from the game's
    // per-thread rand(): seed it on whichever thread draws this frame, so the
    // picture does not depend on which thread that is.
    using SrandFn = void(__cdecl*)(unsigned int);
    static const auto srandFn = reinterpret_cast<SrandFn>(
        GetProcAddress(GetModuleHandleW(L"msvcr71.dll"), "srand"));
    if (srandFn != nullptr) {
        srandFn(0x5EED0000U ^ static_cast<unsigned int>(completedTicks));
    }
    return true;
}

static void ReadCapture() noexcept {
    const std::int64_t tick = g_pending.exchange(-1, std::memory_order_relaxed);
    if (!g_enabled || tick < 0) {
        return;
    }
    GLint viewport[4]{};
    glGetIntegerv(GL_VIEWPORT, viewport);
    const int width = viewport[2];
    const int height = viewport[3];
    if (width <= 0 || height <= 0 || width > 16384 || height > 16384) {
        return;
    }
    try {
        g_pixels.resize(static_cast<std::size_t>(width) * height * 4);
    } catch (...) {
        return;
    }
    glReadBuffer(OffscreenHere() ? kColorAttachment : GL_BACK);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    std::fill(g_pixels.begin(), g_pixels.end(), static_cast<std::uint8_t>(0));
    glReadPixels(0, 0, width, height, kGlBgra, GL_UNSIGNED_BYTE, g_pixels.data());
    // An all-zero read (alpha included) means the window owned no pixels:
    // the game was minimized or covered. Such captures are marked unusable.
    const bool empty = std::all_of(g_pixels.begin(), g_pixels.end(),
                                   [](const std::uint8_t v) { return v == 0; });
    const std::uint64_t hash = Fnv1a(g_pixels.data(), g_pixels.size());
    const bool image = std::find(g_settings.images.begin(), g_settings.images.end(),
                                 static_cast<std::uint32_t>(tick)) != g_settings.images.end();
    wchar_t name[64]{};
    if (image) {
        swprintf_s(name, L"tick%06lld.bmp", static_cast<long long>(tick));
        WriteBmp(g_settings.directory + L"\\" + name, width, height);
    }
    std::fprintf(g_index, "%lld,%d,%d,%016llx,%ls,%d\n", static_cast<long long>(tick), width,
                 height, static_cast<unsigned long long>(hash), image ? name : L"",
                 empty ? 1 : 0);
    std::fflush(g_index);
}

void BeforeSwap() noexcept {
    ReadCapture();
    if (!g_enabled || !OffscreenHere()) {
        return;
    }
    const GLboolean scissor = glIsEnabled(GL_SCISSOR_TEST);
    glDisable(GL_SCISSOR_TEST);
    g_offscreen.bind(kReadFramebuffer, g_offscreen.name);
    g_offscreen.bind(kDrawFramebuffer, 0);
    g_offscreen.blit(0, 0, g_offscreen.width, g_offscreen.height, 0, 0, g_offscreen.width,
                     g_offscreen.height, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    g_offscreen.bind(kFramebuffer, 0);
    if (scissor != GL_FALSE) {
        glEnable(GL_SCISSOR_TEST);
    }
}

void AfterSwap() noexcept {
    if (!g_enabled) {
        return;
    }
    MakeOffscreen();
    if (OffscreenHere()) {
        g_offscreen.bind(kFramebuffer, g_offscreen.name);
    }
}

void Stop() noexcept {
    if (g_index != nullptr) {
        std::fclose(g_index);
        g_index = nullptr;
    }
    g_enabled = false;
}

} // namespace pofps::frame_capture
