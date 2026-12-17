#include "frame_trace.h"

#include <Windows.h>

#include <array>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <limits>
#include <mutex>
#include <thread>
#include <vector>

namespace pofps::frame_trace {
namespace {

struct Row {
    std::int64_t endQpc = 0;
    std::int64_t intervalQpc = 0;
    std::array<std::int64_t, static_cast<int>(Part::count)> parts{};
    double shownTime = std::numeric_limits<double>::quiet_NaN();
    std::int64_t sessionTick = -1;
    std::uint32_t ticks = 0;
    std::uint32_t markers = 0;
};

constexpr std::size_t kChunkRows = 8192;

bool g_active = false;
std::int64_t g_frequency = 0;
std::FILE* g_file = nullptr;
std::uint64_t g_frameIndex = 0;
std::int64_t g_lastEnd = 0;
// Each part is measured on one thread at a time (the tick and render list on
// the main thread; the others on whichever thread draws), so its begin time
// needs no synchronization; the sums and tick count are read by the thread
// that closes the frame, so they are atomic.
std::array<std::int64_t, static_cast<int>(Part::count)> g_begin{};
std::array<std::atomic<std::int64_t>, static_cast<int>(Part::count)> g_parts{};
std::atomic<std::uint32_t> g_ticks{0};
std::atomic<std::int64_t> g_sessionTick{-1};
std::atomic<std::uint32_t> g_markers{0};
Row g_current{};
std::vector<Row> g_chunk;

std::mutex g_mutex;
std::condition_variable g_wake;
std::deque<std::vector<Row>> g_queue;
bool g_stopping = false;
std::thread g_writer;
std::uint64_t g_writtenIndex = 0;

double Microseconds(const std::int64_t ticks) noexcept {
    return g_frequency > 0
               ? static_cast<double>(ticks) * 1.0e6 / static_cast<double>(g_frequency)
               : 0.0;
}

void WriteRows(const std::vector<Row>& rows) {
    for (const Row& row : rows) {
        std::fprintf(
            g_file,
            "%llu,%.3f,%.3f,%u,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,",
            static_cast<unsigned long long>(g_writtenIndex++),
            Microseconds(row.endQpc), Microseconds(row.intervalQpc), row.ticks,
            Microseconds(row.parts[0]), Microseconds(row.parts[1]),
            Microseconds(row.parts[2]), Microseconds(row.parts[3]),
            Microseconds(row.parts[4]), Microseconds(row.parts[5]));
        if (std::isfinite(row.shownTime)) {
            std::fprintf(g_file, "%.6f,", row.shownTime * 1000.0);
        } else {
            std::fputs(",", g_file);
        }
        std::fprintf(g_file, "%lld,%u\n", static_cast<long long>(row.sessionTick),
                     row.markers);
    }
}

void WriterLoop() {
    for (;;) {
        std::vector<Row> rows;
        {
            std::unique_lock lock(g_mutex);
            g_wake.wait(lock, [] { return g_stopping || !g_queue.empty(); });
            if (g_queue.empty()) {
                return;
            }
            rows = std::move(g_queue.front());
            g_queue.pop_front();
        }
        WriteRows(rows);
        std::fflush(g_file);
    }
}

void Submit() {
    if (g_chunk.empty()) {
        return;
    }
    {
        std::lock_guard lock(g_mutex);
        g_queue.push_back(std::move(g_chunk));
    }
    g_wake.notify_one();
    g_chunk = {};
    g_chunk.reserve(kChunkRows);
}

} // namespace

std::int64_t Now() noexcept {
    LARGE_INTEGER counter{};
    QueryPerformanceCounter(&counter);
    return counter.QuadPart;
}

void AddTicks(const Part part, const std::int64_t ticks) noexcept {
    if (g_active) {
        g_parts[static_cast<int>(part)].fetch_add(ticks, std::memory_order_relaxed);
    }
}

bool Start(const std::wstring& path) noexcept {
    if (g_active || path.empty()) {
        return false;
    }
    LARGE_INTEGER frequency{};
    if (!QueryPerformanceFrequency(&frequency) || frequency.QuadPart <= 0) {
        return false;
    }
    if (_wfopen_s(&g_file, path.c_str(), L"wb") != 0 || g_file == nullptr) {
        g_file = nullptr;
        return false;
    }
    std::fputs("frame,end_us,interval_us,ticks,tick_us,renderlist_us,ondraw_us,"
               "scene_us,swap_us,rl_graphics_us,shown_ms,session_tick,markers\n",
               g_file);
    g_frequency = frequency.QuadPart;
    g_chunk.reserve(kChunkRows);
    try {
        g_writer = std::thread(WriterLoop);
    } catch (...) {
        std::fclose(g_file);
        g_file = nullptr;
        return false;
    }
    g_active = true;
    return true;
}

bool Active() noexcept { return g_active; }

void Begin(const Part part) noexcept {
    if (g_active) {
        g_begin[static_cast<int>(part)] = Now();
    }
}

void End(const Part part) noexcept {
    if (!g_active) {
        return;
    }
    const int index = static_cast<int>(part);
    if (g_begin[index] != 0) {
        g_parts[index].fetch_add(Now() - g_begin[index], std::memory_order_relaxed);
        g_begin[index] = 0;
    }
}

void NoteTick() noexcept {
    if (g_active) {
        g_ticks.fetch_add(1, std::memory_order_relaxed);
    }
}

void NoteShownTime(const double seconds) noexcept {
    if (g_active) {
        g_current.shownTime = seconds;
    }
}

void NoteSession(const std::int64_t sessionTick, const std::uint32_t markers) noexcept {
    if (g_active) {
        g_sessionTick.store(sessionTick, std::memory_order_relaxed);
        g_markers.store(markers, std::memory_order_relaxed);
    }
}

void EndFrame() noexcept {
    if (!g_active) {
        return;
    }
    const std::int64_t now = Now();
    for (std::size_t i = 0; i < g_parts.size(); ++i) {
        g_current.parts[i] = g_parts[i].exchange(0, std::memory_order_relaxed);
    }
    g_current.ticks = g_ticks.exchange(0, std::memory_order_relaxed);
    g_current.sessionTick = g_sessionTick.load(std::memory_order_relaxed);
    g_current.markers = g_markers.load(std::memory_order_relaxed);
    g_current.endQpc = now;
    g_current.intervalQpc = g_lastEnd != 0 ? now - g_lastEnd : 0;
    g_lastEnd = now;
    try {
        g_chunk.push_back(g_current);
    } catch (...) {
    }
    g_current = {};
    ++g_frameIndex;
    if (g_chunk.size() >= kChunkRows) {
        try {
            Submit();
        } catch (...) {
        }
    }
}

void Stop() noexcept {
    if (!g_active) {
        return;
    }
    g_active = false;
    try {
        Submit();
        {
            std::lock_guard lock(g_mutex);
            g_stopping = true;
        }
        g_wake.notify_one();
        if (g_writer.joinable()) {
            g_writer.join();
        }
    } catch (...) {
    }
    if (g_file != nullptr) {
        std::fclose(g_file);
        g_file = nullptr;
    }
}

} // namespace pofps::frame_trace
