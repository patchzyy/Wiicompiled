#include "gx_test_common.hpp"
#include "../src/hle/gx/gx_internal.h"
#include "../src/hle/gx/gx_cp_decode.h"
#include "../src/hle/gx/gx_vtx_shadow.h"
#include "isa/big_endian.h"

#include <cstring>
#include <functional>
#include <vector>

// The game-thread vertex-table copy against the real FIFO parser: the copy may only claim to be
// valid while it equals g_hleGxState after everything the parser has been fed.
namespace {
using GxVtxShadow::Tracker;

constexpr uint32_t kDlBase = 0x80001000;

struct Attr {
    GXAttr attr;
    GXAttrType type;
    VtxAttrFmt fmt;
};

class RuntimeVtxShadowTest : public GXFifoTest {
protected:
    void SetUp() override {
        GXFifoTest::SetUp();
        reset_runtime();
    }

    void TearDown() override {
        GxVtxShadow::g_tracker.Invalidate();
        g_dlRecordState = {};
        GXFifoTest::TearDown();
    }

    void reset_runtime() {
        GXInit(nullptr, 0);
        aurora::gx::fifo::clear_buffer();
        g_hleGxState = {};
        g_dlRecordState = {};
        g_alphaCompareValid = false;
        GxWorker::detail::g_active = false;
        GxWorker::detail::t_onWorker = false;
        GxVtxShadow::g_tracker.Invalidate();
    }

    // Programs the worker-side tables through the setters' shared code, with a different layout in
    // the neighbouring format so a row mix-up changes the payload size.
    static void program(GXVtxFmt vf, const std::vector<Attr>& attrs) {
        auto& g = g_hleGxState;
        GxVtxShadow::ApplyClearVtxDesc(g.vtxDesc);
        GxVtxShadow::ApplySetVtxAttrFmt(g.vtxAttrFmt, (vf + 1) % 8, GX_VA_POS, GX_POS_XYZ, GX_F32, 0);
        for (const auto& [attr, type, fmt] : attrs) {
            GxVtxShadow::ApplySetVtxDesc(g.vtxDesc, attr, type);
            GxVtxShadow::ApplySetVtxAttrFmt(g.vtxAttrFmt, vf, attr, fmt.cnt, fmt.type, fmt.frac);
        }
        g.InvalidateVtxLayoutHash();
    }

    // What CurrentVtxTables does once the worker has caught up.
    static void resync(Tracker& tracker) {
        tracker.Resync(g_hleGxState.vtxDesc, g_hleGxState.vtxAttrFmt,
                       !g_hleGxState.inBegin && g_hleGxState.fifoByteCount == 0);
    }

    // What GxBeginImpl does on the worker.
    static void begin(GXVtxFmt vf, u32 count) {
        auto& g = g_hleGxState;
        GxStream::PublishAuroraVtxState(vf, {false, GX_VA_POS, GX_VA_TEX7});
        g.currentVtxFmt = vf;
        g.currentPrim = GX_TRIANGLES;
        g.vertsRemaining = count;
        g.inBegin = count != 0;
        g.auroraBeginCalled = false;
        g.fifoReadOffset = 0;
        g.fifoByteCount = 0;
        g.fifoPendingDrawBytes = 0;
        g.ResetVertex();
        GxStream::PrepareImmediateDirectDraw();
    }

    // One gather-pipe write, seen by the game-thread copy and then by the parser.
    static void fifo(Tracker& tracker, u32 value, u32 width) {
        tracker.FifoWrite(value, width);
        HleFifoWrite(value, width);
    }

    static void burst(Tracker& tracker, const std::vector<u8>& bytes) {
        tracker.FifoBytes(bytes.data(), static_cast<u32>(bytes.size()));
        GX_HLE_FIFO_WriteBurst(bytes.data(), static_cast<u32>(bytes.size()));
    }

    static void fifo_bytes(Tracker& tracker, const std::vector<u8>& bytes, u32 width) {
        size_t pos = 0;
        for (; width == 4 && pos + 4 <= bytes.size(); pos += 4) {
            fifo(tracker, BigEndian::Read32(bytes.data() + pos), 4);
        }
        for (; pos < bytes.size(); ++pos) {
            fifo(tracker, bytes[pos], 1);
        }
    }

