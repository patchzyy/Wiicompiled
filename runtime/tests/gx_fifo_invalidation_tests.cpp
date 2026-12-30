#include "gx_test_common.hpp"
#include "../src/hle/gx/gx_internal.h"
#include "../src/hle/gx/gx_vtx_shadow.h"
#include "isa/big_endian.h"
#include "memory_slow_test_support.h"

#include <algorithm>
#include <functional>

#undef REGISTER_NATIVE_FUNCTION
#define REGISTER_NATIVE_FUNCTION(symbol, fn)
#include "../src/hle/gx/gx_dl.cpp"

namespace aurora::gfx {
extern uint32_t g_testDrawCount;
}

namespace aurora::gfx::testing {
extern std::vector<uint8_t> storageData;
}

namespace {
constexpr uint32_t kGuestBase = 0x80001000;
std::array<uint8_t, 4096> g_guestBytes{};
std::vector<std::vector<uint8_t>> g_deferredBursts;
std::vector<std::pair<uint32_t, uint32_t>> g_deferredWrites;

struct StartedCopy {
    uint32_t trigger;
    uint32_t destination;
    std::vector<uint8_t> encoded; // what aurora had been given by then
    size_t deferredBursts;
};
std::vector<StartedCopy> g_startedCopies;
}

void GxCopyFromRegisters(const GxCopyRegs& regs) {
    const auto* data = aurora::gx::fifo::get_buffer_data();
    g_startedCopies.push_back({regs[GxCopyRegs::kTrigger], regs[GxCopyRegs::kDestination],
                               {data, data + aurora::gx::fifo::get_buffer_size()}, g_deferredBursts.size()});
}

// Host seams; the runtime parser and Aurora encoder/decoder are linked unchanged.
GxDisplayListState g_dlRecordState;
std::atomic_bool g_auroraFrameActive{false};
std::atomic_bool g_auroraFrameHadWork{false};
bool g_alphaCompareValid = false;

namespace GxWorker {
namespace detail {
constinit thread_local bool t_onWorker = false;
constinit thread_local int t_inlineDepth = 0;
void* Reserve(size_t, void (*)(void*)) { throw std::logic_error("unexpected deferred command"); }
void Commit() {}
void FifoWriteSlow(uint32_t value, uint32_t size) { g_deferredWrites.emplace_back(value, size); }
}
void FifoBurst(const uint8_t* bytes, uint32_t size) { g_deferredBursts.emplace_back(bytes, bytes + size); }
void Sync(PerfStats::WaitSite) {}
}

bool Memory::Contains(uint32_t address, size_t length) {
    return address >= kGuestBase && address - kGuestBase <= g_guestBytes.size() &&
           length <= g_guestBytes.size() - (address - kGuestBase);
}
uint8_t MemoryInline::Read8Slow(uint32_t address) { return g_guestBytes.at(address - kGuestBase); }
uint16_t MemoryInline::Read16Slow(uint32_t address) { return BigEndian::Read16(&g_guestBytes.at(address - kGuestBase)); }
uint32_t MemoryInline::Read32Slow(uint32_t address) { return BigEndian::Read32(&g_guestBytes.at(address - kGuestBase)); }
float MemoryInline::ReadFloat32Slow(uint32_t address) { return std::bit_cast<float>(Read32Slow(address)); }
void MemoryInline::Write8Slow(uint32_t address, uint8_t value) { g_guestBytes.at(address - kGuestBase) = value; }
void MemoryInline::Write16Slow(uint32_t address, uint16_t value) {
    BigEndian::Write16(&g_guestBytes.at(address - kGuestBase), value);
}
void MemoryInline::Write32Slow(uint32_t address, uint32_t value) {
    BigEndian::Write32(&g_guestBytes.at(address - kGuestBase), value);
}
void* GuestToHostPtr(uint32_t address, size_t length) {
    return Memory::Contains(address, length) ? &g_guestBytes.at(address - kGuestBase) : nullptr;
}
void EnsureAuroraFrameActive() {}
int g_frameBeginAttempts = 0;
void EnsureAuroraFrameForFifoSlow() { ++g_frameBeginAttempts; }
void WriteDisplayListData(uint32_t value, uint32_t size) {
    size = size == 0 ? 4 : size;
    for (uint32_t i = 0; i < size; ++i) {
        Memory::Write8(g_dlRecordState.writePtr++, static_cast<uint8_t>(value >> (8 * (size - i - 1))));
        ++g_dlRecordState.count;
    }
}

extern void GxWorkerReplayFifoBurst(const uint8_t* bytes, uint32_t size);

namespace {
class RuntimeFifoInvalidationTest : public GXFifoTest {
protected:
    void SetUp() override {
        GXFifoTest::SetUp();
        g_hleGxState = {};
        g_dlRecordState = {};
        g_deferredBursts.clear();
        g_deferredWrites.clear();
        g_startedCopies.clear();
        g_copyRegs = {};
        GxVtxShadow::g_tracker.Invalidate();
        GxWorker::detail::g_fifoRecord = {};
        GxWorker::detail::g_active = false;
        GxWorker::detail::t_onWorker = false;
        g_alphaCompareValid = false;
        DlScanCache().Clear();
        InvalidateAppliedAuroraState();
    }

