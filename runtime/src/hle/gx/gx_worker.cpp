#include "gx_worker.h"

#include "perf_stats.h"
#include "runtime_config.h"
#include "runtime_log.h"

#include <dolphin/gx/GXAurora.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <mutex>
#include <cstring>
#include <memory>
#include <thread>

#if defined(_WIN32)
#include <windows.h>
#endif
#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

// FlushProcessWriteBuffers lets the worker publish its tail without a full fence per record.
#if defined(_WIN32)
#define MKW_GX_ASYMMETRIC_FENCE 1
#else
#define MKW_GX_ASYMMETRIC_FENCE 0
#endif

void GxWorkerReplayFifoWrite(uint32_t value, uint32_t sizeBytes);
void GxWorkerReplayFifoBurst(const uint8_t* data, uint32_t sizeBytes);

namespace GxWorker {
namespace detail {
constinit thread_local bool t_onWorker = false;
constinit thread_local int t_inlineDepth = 0;
void (*g_beforeNextRecord)() = nullptr;
} // namespace detail

namespace {
struct Header {
    void (*run)(void* payload);
    uint32_t size;
    uint32_t reserved;
};
constexpr size_t kHeaderSize = 16;
static_assert(sizeof(Header) == kHeaderSize);

constexpr size_t kCapacity = size_t{8} << 20;
// How long the worker keeps polling before it sleeps; recording arrives in bursts and each wake-up
// costs the game thread a lock and notify.
constexpr auto kIdleSpin = std::chrono::microseconds{15};
// Pause batch between clock reads while idle polling.
constexpr int kIdleSpinBatch = 128;
using detail::kFifoFlushBytes;
constexpr uint8_t kFifoBurstTag = 0xB0;

constexpr uint64_t kNotWaiting = ~uint64_t{0};
} // namespace

namespace detail {
// Isolate the producer cursor, worker polling, and wait state on separate cache lines.
// External linkage keeps the optimizer from splitting the aggregate and reusing its padding.
struct RingState {
    // Producer only; the worker reads ring once when it starts.
    alignas(64) uint8_t* ring = nullptr;
    uint64_t write = 0;
    // The last write position handed to the worker. Publishing every record kept the head line
    // bouncing between the game thread and the polling worker.
    uint64_t published = 0;
    // Bytes up to this position are both free and before the next wrap.
    uint64_t contiguousEnd = kCapacity;
    alignas(64) std::atomic<uint64_t> head{0};
    alignas(64) std::atomic<uint64_t> tail{0};
    alignas(64) std::atomic<bool> consumerWaiting{false};
    // Publish the required tail before rechecking it under tailMutex.
    alignas(64) std::atomic<uint64_t> waitTarget{kNotWaiting};
    alignas(64) std::mutex headMutex;
    std::condition_variable headCv;
    alignas(64) std::mutex tailMutex;
    std::condition_variable tailCv;
};

RingState g_ringState;
} // namespace detail

namespace {
constexpr uint8_t*& g_ring = detail::g_ringState.ring;
constexpr uint64_t& g_write = detail::g_ringState.write;
constexpr uint64_t& g_published = detail::g_ringState.published;
constexpr uint64_t& g_contiguousEnd = detail::g_ringState.contiguousEnd;
// pending FIFO span in the ring. g_write stays at its header until FlushFifo.
constexpr size_t& g_fifoUsed = detail::g_fifoRecord.used;
constexpr uint8_t*& g_fifoBytes = detail::g_fifoRecord.bytes;
constexpr std::atomic<uint64_t>& g_head = detail::g_ringState.head;
constexpr std::atomic<uint64_t>& g_tail = detail::g_ringState.tail;
constexpr std::atomic<bool>& g_consumerWaiting = detail::g_ringState.consumerWaiting;
constexpr std::atomic<uint64_t>& g_waitTarget = detail::g_ringState.waitTarget;
constexpr std::mutex& g_headMutex = detail::g_ringState.headMutex;
constexpr std::condition_variable& g_headCv = detail::g_ringState.headCv;
constexpr std::mutex& g_tailMutex = detail::g_ringState.tailMutex;
constexpr std::condition_variable& g_tailCv = detail::g_ringState.tailCv;
void (*g_waitCallback)() = nullptr;
constexpr auto& g_stop = detail::g_flags.stop;
constexpr auto& g_abandon = detail::g_flags.abandon;
constexpr auto& g_exited = detail::g_flags.exited;
std::thread* g_thread = nullptr;

#if defined(MKW_GX_WORKER_TESTING)
bool g_testEnabled = true;
bool g_testWakeEachRecord = false;
std::atomic<uint64_t> g_testNotifications{0};
std::atomic<uint64_t> g_testWaits{0};
uint64_t g_testHeavyFences = 0;
uint64_t g_testWakes = 0; // Producer only.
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

constexpr uint64_t kPublishBytes = 2048;

// ring backpressure can wait on a record in the middle of a batch.
inline void HeavyFence() {
#if defined(MKW_GX_WORKER_TESTING)
    ++g_testHeavyFences;
#endif
#if MKW_GX_ASYMMETRIC_FENCE
    FlushProcessWriteBuffers();
#endif
}

[[gnu::noinline]] void Publish() {
    if (g_published == g_write) {
        return;
    }
    g_published = g_write;
    g_head.store(g_write, std::memory_order_seq_cst);
    if (g_consumerWaiting.load(std::memory_order_seq_cst)) {
        // One notify is enough until the worker looks at the head again.
        g_consumerWaiting.store(false, std::memory_order_relaxed);
        // Taking the lock keeps the notify from landing between the worker's recheck and its wait.
        { std::lock_guard lock{g_headMutex}; }
#if defined(MKW_GX_WORKER_TESTING)
        ++g_testWakes;
#endif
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
        // short draw barriers often finish before a sleep and wake would complete.
        const int spins = site == PerfStats::WaitSite::GXDrawDone ? 1024 : 256;
        for (int spin = 0; spin < spins && g_tail.load(std::memory_order_acquire) < minTail; ++spin) {
            CpuRelax();
        }
    }
    while (g_tail.load(std::memory_order_acquire) < minTail) {
        {
            PerfStats::WaitScope wait{site};
            std::unique_lock lock{g_tailMutex};
            g_waitTarget.store(minTail, std::memory_order_seq_cst);
            // the published head ends a batch while this producer waits.
            if (minTail != g_published) {
                HeavyFence();
            }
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

// Returns the first position not yet known to be free.
uint64_t WaitForSpace(size_t bytes) {
    const uint64_t end = g_write + bytes;
    const uint64_t freeEnd = g_tail.load(std::memory_order_acquire) + kCapacity;
    if (freeEnd < end) {
        WaitForTail(end - kCapacity, false, PerfStats::WaitSite::GxRingBackpressure);
        return end;
    }
    return freeEnd;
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

// pair the last record with the waiter's store and recheck. earlier records
// still release space individually, with the backpressure waiter fencing both sides.
void PublishTail(uint64_t tail, bool batchEnd) {
    if (MKW_GX_ASYMMETRIC_FENCE && !batchEnd) {
        g_tail.store(tail, std::memory_order_release);
        std::atomic_signal_fence(std::memory_order_seq_cst);
    } else {
        g_tail.store(tail, std::memory_order_seq_cst);
    }
    if (tail >= g_waitTarget.load(std::memory_order_seq_cst)) {
        std::lock_guard lock{g_tailMutex};
#if defined(MKW_GX_WORKER_TESTING)
        g_testNotifications.fetch_add(1, std::memory_order_relaxed);
#endif
        g_tailCv.notify_all();
    }
}

void WorkerMain() {
    detail::t_onWorker = true;
    struct SignalExit {
        ~SignalExit() {
            std::lock_guard lock{g_tailMutex};
            g_exited.store(true, std::memory_order_release);
            g_tailCv.notify_all();
        }
    } signalExit;
    AuroraSetGxProducerThread();
#if defined(_WIN32)
    SetThreadDescription(GetCurrentThread(), L"GX worker");
#endif
    uint8_t* const ring = g_ring;
    uint64_t tail = g_tail.load(std::memory_order_relaxed);
    for (;;) {
        uint64_t head = g_head.load(std::memory_order_acquire);
        if (head == tail) {
            const auto spinUntil = std::chrono::steady_clock::now() + kIdleSpin;
            while (head == tail) {
                for (int spin = 0; spin < kIdleSpinBatch && head == tail; ++spin) {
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
                    // The producer clears it with each notify, so set it again before rechecking.
                    g_consumerWaiting.store(true, std::memory_order_seq_cst);
                }
                g_consumerWaiting.store(false, std::memory_order_relaxed);
            }
            continue;
        }
        while (tail != head) {
            if (g_abandon.load(std::memory_order_acquire)) {
                PublishTail(tail, true);
                return;
            }
            uint8_t* record = ring + tail % kCapacity;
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
            PublishTail(tail, tail == head);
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
[[gnu::noinline]] static uint8_t* ReserveSpaceSlow(size_t total) {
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
    g_contiguousEnd = std::min(g_write + kCapacity - offset, WaitForSpace(total));
    return g_ring + offset;
}

static uint8_t* ReserveSpace(size_t total) {
    if (total > g_contiguousEnd - g_write) [[unlikely]] {
        return ReserveSpaceSlow(total);
    }
    return g_ring + g_write % kCapacity;
}

// Anything that waits on the worker publishes first (WaitForTail), so batching here only delays it.
void Commit() {
    if (g_write - g_published >= kPublishBytes) {
        Publish();
    }
}

[[gnu::noinline]] void RunBeforeNextRecord() {
    // Inline work has already caught up; the callback waits for the next deferred record.
    if (t_inlineDepth != 0) {
        return;
    }
    if (auto* callback = std::exchange(g_beforeNextRecord, nullptr)) {
        callback();
    }
}

static void BeginFifo(size_t bytes) {
    if (g_beforeNextRecord != nullptr) [[unlikely]] {
        RunBeforeNextRecord();
    }
    // A final scalar (tag + word) can cross the flush threshold by four bytes.
    const size_t capacity = std::max(bytes, kFifoFlushBytes + sizeof(uint32_t));
    auto* record = ReserveSpace(kHeaderSize + AlignUp(sizeof(uint32_t) + capacity));
    g_fifoBytes = record + kHeaderSize + sizeof(uint32_t);
}

[[gnu::noinline]] static void FlushFifo() {
    if (g_fifoUsed == 0) {
        return;
    }
    const uint32_t size = static_cast<uint32_t>(g_fifoUsed);
    auto* payload = g_fifoBytes - sizeof(size);
    auto* header = reinterpret_cast<Header*>(payload - kHeaderSize);
    header->run = &ReplayFifo;
    header->size = static_cast<uint32_t>(kHeaderSize + AlignUp(sizeof(size) + size));
    std::memcpy(payload, &size, sizeof(size));
    g_write += header->size;
    g_fifoUsed = 0;
    Commit();
}

void* Reserve(size_t payloadSize, void (*run)(void*)) {
    if (g_beforeNextRecord != nullptr) [[unlikely]] {
        RunBeforeNextRecord();
    }
    if (g_fifoUsed != 0) {
        FlushFifo();
    }
    const size_t total = kHeaderSize + AlignUp(payloadSize);
    auto* record = ReserveSpace(total);
    auto* header = reinterpret_cast<Header*>(record);
    header->run = run;
    header->size = static_cast<uint32_t>(total);
    g_write += total;
    return record + kHeaderSize;
}

[[gnu::noinline]] void FifoWriteSlow(uint32_t value, uint32_t sizeBytes) {
    if (g_fifoUsed == 0) {
        BeginFifo(0);
    }
    AppendFifoWrite(value, sizeBytes);
    if (g_fifoUsed >= kFifoFlushBytes) {
        FlushFifo();
    }
}
} // namespace detail

void FifoBurst(const uint8_t* data, uint32_t sizeBytes) {
    const size_t bytes = 1 + sizeof(sizeBytes) + sizeBytes;
    if (g_fifoUsed + bytes > kFifoFlushBytes) {
        detail::FlushFifo();
    }
    const size_t used = g_fifoUsed;
    if (used == 0) {
        detail::BeginFifo(bytes);
    }
    uint8_t* out = g_fifoBytes + used;
    out[0] = kFifoBurstTag;
    std::memcpy(out + 1, &sizeBytes, sizeof(sizeBytes));
    std::memcpy(out + 1 + sizeof(sizeBytes), data, sizeBytes);
    g_fifoUsed = used + bytes;
    if (g_fifoUsed >= kFifoFlushBytes) {
        detail::FlushFifo();
    }
}

void Sync(PerfStats::WaitSite site) {
    if (!Active() || detail::t_onWorker) {
        return;
    }
    // Guest callbacks serviced while waiting can record more work.
    do {
        detail::FlushFifo();
        WaitForTail(g_write, true, site);
    } while (g_fifoUsed != 0 || g_tail.load(std::memory_order_acquire) != g_write);
}

void SetWaitCallback(void (*callback)()) { g_waitCallback = callback; }

void SetBeforeNextRecord(void (*callback)()) { detail::g_beforeNextRecord = callback; }

void Kick() {
    if (!Active() || detail::t_onWorker) {
        return;
    }
    detail::FlushFifo();
    Publish();
}

uint64_t RecordPosition() { return g_write + g_fifoUsed; }

bool CaughtUp() {
    return !Active() || detail::t_onWorker ||
           (g_fifoUsed == 0 && g_tail.load(std::memory_order_acquire) == g_write);
}

void BeginInline(PerfStats::WaitSite site) {
    if (ShouldDefer()) {
        const bool drawWait = site == PerfStats::WaitSite::GXDrawDone && !CaughtUp();
        Sync(site);
        // repeated tiny batches cost more to hand off than to run on the producer.
        if (drawWait && !BeforeNextRecordPending()) {
            ++detail::t_drawWaits;
        }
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
    ResetDrawWaits();
    g_waitTarget.store(kNotWaiting, std::memory_order_relaxed);
    g_stop.store(false, std::memory_order_relaxed);
    g_abandon.store(false, std::memory_order_relaxed);
    g_exited.store(false, std::memory_order_relaxed);
    g_thread = new std::thread(WorkerMain);
    detail::g_active.store(true, std::memory_order_release);
    RT_LOGF(RT_TAG_GX, "GX worker started\n");
}

void Stop() {
    if (!Active()) {
        return;
    }
    // Guest state may already be torn down; don't service it while draining.
    g_waitCallback = nullptr;
    detail::g_beforeNextRecord = nullptr;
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
    detail::g_beforeNextRecord = nullptr;
    detail::g_active.store(false, std::memory_order_release);
    g_fifoUsed = 0;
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
