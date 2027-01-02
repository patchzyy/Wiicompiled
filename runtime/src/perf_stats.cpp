#include "perf_stats.h"

#include "gx_worker.h"
#include "perf_thread.h"
#include "replay.h"
#include "runtime_log.h"

#include <aurora/gfx.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>
#include <thread>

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
    "Other", "GXDrawDone", "GXGetVtx", "EndFrameSync",
    "BeginFrameSync", "FrameSlot", "VI", "AudioJoin", "GxRingBackpressure", "Events",
    "Netplay", "DisplayCopy", "InlineBegin", "GxReadback", "DiscRead",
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

std::atomic_bool g_overlayEnabled{false};

// Guest frame history for the debug overlay. Written by the game thread, read by the overlay.
std::mutex g_historyMutex;
std::array<FrameSample, kFrameHistorySize> g_history{};
size_t g_historyWriteIndex = 0;
size_t g_historyCount = 0;
Clock::time_point g_historyLast{};

bool LoggingEnabled() noexcept {
    static const bool enabled = [] {
        const char* value = std::getenv("MKW_PERF_STATS");
        return value != nullptr && std::strcmp(value, "0") != 0;
    }();
    return enabled;
}

// Wait time per site since the previous guest frame, summed over every thread (frame trace only).
std::array<std::atomic<int64_t>, kSiteCount> g_frameSiteNs{};

struct FrameTrace {
    ThreadMeter game, gx, audio;
    std::FILE* frames = nullptr;
    std::FILE* presents = nullptr;
    Clock::time_point start{};
    uint64_t frameIndex = 0;
    uint64_t lastPresentNanos = 0;
    // Cumulative interpolation counters at the previous row; rows hold the deltas.
    uint64_t lateSkips = 0;
    uint64_t admitRefused = 0;
    uint64_t framesLate = 0;
    uint64_t lowMatch = 0;
    // Rows are formatted here and written by a writer thread: file writes can block for 100+ ms.
    std::string framesBuf;
    std::string presentsBuf;
    std::mutex queueMutex;
    std::condition_variable queueReady;
    std::string pendingFrames;
    std::string pendingPresents;
    std::mutex fileMutex;
};

void Appendf(std::string& out, const char* format, ...) noexcept {
    char line[512];
    va_list args;
    va_start(args, format);
    const int length = std::vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    if (length > 0) {
        out.append(line, std::min(static_cast<size_t>(length), sizeof(line) - 1));
    }
}

void HandOff(FrameTrace& trace) noexcept {
    {
        std::lock_guard lock(trace.queueMutex);
        trace.pendingFrames += trace.framesBuf;
        trace.pendingPresents += trace.presentsBuf;
    }
    trace.framesBuf.clear();
    trace.presentsBuf.clear();
    trace.queueReady.notify_one();
}

void WritePending(FrameTrace& trace) noexcept {
    std::lock_guard fileLock(trace.fileMutex);
    std::string frames;
    std::string presents;
    {
        std::lock_guard lock(trace.queueMutex);
        frames.swap(trace.pendingFrames);
        presents.swap(trace.pendingPresents);
    }
    std::fwrite(frames.data(), 1, frames.size(), trace.frames);
    std::fwrite(presents.data(), 1, presents.size(), trace.presents);
    std::fflush(trace.frames);
    std::fflush(trace.presents);
}

void WriterMain(FrameTrace* trace) noexcept {
    for (;;) {
        {
            std::unique_lock lock(trace->queueMutex);
            trace->queueReady.wait(
                lock, [trace] { return !trace->pendingFrames.empty() || !trace->pendingPresents.empty(); });
        }
        WritePending(*trace);
    }
}

FrameTrace* Trace() noexcept {
    static FrameTrace* trace = []() -> FrameTrace* {
        const char* prefix = std::getenv("MKW_FRAME_TRACE");
        if (prefix == nullptr || *prefix == '\0') {
            return nullptr;
        }
        // Leaked: the writer thread outlives static destruction.
        static FrameTrace& state = *new FrameTrace;
        const std::string base(prefix);
        state.frames = std::fopen((base + ".frames.csv").c_str(), "w");
        state.presents = std::fopen((base + ".presents.csv").c_str(), "w");
        if (state.frames == nullptr || state.presents == nullptr) {
            RT_LOGF("perf", "MKW_FRAME_TRACE: could not open %s.*.csv\n", prefix);
            for (std::FILE* file : {state.frames, state.presents}) {
                if (file != nullptr) {
                    std::fclose(file);
                }
            }
            return nullptr;
        }
        state.start = Clock::now();
        // Absolute steady_clock origin of t_ms, so external samplers on the same clock can be aligned.
        if (std::FILE* origin = std::fopen((base + ".origin.txt").c_str(), "w")) {
            std::fprintf(origin, "%lld\n",
                         static_cast<long long>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                    state.start.time_since_epoch())
                                                    .count()));
            std::fclose(origin);
        }
        std::fprintf(state.frames, "frame,t_ms,interval_ms,busy_ms,retraces,paced,slack_ms,endframe_ms,pace_late_ms");
        for (const char* name : kSiteNames) {
            std::fprintf(state.frames, ",w_%s", name);
        }
        std::fprintf(state.frames, ",pictures,skip_due,skip_admit,late_frames,low_match,delay_ms,prep_ms,gpu_ms,stalls,stride,vblank_ms,refresh_ms,"
                                  "matchable,matches,frozen,moved,turned,spinning,changed,flat,placed,carried,particles,new_particles,cuts,"
                                  "replay_frame,game_ns,game_ticks,game_instructions,gx_ns,gx_ticks,gx_instructions,"
                                  "audio_ns,audio_ticks,audio_instructions\n");
        std::fprintf(state.presents, "t_ms,interval_ms,wait_ms,interpolated,late_ms,slack_ms,wake_late_ms,acquire_ms,call_ms,acq_start_ms,content_ms\n");
        std::thread(WriterMain, &state).detach();
        return &state;
    }();
    return trace;
}