    static void expect_matches_worker(const Tracker& tracker) {
        ASSERT_TRUE(tracker.Valid());
        EXPECT_EQ(std::memcmp(tracker.VtxDesc(), g_hleGxState.vtxDesc, sizeof(g_hleGxState.vtxDesc)), 0);
        for (int vf = 0; vf < 8; ++vf) {
            for (int attr = 0; attr < 26; ++attr) {
                const auto& lhs = tracker.VtxAttrFmts()[vf][attr];
                const auto& rhs = g_hleGxState.vtxAttrFmt[vf][attr];
                EXPECT_TRUE(lhs.cnt == rhs.cnt && lhs.type == rhs.type && lhs.frac == rhs.frac)
                    << "format " << vf << " attribute " << attr;
            }
        }
    }

    // Vertex data shaped like CP vertex-descriptor loads, so the parser treating any of it as a
    // command would visibly change the tables.
    static std::vector<u8> cp_lookalike(u32 size) {
        constexpr u8 kPattern[] = {0x08, 0x50, 0x00, 0x00, 0x7E, 0x00};
        std::vector<u8> bytes(size);
        for (u32 i = 0; i < size; ++i) {
            bytes[i] = kPattern[i % sizeof(kPattern)];
        }
        return bytes;
    }
};

const std::vector<std::vector<Attr>> kLayouts{
    {{GX_VA_POS, GX_DIRECT, {GX_POS_XYZ, GX_F32, 0}}},
    {{GX_VA_PNMTXIDX, GX_DIRECT, {}},
     {GX_VA_TEX1MTXIDX, GX_INDEX8, {}},
     {GX_VA_POS, GX_DIRECT, {GX_POS_XY, GX_S16, 4}},
     {GX_VA_NRM, GX_DIRECT, {GX_NRM_NBT, GX_S8, 6}},
     {GX_VA_CLR0, GX_DIRECT, {GX_CLR_RGB, GX_RGB565, 0}},
     {GX_VA_CLR1, GX_DIRECT, {GX_CLR_RGBA, GX_RGBA6, 0}},
     {GX_VA_TEX0, GX_DIRECT, {GX_TEX_ST, GX_U16, 8}},
     {GX_VA_TEX3, GX_DIRECT, {GX_TEX_S, GX_F32, 0}}},
    {{GX_VA_POS, GX_INDEX16, {GX_POS_XYZ, GX_S16, 0}},
     {GX_VA_NRM, GX_INDEX8, {GX_NRM_NBT3, GX_S16, 14}},
     {GX_VA_CLR0, GX_INDEX16, {GX_CLR_RGBA, GX_RGBA8, 0}},
     {GX_VA_TEX0, GX_INDEX8, {GX_TEX_ST, GX_F32, 0}},
     {GX_POS_MTX_ARRAY, GX_INDEX8, {}}},
    {{GX_VA_POS, GX_DIRECT, {GX_POS_XYZ, GX_U8, 0}},
     {GX_VA_CLR0, GX_DIRECT, {GX_CLR_RGBA, GX_RGBA8, 0}},
     {GX_VA_TEX0, GX_DIRECT, {GX_TEX_ST, GX_S8, 2}}},
};

TEST_F(RuntimeVtxShadowTest, PayloadEndsExactlyWhereTheParserLeavesTheBegin) {
    for (size_t layout = 0; layout < kLayouts.size(); ++layout) {
        for (u32 count : {1u, 3u}) {
            for (u32 width : {1u, 4u}) {
                SCOPED_TRACE(testing::Message() << "layout " << layout << " count " << count << " width " << width);
                reset_runtime();
                Tracker tracker;
                program(GX_VTXFMT1, kLayouts[layout]);
                resync(tracker);
                begin(GX_VTXFMT1, count);
                tracker.Begin(GX_VTXFMT1, count);
                const u32 payload = tracker.PayloadBytes();
                ASSERT_GT(payload, 0u);
                const auto bytes = cp_lookalike(payload);
                fifo_bytes(tracker, std::vector<u8>(bytes.begin(), bytes.end() - 1), width);
                EXPECT_TRUE(g_hleGxState.inBegin) << "the parser left the primitive early";
                expect_matches_worker(tracker);
                fifo(tracker, bytes.back(), 1);
                EXPECT_FALSE(g_hleGxState.inBegin) << "the parser wants more vertex bytes";
                EXPECT_EQ(tracker.PayloadBytes(), 0u);
                expect_matches_worker(tracker);
            }
        }
    }
}

TEST_F(RuntimeVtxShadowTest, AttributeWithAnInvalidTypeNeverEndsThePayloadEarly) {
    // The parser skips such an attribute without finishing the vertex, so the primitive outlives
    // the copy's payload. Later bytes stay vertex data there, which leaves the tables alone however
    // the copy frames them; it only has to stop vouching once a byte could be a CP load.
    Tracker tracker;
    program(GX_VTXFMT0, {{GX_VA_POS, GX_DIRECT, {GX_POS_XYZ, GX_U8, 0}}});
    GxVtxShadow::ApplySetVtxDesc(g_hleGxState.vtxDesc, GX_VA_TEX0, 7);
    resync(tracker);
    begin(GX_VTXFMT0, 2);
    tracker.Begin(GX_VTXFMT0, 2);
    ASSERT_EQ(tracker.PayloadBytes(), 6u);
    fifo_bytes(tracker, cp_lookalike(6), 1);
    EXPECT_TRUE(g_hleGxState.inBegin);
    expect_matches_worker(tracker);
    fifo(tracker, 0x00, 1);
    EXPECT_TRUE(g_hleGxState.inBegin);
    expect_matches_worker(tracker);
    fifo(tracker, 0x50, 1);
    EXPECT_FALSE(tracker.Valid());
}

TEST_F(RuntimeVtxShadowTest, GatherPipeCpLoadsAreAppliedLikeTheParserDoes) {
    Tracker tracker;
    program(GX_VTXFMT0, {{GX_VA_POS, GX_DIRECT, {GX_POS_XYZ, GX_U8, 0}}});
    resync(tracker);
    begin(GX_VTXFMT0, 1);
    tracker.Begin(GX_VTXFMT0, 1);
    fifo_bytes(tracker, {1, 2, 3}, 1);
    expect_matches_worker(tracker);
    // CP VCD_LO: position indexed8, colour 0 direct; then VAT_B of format 1.
    fifo(tracker, 0x08, 1);
    fifo(tracker, 0x50, 1);
    fifo(tracker, (GX_INDEX8 << 9) | (GX_DIRECT << 13), 4);
    fifo_bytes(tracker, {0x08, 0x81, 0x12, 0x34, 0x56, 0x78}, 4);
    EXPECT_EQ(g_hleGxState.vtxDesc[GX_VA_POS], GX_INDEX8);
    EXPECT_EQ(g_hleGxState.vtxDesc[GX_VA_CLR0], GX_DIRECT);
    expect_matches_worker(tracker);
    // The next primitive is sized with the new layout: one index byte and a colour.
    g_hleGxState.vtxAttrFmt[0][GX_VA_CLR0] = {GX_CLR_RGBA, GX_RGBA8, 0};
    tracker.SetVtxAttrFmt(0, GX_VA_CLR0, GX_CLR_RGBA, GX_RGBA8, 0);
    begin(GX_VTXFMT0, 1);
    tracker.Begin(GX_VTXFMT0, 1);
    EXPECT_EQ(tracker.PayloadBytes(), 5u);
    // A byte that starts no known command invalidates.
    fifo_bytes(tracker, {0, 1, 2, 3, 4}, 1);
    fifo(tracker, 0x50, 1);
    EXPECT_FALSE(tracker.Valid());
    // Setters on an invalid copy do not make it trustworthy again.
    tracker.SetVtxDesc(GX_VA_TEX0, GX_DIRECT);
    EXPECT_FALSE(tracker.Valid());
    tracker.Begin(GX_VTXFMT0, 4);
    EXPECT_EQ(tracker.PayloadBytes(), 0u);
    resync(tracker);
    expect_matches_worker(tracker);
}

TEST_F(RuntimeVtxShadowTest, ListCpLoadsAreAppliedWhenTheListIsCalled) {
    Tracker tracker;
    program(GX_VTXFMT0, {{GX_VA_POS, GX_DIRECT, {GX_POS_XYZ, GX_F32, 0}}});
    resync(tracker);
    // A g3d-style pre-primitive list: BP mask, VCD_LO with an indexed normal, VAT_A of format 0
    // with s16 positions, an array base and an XF load. The worker applies the same CP writes.
    const std::vector<u8> list{0x61, 0xFE, 0x00, 0xFF, 0xFF, 0x08, 0x50, 0x00, 0x00, 0x1A, 0x00,
                               0x08, 0x70, 0x00, 0x00, 0x00, 0x57, 0x08, 0xA0, 0x00, 0x01, 0x00, 0x00,
                               0x10, 0x00, 0x00, 0x10, 0x40, 0x3F, 0x80, 0x00, 0x00};
    tracker.CallDisplayList(list.data(), static_cast<u32>(list.size()));
    GxCpDecode::ApplyCpRegWrite(0x50, (GX_DIRECT << 9) | (GX_INDEX16 << 11));
    GxCpDecode::ApplyCpRegWrite(0x70, 1u | (GX_S16 << 1) | (5u << 4));
    expect_matches_worker(tracker);
    EXPECT_EQ(tracker.VtxDesc()[GX_VA_NRM], GX_INDEX16);
    EXPECT_EQ(tracker.VtxAttrFmts()[GX_VTXFMT0][GX_VA_POS].type, GX_S16);
    EXPECT_EQ(tracker.VtxAttrFmts()[GX_VTXFMT0][GX_VA_POS].frac, 5u);
}

TEST_F(RuntimeVtxShadowTest, SettersKeepTheCopyEqualToTheWorker) {
    Tracker tracker;
    resync(tracker);
    const std::vector<std::function<void(GXAttrType(&)[26], VtxAttrFmt(&)[8][26])>> steps{
        [](auto& desc, auto&) { GxVtxShadow::ApplySetVtxDesc(desc, GX_VA_POS, GX_INDEX16); },
        [](auto& desc, auto&) { GxVtxShadow::ApplySetVtxDesc(desc, GX_VA_NBT, GX_INDEX8); },
        [](auto&, auto& fmts) { GxVtxShadow::ApplySetVtxAttrFmt(fmts, 3, GX_VA_NBT, GX_NRM_NBT3, GX_S8, 6); },
        [](auto&, auto& fmts) { GxVtxShadow::ApplySetVtxAttrFmt(fmts, 9, GX_VA_POS, GX_POS_XY, GX_U8, 1); },
        [](auto& desc, auto&) { GxVtxShadow::ApplySetVtxDesc(desc, GX_VA_NULL, GX_DIRECT); },
        [](auto& desc, auto&) { GxVtxShadow::ApplyClearVtxDesc(desc); },
        [](auto& desc, auto&) { GxVtxShadow::ApplySetVtxDesc(desc, GX_VA_TEX7MTXIDX, GX_DIRECT); },
    };
    tracker.SetVtxDesc(GX_VA_POS, GX_INDEX16);
    tracker.SetVtxDesc(GX_VA_NBT, GX_INDEX8);
    tracker.SetVtxAttrFmt(3, GX_VA_NBT, GX_NRM_NBT3, GX_S8, 6);
    tracker.SetVtxAttrFmt(9, GX_VA_POS, GX_POS_XY, GX_U8, 1);
    tracker.SetVtxDesc(GX_VA_NULL, GX_DIRECT);
    tracker.ClearVtxDesc();
    tracker.SetVtxDesc(GX_VA_TEX7MTXIDX, GX_DIRECT);
    for (const auto& step : steps) {
        step(g_hleGxState.vtxDesc, g_hleGxState.vtxAttrFmt);
    }
    expect_matches_worker(tracker);
    EXPECT_EQ(tracker.VtxDesc()[GX_VA_TEX7MTXIDX], GX_DIRECT);
    EXPECT_EQ(tracker.VtxAttrFmts()[3][GX_VA_NRM].cnt, GX_NRM_NBT3);
}

TEST_F(RuntimeVtxShadowTest, RecordedBurstsDoNotReachTheParser) {
    auto& tracker = GxVtxShadow::g_tracker;
    program(GX_VTXFMT0, {{GX_VA_POS, GX_DIRECT, {GX_POS_XYZ, GX_F32, 0}}});
    resync(tracker);
    g_dlRecordState = {kDlBase, 256, kDlBase, 0, true};
    const std::array<u8, 6> vcd{0x08, 0x50, 0x00, 0x00, 0x7E, 0x00};
    GX_HLE_FIFO_WriteBurst(vcd.data(), vcd.size());
    EXPECT_EQ(g_dlRecordState.count, vcd.size());
    expect_matches_worker(tracker);
    EXPECT_EQ(g_hleGxState.vtxDesc[GX_VA_POS], GX_DIRECT);
    // Once recording ends the same burst reaches the parser, and the copy follows it.
    g_dlRecordState = {};
    GX_HLE_FIFO_WriteBurst(vcd.data(), vcd.size());
    EXPECT_EQ(g_hleGxState.vtxDesc[GX_VA_POS], GX_INDEX16);
    expect_matches_worker(tracker);
}

TEST_F(RuntimeVtxShadowTest, BpLoadsBetweenPrimitivesKeepTheCopyValid) {
    // GXSetCopyClear's three BP loads, written as translated code writes them (opcode byte, then
    // a word) and split every other way the stream allows, with a primitive in between.
    Tracker tracker;
    program(GX_VTXFMT0, {{GX_VA_POS, GX_DIRECT, {GX_POS_XYZ, GX_U8, 0}}});
    resync(tracker);
    for (u32 reg : {0x4Fu, 0x50u, 0x51u}) {
        fifo(tracker, 0x61, 1);
        fifo(tracker, (reg << 24) | 0x00FFFFu, 4);
        expect_matches_worker(tracker);
    }
    begin(GX_VTXFMT0, 1);
    tracker.Begin(GX_VTXFMT0, 1);
    fifo_bytes(tracker, {1, 2, 3}, 1);
    fifo(tracker, 0x6150, 2);
    fifo(tracker, 0x0000, 2);
    fifo(tracker, 0x7E, 1);
    EXPECT_EQ(g_hleGxState.fifoByteCount, 0u);
    expect_matches_worker(tracker);
    // A burst that finishes one load and carries another whole one.
    fifo(tracker, 0x61, 1);
    fifo(tracker, 0x50, 1);
    burst(tracker, {0x00, 0x00, 0x7E, 0x61, 0x51, 0x00, 0x00, 0x00});
    EXPECT_EQ(g_hleGxState.fifoByteCount, 0u);
    expect_matches_worker(tracker);
    // NOPs and vertex-cache invalidates are single-byte commands.
    fifo(tracker, 0x48, 1);
    fifo(tracker, 0x00, 1);
    fifo(tracker, 0x0048614F, 4);
    fifo(tracker, 0x00000000, 4);
    EXPECT_EQ(g_hleGxState.fifoByteCount, 0u);
    expect_matches_worker(tracker);
    // A byte that starts no command the parser knows cannot be framed.
    fifo(tracker, 0x50, 1);
    EXPECT_FALSE(tracker.Valid());
}

TEST_F(RuntimeVtxShadowTest, BpOpcodeOnlyCountsWhereTheParserIsIdle) {
    program(GX_VTXFMT0, {{GX_VA_POS, GX_DIRECT, {GX_POS_XYZ, GX_U8, 0}}});
    {
        // Straight after GX__End the parser still holds the partial vertex, so a 0x61 there is
        // not an opcode.
        Tracker tracker;
        resync(tracker);
        begin(GX_VTXFMT0, 1);
        tracker.Begin(GX_VTXFMT0, 1);
        fifo(tracker, 1, 1);
        tracker.End();
        g_hleGxState.inBegin = false;
        g_hleGxState.fifoDirectBytesRemaining = 0;
        fifo(tracker, 0x61, 1);
        EXPECT_FALSE(tracker.Valid());
    }
    {
        // The worker caught up in the middle of a packet: the copy holds, the next byte is no opcode.
        reset_runtime();
        program(GX_VTXFMT0, {{GX_VA_POS, GX_DIRECT, {GX_POS_XYZ, GX_U8, 0}}});
        HleFifoWrite(0x08, 1);
        Tracker tracker;
        resync(tracker);
        expect_matches_worker(tracker);
        fifo(tracker, 0x61, 1);
        EXPECT_FALSE(tracker.Valid());
    }
    {
        // Nor does it inside a primitive the copy cannot size.
        reset_runtime();
        program(GX_VTXFMT0, {{GX_VA_POS, GX_DIRECT, {GX_POS_XYZ, GX_U8, 0}}});
        Tracker tracker;
        resync(tracker);
        begin(GX_VTXFMT0, 0);
        tracker.Begin(GX_VTXFMT0, 0);
        fifo(tracker, 0x61, 1);
        EXPECT_FALSE(tracker.Valid());
    }
}
TEST_F(RuntimeVtxShadowTest, ListsAreFollowedUpToTheirFirstDraw) {
    const auto keepsValid = [](const std::vector<u8>& list) {
        Tracker tracker;
        tracker.Resync(g_hleGxState.vtxDesc, g_hleGxState.vtxAttrFmt, true);
        tracker.CallDisplayList(list.data(), static_cast<u32>(list.size()));
        return tracker.Valid();
    };
    // EGG's screen quad: one indexed draw.
    EXPECT_TRUE(keepsValid({0x80, 0x00, 0x04, 0x00, 0x00, 0x01, 0x01, 0x02, 0x02, 0x03, 0x03}));
    // BP and XF loads, and CP writes to array bases and strides only.
    EXPECT_TRUE(keepsValid({0x61, 0x4F, 0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x10, 0x00, 0x3F, 0x80, 0x00, 0x00,
                            0x08, 0xA0, 0x00, 0x01, 0x00, 0x00, 0x08, 0xB0, 0x00, 0x00, 0x00, 0x14}));
    // VCD/VAT loads before any draw are applied.
    EXPECT_TRUE(keepsValid({0x08, 0x60, 0x00, 0x00, 0x00, 0x01}));
    EXPECT_TRUE(keepsValid({0x0F, 0x97, 0x00, 0x00, 0x00, 0x01}));
    EXPECT_FALSE(keepsValid({0x40, 0x80, 0x00, 0x20, 0x00, 0x00, 0x00, 0x00, 0x20}));
    // A material list: z/blend mode BP loads (registers that read like a call opcode), an XF
    // load, a CP matrix-index write and the BP mask.
    EXPECT_TRUE(keepsValid({0x61, 0x40, 0x00, 0x00, 0x17, 0x61, 0x41, 0x00, 0x04, 0xBC, 0x10, 0x00, 0x00, 0x10,
                            0x40, 0x40, 0x00, 0x00, 0x00, 0x08, 0x30, 0x3C, 0xF3, 0xCF, 0x00, 0x61, 0xFE, 0x00,
                            0xFF, 0xFF, 0x00, 0x48}));
    // Framed register data is not mistaken for an opcode...
    EXPECT_TRUE(keepsValid({0x61, 0x00, 0x00, 0x00, 0x08}));
    // ...but from a draw on, whose vertex size the worker's paths derive differently, any byte
    // pair that could be a VCD/VAT load counts.
    EXPECT_FALSE(keepsValid({0x80, 0x00, 0x01, 0x08, 0x50}));
    EXPECT_FALSE(keepsValid({0x61, 0x40, 0x00, 0x00, 0x17, 0x90, 0x00, 0x01, 0x40}));
    EXPECT_FALSE(keepsValid({0x80, 0x00, 0x01, 0x0C}));
    EXPECT_TRUE(keepsValid({0x61, 0x41, 0x00, 0x04, 0xBC, 0x08, 0x50, 0x00, 0x00, 0x1A, 0x00}));
    EXPECT_FALSE(keepsValid({0x90, 0x00, 0x00, 0x08, 0x50, 0x00, 0x00, 0x1A, 0x00}));
    // Truncated commands count too.
    EXPECT_FALSE(keepsValid({0x61, 0x41, 0x00}));
    EXPECT_FALSE(keepsValid({0x10, 0x00, 0x01, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00}));
    EXPECT_FALSE(keepsValid({0x08}));
    EXPECT_FALSE(keepsValid({0x08, 0x50, 0x00, 0x00, 0x1A}));
    EXPECT_FALSE(keepsValid(std::vector<u8>(GxVtxShadow::kMaxScannedListBytes + 1, 0x00)));
    Tracker tracker;
    tracker.Resync(g_hleGxState.vtxDesc, g_hleGxState.vtxAttrFmt, true);
    tracker.CallDisplayList(nullptr, 16);
    EXPECT_FALSE(tracker.Valid());
}

TEST_F(RuntimeVtxShadowTest, ListCallKeepsAnOpenPayloadAndParserState) {
    Tracker tracker;
    program(GX_VTXFMT0, {{GX_VA_POS, GX_DIRECT, {GX_POS_XYZ, GX_U8, 0}}});
    resync(tracker);
    begin(GX_VTXFMT0, 2);
    tracker.Begin(GX_VTXFMT0, 2);
    fifo_bytes(tracker, {1, 2, 3}, 1);
    const std::vector<u8> quad{0x80, 0x00, 0x01, 0x00, 0x00, 0x00};
    tracker.CallDisplayList(quad.data(), static_cast<u32>(quad.size()));
    EXPECT_EQ(tracker.PayloadBytes(), 3u);
    fifo_bytes(tracker, {4, 5, 6}, 1);
    EXPECT_FALSE(g_hleGxState.inBegin);
    fifo(tracker, 0x61, 1);
    fifo(tracker, 0x4F000000, 4);
    expect_matches_worker(tracker);
}

TEST_F(RuntimeVtxShadowTest, ListCallThatChangesTheLayoutMidPayloadInvalidates) {
    Tracker tracker;
    program(GX_VTXFMT0, {{GX_VA_POS, GX_INDEX8, {GX_POS_XYZ, GX_U8, 0}}});
    resync(tracker);
    begin(GX_VTXFMT0, 1);
    tracker.Begin(GX_VTXFMT0, 1);
    ASSERT_EQ(tracker.PayloadBytes(), 1u);
    // CP 0x50 (position in bits 9-10): INDEX8 becomes INDEX16 while the one-byte payload is still open.
    const u32 vcdLo = static_cast<u32>(GX_INDEX16) << 9;
    const std::vector<u8> list{0x08, 0x50, static_cast<u8>(vcdLo >> 24), static_cast<u8>(vcdLo >> 16),
                               static_cast<u8>(vcdLo >> 8), static_cast<u8>(vcdLo)};
    tracker.CallDisplayList(list.data(), static_cast<u32>(list.size()));
    EXPECT_FALSE(tracker.Valid());
}
// Writes a list into the fixture's guest RAM and returns its address.
uint32_t PlaceList(uint32_t offset, const std::vector<u8>& list) {
    const uint32_t address = kDlBase + offset;
    std::memcpy(GuestToHostPtr(address, list.size()), list.data(), list.size());
    return address;
}

std::vector<u8> CallDlPacket(uint32_t address, uint32_t size) {
    std::vector<u8> packet(9);
    packet[0] = 0x40;
    BigEndian::Write32(packet.data() + 1, address);
    BigEndian::Write32(packet.data() + 5, size);
    return packet;
}

TEST_F(RuntimeVtxShadowTest, GatherPipeListCallsAreCheckedLikeDirectCalls) {
    Tracker tracker;
    program(GX_VTXFMT0, {{GX_VA_POS, GX_DIRECT, {GX_POS_XYZ, GX_F32, 0}}});
    resync(tracker);
    const std::vector<u8> material{0x61, 0x40, 0x00, 0x00, 0x17, 0x61, 0xFE, 0x00, 0xFF, 0xFF, 0x00, 0x00};
    const std::vector<u8> shape{0x08, 0x50, 0x00, 0x00, 0x1A, 0x00, 0x00, 0x00};
    const uint32_t materialAddr = PlaceList(0x100, material);
    const uint32_t shapeAddr = PlaceList(0x200, shape);
    // nw4r g3d writes the call opcode, then the address and size words.
    const auto materialCall = CallDlPacket(materialAddr, static_cast<u32>(material.size()));
    fifo(tracker, materialCall[0], 1);
    fifo(tracker, materialAddr, 4);
    fifo(tracker, static_cast<u32>(material.size()), 4);
    EXPECT_EQ(g_hleGxState.fifoByteCount, 0u);
    expect_matches_worker(tracker);
    burst(tracker, CallDlPacket(0, 32));
    expect_matches_worker(tracker);
    fifo(tracker, 0x61, 1);
    fifo(tracker, 0x41000000, 4);
    expect_matches_worker(tracker);
    // The shape list's VCD load is applied, as the worker does when it calls the list (the fixture
    // forwards list calls to Aurora only, so the test applies it on the worker side).
    burst(tracker, CallDlPacket(shapeAddr, static_cast<u32>(shape.size())));
    GxCpDecode::ApplyCpRegWrite(0x50, 0x00001A00);
    expect_matches_worker(tracker);
    EXPECT_EQ(tracker.VtxDesc()[GX_VA_NRM], GX_INDEX16);
    // A VCD load past a draw is not followed.
    const std::vector<u8> primitives{0x90, 0x00, 0x00, 0x08, 0x50, 0x00, 0x00, 0x1A, 0x00};
    burst(tracker, CallDlPacket(PlaceList(0x300, primitives), static_cast<u32>(primitives.size())));
    EXPECT_FALSE(tracker.Valid());
}

TEST_F(RuntimeVtxShadowTest, RawDrawXfAndArrayLoadsFrameLikeTheParser) {
    Tracker tracker;
    program(GX_VTXFMT2, {{GX_VA_POS, GX_DIRECT, {GX_POS_XYZ, GX_S16, 0}},
                         {GX_VA_CLR0, GX_DIRECT, {GX_CLR_RGBA, GX_RGBA8, 0}}});
    resync(tracker);
    // A raw quad: 4 vertices of 6 position and 4 colour bytes, data shaped like VCD loads.
    std::vector<u8> draw{static_cast<u8>(0x80 | GX_VTXFMT2), 0x00, 0x04};
    const auto vertices = cp_lookalike(40);
    draw.insert(draw.end(), vertices.begin(), vertices.end());
    fifo_bytes(tracker, draw, 4);
    EXPECT_FALSE(g_hleGxState.inBegin);
    EXPECT_EQ(g_hleGxState.fifoByteCount, 0u);
    expect_matches_worker(tracker);
    // An empty draw, an XF load of two words and CP array base/stride loads.
    burst(tracker, {0x90, 0x00, 0x00, 0x10, 0x00, 0x01, 0x10, 0x00, 0x3F, 0x80, 0x00, 0x00, 0x40, 0x00,
                    0x00, 0x00, 0x08, 0xA0, 0x00, 0x01, 0x23, 0x40, 0x08, 0xB0, 0x00, 0x00, 0x00, 0x06});
    EXPECT_EQ(g_hleGxState.fifoByteCount, 0u);
    EXPECT_EQ(g_hleGxState.vtxArray[GX_VA_POS].stride, 6u);
    expect_matches_worker(tracker);
    // The same CP load aimed at VAT_A changes the layout on both sides.
    fifo_bytes(tracker, {0x08, 0x72, 0x00, 0x00, 0x00, 0x05}, 1);
    EXPECT_EQ(g_hleGxState.vtxAttrFmt[2][GX_VA_POS].type, GX_U16);
    expect_matches_worker(tracker);
}
} // namespace
