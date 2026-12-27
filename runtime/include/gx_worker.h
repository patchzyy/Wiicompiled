#pragma once

#include "perf_stats.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <new>
#include <type_traits>
#include <utility>

// Dedicated GX thread (Dolphin "dual core"): the game thread records GX HLE calls in order and
// the worker executes them. While active, GX work runs on the worker except inside inline scopes,
// which run on the game thread after the worker has caught up.
namespace GxWorker {

namespace detail {
inline constexpr size_t kAlign = 16;

// Both threads poll these flags. Keep the whole line free of per-command writes.
struct alignas(64) WorkerFlags {
    std::atomic<bool> active{false};
    std::atomic<bool> stop{false};
    std::atomic<bool> abandon{false};
    std::atomic<bool> exited{false};
};
inline constinit WorkerFlags g_flags;
inline constexpr auto& g_active = g_flags.active;
extern constinit thread_local bool t_onWorker;
extern constinit thread_local int t_inlineDepth;
inline constexpr unsigned kInlineAfterDrawWaits = 8;
inline constinit thread_local unsigned t_drawWaits = 0;
// Recording thread only.
extern void (*g_beforeNextRecord)();

void* Reserve(size_t payloadSize, void (*run)(void*));
void Commit();
void RunBeforeNextRecord();
} // namespace detail

// resume recording at the frame boundary after a run of synchronous draws.
inline void ResetDrawWaits() noexcept { detail::t_drawWaits = 0; }

// Starts the worker unless [video] gx_worker disables it. Call once Aurora is up.
void Start();
void Stop();
// Stops without running queued work; bounded, for fatal exits.
void Abandon();

inline bool Active() noexcept { return detail::g_active.load(std::memory_order_relaxed); }
inline bool OnWorker() noexcept { return detail::t_onWorker; }
// True when a GX entry point on this thread must be recorded instead of executed.
inline bool ShouldDefer() noexcept {
    return Active() && !detail::t_onWorker && detail::t_inlineDepth == 0 &&
           detail::t_drawWaits < detail::kInlineAfterDrawWaits;
}

template <typename F>
void Submit(F&& fn) {
    using Fn = std::decay_t<F>;
    static_assert(alignof(Fn) <= detail::kAlign, "over-aligned GX command");
    void* storage = detail::Reserve(sizeof(Fn), [](void* p) {
        struct Destroy {
            Fn* f;
            ~Destroy() { f->~Fn(); }
        } guard{static_cast<Fn*>(p)};
        (*guard.f)();
    });
    new (storage) Fn(std::forward<F>(fn));
    detail::Commit();
}

// Records fn when deferring, otherwise runs it now. Read call-time guest memory before calling.
template <typename F>
void Run(F&& fn) {
    if (ShouldDefer()) {
        Submit(std::forward<F>(fn));
    } else {
        fn();
    }
}

// Gather-pipe writes, coalesced into one record per run of consecutive writes and replayed
// with their original sizes.
void FifoWrite(uint32_t value, uint32_t sizeBytes);
void FifoBurst(const uint8_t* data, uint32_t sizeBytes);

// Called about every millisecond while the game thread waits in Sync.
void SetWaitCallback(void (*callback)());

// Runs callback once on the recording thread before the next command or FIFO run is recorded. It is
// cleared before it runs, so it may record work itself. Inline scopes do not trigger it.
void SetBeforeNextRecord(void (*callback)());
inline bool BeforeNextRecordPending() noexcept { return detail::g_beforeNextRecord != nullptr; }

// Hands everything recorded so far to the worker without waiting for it.
void Kick();
// True when the worker has executed everything recorded; never waits. Recording thread only.
bool CaughtUp();
// Grows whenever anything is recorded. Recording thread only.
uint64_t RecordPosition();

// Blocks until every recorded command has executed; MKW_PERF_STATS attributes the wait to site.
void Sync(PerfStats::WaitSite site = PerfStats::WaitSite::Other);

// GX entry points run inline on the game thread while inside (after a Sync), for work whose
// results the guest needs immediately.
void BeginInline(PerfStats::WaitSite site = PerfStats::WaitSite::Other);
void EndInline();

class InlineScope {
public:
    explicit InlineScope(PerfStats::WaitSite site = PerfStats::WaitSite::Other) { BeginInline(site); }
    ~InlineScope() { EndInline(); }
    InlineScope(const InlineScope&) = delete;
    InlineScope& operator=(const InlineScope&) = delete;
};

} // namespace GxWorker

// Records the enclosing call for the GX worker and returns, or falls through when it should run
// here (worker thread, inline scope, worker disabled).
#define GX_DEFER_CALL(fn, ...)                                                                     \
    do {                                                                                           \
        if (GxWorker::ShouldDefer()) {                                                             \
            GxWorker::Submit([=] { fn(__VA_ARGS__); });                                            \
            return;                                                                                \
        }                                                                                          \
    } while (false)

#define GX_DEFER_CALL0(fn)                                                                         \
    do {                                                                                           \
        if (GxWorker::ShouldDefer()) {                                                             \
            GxWorker::Submit([] { fn(); });                                                        \
            return;                                                                                \
        }                                                                                          \
    } while (false)

// Runs the rest of the enclosing function on this thread once the worker has caught up. Takes an
// optional PerfStats::WaitSite for the catch-up wait.
#define GX_SYNC_INLINE(...) GxWorker::InlineScope gxInlineScope_{__VA_ARGS__}