bool TraceEnabled() noexcept { return Trace() != nullptr; }

double MsSince(Clock::time_point start, uint64_t nanos) noexcept {
    const auto startNanos = std::chrono::duration_cast<std::chrono::nanoseconds>(start.time_since_epoch()).count();
    return static_cast<double>(static_cast<int64_t>(nanos) - startNanos) / 1e6;
}

void WriteTrace(Clock::time_point now, double intervalMs, double busyMs, const FrameTiming& timing) noexcept {
    FrameTrace& trace = *Trace();
    thread_local ThreadMeter::Registration game(trace.game);
    const ThreadSample samples[] = {trace.game.Read(), trace.gx.Read(), trace.audio.Read()};
    const double t = std::chrono::duration<double, std::milli>(now - trace.start).count();
    Appendf(trace.framesBuf, "%llu,%.3f,%.3f,%.3f,%u,%d,%.3f,%.3f,%.3f",
            static_cast<unsigned long long>(trace.frameIndex++), t, intervalMs, busyMs, timing.retracesElapsed,
            timing.paced ? 1 : 0, timing.slackMs, timing.endFrameMs, timing.paceLateMs);
    for (auto& site : g_frameSiteNs) {
        Appendf(trace.framesBuf, ",%.3f", static_cast<double>(site.exchange(0, std::memory_order_relaxed)) / 1e6);
    }
    AuroraFrameInterpolationDiagnostics diag{};
    aurora_get_frame_interpolation_diagnostics(&diag);
    // Counters restart from zero when the interpolation FPS changes.
    const auto delta = [](uint64_t now, uint64_t& last) {
        const uint64_t d = now >= last ? now - last : now;
        last = now;
        return static_cast<unsigned long long>(d);
    };
    uint64_t vblankNanos = 0;
    uint64_t periodNanos = 0;
    aurora_get_display_vblank(&vblankNanos, &periodNanos);
    AuroraPictureTiming pictures{};
    aurora_get_picture_timing(&pictures);
    Appendf(trace.framesBuf, ",%u,%llu,%llu,%llu,%llu,%.3f,%.3f,%.3f,%llu,%u,%.4f,%.5f", diag.pictures,
            delta(aurora_get_late_interpolation_slots(), trace.lateSkips),
            delta(aurora_get_admit_refused_interpolation_slots(), trace.admitRefused),
            delta(diag.framesLate, trace.framesLate), delta(diag.framesLowMatch, trace.lowMatch),
            pictures.delayMs, pictures.preparationMs, pictures.pictureWorkMs,
            static_cast<unsigned long long>(pictures.stalls), pictures.stride,
            vblankNanos != 0 ? MsSince(trace.start, vblankNanos) : 0.0, static_cast<double>(periodNanos) / 1e6);
    Appendf(trace.framesBuf, ",%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%llu", diag.matchable, diag.matches, diag.frozen,
            diag.frozenMoved, diag.frozenTurned, diag.spinning, diag.changed, diag.flat, diag.placed, diag.carried,
            diag.particles, diag.newParticles,
            static_cast<unsigned long long>(diag.cuts));
    Appendf(trace.framesBuf, ",%lld", Replay::Active() ? static_cast<long long>(Replay::Frame()) : -1LL);
    for (const auto& sample : samples) {
        Appendf(trace.framesBuf, ",%lld,%lld,%lld", static_cast<long long>(sample.cpuNs),
                static_cast<long long>(sample.ticks), static_cast<long long>(sample.instructions));
    }
    trace.framesBuf += '\n';

    // Enough for a multi-frame stall at 360 FPS; the trace drops rows past this.
    static std::array<AuroraPresentSample, 256> presents{};
    const uint32_t count = aurora_get_present_history(presents.data(), static_cast<uint32_t>(presents.size()));
    for (uint32_t i = 0; i < count; ++i) {
        const auto& present = presents[i];
        if (present.presentedAtNanos <= trace.lastPresentNanos) {
            continue;
        }
        trace.lastPresentNanos = present.presentedAtNanos;
        Appendf(trace.presentsBuf, "%.3f,%.3f,%.3f,%u,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f\n",
                MsSince(trace.start, present.presentedAtNanos), present.intervalMs, present.waitMs,
                present.interpolated, present.lateMs, present.slackMs, present.wakeLateMs, present.acquireMs,
                present.presentCallNanos != 0 ? MsSince(trace.start, present.presentCallNanos) : 0.0,
                present.acquireStartNanos != 0 ? MsSince(trace.start, present.acquireStartNanos) : 0.0,
                present.contentNanos != 0 ? MsSince(trace.start, present.contentNanos) : 0.0);
    }
    if ((trace.frameIndex & 63) == 0) {
        HandOff(trace);
    }
}