    void TearDown() override {
        GxWorker::detail::g_fifoRecord = {};
        GxWorker::detail::g_active = false;
        GxWorker::detail::t_onWorker = false;
        GXFifoTest::TearDown();
    }

    static void follow_fifo() {
        GxVtxShadow::g_tracker.Resync(g_hleGxState.vtxDesc, g_hleGxState.vtxAttrFmt, true);
    }

    void seed_cache() {
        for (auto& array : gxState().arrays) {
            array.cachedRange = {32, 64};
        }
        gxState().dirty = 0;
    }

    void expect_invalidated() {
        for (const auto& array : gxState().arrays) {
            EXPECT_EQ(array.cachedRange.size, 0u);
        }
        EXPECT_NE(gxState().dirty & aurora::gx::DirtyImmediates, 0u);
    }
};

TEST_F(RuntimeFifoInvalidationTest, ScalarCommandClearsEveryCachedArray) {
    seed_cache();
    HleFifoWrite(0x48, 1);
    const auto bytes = capture_fifo();
    ASSERT_EQ(bytes, (std::vector<uint8_t>{0x48}));
    EXPECT_EQ(gxState().arrays[GX_VA_POS].cachedRange.size, 64u);
    decode_fifo(bytes);
    expect_invalidated();
}

TEST_F(RuntimeFifoInvalidationTest, BurstFastPrefixAndFallbackKeepCommandOrder) {
    const std::vector<uint8_t> stream{0x61, 0x41, 0, 0, 1, 0x48, 0x61, 0x42, 0, 0, 2, 0x48};
    GX_HLE_FIFO_WriteBurst(stream.data(), stream.size());
    EXPECT_EQ(capture_fifo(), stream);
    EXPECT_EQ(g_hleGxState.fifoByteCount, 0u);
}

TEST_F(RuntimeFifoInvalidationTest, PartialPacketPayloadDoesNotBecomeAnInvalidation) {
    const std::array<uint8_t, 4> prefix{0x08, 0x50, 0, 0};
    const std::array<uint8_t, 3> tail{0x48, 0, 0x48};
    GX_HLE_FIFO_WriteBurst(prefix.data(), prefix.size());
    EXPECT_TRUE(capture_fifo().empty());
    GX_HLE_FIFO_WriteBurst(tail.data(), tail.size());
    EXPECT_EQ(capture_fifo(), (std::vector<uint8_t>{0x48}));
    EXPECT_EQ(g_hleGxState.fifoByteCount, 0u);
}

TEST_F(RuntimeFifoInvalidationTest, DeferredBurstOwnsBytesUntilWorkerReplay) {
    GxWorker::detail::g_active = true;
    std::array<uint8_t, 1> stream{0x48};
    GX_HLE_FIFO_WriteBurst(stream.data(), stream.size());
    stream[0] = 0;
    EXPECT_TRUE(capture_fifo().empty());
    ASSERT_EQ(g_deferredBursts.size(), 1u);
    GxWorker::detail::t_onWorker = true;
    const auto& copy = g_deferredBursts.front();
    GxWorkerReplayFifoBurst(copy.data(), copy.size());
    EXPECT_EQ(capture_fifo(), (std::vector<uint8_t>{0x48}));
    EXPECT_EQ(g_deferredBursts.size(), 1u);
}

TEST_F(RuntimeFifoInvalidationTest, DeferredWritesTryToBeginTheFrameOnlyWhileItIsInactive) {
    GxWorker::detail::g_active = true;
    g_frameBeginAttempts = 0;
    g_auroraFrameActive = true;
    const std::array<uint8_t, 1> first{0x48};
    GX_HLE_FIFO_WriteBurst(first.data(), first.size());
    EXPECT_EQ(g_frameBeginAttempts, 0);

    g_auroraFrameActive = false;
    const std::array<uint8_t, 1> second{0x00};
    GX_HLE_FIFO_WriteBurst(second.data(), second.size());
    EXPECT_EQ(g_frameBeginAttempts, 1);
    // Either way the bytes are recorded once each, in call order.
    ASSERT_EQ(g_deferredBursts.size(), 2u);
    EXPECT_EQ(g_deferredBursts[0], (std::vector<uint8_t>{0x48}));
    EXPECT_EQ(g_deferredBursts[1], (std::vector<uint8_t>{0x00}));
}

TEST_F(RuntimeFifoInvalidationTest, WritesBehindAnOpenRecordAreTrackedAndAppended) {
    auto& tracker = GxVtxShadow::g_tracker;
    tracker.Resync(g_hleGxState.vtxDesc, g_hleGxState.vtxAttrFmt, true);
    std::array<uint8_t, 64> record{};
    GxWorker::detail::g_fifoRecord = {5, record.data()};
    GxWorker::detail::g_active = true;
    g_auroraFrameActive = true;
    g_frameBeginAttempts = 0;
    GX_HLE_FIFO_Write8(0x08);
    GX_HLE_FIFO_Write8(0x50);
    EXPECT_EQ(g_frameBeginAttempts, 0);
    g_auroraFrameActive = false;
    GX_HLE_FIFO_Write16(0);
    EXPECT_EQ(g_frameBeginAttempts, 1);
    g_auroraFrameActive = true;
    EXPECT_EQ(tracker.VtxDesc()[GX_VA_POS], GX_NONE);
    GX_HLE_FIFO_Write16(GX_INDEX8 << 9);
    EXPECT_TRUE(tracker.Valid());
    EXPECT_EQ(tracker.VtxDesc()[GX_VA_POS], GX_INDEX8);

    std::vector<std::pair<uint32_t, uint32_t>> writes;
    for (size_t at = 5; at < GxWorker::detail::g_fifoRecord.used; at += GxWorker::detail::kFifoWriteBytes) {
        uint32_t value = 0;
        std::memcpy(&value, record.data() + at + 1, sizeof(value));
        writes.emplace_back(value, record[at]);
    }
    EXPECT_EQ(writes, (std::vector<std::pair<uint32_t, uint32_t>>{{0x08, 1}, {0x50, 1}, {0, 2}, {GX_INDEX8 << 9, 2}}));
    EXPECT_TRUE(g_deferredWrites.empty());
    EXPECT_TRUE(capture_fifo().empty());
    tracker.Invalidate();
    g_auroraFrameActive = false;
}

TEST_F(RuntimeFifoInvalidationTest, WholeCommandKeepsEachWriteAndTracksListLoads) {
    auto& tracker = GxVtxShadow::g_tracker;
    tracker.Resync(g_hleGxState.vtxDesc, g_hleGxState.vtxAttrFmt, true);
    GxWorker::detail::g_active = true;
    g_auroraFrameActive = true;
    const uint8_t list[]{0x08, 0x50, 0x00, 0x00, 0x7E, 0x00};
    std::memcpy(GuestToHostPtr(kGuestBase, sizeof(list)), list, sizeof(list));
    GX_HLE_FIFO_WriteCommand(0x40, kGuestBase, sizeof(list));
    EXPECT_EQ(g_deferredWrites, (std::vector<std::pair<uint32_t, uint32_t>>{
        {0x40, 1}, {kGuestBase, 4}, {sizeof(list), 4}}));
    EXPECT_TRUE(g_deferredBursts.empty());
    EXPECT_TRUE(tracker.Valid());
    EXPECT_EQ(tracker.VtxDesc()[GX_VA_POS], GX_INDEX16);
    tracker.Invalidate();
    g_auroraFrameActive = false;
}

TEST_F(RuntimeFifoInvalidationTest, EfbCopyInABurstRunsBetweenItsNeighbours) {
    follow_fifo();
    const std::vector<uint8_t> before{0x61, 0x41, 0, 0, 1, 0x61, 0x4b, 0, 0, 0x80};
    const std::vector<uint8_t> after{0x61, 0x42, 0, 0, 2, 0x48};
    std::vector<uint8_t> stream = before;
    stream.insert(stream.end(), {0x61, 0x52, 0, 0x48, 0x60});
    stream.insert(stream.end(), after.begin(), after.end());
    GX_HLE_FIFO_WriteBurst(stream.data(), stream.size());
    ASSERT_EQ(g_startedCopies.size(), 1u);
    EXPECT_EQ(g_startedCopies[0].trigger, 0x4860u);
    EXPECT_EQ(g_startedCopies[0].destination, 0x80u);
    EXPECT_EQ(g_startedCopies[0].encoded, before);
    auto encoded = before;
    encoded.insert(encoded.end(), after.begin(), after.end());
    EXPECT_EQ(capture_fifo(), encoded);
    EXPECT_EQ(g_hleGxState.fifoByteCount, 0u);
    EXPECT_TRUE(GxVtxShadow::g_tracker.Valid());
}

TEST_F(RuntimeFifoInvalidationTest, DeferredEfbCopySplitsItsBurst) {
    follow_fifo();
    GxWorker::detail::g_active = true;
    g_auroraFrameActive = true;
    const uint8_t stream[]{0x61, 0x41, 0, 0, 1, 0x61, 0x52, 0, 0x40, 0, 0x48, 0x61, 0x52, 0, 0, 0x60, 0};
    GX_HLE_FIFO_WriteBurst(stream, sizeof(stream));
    ASSERT_EQ(g_startedCopies.size(), 2u);
    EXPECT_EQ(g_startedCopies[0].trigger, 0x4000u);
    EXPECT_EQ(g_startedCopies[0].deferredBursts, 1u);
    EXPECT_EQ(g_startedCopies[1].trigger, 0x60u);
    EXPECT_EQ(g_startedCopies[1].deferredBursts, 2u);
    EXPECT_EQ(g_deferredBursts, (std::vector<std::vector<uint8_t>>{
        {stream, stream + 10}, {stream + 10, stream + 16}, {stream + 16, stream + 17}}));
    g_auroraFrameActive = false;
}

TEST_F(RuntimeFifoInvalidationTest, EfbCopySplitOverWritesRunsOnce) {
    follow_fifo();
    GX_HLE_FIFO_Write8(0x61);
    GX_HLE_FIFO_Write32(0x52004000);
    ASSERT_EQ(g_startedCopies.size(), 1u);
    EXPECT_EQ(g_startedCopies[0].trigger, 0x4000u);
    // the last write also starts the next command
    GX_HLE_FIFO_Write16(0x6152);
    GX_HLE_FIFO_Write16(0x0000);
    EXPECT_EQ(g_startedCopies.size(), 1u);
    GX_HLE_FIFO_Write16(0x6048);
    ASSERT_EQ(g_startedCopies.size(), 2u);
    EXPECT_EQ(g_startedCopies[1].trigger, 0x60u);
    EXPECT_TRUE(g_startedCopies[1].encoded.empty());
    EXPECT_EQ(capture_fifo(), (std::vector<uint8_t>{0x48}));
}

TEST_F(RuntimeFifoInvalidationTest, EfbCopyRegistersAreFoundWithoutAValidShadow) {
    ASSERT_FALSE(GxVtxShadow::g_tracker.Valid());
    GX_HLE_FIFO_Write8(0x61);
    GX_HLE_FIFO_Write32(0x4b000080);
    EXPECT_TRUE(GxVtxShadow::g_tracker.Valid());
    EXPECT_TRUE(g_startedCopies.empty());
    GX_HLE_FIFO_Write8(0x61);
    GX_HLE_FIFO_Write32(0x52004000);
    ASSERT_EQ(g_startedCopies.size(), 1u);
    EXPECT_EQ(g_startedCopies[0].destination, 0x80u);

    GxVtxShadow::g_tracker.Invalidate();
    const uint8_t stream[]{0x61, 0x41, 0, 0, 1, 0x61, 0x52, 0, 0x40, 0, 0x48};
    GX_HLE_FIFO_WriteBurst(stream, sizeof(stream));
    EXPECT_EQ(g_startedCopies.size(), 2u);
    EXPECT_EQ(capture_fifo(), (std::vector<uint8_t>{0x61, 0x4b, 0, 0, 0x80, 0x61, 0x41, 0, 0, 1, 0x48}));
}

TEST_F(RuntimeFifoInvalidationTest, MaskedCopyRegisterKeepsItsOtherBits) {
    follow_fifo();
    const uint8_t stream[]{0x61, 0x4b, 0x12, 0x34, 0x56, 0x61, 0xfe, 0, 0, 0xff, 0x61, 0x4b, 0, 0, 0x80,
                           0x61, 0x52, 0, 0x40, 0};
    GX_HLE_FIFO_WriteBurst(stream, sizeof(stream));
    ASSERT_EQ(g_startedCopies.size(), 1u);
    EXPECT_EQ(g_startedCopies[0].destination, 0x123480u);
}

TEST_F(RuntimeFifoInvalidationTest, ACopyRegisterMaskCrossesTheEndOfAList) {
    const uint8_t setsMask[]{0x61, 0xfe, 0, 0, 0xff};
    const uint8_t usesMask[]{0x61, 0x41, 0, 0, 1};
    const uint8_t destination[]{0x61, 0x4b, 0x12, 0x34, 0x56};
    const uint8_t copy[]{0x61, 0x4b, 0, 0, 0x80, 0x61, 0x52, 0, 0x40, 0};
    std::memcpy(g_guestBytes.data(), setsMask, sizeof(setsMask));
    std::memcpy(g_guestBytes.data() + 32, usesMask, sizeof(usesMask));
    g_auroraFrameActive = true;
    follow_fifo();
    for (int pass = 0; pass < 3; ++pass) {
        g_startedCopies.clear();
        GX_HLE_FIFO_WriteBurst(destination, sizeof(destination));
        GX__CallDisplayList(kGuestBase, sizeof(setsMask));
        GX_HLE_FIFO_WriteBurst(copy, sizeof(copy));
        GX_HLE_FIFO_WriteBurst(setsMask, sizeof(setsMask));
        GX__CallDisplayList(kGuestBase + 32, sizeof(usesMask));
        GX_HLE_FIFO_WriteBurst(copy, sizeof(copy));
        ASSERT_EQ(g_startedCopies.size(), 2u);
        EXPECT_EQ(g_startedCopies[0].destination, 0x123480u);
        EXPECT_EQ(g_startedCopies[1].destination, 0x80u);
    }
    g_auroraFrameActive = false;
}

TEST_F(RuntimeFifoInvalidationTest, ListWithEfbCopiesRunsInParts) {
    const uint8_t list[]{
        0x61, 0x41, 0, 0, 1, 0x61, 0x4b, 0, 0, 0x80, 0x61, 0x52, 0, 0x40, 0,
        0x61, 0x4b, 0, 0, 0x90, 0x61, 0x52, 0, 0, 0x60,
        0x61, 0x42, 0, 0, 2, 0,
    };
    constexpr std::array<uint8_t, 2> trigger{0x61, 0x52};
    std::memcpy(g_guestBytes.data(), list, sizeof(list));
    g_auroraFrameActive = true;
    const std::function<void()> calls[]{
        [&] { GX__CallDisplayList(kGuestBase, sizeof(list)); },
        [&] { GX_HLE_FIFO_WriteCommand(0x40, kGuestBase, sizeof(list)); },
        [&] {
            const uint8_t call[]{0x40, 0x80, 0, 0x10, 0, 0, 0, 0, sizeof(list)};
            GX_HLE_FIFO_WriteBurst(call, sizeof(call));
        },
    };
    for (const auto& call : calls) {
        for (int pass = 0; pass < 2; ++pass) {
            g_startedCopies.clear();
            GxNotifyDisplayListMemoryWrite(kGuestBase, sizeof(list));
            follow_fifo();
            call();
            ASSERT_EQ(g_startedCopies.size(), 2u);
            EXPECT_EQ(g_startedCopies[0].destination, 0x80u);
            EXPECT_EQ(g_startedCopies[1].destination, 0x90u);
            const auto& first = g_startedCopies[0].encoded;
            ASSERT_GE(first.size(), 10u);
            EXPECT_TRUE(std::equal(first.end() - 10, first.end(), list));
            const auto bytes = capture_fifo();
            ASSERT_GE(bytes.size(), 6u);
            EXPECT_TRUE(std::equal(bytes.end() - 6, bytes.end(), std::end(list) - 6));
            EXPECT_EQ(std::search(bytes.begin(), bytes.end(), trigger.begin(), trigger.end()), bytes.end());
            EXPECT_EQ(g_hleGxState.fifoByteCount, 0u);
            EXPECT_TRUE(GxVtxShadow::g_tracker.Valid());
        }
    }
    g_auroraFrameActive = false;
}

TEST_F(RuntimeFifoInvalidationTest, RecordedEfbCopyWaitsForItsList) {
    follow_fifo();
    const uint8_t stream[]{0x61, 0x52, 0, 0x40, 0};
    g_dlRecordState = {kGuestBase, 32, kGuestBase, 0, true};
    GX_HLE_FIFO_WriteBurst(stream, sizeof(stream));
    GX_HLE_FIFO_Write8(0x61);
    GX_HLE_FIFO_Write32(0x52004000);
    EXPECT_EQ(g_dlRecordState.count, 10u);
    EXPECT_TRUE(std::equal(std::begin(stream), std::end(stream), g_guestBytes.begin()));
    EXPECT_TRUE(g_startedCopies.empty());
    EXPECT_EQ(g_copyRegs.seen, 0u);
}

TEST_F(RuntimeFifoInvalidationTest, CommandDuringRecordingIsStoredWithOriginalWidths) {
    g_dlRecordState = {kGuestBase, 32, kGuestBase, 0, true};
    GX_HLE_FIFO_WriteCommand(0x40, 0x81234567u, 0x100u);
    EXPECT_EQ(g_dlRecordState.count, 9u);
    EXPECT_EQ(g_guestBytes[0], 0x40);
    EXPECT_EQ(BigEndian::Read32(g_guestBytes.data() + 1), 0x81234567u);
    EXPECT_EQ(BigEndian::Read32(g_guestBytes.data() + 5), 0x100u);
    EXPECT_TRUE(g_deferredWrites.empty());
}

TEST_F(RuntimeFifoInvalidationTest, RecordingDefersInvalidationUntilPlayback) {
    g_dlRecordState = {kGuestBase, 32, kGuestBase, 0, true};
    HleFifoWrite(0x48, 1);
    EXPECT_TRUE(capture_fifo().empty());
    EXPECT_EQ(g_guestBytes[0], 0x48);
    EXPECT_EQ(g_dlRecordState.count, 1u);
    g_dlRecordState.active = false;
    GX_HLE_FIFO_WriteBurst(g_guestBytes.data(), 1);
    seed_cache();
    decode_fifo(capture_fifo());
    expect_invalidated();
}

TEST_F(RuntimeFifoInvalidationTest, CallPacketForwardsChildInvalidation) {
    g_guestBytes[0] = 0x48;
    const std::array<uint8_t, 9> call{0x40, 0x80, 0, 0x10, 0, 0, 0, 0, 1};
    GX_HLE_FIFO_WriteBurst(call.data(), call.size());
    seed_cache();
    decode_fifo(capture_fifo());
    expect_invalidated();
}

TEST_F(RuntimeFifoInvalidationTest, ZeroStrideIndexedXfUsesOneWordFromEachArray) {
    for (uint32_t slot = 0; slot < 4; ++slot) {
        const uint32_t offset = 0xff0 + 4 * slot;
        BigEndian::WriteFloat32(g_guestBytes.data() + offset, 11.0f + slot);
        HleFifoWrite(0x08ac + slot, 2);
        HleFifoWrite(kGuestBase + offset, 4);
        HleFifoWrite(0x08bc + slot, 2);
        HleFifoWrite(0x100, 4);
        HleFifoWrite(0x20 + 8 * slot, 1);
        HleFifoWrite(0xffff0000u | slot, 4);
    }
    // a second word would extend past the last array's mapping.
    HleFifoWrite(0x38, 1);
    HleFifoWrite(0xffff1000u, 4);
    HleFifoWrite(0x48, 1);
    seed_cache();
    decode_fifo(capture_fifo());
    for (uint32_t slot = 0; slot < 4; ++slot) {
        EXPECT_FLOAT_EQ(gxState().pnMtx[0].pos.m0[slot], 11.0f + slot);
    }
    expect_invalidated();
}

TEST_F(RuntimeFifoInvalidationTest, ZeroStridePositionReusesTheBaseForEveryIndex) {
    g_guestBytes[0] = 17;
    g_guestBytes[1] = 42;
    const uint8_t stream[]{
        0x08, 0xa0, 0, 0, 0x10, 0,
        0x08, 0xb0, 0, 0, 0, 0,
        0x08, 0x50, 0, 0, 0x06, 0, // index16 position
        0x08, 0x70, 0, 0, 0, 0,    // xy, u8
        GX_TRIANGLES, 0, 3, 0, 1, 0x12, 0x34, 0xfe, 0xdc, 0x48,
    };
    GX_HLE_FIFO_WriteBurst(stream, sizeof(stream));
    const auto bytes = capture_fifo();
    const std::array<uint8_t, 10> tail{GX_TRIANGLES, 0, 3, 17, 42, 17, 42, 17, 42, 0x48};
    ASSERT_GE(bytes.size(), tail.size());
    EXPECT_TRUE(std::equal(tail.rbegin(), tail.rend(), bytes.rbegin()));
    EXPECT_FALSE(g_hleGxState.inBegin);
    EXPECT_EQ(g_hleGxState.fifoByteCount, 0u);
}

TEST_F(RuntimeFifoInvalidationTest, ZeroStrideColorSurvivesMixedAttributeDraw) {
    BigEndian::Write32(g_guestBytes.data(), 0x12345678);
    const uint8_t stream[]{
        0x08, 0xa2, 0, 0, 0x10, 0,
        0x08, 0xb2, 0, 0, 0, 0,
        0x08, 0x50, 0, 0, 0x42, 0, // direct position, index8 color
        0x08, 0x70, 0, 1, 0x60, 0, // xy, u8, rgba8
        GX_POINTS, 0, 1, 7, 8, 0xff, 0x48,
    };
    GX_HLE_FIFO_WriteBurst(stream, sizeof(stream));
    const auto bytes = capture_fifo();
    const std::array<uint8_t, 10> tail{GX_POINTS, 0, 1, 7, 8, 0x12, 0x34, 0x56, 0x78, 0x48};
    ASSERT_GE(bytes.size(), tail.size());
    EXPECT_TRUE(std::equal(tail.rbegin(), tail.rend(), bytes.rbegin()));
}

TEST_F(RuntimeFifoInvalidationTest, AliasedMatrixRegistersReachAurora) {
    const uint8_t stream[]{0x08, 0x3f, 0, 0, 0, 6, 0x08, 0x49, 0, 0, 0, 0x1e};
    GX_HLE_FIFO_WriteBurst(stream, sizeof(stream));
    decode_fifo(capture_fifo());
    EXPECT_EQ(gxState().currentPnMtx, 2u);
    EXPECT_EQ(gxState().cpRegCache[0x40], 0x1eu);
}

TEST_F(RuntimeFifoInvalidationTest, FlattenedNormalDrawKeepsFollowingBpWriteOnCachedReplay) {
    const uint8_t list[]{
        0x08, 0xa1, 0, 0, 0x11, 0, // normal array at 0x80001100
        0x08, 0xb1, 0, 0, 0, 3,
        0x08, 0x50, 0, 0, 0x1a, 0,
        0x08, 0x60, 0, 0, 0, 0,
        0x08, 0x70, 0x80, 0, 4, 1, // normalindex3 without nbt
        GX_TRIANGLES, 0, 3,
        0, 0, 0, 0, 0, 1, 0, 0, 0, 1, 0, 1, 0, 0, 2,
        0x61, 0x41, 0x12, 0x34, 0x56,
    };
    std::memcpy(g_guestBytes.data(), list, sizeof(list));
    std::fill_n(g_guestBytes.begin() + 0x100, 9, 1);
    GxNotifyDisplayListMemoryWrite(kGuestBase, sizeof(list));
    const auto key = GxDisplayListScanCache::MakeIdentityKey(kGuestBase, sizeof(list), HashScanLayoutState());
    for (int pass = 0; pass < 2; ++pass) {
        g_hleGxState = {};
        decode_fifo({0x61, 0x41, 0, 0, 0});
        const auto before = aurora::gfx::g_testDrawCount;
        GX__CallDisplayList(kGuestBase, sizeof(list));
        decode_fifo(capture_fifo());
        EXPECT_EQ(aurora::gfx::g_testDrawCount, before + 1);
        EXPECT_EQ(gxState().vtxFmts[0].attrs[GX_VA_NRM].cnt, GX_NRM_XYZ);
        EXPECT_EQ(gxState().bpRegCache[0x41], 0x41123456u);
        const auto* record = DlScanCache().Find(key);
        ASSERT_NE(record, nullptr);
        EXPECT_FALSE(record->streamIsSource);
        EXPECT_EQ(record->stream.size(), sizeof(list) - 12);
        // without a cache flush the next call must still use the captured bp command
        g_guestBytes[sizeof(list) - 1] = 0;
    }
}

TEST_F(RuntimeFifoInvalidationTest, DisplayListMetricsLeavesFollowingInvalidationIntact) {
    const uint8_t list[]{0x44, 0x48, 0, 0, 0, 0, 0, 0, 0};
    std::memcpy(g_guestBytes.data(), list, sizeof(list));
    GxNotifyDisplayListMemoryWrite(kGuestBase, sizeof(list));
    GX__CallDisplayList(kGuestBase, sizeof(list));
    EXPECT_EQ(capture_fifo(), (std::vector<uint8_t>{0x48}));
}

TEST_F(RuntimeFifoInvalidationTest, NestedMetricsKeepsChildAndParentCommandsInOrder) {
    const uint8_t child[]{
        0x44,
        0x08, 0x50, 0, 0, 4, 0,
        0x08, 0x60, 0, 0, 0, 2,
    };
    const uint8_t parent[]{
        0x40, 0x80, 0, 0x11, 0, 0, 0, 0, sizeof(child),
        0x08, 0x60, 0, 0, 0, 1,
    };
    std::memcpy(g_guestBytes.data(), parent, sizeof(parent));
    std::memcpy(g_guestBytes.data() + 0x100, child, sizeof(child));
    GxNotifyDisplayListMemoryWrite(kGuestBase, sizeof(parent));
    GxNotifyDisplayListMemoryWrite(kGuestBase + 0x100, sizeof(child));
    GX__CallDisplayList(kGuestBase, sizeof(parent));
    EXPECT_EQ(g_hleGxState.vtxDesc[GX_VA_POS], GX_INDEX8);
    EXPECT_EQ(g_hleGxState.vtxDesc[GX_VA_TEX0], GX_DIRECT);
}

TEST_F(RuntimeFifoInvalidationTest, CachedDisplayListNormalizesCpAliasesAndFloatFormats) {
    const uint8_t list[]{0x08, 0x5f, 0, 0, 2, 0, 0x08, 0x78, 0, 0, 0, 0x0e};
    std::memcpy(g_guestBytes.data(), list, sizeof(list));
    GxNotifyDisplayListMemoryWrite(kGuestBase, sizeof(list));
    const auto key = GxDisplayListScanCache::MakeIdentityKey(kGuestBase, sizeof(list), HashScanLayoutState());
    for (int pass = 0; pass < 2; ++pass) {
        g_hleGxState = {};
        GX__CallDisplayList(kGuestBase, sizeof(list));
        decode_fifo(capture_fifo());
        EXPECT_EQ(g_hleGxState.vtxDesc[GX_VA_POS], GX_DIRECT);
        EXPECT_EQ(g_hleGxState.vtxAttrFmt[0][GX_VA_POS].cnt, GX_POS_XY);
        EXPECT_EQ(g_hleGxState.vtxAttrFmt[0][GX_VA_POS].type, GX_F32);
        EXPECT_EQ(gxState().vtxFmts[0].attrs[GX_VA_POS].type, GX_F32);
        const auto* record = DlScanCache().Find(key);
        ASSERT_NE(record, nullptr);
        EXPECT_FALSE(record->streamIsSource);
        ASSERT_EQ(record->cpWrites.size(), 2u);
        EXPECT_EQ(record->cpWrites[0].reg, 0x50);
        EXPECT_EQ(record->cpWrites[1].reg, 0x70);
        EXPECT_EQ(record->stream, (std::vector<uint8_t>{0x08, 0x50, 0, 0, 2, 0, 0x08, 0x70, 0, 0, 0, 8}));
        EXPECT_EQ(std::memcmp(g_guestBytes.data(), list, sizeof(list)), 0);
    }
}

TEST_F(RuntimeFifoInvalidationTest, RegisterOnlyDisplayListChecksLiveBytesLikeVertexShadow) {
    const uint8_t list[]{0x08, 0x50, 0, 0, 2, 0};
    std::memcpy(g_guestBytes.data(), list, sizeof(list));
    GxNotifyDisplayListMemoryWrite(kGuestBase, sizeof(list));
    const auto call = [&] {
        g_hleGxState = {};
        GX__CallDisplayList(kGuestBase, sizeof(list));
        decode_fifo(capture_fifo());
        return g_hleGxState.vtxDesc[GX_VA_POS];
    };
    EXPECT_EQ(call(), GX_DIRECT);
    EXPECT_EQ(call(), GX_DIRECT);
    g_guestBytes[4] = 4;
    EXPECT_EQ(call(), GX_INDEX8);
    EXPECT_EQ(gxState().vtxDesc[GX_VA_POS], GX_INDEX8);
}

TEST_F(RuntimeFifoInvalidationTest, RememberedRegisterListFollowsItsLiveBytes) {
    const auto call = [&](const std::array<uint8_t, 6>& list) {
        std::copy(list.begin(), list.end(), g_guestBytes.begin());
        GX__CallDisplayList(kGuestBase, sizeof(list));
        const auto bytes = capture_fifo();
        ASSERT_GE(bytes.size(), list.size());
        EXPECT_TRUE(std::equal(list.rbegin(), list.rend(), bytes.rbegin()));
    };
    const std::array<uint8_t, 6> first{0x61, 0x41, 1, 2, 3, 0};
    const std::array<uint8_t, 6> second{0x61, 0x41, 4, 5, 6, 0};
    // no write is notified, and a list that takes over the address has to reach the vertex state.
    for (const auto& list : {first, first, second, second, first}) {
        call(list);
    }
    call({0x08, 0x50, 0, 0, 4, 0});
    EXPECT_EQ(g_hleGxState.vtxDesc[GX_VA_POS], GX_INDEX8);
    call(first);
    call({0x08, 0x50, 0, 0, 2, 0});
    EXPECT_EQ(g_hleGxState.vtxDesc[GX_VA_POS], GX_DIRECT);
}

TEST_F(RuntimeFifoInvalidationTest, ListRepublishesADescriptorChangedBehindIt) {
    g_hleGxState.vtxDesc[GX_VA_POS] = GX_DIRECT;
    g_hleGxState.vtxAttrFmt[0][GX_VA_POS] = {GX_POS_XY, GX_U8, 0};
    g_hleGxState.InvalidateVtxLayoutHash();
    const uint8_t list[]{GX_TRIANGLES, 0, 3, 1, 2, 3, 4, 5, 6};
    std::memcpy(g_guestBytes.data(), list, sizeof(list));
    GxNotifyDisplayListMemoryWrite(kGuestBase, sizeof(list));
    for (int pass = 0; pass < 3; ++pass) {
        const auto before = aurora::gfx::g_testDrawCount;
        GX__CallDisplayList(kGuestBase, sizeof(list));
        decode_fifo(capture_fifo());
        EXPECT_EQ(aurora::gfx::g_testDrawCount, before + 1);
        EXPECT_EQ(gxState().vtxDesc[GX_VA_POS], GX_DIRECT);
        EXPECT_EQ(gxState().vtxDesc[GX_VA_NRM], GX_NONE);
        EXPECT_EQ(gxState().vtxDesc[GX_VA_TEX3], GX_NONE);
        GXSetVtxDesc(pass == 0 ? GX_VA_NRM : GX_VA_NBT, GX_DIRECT);
        GXSetVtxDesc(GX_VA_TEX3, GX_INDEX8);
    }
}

TEST_F(RuntimeFifoInvalidationTest, CachedListFallsBackWithoutLosingFormats) {
    const uint8_t list[]{
        0x08, 0x50, 0, 0, 4, 0,    // index8 position
        0x08, 0x70, 0x40, 0, 0, 1, // xyz, u8
        GX_TRIANGLES, 0, 3, 0, 1, 2,
    };
    std::memcpy(g_guestBytes.data(), list, sizeof(list));
    GxNotifyDisplayListMemoryWrite(kGuestBase, sizeof(list));
    for (const uint32_t base : {kGuestBase + 0x100, kGuestBase + 0x100, 0u}) {
        g_hleGxState = {};
        g_hleGxState.vtxAttrFmt[0][GX_VA_TEX5] = {GX_TEX_ST, GX_S16, 7};
        g_hleGxState.vtxAttrFmt[1][GX_VA_TEX0] = {GX_TEX_S, GX_U16, 3};
        g_hleGxState.vtxArray[GX_VA_POS] = {base, 3};
        const auto before = aurora::gfx::g_testDrawCount;
        // without an array the cached list is interpreted, from the state before its cp writes.
        GX__CallDisplayList(kGuestBase, sizeof(list));
        decode_fifo(capture_fifo());
        EXPECT_EQ(aurora::gfx::g_testDrawCount, before + 1);
        EXPECT_EQ(g_hleGxState.vtxDesc[GX_VA_POS], GX_INDEX8);
        EXPECT_EQ(g_hleGxState.vtxArray[GX_VA_POS].base, base);
        EXPECT_TRUE(SameVtxAttrFmt(g_hleGxState.vtxAttrFmt[0][GX_VA_POS], {GX_POS_XYZ, GX_U8, 0}));
        EXPECT_TRUE(SameVtxAttrFmt(g_hleGxState.vtxAttrFmt[0][GX_VA_TEX5], {GX_TEX_ST, GX_S16, 7}));
        EXPECT_TRUE(SameVtxAttrFmt(g_hleGxState.vtxAttrFmt[1][GX_VA_TEX0], {GX_TEX_S, GX_U16, 3}));
    }
}

TEST_F(RuntimeFifoInvalidationTest, SameAddressUploadsNewVerticesAfterInvalidation) {
    auto& storage = aurora::gfx::testing::storageData;
    storage.clear();
    std::array<uint8_t, 9> vertices{1, 2, 3, 4, 5, 6, 7, 8, 9};
    GXClearVtxDesc();
    GXSetVtxDesc(GX_VA_POS, GX_INDEX8);
    GXSetVtxAttrFmt(GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_U8, 0);
    GXSetArray(GX_VA_POS, vertices.data(), vertices.size(), 3, false);
    const auto draw = [&] {
        GXBegin(GX_TRIANGLES, GX_VTXFMT0, 3);
        GXPosition1x8(0);
        GXPosition1x8(1);
        GXPosition1x8(2);
        GXEnd();
        decode_fifo(capture_fifo());
    };
    draw();
    const auto first = gxState().arrays[GX_VA_POS].cachedRange;
    ASSERT_EQ(first.size, vertices.size());
    ASSERT_LE(first.offset + first.size, storage.size());
    EXPECT_TRUE(std::equal(vertices.begin(), vertices.end(), storage.begin() + first.offset));

    vertices.fill(42);
    draw();
    EXPECT_EQ(gxState().arrays[GX_VA_POS].cachedRange.offset, first.offset);
    EXPECT_NE(storage[first.offset], 42);

    HleFifoWrite(0x48, 1);
    draw();
    const auto second = gxState().arrays[GX_VA_POS].cachedRange;
    ASSERT_EQ(second.size, vertices.size());
    ASSERT_LE(second.offset + second.size, storage.size());
    EXPECT_NE(second.offset, first.offset);
    EXPECT_TRUE(std::equal(vertices.begin(), vertices.end(), storage.begin() + second.offset));
}
} // namespace
