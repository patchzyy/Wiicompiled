#define MKW_GX_WORKER_TESTING 1
#include "../src/hle/gx/gx_worker.cpp"
#include "aurora_events.h"

#include <gtest/gtest.h>

#include <array>
#include <functional>
#include <stdexcept>
#include <vector>

std::atomic_bool g_auroraFrameActive{false};
static unsigned g_windowBegins = 0;
static unsigned g_gxBegins = 0;
extern "C" bool aurora_begin_frame_window() { ++g_windowBegins; return true; }
extern "C" bool aurora_begin_frame() { std::abort(); }
bool RetryNetplayAuroraFrame() { std::abort(); }

void UpdateMkwDynamicAspectSurface(uint32_t, uint32_t) { std::abort(); }
void SetAuroraFrameGxBegun(bool) { std::abort(); }
void GxWorkerBeginFrame() { ++g_gxBegins; }
void BeginDeferredAuroraFrameBeforeRecord() { EXPECT_TRUE(BeginAuroraFrame()); }

namespace PerfStats {
bool g_testEnabled = false;
std::vector<WaitSite> g_testWaitSites;
bool Enabled() noexcept { return g_testEnabled; }
void AddWait(WaitSite site, std::chrono::steady_clock::duration) noexcept { g_testWaitSites.push_back(site); }
} // namespace PerfStats

namespace {
std::vector<std::pair<uint32_t, uint32_t>> g_fifoReplay;
std::function<void()> g_service;
std::function<void()> g_beforeRecheck;

void ServiceWait() { g_service(); }
void BeforeRecheck() { g_beforeRecheck(); }

template <typename F>
bool WaitUntil(F&& ready) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
    while (!ready()) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::yield();
    }
    return true;
}

class Gate {
public:
    ~Gate() { Open(); }
    void Block() {
        std::unique_lock lock{m_mutex};
        m_entered = true;
        m_cv.notify_all();
        m_cv.wait(lock, [&] { return m_open; });
    }
    bool WaitEntered() {
        std::unique_lock lock{m_mutex};
        return m_cv.wait_for(lock, std::chrono::seconds{2}, [&] { return m_entered; });
    }
    bool WaitOpened() {
        std::unique_lock lock{m_mutex};
        return m_cv.wait_for(lock, std::chrono::seconds{2}, [&] { return m_open; });
    }
    void Open() {
        std::lock_guard lock{m_mutex};
        m_open = true;
        m_cv.notify_all();
    }

private:
    std::mutex m_mutex;
    std::condition_variable m_cv;
    bool m_entered = false;
    bool m_open = false;
};

class GxWorkerTest : public ::testing::Test {
protected:
    void SetUp() override {
        GxWorker::g_testEnabled = true;
        GxWorker::g_testWakeEachRecord = false;
        GxWorker::g_testNotifications = 0;
        GxWorker::g_testWaits = 0;
        GxWorker::g_testHeavyFences = 0;
        GxWorker::g_testWakes = 0;
        g_fifoReplay.clear();
        GxWorker::Start();
    }
    void TearDown() override {
        GxWorker::g_testBeforeTailRecheck = nullptr;
        GxWorker::SetWaitCallback(nullptr);
        GxWorker::Stop();
        g_service = {};
        g_beforeRecheck = {};
    }
};

TEST_F(GxWorkerTest, RepeatedDrawWaitsStayOrderedAndOnlyInlineTheCurrentFrame) {
    unsigned count = 0;
    for (unsigned i = 0; i < 32; ++i) {
        GxWorker::InlineScope empty{PerfStats::WaitSite::GXDrawDone};
    }
    ASSERT_TRUE(GxWorker::ShouldDefer());
    for (unsigned i = 0; i < GxWorker::detail::kInlineAfterDrawWaits; ++i) {
        ASSERT_TRUE(GxWorker::ShouldDefer());
        GxWorker::Run([&] { ++count; });
        GxWorker::InlineScope wait{PerfStats::WaitSite::GXDrawDone};
        EXPECT_EQ(count, i + 1);
    }
    EXPECT_FALSE(GxWorker::ShouldDefer());
    EXPECT_TRUE(GxWorker::CaughtUp());
    GxWorker::Run([] { EXPECT_FALSE(GxWorker::OnWorker()); });
    GxWorker::ResetDrawWaits();
    EXPECT_TRUE(GxWorker::ShouldDefer());
    GxWorker::Run([] { EXPECT_TRUE(GxWorker::OnWorker()); });
    GxWorker::Sync();
}

