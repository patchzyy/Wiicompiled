#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>

// MKW_PERF_STATS=1: logs the game thread's busy time per presented frame, i.e. wall time minus the
// time it spends blocked on VI pacing, the GX worker or the audio mixer. Each window also logs
// wait count and time per frame for every site that waited (on whichever thread blocked: FrameSlot
// is the GX worker, the rest the game thread) and the CPU time of the game and GX worker threads.
// MKW_FRAME_TRACE=<prefix>: writes <prefix>.frames.csv (one row per guest frame: pacing slack,
// seal time, per-site waits, cumulative thread counters) and <prefix>.presents.csv (one row per surface present).
// a missing counter is -1. MKW_INSTRUCTION_COUNTER selects the configured windows pmc slot.
namespace PerfStats {

enum class WaitSite : uint8_t {
    Other,
    GXDrawDone,
    GXGetVtx,
    EndFrameSync,
    BeginFrameSync,
    FrameSlot,
    VI,
    AudioJoin,
    GxRingBackpressure,
    // Not a wait: the host event pump (SDL, window, input), timed so frame traces can see it.
    Events,
    Netplay,
    DisplayCopy,
    InlineBegin,
    GxReadback,
    DiscRead,
    Count,
};

// True when MKW_PERF_STATS is set or the debug overlay asked for frame history.
bool Enabled() noexcept;
// Turns per-frame collection on for the debug overlay; logging stays tied to MKW_PERF_STATS.
void SetOverlayEnabled(bool enabled) noexcept;
void AddWait(WaitSite site, std::chrono::steady_clock::duration wait) noexcept;
// How the VI presenter handled one guest frame.
struct FrameTiming {
    // 2+ retraces passed while the frame was produced (it ran below 60 Hz).
    bool missedRetrace = false;
    // Held to its retrace boundary; false when it arrived late and presented immediately.
    bool paced = false;
    uint32_t retracesElapsed = 0;
    // Retrace boundary minus the time the present sequence started (negative: overran it).
    float slackMs = 0.0f;
    // Sealing the frame, including the join with the GX worker.
    float endFrameMs = 0.0f;
    // How far past the boundary the pacing sleep woke up (paced frames only).
    float paceLateMs = 0.0f;
};
void OnFramePresented(const FrameTiming& timing = {}) noexcept;

struct FrameSample {
    float intervalMs = 0.0f; // wall time since the previous guest frame
    float busyMs = 0.0f;     // intervalMs minus time the game thread spent blocked
    bool missedRetrace = false;
    float slackMs = 0.0f;
};
// Writes out buffered MKW_FRAME_TRACE rows; exit paths that skip destructors call it first.
void FlushTrace() noexcept;

inline constexpr size_t kFrameHistorySize = 240;
// Copies up to `capacity` of the most recent guest frames, oldest first; returns the count.
size_t CopyFrameHistory(FrameSample* samples, size_t capacity) noexcept;
// Called by the GX worker once per frame; records its thread CPU time for the next log window.
void OnGxWorkerFrame() noexcept;
void OnAudioWorkerStart() noexcept;

class WaitScope {
public:
    explicit WaitScope(WaitSite site = WaitSite::Other) noexcept
        : m_start(Enabled() ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{}),
          m_site(site) {}
    ~WaitScope() {
        if (m_start != std::chrono::steady_clock::time_point{}) {
            AddWait(m_site, std::chrono::steady_clock::now() - m_start);
        }
    }
    WaitScope(const WaitScope&) = delete;
    WaitScope& operator=(const WaitScope&) = delete;

private:
    std::chrono::steady_clock::time_point m_start;
    WaitSite m_site;
};

} // namespace PerfStats
