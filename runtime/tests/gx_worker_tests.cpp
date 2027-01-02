#include "aurora_events.h"
#include "gx_worker.h"
#include "runtime_config.h"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>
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
// called on the thread that is about to wait for the worker.
std::function<void()> g_testBeforeWait;
bool Enabled() noexcept {
    if (g_testBeforeWait) {
        g_testBeforeWait();
    }
    return g_testEnabled;
}
void AddWait(WaitSite site, std::chrono::steady_clock::duration) noexcept { g_testWaitSites.push_back(site); }
} // namespace PerfStats

namespace {
std::vector<std::pair<uint32_t, uint32_t>> g_fifoReplay;
std::function<void()> g_service;

void ServiceWait() { g_service(); }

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
        RuntimeConfigFile::Mutable().gxWorker = true;
        g_fifoReplay.clear();
        GxWorker::Start();
    }
    void TearDown() override {
        StopRecordingWaits();
        GxWorker::SetWaitCallback(nullptr);
        GxWorker::Stop();
        g_service = {};
    }

    // opens the gate only once the game thread is about to wait, so that wait always happens.
    static void RecordWaits(Gate& gate) {
        PerfStats::g_testWaitSites.clear();
        PerfStats::g_testBeforeWait = [&gate] { gate.Open(); };
        PerfStats::g_testEnabled = true;
    }
    static void StopRecordingWaits() {
        PerfStats::g_testEnabled = false;
        PerfStats::g_testBeforeWait = {};
    }
    static void ExpectOnlyWaitsAt(PerfStats::WaitSite expected) {
        EXPECT_FALSE(PerfStats::g_testWaitSites.empty());
        for (const PerfStats::WaitSite site : PerfStats::g_testWaitSites) {
            EXPECT_EQ(site, expected);
        }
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
    GxWorker::Sync();
    EXPECT_GE(callbacks, 1u);
    EXPECT_EQ(completed.load(), 2u);
    EXPECT_EQ(g_fifoReplay, (std::vector<std::pair<uint32_t, uint32_t>>{{0x61, 1}}));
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
    g_service = [&] { ++callbacks; };
    GxWorker::SetWaitCallback(ServiceWait);
    RecordWaits(gate);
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
    StopRecordingWaits();
    EXPECT_EQ(callbacks, 0u);
    ExpectOnlyWaitsAt(PerfStats::WaitSite::GxRingBackpressure);
    GxWorker::SetWaitCallback(nullptr);
    GxWorker::Sync();
    EXPECT_EQ(completed, 160u);
}

TEST_F(GxWorkerTest, RepeatedDrawBarriersKeepWorkerOrder) {
    uint32_t completed = 0;
    for (uint32_t i = 0; i < 512; ++i) {
        GxWorker::Submit([&, i] {
            EXPECT_TRUE(GxWorker::OnWorker());
            EXPECT_EQ(completed++, i);
        });
        GxWorker::Sync(PerfStats::WaitSite::GXDrawDone);
        EXPECT_EQ(completed, i + 1);
    }
}

TEST_F(GxWorkerTest, WaitsAreAttributedToTheirSite) {
    using PerfStats::WaitSite;
    Gate gate;
    GxWorker::Submit([&] { gate.Block(); });
    RecordWaits(gate);
    {
        GxWorker::InlineScope scope{WaitSite::GXDrawDone};
        // Nested scopes are already caught up and do not wait again.
        GxWorker::InlineScope nested{WaitSite::GXGetVtx};
    }
    StopRecordingWaits();
    ExpectOnlyWaitsAt(WaitSite::GXDrawDone);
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
    RuntimeConfigFile::Mutable().gxWorker = false;
    GxWorker::Start();
    EXPECT_FALSE(GxWorker::Active());
    bool ran = false;
    GxWorker::Run([&] { ran = true; });
    EXPECT_TRUE(ran);
    RuntimeConfigFile::Mutable().gxWorker = true;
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
    for (size_t used = detail::kFifoWriteBytes; used < detail::kFifoFlushBytes; used += detail::kFifoWriteBytes) {
        EXPECT_TRUE(FifoRecordOpen());
        FifoWrite(0x12345678, 4);
    }
    EXPECT_FALSE(FifoRecordOpen());
    open();
    Stop();
    EXPECT_FALSE(FifoRecordOpen());
}

TEST_F(GxWorkerTest, FifoKeepsOrderAcrossFlushesLargeBurstsAndTheRingWrap) {
    // stop just short of the ring's end, so the runs below wrap.
    constexpr uint64_t kRingBytes = 8 << 20;
    constexpr uint64_t kTailBytes = 80 << 10;
    while (GxWorker::RecordPosition() % kRingBytes < kRingBytes - kTailBytes) {
        GxWorker::Submit([bytes = std::array<uint8_t, 65536>{}] { EXPECT_EQ(bytes.front(), 0); });
    }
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

TEST_F(GxWorkerTest, WorkerNeverMissesAKick) {
    for (uint32_t round = 0; round < 2000; ++round) {
        for (uint32_t i = 0; i <= round % 4; ++i) {
            GxWorker::Submit([] {});
            GxWorker::Kick();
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
TEST(GxWorkerDeathTest, AbandonStopsTheWorkerAndClosesTheFifoRecord) {
    ASSERT_EXIT({
        RuntimeConfigFile::Mutable().gxWorker = true;
        GxWorker::Start();
        GxWorker::FifoWrite(0x61, 1);
        const bool open = GxWorker::FifoRecordOpen();
        GxWorker::Abandon();
        std::_Exit(open && !GxWorker::FifoRecordOpen() && !GxWorker::Active() &&
                   GxWorker::detail::g_flags.exited.load() ? 0 : 1);
    }, ::testing::ExitedWithCode(0), "");
}

TEST(GxWorkerDeathTest, AbandonDoesNotExecuteTheFollowingRecord) {
    ASSERT_EXIT({
        std::atomic<bool> entered{false};
        std::atomic<bool> ran{false};
        RuntimeConfigFile::Mutable().gxWorker = true;
        GxWorker::Start();
        GxWorker::Submit([&] {
            entered = true;
            WaitUntil([] { return GxWorker::detail::g_flags.abandon.load(); });
        });
        GxWorker::Submit([&] { ran = true; });
        GxWorker::Kick();
        if (!WaitUntil([&] { return entered.load(); })) {
            std::_Exit(2);
        }
        GxWorker::Abandon();
        std::_Exit(!ran.load() && GxWorker::detail::g_flags.exited.load() ? 0 : 1);
    }, ::testing::ExitedWithCode(0), "");
}
#endif
} // namespace

void GxWorkerReplayFifoWrite(uint32_t value, uint32_t sizeBytes) { g_fifoReplay.emplace_back(value, sizeBytes); }
void GxWorkerReplayFifoBurst(const uint8_t* data, uint32_t sizeBytes) {
    for (uint32_t i = 0; i < sizeBytes; ++i) {
        GxWorkerReplayFifoWrite(data[i], 1);
    }
}