// The game thread's producer state must not share a cache line with anything the worker writes or
// polls, or every FIFO write and record pays a cross-core miss.
TEST(GxWorkerLayout, SharedRingStateKeepsItsOwnCacheLines) {
    const auto line = [](const void* p) { return reinterpret_cast<uintptr_t>(p) / 64; };
    const auto& s = GxWorker::detail::g_ringState;
    const auto& flags = GxWorker::detail::g_flags;
    const std::array<uintptr_t, 9> lines{line(&s.ring), line(&s.head), line(&s.tail), line(&s.consumerWaiting),
                                         line(&s.waitTarget), line(&s.headMutex), line(&s.tailMutex), line(&flags),
                                         line(&GxWorker::detail::g_fifoRecord)};
    for (size_t i = 0; i < lines.size(); ++i) {
        for (size_t j = i + 1; j < lines.size(); ++j) {
            EXPECT_NE(lines[i], lines[j]) << i << " and " << j;
        }
    }
    // Every producer field sits on the producer line(s), before the head.
    for (const void* p : {static_cast<const void*>(&s.write), static_cast<const void*>(&s.published),
                          static_cast<const void*>(&s.contiguousEnd)}) {
        EXPECT_LT(line(p), line(&s.head));
    }
    EXPECT_EQ(reinterpret_cast<uintptr_t>(&s) % 64, 0u);
    EXPECT_EQ(sizeof(s) % 64, 0u);
    EXPECT_EQ(reinterpret_cast<uintptr_t>(&flags) % 64, 0u);
    EXPECT_EQ(sizeof(flags), 64u);
    EXPECT_EQ(sizeof(GxWorker::detail::g_fifoRecord), 64u);
    EXPECT_EQ(&GxWorker::detail::g_active, &flags.active);
    EXPECT_EQ(&GxWorker::g_tail, &s.tail);
    EXPECT_EQ(&GxWorker::g_headMutex, &s.headMutex);
}

TEST_F(GxWorkerTest, GuestRecordDuringDeferredJoinBeginsFrameOnce) {
    Gate gate;
    GxWorker::Submit([&] { gate.Block(); });
    GxWorker::Kick();
    ASSERT_TRUE(gate.WaitEntered());
    DeferAuroraFrameBegin();
    g_windowBegins = g_gxBegins = 0;
    bool ran = false;
    g_service = [&] {
        GxWorker::SetWaitCallback(nullptr);
        gate.Open();
        GxWorker::Submit([&] { ran = g_gxBegins == 1; });
    };
    GxWorker::SetWaitCallback(ServiceWait);
    EXPECT_TRUE(BeginAuroraFrame());
    GxWorker::Sync();
    EXPECT_TRUE(ran);
    EXPECT_EQ(g_windowBegins, 1u);
    EXPECT_EQ(g_gxBegins, 1u);
    EXPECT_FALSE(g_auroraFrameBeginDeferred);
    g_auroraFrameActive = false;
}

TEST_F(GxWorkerTest, DoesNotNotifyBeforeTheRequestedTail) {
    Gate first;
    Gate last;
    uint32_t completed = 0;
    GxWorker::Submit([&] { first.Block(); });
    for (uint32_t i = 0; i < 512; ++i) {
        GxWorker::Submit([&, i] { EXPECT_EQ(completed++, i); });
    }
    GxWorker::Submit([&] { last.Block(); });
    std::thread release{[&] {
        EXPECT_TRUE(WaitUntil([] { return GxWorker::g_testWaits.load() != 0; }));
        first.Open();
        EXPECT_TRUE(last.WaitEntered());
        EXPECT_EQ(GxWorker::g_testNotifications.load(), 0u);
        last.Open();
    }};
    GxWorker::Sync();
    release.join();
    EXPECT_EQ(completed, 512u);
    EXPECT_GE(GxWorker::g_testWaits.load(), 1u);
    EXPECT_EQ(GxWorker::g_waitTarget.load(), GxWorker::kNotWaiting);
}

TEST_F(GxWorkerTest, ReachingTargetNotifiesTheBlockedProducer) {
    Gate gate;
    GxWorker::Submit([&] { gate.Block(); });
    GxWorker::Publish();
    if (!gate.WaitEntered()) {
        gate.Open();
        GxWorker::Sync();
        FAIL() << "The worker did not enter the gate";
    }
    std::unique_lock lock{GxWorker::g_tailMutex};
    GxWorker::g_waitTarget.store(GxWorker::g_write);
    gate.Open();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
    while (GxWorker::g_testNotifications.load() == 0) {
        if (GxWorker::g_tailCv.wait_until(lock, deadline) == std::cv_status::timeout) {
            ADD_FAILURE() << "The worker did not signal the target";
            break;
        }
    }
    EXPECT_EQ(GxWorker::g_tail.load(), GxWorker::g_write);
    GxWorker::g_waitTarget.store(GxWorker::kNotWaiting);
}