void RecordHistory(Clock::time_point now, Clock::duration wait, const FrameTiming& timing) noexcept {
    std::lock_guard lock(g_historyMutex);
    if (g_historyLast != Clock::time_point{}) {
        const auto interval = now - g_historyLast;
        g_history[g_historyWriteIndex] = {
            .intervalMs = std::chrono::duration<float, std::milli>(interval).count(),
            .busyMs = std::chrono::duration<float, std::milli>(interval - std::min(wait, interval)).count(),
            .missedRetrace = timing.missedRetrace,
            .slackMs = timing.slackMs,
        };
        g_historyWriteIndex = (g_historyWriteIndex + 1) % g_history.size();
        g_historyCount = std::min(g_historyCount + 1, g_history.size());
    }
    g_historyLast = now;
}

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
        // A wait on another thread can land between the two exchanges, splitting its count and time
        // across windows, so report a site when either is nonzero.
        if ((count == 0 && ns == 0) || length >= static_cast<int>(sizeof(waits))) {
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

void FlushTrace() noexcept {
    if (FrameTrace* trace = Trace()) {
        HandOff(*trace);
        WritePending(*trace);
    }
}

bool Enabled() noexcept {
    return LoggingEnabled() || TraceEnabled() || g_overlayEnabled.load(std::memory_order_relaxed);
}

void SetOverlayEnabled(bool enabled) noexcept {
    if (g_overlayEnabled.exchange(enabled, std::memory_order_relaxed) == enabled || enabled) {
        return;
    }
    // Drop the stale history so re-enabling does not graph a gap as one huge frame.
    std::lock_guard lock(g_historyMutex);
    g_historyCount = 0;
    g_historyWriteIndex = 0;
    g_historyLast = {};
}

size_t CopyFrameHistory(FrameSample* samples, size_t capacity) noexcept {
    if (samples == nullptr || capacity == 0) {
        return 0;
    }
    std::lock_guard lock(g_historyMutex);
    const size_t count = std::min(capacity, g_historyCount);
    const size_t size = g_history.size();
    const size_t first = (g_historyWriteIndex + size - count) % size;
    for (size_t i = 0; i < count; ++i) {
        samples[i] = g_history[(first + i) % size];
    }
    return count;
}

void AddWait(WaitSite site, Clock::duration wait) noexcept {
    if (site != WaitSite::Events) {
        t_wait += wait;
    }
    SiteTotals& totals = g_sites[static_cast<size_t>(site)];
    totals.count.fetch_add(1, std::memory_order_relaxed);
    const int64_t ns = std::chrono::duration_cast<std::chrono::nanoseconds>(wait).count();
    totals.ns.fetch_add(ns, std::memory_order_relaxed);
    if (TraceEnabled()) {
        g_frameSiteNs[static_cast<size_t>(site)].fetch_add(ns, std::memory_order_relaxed);
    }
}

void OnGxWorkerFrame() noexcept {
    if (TraceEnabled() && GxWorker::OnWorker()) {
        thread_local ThreadMeter::Registration gx(Trace()->gx);
    }
    if (LoggingEnabled()) {
        g_gxWorkerCpuTicks.store(ThreadCpuTicks(), std::memory_order_relaxed);
    }
}

void OnAudioWorkerStart() noexcept {
    if (TraceEnabled()) {
        thread_local ThreadMeter::Registration audio(Trace()->audio);
    }
}

void OnFramePresented(const FrameTiming& timing) noexcept {
    if (!Enabled()) {
        return;
    }
    const auto now = Clock::now();
    const Clock::duration wait = t_wait;
    t_wait = {};
    if (g_overlayEnabled.load(std::memory_order_relaxed)) {
        RecordHistory(now, wait, timing);
    }
    if (TraceEnabled()) {
        static Clock::time_point last{};
        if (last != Clock::time_point{}) {
            const auto interval = now - last;
            WriteTrace(now, std::chrono::duration<double, std::milli>(interval).count(),
                       std::chrono::duration<double, std::milli>(interval - std::min(wait, interval)).count(), timing);
        }
        last = now;
    }
    if (!LoggingEnabled()) {
        return;
    }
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
