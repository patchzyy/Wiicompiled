#include "gx_worker.h"
#include "platform/thread_local.h"

#include "perf_stats.h"
#include "runtime_config.h"
#include "runtime_log.h"

#include <dolphin/gx/GXAurora.h>

#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <mutex>
#include <cstring>
#include <memory>
#include <thread>

#include "platform/host_platform.h"
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#endif
#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

void GxWorkerReplayFifoWrite(uint32_t value, uint32_t sizeBytes);
void GxWorkerReplayFifoBurst(const uint8_t* data, uint32_t sizeBytes);

namespace GxWorker {
namespace detail {
std::atomic<bool> g_active{false};
#if !MKW_EMULATED_TLS
constinit thread_local bool t_onWorker = false;
constinit thread_local int t_inlineDepth = 0;
#endif
bool g_fifoPending = false;
} // namespace detail

namespace {
struct Header {
    void (*run)(void* payload);
    uint32_t size;
    uint32_t reserved;
#if UINTPTR_MAX == UINT32_MAX
    uint32_t padding; // 32-bit hosts: keeps the header, and so each payload, kAlign-sized
#endif
};
constexpr size_t kHeaderSize = 16;
static_assert(sizeof(Header) == kHeaderSize);

constexpr size_t kCapacity = size_t{8} << 20;
// How long the worker keeps polling before it sleeps; recording arrives in bursts and each wake-up
// costs the game thread a lock and notify.
constexpr auto kIdleSpin = std::chrono::microseconds{50};
constexpr size_t kFifoFlushBytes = 8 * 1024;
constexpr uint8_t kFifoBurstTag = 0xB0;

uint8_t* g_ring = nullptr;
uint64_t g_write = 0;
std::atomic<uint64_t> g_head{0};
std::atomic<uint64_t> g_tail{0};
std::atomic<bool> g_consumerWaiting{false};
constexpr uint64_t kNotWaiting = ~uint64_t{0};
// Publish the required tail before rechecking it under g_tailMutex.
std::atomic<uint64_t> g_waitTarget{kNotWaiting};
std::mutex g_headMutex;
std::condition_variable g_headCv;
std::mutex g_tailMutex;
std::condition_variable g_tailCv;
void (*g_waitCallback)() = nullptr;
std::atomic<bool> g_stop{false};
std::atomic<bool> g_abandon{false};
std::atomic<bool> g_exited{false};
std::thread* g_thread = nullptr;
std::vector<uint8_t> g_fifoBytes;

#if defined(MKW_GX_WORKER_TESTING)
bool g_testEnabled = true;
bool g_testWakeEachRecord = false;
std::atomic<uint64_t> g_testNotifications{0};
std::atomic<uint64_t> g_testWaits{0};
bool g_testAcknowledgeRecord = false; // Worker only.
std::atomic<uint64_t> g_testAccountedTail{0};
void (*g_testBeforeTailRecheck)() = nullptr;
#endif

constexpr size_t AlignUp(size_t value) { return (value + detail::kAlign - 1) & ~(detail::kAlign - 1); }

inline void CpuRelax() {
#if defined(__x86_64__) || defined(_M_X64)
    _mm_pause();
#endif
}

// libc++ on Windows truncates sub-millisecond condvar timeouts to zero (a spin), so the bounded
// wait goes straight to the OS there.
void WaitTailBriefly(std::unique_lock<std::mutex>& lock) {
#if defined(_WIN32) && defined(_LIBCPP_VERSION)
    SleepConditionVariableSRW(reinterpret_cast<PCONDITION_VARIABLE>(g_tailCv.native_handle()),
                              reinterpret_cast<PSRWLOCK>(lock.mutex()->native_handle()), 1, 0);
#else
    g_tailCv.wait_for(lock, std::chrono::milliseconds{1});
#endif
}

// Producer-only: the last write position handed to the worker. Publishing every record kept the
// head cache line bouncing between the game thread and the polling worker.
uint64_t g_published = 0;
constexpr uint64_t kPublishBytes = 2048;

void Publish() {
    if (g_published == g_write) {
        return;
    }
    g_published = g_write;
    g_head.store(g_write, std::memory_order_seq_cst);
    if (g_consumerWaiting.load(std::memory_order_seq_cst)) {
        std::lock_guard lock{g_headMutex};
        g_headCv.notify_one();
    }
}

void WaitForTail(uint64_t minTail, bool service, PerfStats::WaitSite site) {
    if (g_tail.load(std::memory_order_acquire) >= minTail) {
        return;
    }
    Publish();
    {
        PerfStats::WaitScope wait{site};
        for (int spin = 0; spin < 256 && g_tail.load(std::memory_order_acquire) < minTail; ++spin) {
            CpuRelax();
        }
    }
    while (g_tail.load(std::memory_order_acquire) < minTail) {
        {
            PerfStats::WaitScope wait{site};
            std::unique_lock lock{g_tailMutex};
            g_waitTarget.store(minTail, std::memory_order_seq_cst);
#if defined(MKW_GX_WORKER_TESTING)
            if (g_testWakeEachRecord) {
                g_waitTarget.store(0, std::memory_order_seq_cst);
            }
            if (g_testBeforeTailRecheck != nullptr) {
                g_testBeforeTailRecheck();
            }
#endif
            if (g_tail.load(std::memory_order_seq_cst) < minTail) {
#if defined(MKW_GX_WORKER_TESTING)
                g_testWaits.fetch_add(1, std::memory_order_relaxed);
#endif
                WaitTailBriefly(lock);
            }
            g_waitTarget.store(kNotWaiting, std::memory_order_relaxed);
        }
        if (service && g_waitCallback != nullptr && g_tail.load(std::memory_order_acquire) < minTail) {
            g_waitCallback();
        }
    }
}

// Producer-only copy of a tail already observed; avoids reading the worker-written line per record.
uint64_t g_tailSeen = 0;

void WaitForSpace(size_t bytes) {
    if (g_write + bytes > kCapacity) {
        const uint64_t minTail = g_write + bytes - kCapacity;
        if (g_tailSeen >= minTail) {
            return;
        }
        g_tailSeen = g_tail.load(std::memory_order_acquire);
        if (g_tailSeen < minTail) {
            WaitForTail(minTail, false, PerfStats::WaitSite::GxRingBackpressure);
        }
    }
}

void ReplayFifo(void* payload) {
    uint32_t size = 0;
    std::memcpy(&size, payload, sizeof(size));
    const uint8_t* data = static_cast<const uint8_t*>(payload) + sizeof(size);
    const uint8_t* end = data + size;
    while (data < end) {
        const uint8_t tag = *data++;
        if (tag == kFifoBurstTag) {
            uint32_t length = 0;
            std::memcpy(&length, data, sizeof(length));
            data += sizeof(length);
            try {
                GxWorkerReplayFifoBurst(data, length);
            } catch (...) {
                RT_LOGF(RT_TAG_GX, "GX worker FIFO burst failed\n");
            }
            data += length;
        } else {
            uint32_t value = 0;
            std::memcpy(&value, data, sizeof(value));
            data += sizeof(value);
            try {
                GxWorkerReplayFifoWrite(value, tag);
            } catch (...) {
                RT_LOGF(RT_TAG_GX, "GX worker FIFO write failed\n");
            }
        }
    }
}

void WorkerMain() {
    detail::t_onWorker = true;
    detail::t_inlineDepth = 1; // never deferred; ShouldDefer reads only the depth
#if MKW_EMULATED_TLS
    // Registered while this thread runs, so its thread-local lookups skip the OS call.
    MkwTls::RegisterCurrentThreadStack();
    struct StackGuard {
        ~StackGuard() { MkwTls::UnregisterCurrentThreadStack(); }
    } stackGuard;
#endif
    struct SignalExit {
        ~SignalExit() {
            std::lock_guard lock{g_tailMutex};
            g_exited.store(true, std::memory_order_release);
            g_tailCv.notify_all();
        }
    } signalExit;
    AuroraSetGxProducerThread();
    RuntimePlatform::NameCurrentThread("GX worker");
    uint64_t tail = g_tail.load(std::memory_order_relaxed);
    for (;;) {
        uint64_t head = g_head.load(std::memory_order_acquire);
        if (head == tail) {
            const auto spinUntil = std::chrono::steady_clock::now() + kIdleSpin;
            while (head == tail) {
                for (int spin = 0; spin < 64 && head == tail; ++spin) {
                    CpuRelax();
                    head = g_head.load(std::memory_order_acquire);
                }
                if (head == tail && std::chrono::steady_clock::now() >= spinUntil) {
                    break;
                }
            }
        }
        if (head == tail) {
            if (g_stop.load(std::memory_order_acquire)) {
                return;
            }
            {
                std::unique_lock lock{g_headMutex};
                g_consumerWaiting.store(true, std::memory_order_seq_cst);
                while (g_head.load(std::memory_order_seq_cst) == tail && !g_stop.load(std::memory_order_acquire)) {
                    g_headCv.wait(lock);
                }
                g_consumerWaiting.store(false, std::memory_order_relaxed);
            }
            continue;
        }
        while (tail != head) {
            if (g_abandon.load(std::memory_order_acquire)) {
                return;
            }
            uint8_t* record = g_ring + tail % kCapacity;
            const Header* header = reinterpret_cast<const Header*>(record);
            if (header->run != nullptr) {
                try {
                    header->run(record + kHeaderSize);
                } catch (const std::exception& error) {
                    RT_LOGF(RT_TAG_GX, "GX worker command failed: %s\n", error.what());
                } catch (...) {
                    RT_LOGF(RT_TAG_GX, "GX worker command failed\n");
                }
            }
            tail += header->size;
            g_tail.store(tail, std::memory_order_seq_cst);
            if (tail >= g_waitTarget.load(std::memory_order_seq_cst)) {
                std::lock_guard lock{g_tailMutex};
#if defined(MKW_GX_WORKER_TESTING)
                g_testNotifications.fetch_add(1, std::memory_order_relaxed);
#endif
                g_tailCv.notify_all();
            }
#if defined(MKW_GX_WORKER_TESTING)
            if (g_testAcknowledgeRecord) {
                g_testAcknowledgeRecord = false;
                g_testAccountedTail.store(tail, std::memory_order_release);
            }
#endif
        }
    }
}
} // namespace

namespace detail {
void* Reserve(size_t payloadSize, void (*run)(void*)) {
    const size_t total = kHeaderSize + AlignUp(payloadSize);
    if (total > kCapacity) {
        RT_LOGF(RT_TAG_GX, "GX worker command of %zu bytes exceeds the ring\n", total);
        std::abort();
    }
    size_t offset = static_cast<size_t>(g_write % kCapacity);
    const size_t remaining = kCapacity - offset;
    if (total > remaining) {
        WaitForSpace(remaining);
        auto* wrap = reinterpret_cast<Header*>(g_ring + offset);
        wrap->run = nullptr;
        wrap->size = static_cast<uint32_t>(remaining);
        g_write += remaining;
        // Publish the skip so the worker can drain past it while we wait for the front.
        Commit();
        offset = 0;
    }
    WaitForSpace(total);
    auto* header = reinterpret_cast<Header*>(g_ring + offset);
    header->run = run;
    header->size = static_cast<uint32_t>(total);
    g_write += total;
    return g_ring + offset + kHeaderSize;
}

// Anything that waits on the worker publishes first (WaitForTail), so batching here only delays it.
void Commit() {
    if (g_write - g_published >= kPublishBytes) {
        Publish();
    }
}

void FlushFifo() {
    g_fifoPending = false;
    if (g_fifoBytes.empty()) {
        return;
    }
    const uint32_t size = static_cast<uint32_t>(g_fifoBytes.size());
    void* payload = Reserve(sizeof(size) + size, &ReplayFifo);
    std::memcpy(payload, &size, sizeof(size));
    std::memcpy(static_cast<uint8_t*>(payload) + sizeof(size), g_fifoBytes.data(), size);
    g_fifoBytes.clear();
    Commit();
}
} // namespace detail

void FifoWrite(uint32_t value, uint32_t sizeBytes) {
    const size_t at = g_fifoBytes.size();
    g_fifoBytes.resize(at + 1 + sizeof(value));
    g_fifoBytes[at] = static_cast<uint8_t>(sizeBytes);
    std::memcpy(g_fifoBytes.data() + at + 1, &value, sizeof(value));
    detail::g_fifoPending = true;
    if (g_fifoBytes.size() >= kFifoFlushBytes) {
        detail::FlushFifo();
    }
}

void FifoBurst(const uint8_t* data, uint32_t sizeBytes) {
    const size_t at = g_fifoBytes.size();
    g_fifoBytes.resize(at + 1 + sizeof(sizeBytes) + sizeBytes);
    g_fifoBytes[at] = kFifoBurstTag;
    std::memcpy(g_fifoBytes.data() + at + 1, &sizeBytes, sizeof(sizeBytes));
    std::memcpy(g_fifoBytes.data() + at + 1 + sizeof(sizeBytes), data, sizeBytes);
    detail::g_fifoPending = true;
    if (g_fifoBytes.size() >= kFifoFlushBytes) {
        detail::FlushFifo();
    }
}

void Sync(PerfStats::WaitSite site) {
    if (!Active() || detail::t_onWorker) {
        return;
    }
    // Guest callbacks serviced while waiting can record more work.
    do {
        if (detail::g_fifoPending) {
            detail::FlushFifo();
        }
        WaitForTail(g_write, true, site);
    } while (detail::g_fifoPending || g_tail.load(std::memory_order_acquire) != g_write);
}

void SetWaitCallback(void (*callback)()) { g_waitCallback = callback; }

void BeginInline(PerfStats::WaitSite site) {
    if (detail::t_inlineDepth == 0 && Active() && !detail::t_onWorker) {
        Sync(site);
    }
    ++detail::t_inlineDepth;
}

void EndInline() { --detail::t_inlineDepth; }

void Start() {
    if (Active()) {
        return;
    }
#if defined(MKW_GX_WORKER_TESTING)
    const bool enabled = g_testEnabled;
#else
    const bool enabled = RuntimeConfigFile::GxWorkerEnabled(true);
#endif
    if (!enabled) {
        RT_LOGF(RT_TAG_GX, "GX worker disabled\n");
        return;
    }
    if (g_ring == nullptr) {
        g_ring = static_cast<uint8_t*>(::operator new(kCapacity, std::align_val_t{64}));
    }
    g_fifoBytes.reserve(kFifoFlushBytes + 4096);
    g_waitTarget.store(kNotWaiting, std::memory_order_relaxed);
    g_stop.store(false, std::memory_order_relaxed);
    g_abandon.store(false, std::memory_order_relaxed);
    g_exited.store(false, std::memory_order_relaxed);
    {
        // Core 2, beside GX2's own thread: off the game thread's core 1, so the two overlap.
        // Level with GX2 (15) and above the other threads there, so it starts as soon as the game
        // thread hands it work or waits for it; it idles in a short spin and then a wait.
        RuntimePlatform::ThreadPlacementScope placement{2, 15};
        g_thread = new std::thread(WorkerMain);
    }
    detail::g_active.store(true, std::memory_order_release);
    RT_LOGF(RT_TAG_GX, "GX worker started\n");
}

void Stop() {
    if (!Active()) {
        return;
    }
    // Guest state may already be torn down; don't service it while draining.
    g_waitCallback = nullptr;
    Sync();
    detail::g_active.store(false, std::memory_order_release);
    g_stop.store(true, std::memory_order_release);
    Submit([] {});
    Publish();
    if (g_thread != nullptr) {
        g_thread->join();
        delete g_thread;
        g_thread = nullptr;
    }
}

void Abandon() {
    if (!Active() || detail::t_onWorker) {
        return;
    }
    detail::g_active.store(false, std::memory_order_release);
    g_abandon.store(true, std::memory_order_release);
    g_stop.store(true, std::memory_order_release);
    {
        std::lock_guard lock{g_headMutex};
        g_headCv.notify_one();
    }
    bool exited = false;
    {
        std::unique_lock lock{g_tailMutex};
        exited = g_tailCv.wait_for(lock, std::chrono::seconds{2},
                                   [] { return g_exited.load(std::memory_order_acquire); });
    }
    if (g_thread != nullptr) {
        if (exited) {
            g_thread->join();
            delete g_thread;
        } else {
            g_thread->detach();
        }
        g_thread = nullptr;
    }
}

} // namespace GxWorker