// A completed record's tail must be visible before the worker enters a later blocking record,
// even when no waiter registered a target ahead of time (prevents ring-full deadlock).
TEST_F(GxWorkerTest, CompletedRecordPublishesTailBeforeLaterRecordBlocks) {
    Gate later;
    GxWorker::Submit([] {});
    const uint64_t target = GxWorker::g_write;
    GxWorker::Submit([&] { later.Block(); });
    GxWorker::Publish();
    if (!later.WaitEntered()) {
        later.Open();
        GxWorker::Sync();
        FAIL() << "The worker did not enter the later gate";
    }
    EXPECT_GE(GxWorker::g_tail.load(std::memory_order_acquire), target);
    EXPECT_LT(GxWorker::g_tail.load(std::memory_order_acquire), GxWorker::g_write);
    later.Open();
    GxWorker::Sync();
}

// Tail publication must still wake a waiter whose target falls before a later blocking record.
TEST_F(GxWorkerTest, TargetInsideABatchIsPublishedBeforeLaterRecords) {
    Gate first;
    Gate later;
    GxWorker::Submit([&] { first.Block(); });
    GxWorker::Submit([] {});
    GxWorker::Submit([] {});
    const uint64_t target = GxWorker::g_write;
    GxWorker::Submit([&] { later.Block(); });
    GxWorker::Publish();
    if (!first.WaitEntered()) {
        first.Open();
        later.Open();
        GxWorker::Sync();
        FAIL() << "The worker did not enter the first gate";
    }
    {
        std::unique_lock lock{GxWorker::g_tailMutex};
        GxWorker::g_waitTarget.store(target);
        first.Open();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
        while (GxWorker::g_tail.load() < target) {
            if (GxWorker::g_tailCv.wait_until(lock, deadline) == std::cv_status::timeout) {
                ADD_FAILURE() << "The worker did not publish the target inside its batch";
                break;
            }
        }
        EXPECT_GE(GxWorker::g_tail.load(), target);
        EXPECT_LT(GxWorker::g_tail.load(), GxWorker::g_write);
        GxWorker::g_waitTarget.store(GxWorker::kNotWaiting);
    }
    EXPECT_TRUE(later.WaitEntered());
    later.Open();
    GxWorker::Sync();
}

TEST_F(GxWorkerTest, RechecksCompletionAfterPublishingTheWaitTarget) {
    Gate gate;
    GxWorker::Submit([&] { gate.Block(); });
    g_beforeRecheck = [&] {
        GxWorker::g_testBeforeTailRecheck = nullptr;
        gate.Open();
        EXPECT_TRUE(WaitUntil([] { return GxWorker::g_tail.load() >= GxWorker::g_waitTarget.load(); }));
    };
    GxWorker::g_testBeforeTailRecheck = BeforeRecheck;
    GxWorker::Sync();
    EXPECT_EQ(GxWorker::g_testWaits.load(), 0u);
    EXPECT_EQ(GxWorker::g_testHeavyFences, 0u);
    EXPECT_EQ(GxWorker::g_waitTarget.load(), GxWorker::kNotWaiting);
}

void CheckWorkSubmittedByCallback(bool syncInsideCallback) {
    Gate gate;
    uint32_t callbacks = 0;
    std::atomic_uint32_t completed{0};
    GxWorker::Submit([&] { gate.Block(); ++completed; });
    g_service = [&] {
        if (++callbacks == 1) {
            GxWorker::Submit([&] { ++completed; });
            GxWorker::FifoWrite(0x61, 1);
            gate.Open();
            if (syncInsideCallback) {
                GxWorker::Sync();
                EXPECT_EQ(completed.load(), 2u);
                EXPECT_EQ(g_fifoReplay.size(), 1u);
            }
        }
    };
    GxWorker::SetWaitCallback(ServiceWait);
    std::thread watchdog{[&] {
        if (!gate.WaitOpened()) {
            ADD_FAILURE() << "The wait callback did not release the worker gate";
            gate.Open();
        }
    }};
    GxWorker::Sync();
    watchdog.join();
    EXPECT_GE(callbacks, 1u);
    EXPECT_EQ(completed.load(), 2u);
    EXPECT_EQ(g_fifoReplay, (std::vector<std::pair<uint32_t, uint32_t>>{{0x61, 1}}));
    GxWorker::SetWaitCallback(nullptr);
    GxWorker::Publish();
    GxWorker::Sync();
    EXPECT_EQ(GxWorker::g_waitTarget.load(), GxWorker::kNotWaiting);
}

