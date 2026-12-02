#pragma once

#include <chrono>
#include <cstdint>

// MKW_PERF_STATS=1: logs the game thread's busy time per presented frame, i.e. wall time minus the
// time it spends blocked on VI pacing, the GX worker or the audio mixer. Each window also logs
// wait count and time per frame for every site that waited (on whichever thread blocked: FrameSlot
// is the GX worker, the rest the game thread) and the CPU time of the game and GX worker threads.
namespace PerfStats {

enum class WaitSite : uint8_t {
    Other,
    GXCopyTex,
    GXDrawDone,
    GXGetVtx,
    EndFrameSync,
    BeginFrameSync,
    FrameSlot,
    VI,
    AudioJoin,
    GxRingBackpressure,
    Count,
};

bool Enabled() noexcept;
void AddWait(WaitSite site, std::chrono::steady_clock::duration wait) noexcept;
void OnFramePresented() noexcept;
// Called by the GX worker once per frame; records its thread CPU time for the next log window.
void OnGxWorkerFrame() noexcept;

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
