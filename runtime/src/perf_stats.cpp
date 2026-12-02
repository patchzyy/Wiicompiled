#include "perf_stats.h"

#include "runtime_log.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

#if defined(_WIN32)
#include <intrin.h>
#include <windows.h>
#endif

namespace PerfStats {
namespace {

using Clock = std::chrono::steady_clock;

constexpr size_t kWindow = 240;
constexpr size_t kSiteCount = static_cast<size_t>(WaitSite::Count);
constexpr std::array<const char*, kSiteCount> kSiteNames{
    "Other", "GXCopyTex", "GXDrawDone", "GXGetVtx", "EndFrameSync",
    "BeginFrameSync", "FrameSlot", "VI", "AudioJoin", "GxRingBackpressure",
};

thread_local Clock::duration t_wait{};

struct SiteTotals {
    std::atomic<uint64_t> count{0};
    std::atomic<int64_t> ns{0};
};
std::array<SiteTotals, kSiteCount> g_sites;

// Last GX worker ThreadCpuTicks(), or -1 before its first frame.
std::atomic<int64_t> g_gxWorkerCpuTicks{-1};

struct FrameWindow {
    Clock::time_point last{};
    std::array<double, kWindow> busyMs{};
    size_t count = 0;
    Clock::time_point logged{};
    int64_t loggedTsc = 0;
    int64_t gameCpuTicks = -1;
    int64_t gxWorkerCpuTicks = -1;
};

FrameWindow g_window;

// CPU time used by the calling thread, or -1 if unavailable: TSC cycles on Windows (GetThreadTimes
// only charges whole scheduler ticks, too coarse for one window), nanoseconds elsewhere.
int64_t ThreadCpuTicks() noexcept {
#if defined(_WIN32)
    ULONG64 cycles = 0;
    return QueryThreadCycleTime(GetCurrentThread(), &cycles) ? static_cast<int64_t>(cycles) : -1;
#else
    timespec ts{};
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0) {
        return -1;
    }
    return static_cast<int64_t>(ts.tv_sec) * 1'000'000'000 + ts.tv_nsec;
#endif
}

// ThreadCpuTicks per millisecond over the window ending now, or 0 when not yet known.
double TicksPerMs(Clock::time_point now) noexcept {
#if defined(_WIN32)
    const int64_t tsc = static_cast<int64_t>(__rdtsc());
    const double ms = std::chrono::duration<double, std::milli>(now - g_window.logged).count();
    const double rate = g_window.logged != Clock::time_point{} && ms > 0 ? (tsc - g_window.loggedTsc) / ms : 0;
    g_window.logged = now;
    g_window.loggedTsc = tsc;
    return rate;
#else
    (void)now;
    return 1e6;
#endif
}

// Milliseconds per frame since the previous sample; negative when either sample is missing.
double CpuMsPerFrame(int64_t& previous, int64_t now, double ticksPerMs) noexcept {
    const bool valid = ticksPerMs > 0 && previous >= 0 && now >= previous;
    const double ms = valid ? static_cast<double>(now - previous) / ticksPerMs / kWindow : -1;
    previous = now;
    return ms;
}

void LogWindowExtras(Clock::time_point now) noexcept {
    char waits[512];
    int length = 0;
    for (size_t i = 0; i < kSiteCount; ++i) {
        const uint64_t count = g_sites[i].count.exchange(0, std::memory_order_relaxed);
        const int64_t ns = g_sites[i].ns.exchange(0, std::memory_order_relaxed);
        if (count == 0 || length >= static_cast<int>(sizeof(waits))) {
            continue;
        }
        length += std::snprintf(waits + length, sizeof(waits) - length, " %s %.2fx %.3fms", kSiteNames[i],
                                static_cast<double>(count) / kWindow, static_cast<double>(ns) / 1e6 / kWindow);
    }
    if (length > 0) {
        RT_LOGF("perf", "waits/frame:%s\n", waits);
    }
    const double ticksPerMs = TicksPerMs(now);
    const double gameMs = CpuMsPerFrame(g_window.gameCpuTicks, ThreadCpuTicks(), ticksPerMs);
    const double gxMs =
        CpuMsPerFrame(g_window.gxWorkerCpuTicks, g_gxWorkerCpuTicks.load(std::memory_order_relaxed), ticksPerMs);
    if (gameMs >= 0 && gxMs >= 0) {
        RT_LOGF("perf", "cpu ms/frame: game %.3f gx-worker %.3f\n", gameMs, gxMs);
    } else if (gameMs >= 0) {
        RT_LOGF("perf", "cpu ms/frame: game %.3f\n", gameMs);
    }
}

} // namespace

bool Enabled() noexcept {
    static const bool enabled = [] {
        const char* value = std::getenv("MKW_PERF_STATS");
        return value != nullptr && std::strcmp(value, "0") != 0;
    }();
    return enabled;
}

void AddWait(WaitSite site, Clock::duration wait) noexcept {
    t_wait += wait;
    SiteTotals& totals = g_sites[static_cast<size_t>(site)];
    totals.count.fetch_add(1, std::memory_order_relaxed);
    totals.ns.fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(wait).count(), std::memory_order_relaxed);
}

void OnGxWorkerFrame() noexcept {
    if (Enabled()) {
        g_gxWorkerCpuTicks.store(ThreadCpuTicks(), std::memory_order_relaxed);
    }
}

void OnFramePresented() noexcept {
    if (!Enabled()) {
        return;
    }
    const auto now = Clock::now();
    const Clock::duration wait = t_wait;
    t_wait = {};
    if (g_window.last == Clock::time_point{}) {
        g_window.last = now;
        return;
    }
    const auto busy = (now - g_window.last) - wait;
    g_window.last = now;
    g_window.busyMs[g_window.count++] = std::chrono::duration<double, std::milli>(busy).count();
    if (g_window.count < kWindow) {
        return;
    }
    std::array<double, kWindow> sorted = g_window.busyMs;
    std::sort(sorted.begin(), sorted.end());
    double sum = 0;
    for (const double ms : sorted) {
        sum += ms;
    }
    RT_LOGF("perf", "busy ms/frame over %zu frames: avg %.3f median %.3f p95 %.3f max %.3f\n", kWindow,
            sum / kWindow, sorted[kWindow / 2], sorted[kWindow * 95 / 100], sorted[kWindow - 1]);
    LogWindowExtras(now);
    g_window.count = 0;
}

} // namespace PerfStats