TEST_F(GxWorkerTest, NestedSyncDrainsWorkBeforeReturningToCallback) {
    CheckWorkSubmittedByCallback(true);
}

TEST_F(GxWorkerTest, OuterSyncDrainsWorkSubmittedByCallback) {
    CheckWorkSubmittedByCallback(false);
}

TEST_F(GxWorkerTest, RingBackpressureAndWrapPreserveOrderWithoutServicingGuestCallbacks) {
    Gate gate;
    uint32_t callbacks = 0;
    uint32_t completed = 0;
    GxWorker::Submit([&] { gate.Block(); });
    std::thread release{[&] {
        EXPECT_TRUE(WaitUntil([] { return GxWorker::g_waitTarget.load() != GxWorker::kNotWaiting; }));
        gate.Open();
    }};
    g_service = [&] { ++callbacks; };
    GxWorker::SetWaitCallback(ServiceWait);
    PerfStats::g_testEnabled = true;
    PerfStats::g_testWaitSites.clear();
    for (uint32_t i = 0; i < 160; ++i) {
        std::array<uint8_t, 65536> bytes{};
        bytes.front() = static_cast<uint8_t>(i);
        bytes.back() = static_cast<uint8_t>(i ^ 0xff);
        GxWorker::Submit([&, bytes, i] {
            EXPECT_EQ(completed++, i);
            EXPECT_EQ(bytes.front(), static_cast<uint8_t>(i));
            EXPECT_EQ(bytes.back(), static_cast<uint8_t>(i ^ 0xff));
        });
    }
    release.join();
    PerfStats::g_testEnabled = false;
    EXPECT_EQ(callbacks, 0u);
    EXPECT_GT(GxWorker::g_testHeavyFences, 0u);
    ASSERT_FALSE(PerfStats::g_testWaitSites.empty());
    for (const PerfStats::WaitSite site : PerfStats::g_testWaitSites) {
        EXPECT_EQ(site, PerfStats::WaitSite::GxRingBackpressure);
    }
    GxWorker::SetWaitCallback(nullptr);
    GxWorker::Sync();
    EXPECT_EQ(completed, 160u);
}

TEST_F(GxWorkerTest, RepeatedDrawBarriersKeepWorkerOrderAndAvoidProcessFences) {
    uint32_t completed = 0;
    for (uint32_t i = 0; i < 512; ++i) {
        GxWorker::Submit([&, i] {
            EXPECT_TRUE(GxWorker::OnWorker());
            EXPECT_EQ(completed++, i);
        });
        GxWorker::Sync(PerfStats::WaitSite::GXDrawDone);
        EXPECT_EQ(completed, i + 1);
    }
    EXPECT_EQ(GxWorker::g_testHeavyFences, 0u);
}

TEST_F(GxWorkerTest, WaitsAreAttributedToTheirSite) {
    using PerfStats::WaitSite;
    PerfStats::g_testEnabled = true;
    PerfStats::g_testWaitSites.clear();
    Gate gate;
    GxWorker::Submit([&] { gate.Block(); });
    std::thread release{[&] {
        EXPECT_TRUE(WaitUntil([] { return GxWorker::g_waitTarget.load() != GxWorker::kNotWaiting; }));
        gate.Open();
    }};
    {
        GxWorker::InlineScope scope{WaitSite::GXDrawDone};
        // Nested scopes are already caught up and do not wait again.
        GxWorker::InlineScope nested{WaitSite::GXGetVtx};
    }
    release.join();
    PerfStats::g_testEnabled = false;
    ASSERT_FALSE(PerfStats::g_testWaitSites.empty());
    for (const WaitSite site : PerfStats::g_testWaitSites) {
        EXPECT_EQ(site, WaitSite::GXDrawDone);
    }
}

TEST_F(GxWorkerTest, FifoFlushInlineAndRestartRetainTheirBoundaries) {
    GxWorker::FifoWrite(0x61, 1);
    GxWorker::FifoWrite(0x12345678, 4);
    const std::array<uint8_t, 3> burst{1, 2, 3};
    GxWorker::FifoBurst(burst.data(), burst.size());
    GxWorker::Submit([] { EXPECT_EQ(g_fifoReplay.size(), 5u); });
    {
        GxWorker::InlineScope scope;
        EXPECT_FALSE(GxWorker::ShouldDefer());
        EXPECT_EQ(g_fifoReplay, (std::vector<std::pair<uint32_t, uint32_t>>{
                                   {0x61, 1}, {0x12345678, 4}, {1, 1}, {2, 1}, {3, 1}}));
    }
    EXPECT_TRUE(GxWorker::ShouldDefer());
    auto lifetime = std::make_shared<int>(0);
    std::weak_ptr<int> weak = lifetime;
    GxWorker::Submit([owned = std::move(lifetime)] {});
    GxWorker::Stop();
    EXPECT_TRUE(weak.expired());
    GxWorker::g_testEnabled = false;
    GxWorker::Start();
    EXPECT_FALSE(GxWorker::Active());
    bool ran = false;
    GxWorker::Run([&] { ran = true; });
    EXPECT_TRUE(ran);
    GxWorker::g_testEnabled = true;
    GxWorker::Start();
    GxWorker::Submit([&] { ran = false; });
    GxWorker::Sync();
    EXPECT_FALSE(ran);
}

TEST_F(GxWorkerTest, FifoRecordIsOnlyOpenWhileDeferring) {
    using namespace GxWorker;
    const auto open = [] {
        FifoWrite(0x61, 1);
        EXPECT_TRUE(FifoRecordOpen());
        EXPECT_TRUE(ShouldDefer());
    };
    EXPECT_FALSE(FifoRecordOpen());
    open();
    Submit([] {
        EXPECT_FALSE(FifoRecordOpen());
        EXPECT_FALSE(ShouldDefer());
    });
    EXPECT_FALSE(FifoRecordOpen());
    open();
    Kick();
    EXPECT_FALSE(FifoRecordOpen());
    open();
    Sync();
    EXPECT_FALSE(FifoRecordOpen());
    open();
    {
        InlineScope scope;
        EXPECT_FALSE(FifoRecordOpen());
    }
    EXPECT_FALSE(FifoRecordOpen());

    // the draw waits that stop recording leave nothing open either.
    ResetDrawWaits();
    while (ShouldDefer()) {
        open();
        InlineScope wait{PerfStats::WaitSite::GXDrawDone};
        EXPECT_FALSE(FifoRecordOpen());
    }
    EXPECT_FALSE(FifoRecordOpen());
    ResetDrawWaits();

    // a run that fills its record closes it.
    open();
    for (size_t used = detail::kFifoWriteBytes; used < kFifoFlushBytes; used += detail::kFifoWriteBytes) {
        EXPECT_TRUE(FifoRecordOpen());
        FifoWrite(0x12345678, 4);
    }
    EXPECT_FALSE(FifoRecordOpen());
    open();
    Stop();
    EXPECT_FALSE(FifoRecordOpen());
}

TEST_F(GxWorkerTest, FifoWrapPublishesOnlyCompleteRecords) {
    using namespace GxWorker;
    const size_t remaining = kCapacity - g_write % kCapacity;
    if (remaining > 32) {
        detail::Reserve(remaining - 32 - kHeaderSize, [](void*) {});
        detail::Commit();
    }
    Sync();

    // Leave one byte before the flush threshold, then cross it with a tagged word.
    std::vector<uint8_t> burst(kFifoFlushBytes - 6, 0xCD);
    FifoBurst(burst.data(), static_cast<uint32_t>(burst.size()));
    Publish();
    ASSERT_TRUE(WaitUntil([] { return g_tail.load() == g_write; }));
    EXPECT_TRUE(g_fifoReplay.empty());
    FifoWrite(0x12345678, 4);
    FifoWrite(0xAB, 1);
    FifoBurst(burst.data(), static_cast<uint32_t>(burst.size()));
    Sync();

    const std::pair<uint32_t, uint32_t> byte{0xCD, 1};
    std::vector<std::pair<uint32_t, uint32_t>> expected(burst.size(), byte);
    expected.emplace_back(0x12345678, 4);
    expected.emplace_back(0xAB, 1);
    expected.insert(expected.end(), burst.size(), byte);
    EXPECT_EQ(g_fifoReplay, expected);
}

TEST_F(GxWorkerTest, FullRingReservationWaitsForWrapBeforeReusingStorage) {
    using namespace GxWorker;
    if (g_write % kCapacity == 0) {
        Submit([] {});
    }
    Sync();
    const uint64_t start = g_write + kCapacity - g_write % kCapacity;
    constexpr size_t payloadBytes = kCapacity - kHeaderSize;
    auto* bytes = static_cast<uint8_t*>(detail::Reserve(payloadBytes, [](void* payload) {
        const auto* data = static_cast<const uint8_t*>(payload);
        EXPECT_EQ(data[0], 0x12);
        EXPECT_EQ(data[payloadBytes - 1], 0x34);
    }));
    EXPECT_EQ(g_head.load(), start);
    EXPECT_EQ(g_tail.load(), start);
    EXPECT_EQ(g_write, start + kCapacity);
    EXPECT_EQ(g_contiguousEnd, g_write);
    bytes[0] = 0x12;
    bytes[payloadBytes - 1] = 0x34;
    detail::Commit();
    FifoWrite(0xAB, 1);
    Sync();
    EXPECT_EQ(g_fifoReplay, (std::vector<std::pair<uint32_t, uint32_t>>{{0xAB, 1}}));
}

TEST_F(GxWorkerTest, FifoKeepsOrderAcrossFlushesAndLargeBursts) {
    std::vector<std::pair<uint32_t, uint32_t>> expected;
    std::vector<uint8_t> burst(20000);
    for (size_t i = 0; i < burst.size(); ++i) {
        burst[i] = static_cast<uint8_t>(i * 7);
    }
    for (int round = 0; round < 3; ++round) {
        for (uint32_t i = 0; i < 3000; ++i) {
            GxWorker::FifoWrite(i + round, 4);
            expected.emplace_back(i + round, 4);
        }
        GxWorker::FifoBurst(burst.data(), static_cast<uint32_t>(burst.size()));
        for (uint8_t byte : burst) {
            expected.emplace_back(byte, 1);
        }
        GxWorker::FifoWrite(0xAB, 1);
        expected.emplace_back(0xAB, 1);
    }
    GxWorker::Sync();
    EXPECT_EQ(g_fifoReplay, expected);
}

std::vector<int> g_recordOrder;
uint32_t g_beforeRecordRuns = 0;

void RecordAheadOfTheNextRecord() {
    ++g_beforeRecordRuns;
    // The hook may record work itself; it lands ahead of the record that triggered it.
    GxWorker::Submit([] { g_recordOrder.push_back(0); });
}

TEST_F(GxWorkerTest, BeforeNextRecordRunsOnceAheadOfTheNextSubmit) {
    g_recordOrder.clear();
    g_beforeRecordRuns = 0;
    GxWorker::SetBeforeNextRecord(RecordAheadOfTheNextRecord);
    EXPECT_TRUE(GxWorker::BeforeNextRecordPending());
    GxWorker::Submit([] { g_recordOrder.push_back(1); });
    GxWorker::Submit([] { g_recordOrder.push_back(2); });
    GxWorker::Sync();
    EXPECT_EQ(g_beforeRecordRuns, 1u);
    EXPECT_FALSE(GxWorker::BeforeNextRecordPending());
    EXPECT_EQ(g_recordOrder, (std::vector<int>{0, 1, 2}));
}

TEST_F(GxWorkerTest, BeforeNextRecordRunsAheadOfTheFirstFifoWriteOnly) {
    g_recordOrder.clear();
    g_beforeRecordRuns = 0;
    GxWorker::SetBeforeNextRecord(RecordAheadOfTheNextRecord);
    GxWorker::FifoWrite(0x61, 1);
    GxWorker::FifoWrite(0x12345678, 4);
    const std::array<uint8_t, 2> burst{7, 8};
    GxWorker::FifoBurst(burst.data(), burst.size());
    GxWorker::Submit([] { g_recordOrder.push_back(static_cast<int>(g_fifoReplay.size())); });
    GxWorker::Sync();
    EXPECT_EQ(g_beforeRecordRuns, 1u);
    // The hook's record ran before any FIFO byte was replayed.
    EXPECT_EQ(g_recordOrder, (std::vector<int>{0, 4}));
    EXPECT_EQ(g_fifoReplay, (std::vector<std::pair<uint32_t, uint32_t>>{{0x61, 1}, {0x12345678, 4}, {7, 1}, {8, 1}}));
}

TEST_F(GxWorkerTest, InlineWorkAndSyncDoNotRunBeforeNextRecord) {
    g_beforeRecordRuns = 0;
    g_recordOrder.clear();
    GxWorker::SetBeforeNextRecord(RecordAheadOfTheNextRecord);
    GxWorker::Sync();
    {
        GxWorker::InlineScope scope;
        GxWorker::Run([] {});
    }
    GxWorker::Kick();
    EXPECT_EQ(g_beforeRecordRuns, 0u);
    EXPECT_TRUE(GxWorker::BeforeNextRecordPending());
    GxWorker::SetBeforeNextRecord(nullptr);
    GxWorker::Submit([] {});
    GxWorker::Sync();
    EXPECT_EQ(g_beforeRecordRuns, 0u);
}

TEST_F(GxWorkerTest, StopDropsAPendingBeforeNextRecord) {
    g_beforeRecordRuns = 0;
    GxWorker::SetBeforeNextRecord(RecordAheadOfTheNextRecord);
    GxWorker::Stop();
    EXPECT_FALSE(GxWorker::BeforeNextRecordPending());
    EXPECT_EQ(g_beforeRecordRuns, 0u);
    GxWorker::Start();
}

TEST_F(GxWorkerTest, KickStartsTheWorkerWithoutWaitingAndCaughtUpNeverWaits) {
    Gate gate;
    GxWorker::Sync();
    EXPECT_TRUE(GxWorker::CaughtUp());
    const uint64_t before = GxWorker::RecordPosition();
    GxWorker::Submit([&] { gate.Block(); });
    EXPECT_GT(GxWorker::RecordPosition(), before);
    // A small record stays below the publish batch until something hands it over.
    GxWorker::Kick();
    if (!gate.WaitEntered()) {
        gate.Open();
        GxWorker::Sync();
        FAIL() << "Kick did not hand the record to the worker";
    }
    EXPECT_FALSE(GxWorker::CaughtUp());
    gate.Open();
    EXPECT_TRUE(WaitUntil([] { return GxWorker::CaughtUp(); }));
    const uint64_t fifoBefore = GxWorker::RecordPosition();
    GxWorker::FifoWrite(0x61, 1);
    EXPECT_GT(GxWorker::RecordPosition(), fifoBefore);
    EXPECT_FALSE(GxWorker::CaughtUp());
    GxWorker::Sync();
    EXPECT_TRUE(GxWorker::CaughtUp());
}

TEST_F(GxWorkerTest, OneNotifyCoversEveryPublishUntilTheWorkerLooksAgain) {
    std::atomic<uint32_t> ran{0};
    ASSERT_TRUE(WaitUntil([] { return GxWorker::g_consumerWaiting.load(); }));
    {
        // The worker can't leave its wait while the lock is held, as if it had not run yet.
        std::lock_guard lock{GxWorker::g_headMutex};
        GxWorker::g_consumerWaiting = false;
        for (int i = 0; i < 3; ++i) {
            GxWorker::Submit([&] { ++ran; });
            GxWorker::Publish();
        }
        EXPECT_EQ(GxWorker::g_testWakes, 0u);
    }
    GxWorker::g_headCv.notify_one();
    EXPECT_TRUE(WaitUntil([&] { return ran.load() == 3; }));
}

TEST_F(GxWorkerTest, StaleNotifyLeavesTheSleepingWorkerWakeable) {
    std::atomic<bool> ran{false};
    ASSERT_TRUE(WaitUntil([] { return GxWorker::g_consumerWaiting.load(); }));
    {
        std::lock_guard lock{GxWorker::g_headMutex};
        GxWorker::g_consumerWaiting = false;
    }
    GxWorker::g_headCv.notify_one();
    ASSERT_TRUE(WaitUntil([] { return GxWorker::g_consumerWaiting.load(); }));
    GxWorker::Submit([&] { ran = true; });
    GxWorker::Publish();
    EXPECT_EQ(GxWorker::g_testWakes, 1u);
    EXPECT_TRUE(WaitUntil([&] { return ran.load(); }));
}

TEST_F(GxWorkerTest, SleepingWorkerNeverMissesAPublish) {
    for (uint32_t round = 0; round < 2000; ++round) {
        if (round % 2 == 0) {
            ASSERT_TRUE(WaitUntil([] { return GxWorker::g_consumerWaiting.load(); }));
        }
        for (uint32_t i = 0; i <= round % 4; ++i) {
            GxWorker::Submit([] {});
            GxWorker::Publish();
        }
        ASSERT_TRUE(WaitUntil([] { return GxWorker::CaughtUp(); })) << "round " << round;
    }
}

TEST_F(GxWorkerTest, ThrowingCommandsStillCompleteTheirRecordAndReleaseTheirPayload) {
    auto lifetime = std::make_shared<int>(0);
    std::weak_ptr<int> weak = lifetime;
    bool completed = false;
    GxWorker::Submit([owned = std::move(lifetime)] { throw std::runtime_error("injected failure"); });
    GxWorker::Submit([&] { completed = true; });
    GxWorker::Sync();
    EXPECT_TRUE(completed);
    EXPECT_TRUE(weak.expired());
}

#if GTEST_HAS_DEATH_TEST
TEST(GxWorkerDeathTest, AbandonWakesTheIdleConsumerAndSignalsExit) {
    ASSERT_EXIT({
        GxWorker::Start();
        if (!WaitUntil([] { return GxWorker::g_consumerWaiting.load(); })) {
            std::_Exit(2);
        }
        {
            std::lock_guard lock{GxWorker::g_headMutex};
        }
        GxWorker::Abandon();
        std::_Exit(!GxWorker::Active() && GxWorker::g_thread == nullptr && GxWorker::g_exited.load() ? 0 : 1);
    }, ::testing::ExitedWithCode(0), "");
}

TEST(GxWorkerDeathTest, AbandonClosesTheFifoRecord) {
    ASSERT_EXIT({
        GxWorker::Start();
        GxWorker::FifoWrite(0x61, 1);
        const bool open = GxWorker::FifoRecordOpen();
        GxWorker::Abandon();
        std::_Exit(open && !GxWorker::FifoRecordOpen() ? 0 : 1);
    }, ::testing::ExitedWithCode(0), "");
}

TEST(GxWorkerDeathTest, AbandonDoesNotExecuteTheFollowingRecord) {
    ASSERT_EXIT({
        Gate gate;
        std::atomic<bool> ran{false};
        GxWorker::Start();
        GxWorker::Submit([&] { gate.Block(); });
        GxWorker::Submit([&] { ran = true; });
        GxWorker::Publish();
        if (!gate.WaitEntered()) {
            std::_Exit(2);
        }
        std::thread release{[&] {
            WaitUntil([] { return GxWorker::g_abandon.load(); });
            gate.Open();
        }};
        GxWorker::Abandon();
        release.join();
        std::_Exit(!ran.load() && GxWorker::g_exited.load() ? 0 : 1);
    }, ::testing::ExitedWithCode(0), "");
}
#endif

TEST_F(GxWorkerTest, DISABLED_WakeBenchmark) {
    constexpr uint32_t recordsPerBatch = 20000;
    std::array<std::vector<int64_t>, 2> times;
    std::array<uint64_t, 2> notifications{};
    std::array<uint64_t, 2> waits{};
    for (uint32_t batch = 0; batch < 40; ++batch) {
        for (uint32_t order = 0; order < 2; ++order) {
            const uint32_t mode = (batch + order) % 2;
            GxWorker::g_testWakeEachRecord = mode != 0;
            GxWorker::g_testNotifications = 0;
            GxWorker::g_testWaits = 0;
            uint32_t completed = 0;
            Gate gate;
            const auto start = std::chrono::steady_clock::now();
            GxWorker::Submit([&] { gate.Block(); });
            for (uint32_t i = 1; i < recordsPerBatch; ++i) {
                GxWorker::Submit([&] { ++completed; });
            }
            GxWorker::Submit([&] {
                ++completed;
                GxWorker::g_testAcknowledgeRecord = true;
            });
            std::thread release{[&] {
                EXPECT_TRUE(WaitUntil([] { return GxWorker::g_testWaits.load() != 0; }));
                gate.Open();
            }};
            GxWorker::Sync();
            const auto end = std::chrono::steady_clock::now();
            release.join();
            times[mode].push_back(std::chrono::duration_cast<std::chrono::microseconds>(end - start).count());

            // The worker accounts for notifications after publishing the tail.
            ASSERT_TRUE(WaitUntil([] { return GxWorker::g_testAccountedTail.load() == GxWorker::g_write; }));
            notifications[mode] += GxWorker::g_testNotifications.load();
            waits[mode] += GxWorker::g_testWaits.load();
            EXPECT_EQ(completed, recordsPerBatch);
        }
    }
    for (uint32_t mode = 0; mode < 2; ++mode) {
        std::sort(times[mode].begin(), times[mode].end());
        std::printf("wake_each=%u records=800000 notifications=%llu waits=%llu median_us=%lld p95_us=%lld\n", mode,
                    static_cast<unsigned long long>(notifications[mode]), static_cast<unsigned long long>(waits[mode]),
                    static_cast<long long>((times[mode][19] + times[mode][20]) / 2),
                    static_cast<long long>(times[mode][37]));
    }
    GxWorker::g_testWakeEachRecord = false;
}
} // namespace

void GxWorkerReplayFifoWrite(uint32_t value, uint32_t sizeBytes) { g_fifoReplay.emplace_back(value, sizeBytes); }
void GxWorkerReplayFifoBurst(const uint8_t* data, uint32_t sizeBytes) {
    for (uint32_t i = 0; i < sizeBytes; ++i) {
        GxWorkerReplayFifoWrite(data[i], 1);
    }
}
