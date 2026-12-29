#include "gx_test_common.hpp"
#include "../src/hle/gx/gx_internal.h"
#include "../src/hle/gx/gx_cp_decode.h"
#include "../src/hle/gx/gx_vtx_shadow.h"
#include "gx/frame_interpolation.hpp"
#include "isa/big_endian.h"

#include <algorithm>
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
        GxVtxShadow::ApplyClearVtxDesc(g.vtxDesc, g.nbtSelected);
        GxVtxShadow::ApplySetVtxAttrFmt(g.vtxAttrFmt, (vf + 1) % 8, GX_VA_POS, GX_POS_XYZ, GX_F32, 0);
        for (const auto& [attr, type, fmt] : attrs) {
            GxVtxShadow::ApplySetVtxDesc(g.vtxDesc, g.nbtSelected, attr, type);
            GxVtxShadow::ApplySetVtxAttrFmt(g.vtxAttrFmt, vf, attr, fmt.cnt, fmt.type, fmt.frac);
        }
        g.InvalidateVtxLayoutHash();
    }

    // What CurrentVtxTables does once the worker has caught up.
    static void resync(Tracker& tracker) {
        tracker.Resync(g_hleGxState.vtxDesc, g_hleGxState.vtxAttrFmt,
                       !g_hleGxState.inBegin && g_hleGxState.fifoByteCount == 0, g_hleGxState.nbtSelected);
    }

    // What GxBeginImpl does on the worker.
    static void begin(GXVtxFmt vf, u32 count) {
        auto& g = g_hleGxState;
        GxStream::PublishAuroraVtxState(vf);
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

TEST(GxVtxShadow, DescriptorHashMatchesCanonicalWords) {
    GXAttrType desc[26]{};
    uint32_t words[26]{};
    for (uint32_t attr = 0; attr < 26; ++attr) {
        words[attr] = attr % 3 + 1;
        desc[attr] = static_cast<GXAttrType>(words[attr]);
        EXPECT_EQ(GxVtxShadow::DescriptorRowHash(desc), XXH3_64bits(words, sizeof(words)));
    }
}

TEST(GxVtxShadow, ListSizesSurviveOnlyUnrelatedFormatChanges) {
    for (uint32_t rows = 0; rows <= GxVtxShadow::kAllRows; ++rows) {
        uint32_t unchanged = 0;
        for (uint32_t vf = 0; vf < 8; ++vf) {
            const uint32_t dependencies = GxVtxShadow::kDescRow | GxVtxShadow::FormatRow(vf);
            if ((rows & dependencies) == 0) unchanged |= 1u << vf;
        }
        for (auto before : {0xFFu, 0x5Au}) {
            uint8_t sized = static_cast<uint8_t>(before);
            GxVtxShadow::InvalidateListSizes(sized, rows);
            EXPECT_EQ(sized, before & unchanged) << "rows " << rows;
        }
    }
}

TEST_F(RuntimeVtxShadowTest, DisablingOrdinaryNormalsKeepsTheNbtPayload) {
    Tracker tracker;
    program(GX_VTXFMT0, {{GX_VA_POS, GX_INDEX16, {GX_POS_XYZ, GX_F32, 0}},
                         {GX_VA_NBT, GX_DIRECT, {GX_NRM_NBT, GX_S8, 0}},
                         {GX_VA_CLR0, GX_DIRECT, {GX_CLR_RGBA, GX_RGBA8, 0}},
                         {GX_VA_CLR1, GX_DIRECT, {GX_CLR_RGBA, GX_RGBA8, 0}},
                         {GX_VA_TEX0, GX_INDEX16, {GX_TEX_ST, GX_F32, 0}}});
    resync(tracker);
    tracker.SetVtxDesc(GX_VA_NRM, GX_NONE);
    GxVtxShadow::ApplySetVtxDesc(g_hleGxState.vtxDesc, g_hleGxState.nbtSelected, GX_VA_NRM, GX_NONE);
    constexpr u32 count = 2044;
    tracker.Begin(GX_VTXFMT0, count);
    ASSERT_EQ(tracker.PayloadBytes(), count * 21u);
    EXPECT_EQ(GxStream::DescriptorType(tracker.VtxDesc(), tracker.NbtSelected(), GX_VA_NRM), GX_NONE);
    EXPECT_EQ(GxStream::DescriptorType(tracker.VtxDesc(), tracker.NbtSelected(), GX_VA_NBT), GX_DIRECT);
    begin(GX_VTXFMT0, count);
    g_hleGxState.currentPrim = GX_TRIANGLESTRIP;
    GXAttrType type{};
    GXGetVtxDesc(GX_VA_NBT, &type);
    EXPECT_EQ(type, GX_DIRECT);
    GXGetVtxDesc(GX_VA_NRM, &type);
    EXPECT_EQ(type, GX_NONE);
    burst(tracker, cp_lookalike(count * 21u - 1));
    ASSERT_TRUE(g_hleGxState.inBegin);
    EXPECT_EQ(g_hleGxState.vertsRemaining, 1u);
    fifo(tracker, 0, 1);
    EXPECT_FALSE(g_hleGxState.inBegin);
    EXPECT_EQ(tracker.PayloadBytes(), 0u);
    expect_matches_worker(tracker);
}

TEST_F(RuntimeVtxShadowTest, OnlyTheSelectedNormalDescriptorCanDisableNormals) {
    Tracker tracker;
    resync(tracker);
    tracker.SetVtxDesc(GX_VA_NBT, GX_DIRECT);
    tracker.SetVtxDesc(GX_VA_NRM, GX_INDEX16);
    tracker.SetVtxDesc(GX_VA_NBT, GX_NONE);
    EXPECT_EQ(tracker.VtxDesc()[GX_VA_NRM], GX_INDEX16);
    tracker.SetVtxDesc(GX_VA_NRM, GX_NONE);
    EXPECT_EQ(tracker.VtxDesc()[GX_VA_NRM], GX_NONE);
    tracker.SetVtxDesc(GX_VA_NBT, GX_DIRECT);
    tracker.SetVtxDesc(GX_VA_NBT, GX_NONE);
    EXPECT_EQ(tracker.VtxDesc()[GX_VA_NRM], GX_NONE);
}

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

TEST_F(RuntimeVtxShadowTest, AttributeWithAnInvalidTypeLeavesThePayloadUnsized) {
    // The parser skips such an attribute without finishing the vertex when it is the last one, so
    // the primitive outlives any payload the copy could size. A whole CP load past it stays vertex
    // data there, so the copy stops vouching at the first byte.
    Tracker tracker;
    program(GX_VTXFMT0, {{GX_VA_POS, GX_DIRECT, {GX_POS_XYZ, GX_U8, 0}}});
    GxVtxShadow::ApplySetVtxDesc(g_hleGxState.vtxDesc, g_hleGxState.nbtSelected, GX_VA_TEX0, 7);
    resync(tracker);
    begin(GX_VTXFMT0, 2);
    tracker.Begin(GX_VTXFMT0, 2);
    EXPECT_EQ(tracker.PayloadBytes(), 0u);
    fifo_bytes(tracker, {1, 2, 3, 4, 5, 6}, 1);
    EXPECT_TRUE(g_hleGxState.inBegin);
    EXPECT_FALSE(tracker.Valid());
    fifo_bytes(tracker, {0x08, 0x50, 0x00, 0x00, 0x7E, 0x00}, 1);
    EXPECT_TRUE(g_hleGxState.inBegin);
    EXPECT_EQ(g_hleGxState.vtxDesc[GX_VA_POS], GX_DIRECT);
    // The same holds for an invalid attribute ahead of a valid one, and for a raw draw.
    reset_runtime();
    program(GX_VTXFMT0, {{GX_VA_POS, GX_DIRECT, {GX_POS_XYZ, GX_U8, 0}},
                         {GX_VA_CLR0, GX_DIRECT, {GX_CLR_RGBA, GX_RGBA8, 0}}});
    GxVtxShadow::ApplySetVtxDesc(g_hleGxState.vtxDesc, g_hleGxState.nbtSelected, GX_VA_NRM, 5);
    Tracker raw;
    resync(raw);
    fifo_bytes(raw, {GxCmd::GX_DRAW_QUADS_CMD, 0x00, 0x01}, 1);
    EXPECT_EQ(raw.PayloadBytes(), 0u);
    fifo(raw, 0x08, 1);
    EXPECT_FALSE(raw.Valid());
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

TEST_F(RuntimeVtxShadowTest, ThreeNormalIndicesRequireTheNbtComponentCount) {
    auto& g = g_hleGxState;
    program(GX_VTXFMT0, {{GX_VA_POS, GX_DIRECT, {GX_POS_XYZ, GX_U8, 0}},
                         {GX_VA_NRM, GX_INDEX16, {GX_NRM_XYZ, GX_S8, 0}}});
    constexpr uint32_t vat = 1u | (GX_S8 << 10) | (1u << 31);
    GxCpDecode::ApplyCpRegWrite(0x70, vat);
    EXPECT_EQ(g.vtxAttrFmt[0][GX_VA_NRM].cnt, GX_NRM_XYZ);
    EXPECT_EQ(GxVtxShadow::FifoVertexBytes(g.vtxDesc, g.vtxAttrFmt[0]), 5u);
    GxCpDecode::ApplyCpRegWrite(0x70, vat | (1u << 9));
    EXPECT_EQ(g.vtxAttrFmt[0][GX_VA_NRM].cnt, GX_NRM_NBT3);
    EXPECT_EQ(GxVtxShadow::FifoVertexBytes(g.vtxDesc, g.vtxAttrFmt[0]), 9u);
}

TEST_F(RuntimeVtxShadowTest, SeparateNormalIndicesSelectTheirOwnVectorWithinEachRecord) {
    auto draw = [&](GXAttrType type, const std::vector<u8>& vertex) {
        reset_runtime();
        program(GX_VTXFMT0, {{GX_VA_POS, GX_DIRECT, {GX_POS_XYZ, GX_U8, 0}},
                             {GX_VA_NBT, type, {GX_NRM_NBT3, GX_S8, 0}}});
        g_hleGxState.vtxArray[GX_VA_NRM] = {kDlBase, 12};
        for (u32 i = 0; i < 36; ++i) Memory::Write8(kDlBase + i, static_cast<u8>(i + 1));
        begin(GX_VTXFMT0, 1);
        GX_HLE_FIFO_WriteBurst(vertex.data(), static_cast<u32>(vertex.size()));
        EXPECT_FALSE(g_hleGxState.inBegin);
        return capture_fifo();
    };
    const auto direct = draw(GX_DIRECT, {1, 2, 3, 13, 14, 15, 4, 5, 6, 31, 32, 33});
    ASSERT_FALSE(direct.empty());
    EXPECT_EQ(draw(GX_INDEX8, {1, 2, 3, 1, 0, 2}), direct);
    EXPECT_EQ(draw(GX_INDEX16, {1, 2, 3, 0, 1, 0, 0, 0, 2}), direct);
}

TEST_F(RuntimeVtxShadowTest, NormalAndColorFormatsIgnoreTheSuppliedShift) {
    program(GX_VTXFMT0, {{GX_VA_NBT, GX_INDEX16, {GX_NRM_NBT, GX_S16, 0}},
                         {GX_VA_CLR0, GX_DIRECT, {GX_CLR_RGBA, GX_RGBA8, 5}}});
    const auto& attrs = g_hleGxState.vtxAttrFmt[0];
    EXPECT_EQ(attrs[GX_VA_NRM].frac, 14u);
    EXPECT_EQ(attrs[GX_VA_CLR0].frac, 0u);
}

TEST_F(RuntimeVtxShadowTest, ClearRestoresDirectPositionsWithoutChangingTheFormat) {
    program(GX_VTXFMT0, {{GX_VA_POS, GX_INDEX16, {GX_POS_XYZ, GX_F32, 0}},
                         {GX_VA_TEX0, GX_DIRECT, {GX_TEX_ST, GX_F32, 0}}});
    Tracker tracker;
    resync(tracker);
    tracker.ClearVtxDesc();
    auto& g = g_hleGxState;
    EXPECT_TRUE(GxVtxShadow::ApplyClearVtxDesc(g.vtxDesc, g.nbtSelected));
    EXPECT_FALSE(GxVtxShadow::ApplyClearVtxDesc(g.vtxDesc, g.nbtSelected));
    EXPECT_EQ(tracker.VtxDesc()[GX_VA_POS], GX_DIRECT);
    EXPECT_EQ(tracker.VtxDesc()[GX_VA_TEX0], GX_NONE);
    tracker.Begin(GX_VTXFMT0, 4);
    begin(GX_VTXFMT0, 4);
    ASSERT_EQ(g.fifoDirectBytesRemaining, 48u);
    fifo_bytes(tracker, cp_lookalike(48), 4);
    EXPECT_FALSE(g.inBegin);
    expect_matches_worker(tracker);
}

TEST_F(RuntimeVtxShadowTest, SettersKeepTheCopyEqualToTheWorker) {
    Tracker tracker;
    resync(tracker);
    const std::vector<std::function<void(GXAttrType(&)[26], VtxAttrFmt(&)[8][26])>> steps{
        [](auto& desc, auto&) { GxVtxShadow::ApplySetVtxDesc(desc, g_hleGxState.nbtSelected, GX_VA_POS, GX_INDEX16); },
        [](auto& desc, auto&) { GxVtxShadow::ApplySetVtxDesc(desc, g_hleGxState.nbtSelected, GX_VA_NBT, GX_INDEX8); },
        [](auto&, auto& fmts) { GxVtxShadow::ApplySetVtxAttrFmt(fmts, 3, GX_VA_NBT, GX_NRM_NBT3, GX_S8, 6); },
        [](auto&, auto& fmts) { GxVtxShadow::ApplySetVtxAttrFmt(fmts, 9, GX_VA_POS, GX_POS_XY, GX_U8, 1); },
        [](auto& desc, auto&) { GxVtxShadow::ApplySetVtxDesc(desc, g_hleGxState.nbtSelected, GX_VA_NULL, GX_DIRECT); },
        [](auto& desc, auto&) { GxVtxShadow::ApplyClearVtxDesc(desc, g_hleGxState.nbtSelected); },
        [](auto& desc, auto&) { GxVtxShadow::ApplySetVtxDesc(desc, g_hleGxState.nbtSelected, GX_VA_TEX7MTXIDX, GX_DIRECT); },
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

TEST_F(RuntimeVtxShadowTest, WholeListCallRequiresAnIdleCommandBoundary) {
    Tracker tracker;
    tracker.Invalidate();
    EXPECT_FALSE(tracker.CanStartListCall(0x40));
    program(GX_VTXFMT0, {{GX_VA_POS, GX_DIRECT, {GX_POS_XYZ, GX_F32, 0}}});
    resync(tracker);
    EXPECT_TRUE(tracker.CanStartListCall(0x40));
    EXPECT_FALSE(tracker.CanStartListCall(0x61));
    tracker.FifoWrite(0x61, 1);
    EXPECT_FALSE(tracker.CanStartListCall(0x40));
    tracker.FifoWrite(0xFE00FFFF, 4);
    EXPECT_TRUE(tracker.CanStartListCall(0x40));
    tracker.Begin(GX_VTXFMT0, 1);
    EXPECT_FALSE(tracker.CanStartListCall(0x40));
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
TEST_F(RuntimeVtxShadowTest, ListCommandsAreFramedLikeTheWorkerWalk) {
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
    // Framed register data is not mistaken for an opcode.
    EXPECT_TRUE(keepsValid({0x61, 0x00, 0x00, 0x00, 0x08}));
    // With no attributes enabled a draw carries no vertex bytes, so a VCD/VAT load right after it
    // is followed, a truncated one or a call is not.
    EXPECT_TRUE(keepsValid({0x90, 0x00, 0x00, 0x08, 0x50, 0x00, 0x00, 0x1A, 0x00}));
    EXPECT_TRUE(keepsValid({0x80, 0x00, 0x05, 0x08, 0x50, 0x00, 0x00, 0x1A, 0x00}));
    EXPECT_FALSE(keepsValid({0x80, 0x00, 0x01, 0x08, 0x50}));
    EXPECT_FALSE(keepsValid({0x61, 0x40, 0x00, 0x00, 0x17, 0x90, 0x00, 0x01, 0x40}));
    EXPECT_FALSE(keepsValid({0x80, 0x00, 0x01, 0x0C}));
    EXPECT_TRUE(keepsValid({0x61, 0x41, 0x00, 0x04, 0xBC, 0x08, 0x50, 0x00, 0x00, 0x1A, 0x00}));
    // Truncated commands count too, a draw header included.
    EXPECT_FALSE(keepsValid({0x61, 0x41, 0x00}));
    EXPECT_FALSE(keepsValid({0x10, 0x00, 0x01, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00}));
    EXPECT_FALSE(keepsValid({0x08}));
    EXPECT_FALSE(keepsValid({0x08, 0x50, 0x00, 0x00, 0x1A}));
    EXPECT_FALSE(keepsValid({0x90, 0x00}));
    // Length alone does not matter while the list can be framed, but an unknown byte with more
    // than the scan limit behind it does.
    EXPECT_TRUE(keepsValid(std::vector<u8>(GxVtxShadow::kMaxScannedListBytes + 1, 0x00)));
    std::vector<u8> unknownThenLong(GxVtxShadow::kMaxScannedListBytes + 1, 0x00);
    unknownThenLong[0] = 0x01;
    EXPECT_FALSE(keepsValid(unknownThenLong));
    unknownThenLong.pop_back();
    EXPECT_TRUE(keepsValid(unknownThenLong));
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

// A draw command of `count` vertices of `vertexBytes`, its payload shaped like VCD loads.
std::vector<u8> ListDraw(u8 opcode, GXVtxFmt vf, u16 count, u32 vertexBytes) {
    std::vector<u8> draw{static_cast<u8>(opcode | vf), static_cast<u8>(count >> 8), static_cast<u8>(count)};
    constexpr u8 kPattern[] = {0x08, 0x50, 0x00, 0x00, 0x7E, 0x00, 0x40, 0x08, 0x70};
    for (u32 i = 0; i < count * vertexBytes; ++i) {
        draw.push_back(kPattern[i % sizeof(kPattern)]);
    }
    return draw;
}

std::vector<u8> CpLoad(u8 reg, u32 value) {
    return {0x08, reg, static_cast<u8>(value >> 24), static_cast<u8>(value >> 16), static_cast<u8>(value >> 8),
            static_cast<u8>(value)};
}

void Append(std::vector<u8>& list, const std::vector<u8>& bytes) { list.insert(list.end(), bytes.begin(), bytes.end()); }

uint32_t ListBytes(const Tracker& tracker, GXVtxFmt vf) {
    uint32_t bytes = 0;
    EXPECT_TRUE(GxVtxShadow::ListVertexBytes(tracker.VtxDesc(), tracker.VtxAttrFmts()[vf], bytes));
    return bytes;
}

TEST_F(RuntimeVtxShadowTest, MetricsCommandLeavesTheNextLoadAtTheCommandBoundary) {
    for (bool useBurst : {false, true}) {
        reset_runtime();
        Tracker tracker;
        resync(tracker);
        EXPECT_FALSE(tracker.CanStartListCall(0x44));
        std::vector<u8> stream{0x44};
        Append(stream, CpLoad(0x50, GX_INDEX8 << 9));
        stream.push_back(0x48);
        if (useBurst) {
            burst(tracker, stream);
        } else {
            fifo_bytes(tracker, stream, 1);
        }
        EXPECT_TRUE(tracker.CanStartListCall(0x40));
        EXPECT_EQ(g_hleGxState.fifoByteCount, 0u);
        EXPECT_EQ(g_hleGxState.vtxDesc[GX_VA_POS], GX_INDEX8);
        EXPECT_EQ(capture_fifo(), (std::vector<u8>{0x48}));
        expect_matches_worker(tracker);
    }
}

TEST_F(RuntimeVtxShadowTest, EmptyDescriptorDrawHasNoPayloadBeforeNextCommand) {
    Tracker tracker;
    resync(tracker);
    auto stream = CpLoad(0x50, 0);
    Append(stream, CpLoad(0x60, 0));
    Append(stream, {GX_TRIANGLES, 0, 3, 0x48});
    Append(stream, CpLoad(0x50, GX_INDEX8 << 9));
    burst(tracker, stream);
    EXPECT_FALSE(g_hleGxState.inBegin);
    EXPECT_EQ(g_hleGxState.fifoByteCount, 0u);
    EXPECT_EQ(g_hleGxState.vtxDesc[GX_VA_POS], GX_INDEX8);
    EXPECT_EQ(capture_fifo(), (std::vector<u8>{0x48}));
    expect_matches_worker(tracker);
}

TEST_F(RuntimeVtxShadowTest, AliasedLoadsReplaceMemoizedCanonicalValues) {
    Tracker tracker;
    resync(tracker);
    const auto setOriginal = [&] {
        burst(tracker, CpLoad(0x50, GX_DIRECT << 9));
        burst(tracker, CpLoad(0x60, 0));
        burst(tracker, CpLoad(0x77, 0));
        burst(tracker, CpLoad(0x87, 0));
        burst(tracker, CpLoad(0x97, 0));
    };
    setOriginal();
    fifo_bytes(tracker, CpLoad(0x51, GX_INDEX16 << 9), 4);
    fifo_bytes(tracker, CpLoad(0x6f, GX_INDEX8), 4);
    fifo_bytes(tracker, CpLoad(0x7f, GX_F32 << 1), 4);
    fifo_bytes(tracker, CpLoad(0x8f, GX_S16 << 1), 4);
    fifo_bytes(tracker, CpLoad(0x9f, 17), 4);
    expect_matches_worker(tracker);
    EXPECT_EQ(tracker.VtxDesc()[GX_VA_POS], GX_INDEX16);
    EXPECT_EQ(tracker.VtxDesc()[GX_VA_TEX0], GX_INDEX8);
    EXPECT_EQ(tracker.VtxAttrFmts()[7][GX_VA_POS].type, GX_F32);
    EXPECT_EQ(tracker.VtxAttrFmts()[7][GX_VA_TEX1].type, GX_S16);
    EXPECT_EQ(tracker.VtxAttrFmts()[7][GX_VA_TEX4].frac, 17u);
    setOriginal();
    expect_matches_worker(tracker);
    EXPECT_EQ(tracker.VtxDesc()[GX_VA_POS], GX_DIRECT);
    EXPECT_EQ(tracker.VtxAttrFmts()[7][GX_VA_POS].type, GX_U8);
}

TEST_F(RuntimeVtxShadowTest, NumericVatFloatEncodingsKeepTheirFullWidthAndColorFormat) {
    Tracker tracker;
    resync(tracker);
    burst(tracker, CpLoad(0x50, GX_DIRECT << 9));
    burst(tracker, CpLoad(0x70, 1u | (5u << 1) | (6u << 10) | (GX_RGBA8 << 14) | (7u << 22)));
    burst(tracker, CpLoad(0x80, (5u << 1) | (6u << 10) | (7u << 19) | (5u << 28)));
    burst(tracker, CpLoad(0x90, 19u | (6u << 6) | (7u << 15) | (5u << 24)));
    expect_matches_worker(tracker);
    const auto& attrs = tracker.VtxAttrFmts()[0];
    EXPECT_EQ(attrs[GX_VA_POS].type, GX_F32);
    EXPECT_EQ(attrs[GX_VA_NRM].type, GX_F32);
    EXPECT_EQ(attrs[GX_VA_CLR0].type, GX_RGBA8);
    for (int tex = GX_VA_TEX0; tex <= GX_VA_TEX7; ++tex) EXPECT_EQ(attrs[tex].type, GX_F32);
    EXPECT_EQ(attrs[GX_VA_TEX4].frac, 19u);
    ASSERT_EQ(ListBytes(tracker, GX_VTXFMT0), 12u);
    auto stream = ListDraw(GX_TRIANGLES, GX_VTXFMT0, 3, 12);
    Append(stream, CpLoad(0x50, GX_INDEX16 << 9));
    fifo_bytes(tracker, stream, 4);
    EXPECT_EQ(g_hleGxState.fifoByteCount, 0u);
    EXPECT_EQ(g_hleGxState.vtxDesc[GX_VA_POS], GX_INDEX16);
    expect_matches_worker(tracker);
}

TEST_F(RuntimeVtxShadowTest, ListDrawsAreFramedLikeTheWorker) {
    // For these layouts the FIFO parser sizes a raw draw's vertices as every display-list path
    // does, so parsing the list's bytes shows where each of its commands really starts. Every
    // payload is shaped like VCD loads and list calls, and the layout changes between draws.
    for (size_t layout = 0; layout < kLayouts.size(); ++layout) {
        for (u16 bigCount : {u16{2}, u16{1500}}) {
            SCOPED_TRACE(testing::Message() << "layout " << layout << " big draw " << bigCount);
            reset_runtime();
            program(GX_VTXFMT1, kLayouts[layout]);
            Tracker tracker;
            resync(tracker);
            for (GXVtxFmt vf : {GX_VTXFMT1, GX_VTXFMT2}) {
                ASSERT_EQ(GxVtxShadow::FifoVertexBytes(tracker.VtxDesc(), tracker.VtxAttrFmts()[vf]),
                          ListBytes(tracker, vf));
            }
            std::vector<u8> list;
            Append(list, ListDraw(GxCmd::GX_DRAW_TRIANGLES_CMD, GX_VTXFMT1, 3, ListBytes(tracker, GX_VTXFMT1)));
            Append(list, ListDraw(GxCmd::GX_DRAW_QUADS_CMD, GX_VTXFMT2, bigCount, ListBytes(tracker, GX_VTXFMT2)));
            // Position direct and nothing else in VCD_LO, then s16 positions for format 1.
            Tracker sizes;
            sizes.Resync(tracker.VtxDesc(), tracker.VtxAttrFmts(), true);
            const std::vector<u8> vcd = CpLoad(0x50, static_cast<u32>(GX_DIRECT) << 9);
            const std::vector<u8> vat = CpLoad(0x71, 1u | (static_cast<u32>(GX_S16) << 1));
            Append(list, vcd);
            sizes.CallDisplayList(vcd.data(), static_cast<u32>(vcd.size()));
            Append(list, ListDraw(GxCmd::GX_DRAW_TRIANGLE_STRIP_CMD, GX_VTXFMT1, 2, ListBytes(sizes, GX_VTXFMT1)));
            Append(list, vat);
            sizes.CallDisplayList(vat.data(), static_cast<u32>(vat.size()));
            Append(list, ListDraw(GxCmd::GX_DRAW_TRIANGLE_FAN_CMD, GX_VTXFMT1, 4, ListBytes(sizes, GX_VTXFMT1)));
            Append(list, ListDraw(GxCmd::GX_DRAW_POINTS_CMD, GX_VTXFMT2, 1, ListBytes(sizes, GX_VTXFMT2)));
            Append(list, CpLoad(0x60, static_cast<u32>(GX_INDEX8) << 2));
            list.push_back(GxCmd::GX_NOP_CMD);
            ASSERT_EQ(bigCount > 2, list.size() > GxVtxShadow::kMaxScannedListBytes);

            tracker.CallDisplayList(list.data(), static_cast<u32>(list.size()));
            GX_HLE_FIFO_WriteBurst(list.data(), static_cast<u32>(list.size()));
            EXPECT_FALSE(g_hleGxState.inBegin);
            EXPECT_EQ(g_hleGxState.fifoByteCount, 0u);
            EXPECT_EQ(g_hleGxState.vtxDesc[GX_VA_POS], GX_DIRECT);
            EXPECT_EQ(g_hleGxState.vtxDesc[GX_VA_TEX1], GX_INDEX8);
            EXPECT_EQ(g_hleGxState.vtxAttrFmt[GX_VTXFMT1][GX_VA_POS].type, GX_S16);
            expect_matches_worker(tracker);
        }
    }
}

TEST_F(RuntimeVtxShadowTest, ListDrawsThePathsSizeDifferentlyAreNotFramed) {
    // The index scan sizes a matrix index as one byte whatever its type; the walks size a
    // GX_INDEX16 one as two bytes and an invalid one as none.
    for (u32 type : {static_cast<u32>(GX_INDEX16), 6u}) {
        SCOPED_TRACE(testing::Message() << "matrix index type " << type);
        reset_runtime();
        program(GX_VTXFMT0, {{GX_VA_POS, GX_DIRECT, {GX_POS_XYZ, GX_U8, 0}}});
        GxVtxShadow::ApplySetVtxDesc(g_hleGxState.vtxDesc, g_hleGxState.nbtSelected, GX_VA_TEX2MTXIDX, type);
        const auto keepsValid = [](const std::vector<u8>& list) {
            Tracker tracker;
            resync(tracker);
            tracker.CallDisplayList(list.data(), static_cast<u32>(list.size()));
            return tracker.Valid();
        };
        uint32_t bytes = 0;
        EXPECT_FALSE(GxVtxShadow::ListVertexBytes(g_hleGxState.vtxDesc, g_hleGxState.vtxAttrFmt[0], bytes));
        // Nothing after the draw could be a VCD/VAT load or a call under any framing...
        EXPECT_TRUE(keepsValid({0x90, 0x00, 0x01, 0x01, 0x02, 0x03, 0x04, 0x61, 0x4F, 0x00, 0x00, 0x00}));
        // ...but here it could.
        EXPECT_FALSE(keepsValid({0x90, 0x00, 0x01, 0x01, 0x02, 0x03, 0x04, 0x08, 0x50, 0x00, 0x00, 0x02, 0x00}));
        EXPECT_FALSE(keepsValid({0x90, 0x00, 0x01, 0x01, 0x02, 0x03, 0x40}));
        // A VCD/VAT load ahead of the draw is still followed.
        Tracker tracker;
        resync(tracker);
        const std::vector<u8> list{0x08, 0x50, 0x00, 0x00, 0x02, 0x00, 0x90, 0x00, 0x01, 0x01, 0x02, 0x03};
        tracker.CallDisplayList(list.data(), static_cast<u32>(list.size()));
        GxCpDecode::ApplyCpRegWrite(0x50, 0x200);
        expect_matches_worker(tracker);
    }
    // A GX_INDEX8 or GX_DIRECT matrix index is one byte on every path.
    reset_runtime();
    program(GX_VTXFMT0, {{GX_VA_PNMTXIDX, GX_DIRECT, {}},
                         {GX_VA_TEX0MTXIDX, GX_INDEX8, {}},
                         {GX_VA_POS, GX_DIRECT, {GX_POS_XYZ, GX_U8, 0}}});
    uint32_t bytes = 0;
    EXPECT_TRUE(GxVtxShadow::ListVertexBytes(g_hleGxState.vtxDesc, g_hleGxState.vtxAttrFmt[0], bytes));
    EXPECT_EQ(bytes, 5u);
}

TEST_F(RuntimeVtxShadowTest, ListDrawsCutShortOrFollowedByUnknownBytes) {
    program(GX_VTXFMT0, {{GX_VA_POS, GX_DIRECT, {GX_POS_XYZ, GX_U8, 0}}});
    const auto keepsValid = [](const std::vector<u8>& list) {
        Tracker tracker;
        resync(tracker);
        tracker.CallDisplayList(list.data(), static_cast<u32>(list.size()));
        return tracker.Valid();
    };
    // Whole draws of three-byte vertices.
    EXPECT_TRUE(keepsValid({0x90, 0x00, 0x02, 0x08, 0x50, 0x00, 0x08, 0x70, 0x40}));
    // A payload cut short ends the walk on every path; the copy does not vouch for it.
    EXPECT_FALSE(keepsValid({0x90, 0x00, 0x02, 0x01, 0x02, 0x03, 0x04, 0x05}));
    EXPECT_FALSE(keepsValid({0x90, 0x00}));
    // Past an unknown byte only the bytes count.
    EXPECT_TRUE(keepsValid({0x90, 0x00, 0x01, 0x08, 0x50, 0x00, 0x01, 0x61, 0x4F, 0x00, 0x00, 0x00}));
    EXPECT_FALSE(keepsValid({0x90, 0x00, 0x01, 0x08, 0x50, 0x00, 0x01, 0x08, 0x50, 0x00, 0x00, 0x02, 0x00}));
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

TEST_F(RuntimeVtxShadowTest, MetricsDrawListTracksLiveBytesOnReplay) {
    program(GX_VTXFMT0, {{GX_VA_POS, GX_DIRECT, {GX_POS_XYZ, GX_U8, 0}}});
    Tracker tracker;
    resync(tracker);
    const uint32_t addr = PlaceList(0x500, {0x44, GX_TRIANGLES, 0, 0, 0, 0, 0, 0, 0, 0});
    GxGuestWrite::NotifyWrite(addr, 10);
    const auto call = [&] {
        tracker.CallGuestDisplayList(addr, 10);
        GX__CallDisplayList(addr, 10);
        expect_matches_worker(tracker);
    };
    call();
    // the interpreter sees this edit even without a write notification.
    PlaceList(0x504, CpLoad(0x50, GX_INDEX8 << 9));
    call();
    EXPECT_EQ(tracker.VtxDesc()[GX_VA_POS], GX_INDEX8);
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
    fifo(tracker, 0x40, 1);
    fifo(tracker, shapeAddr, 4);
    fifo(tracker, 0, 4);
    fifo(tracker, 0x40, 1);
    fifo(tracker, 0, 4);
    fifo(tracker, static_cast<u32>(shape.size()), 4);
    expect_matches_worker(tracker);
    fifo(tracker, 0x61, 1);
    fifo(tracker, 0x41000000, 4);
    expect_matches_worker(tracker);
    fifo(tracker, 0x47, 1);
    fifo(tracker, shapeAddr >> 16, 2);
    fifo(tracker, shapeAddr & 0xFFFF, 2);
    fifo(tracker, static_cast<u32>(shape.size()), 4);
    expect_matches_worker(tracker);
    EXPECT_EQ(tracker.VtxDesc()[GX_VA_NRM], GX_INDEX16);
    burst(tracker, CallDlPacket(shapeAddr, static_cast<u32>(shape.size())));
    expect_matches_worker(tracker);
    // A VCD load past a draw is followed too, once the draw is framed.
    const std::vector<u8> primitives{0x90, 0x00, 0x00, 0x08, 0x50, 0x00, 0x00, 0x1A, 0x00};
    burst(tracker, CallDlPacket(PlaceList(0x300, primitives), static_cast<u32>(primitives.size())));
    expect_matches_worker(tracker);
    // A call nested in a list is not.
    const std::vector<u8> nested{0x40, 0x80, 0x00, 0x13, 0x00, 0x00, 0x00, 0x00, 0x08};
    burst(tracker, CallDlPacket(PlaceList(0x400, nested), static_cast<u32>(nested.size())));
    EXPECT_FALSE(tracker.Valid());
}

TEST_F(RuntimeVtxShadowTest, RememberedListsAreReadAgainOnceTheyMayFrameDifferently) {
    // Two vertices of three bytes: framed to its end with that layout, cut short with a longer one.
    const std::vector<u8> draw{0x90, 0x00, 0x02, 0x08, 0x50, 0x00, 0x00, 0x7E, 0x00};
    const uint32_t addr = PlaceList(0x500, draw);
    const auto size = static_cast<u32>(draw.size());
    const auto call = [&](Tracker& tracker) { tracker.CallGuestDisplayList(addr, size); };
    program(GX_VTXFMT0, {{GX_VA_POS, GX_DIRECT, {GX_POS_XYZ, GX_U8, 0}}});
    Tracker tracker;
    resync(tracker);
    call(tracker);
    call(tracker);
    expect_matches_worker(tracker);

    // Bytes rewritten without a write notification are, by that contract, the bytes remembered...
    PlaceList(0x500, {0x90, 0x00, 0x03, 0x08, 0x50, 0x00, 0x00, 0x7E, 0x00});
    call(tracker);
    expect_matches_worker(tracker);
    // ...and with one they are read again: three vertices do not fit.
    GxGuestWrite::NotifyWrite(addr, size);
    call(tracker);
    EXPECT_FALSE(tracker.Valid());
    PlaceList(0x500, draw);
    GxGuestWrite::NotifyWrite(addr, size);

    // Every way the tables can change makes the copy size the draw again, and a colour makes it
    // seven bytes: the list is cut short.
    const std::vector<std::function<void(Tracker&)>> lengthenings{
        [](Tracker& t) {
            t.SetVtxDesc(GX_VA_CLR0, GX_DIRECT);
            GxVtxShadow::ApplySetVtxDesc(g_hleGxState.vtxDesc, g_hleGxState.nbtSelected, GX_VA_CLR0, GX_DIRECT);
        },
        [](Tracker& t) { fifo_bytes(t, CpLoad(0x50, (GX_DIRECT << 9) | (GX_DIRECT << 13)), 1); },
        [](Tracker& t) {
            const auto vcd = CpLoad(0x50, (GX_DIRECT << 9) | (GX_DIRECT << 13));
            t.CallGuestDisplayList(PlaceList(0x600, vcd), static_cast<u32>(vcd.size()));
            GxCpDecode::ApplyCpRegWrite(0x50, (GX_DIRECT << 9) | (GX_DIRECT << 13));
        },
        [](Tracker& t) {
            t.SetVtxAttrFmt(GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_F32, 0);
            GxVtxShadow::ApplySetVtxAttrFmt(g_hleGxState.vtxAttrFmt, GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_F32, 0);
        },
    };
    for (size_t i = 0; i < lengthenings.size(); ++i) {
        SCOPED_TRACE(testing::Message() << "change " << i);
        reset_runtime();
        program(GX_VTXFMT0, {{GX_VA_POS, GX_DIRECT, {GX_POS_XYZ, GX_U8, 0}}});
        g_hleGxState.vtxAttrFmt[GX_VTXFMT0][GX_VA_CLR0] = {GX_CLR_RGBA, GX_RGBA8, 0};
        Tracker changed;
        resync(changed);
        call(changed);
        // The list is remembered again here (same bytes, write generation unchanged).
        call(changed);
        expect_matches_worker(changed);
        lengthenings[i](changed);
        expect_matches_worker(changed);
        call(changed);
        EXPECT_FALSE(changed.Valid());
    }
    // A resync to a longer layout too.
    reset_runtime();
    program(GX_VTXFMT0, {{GX_VA_POS, GX_DIRECT, {GX_POS_XYZ, GX_U8, 0}}});
    Tracker resynced;
    resync(resynced);
    call(resynced);
    GxVtxShadow::ApplySetVtxDesc(g_hleGxState.vtxDesc, g_hleGxState.nbtSelected, GX_VA_TEX0, GX_INDEX16);
    resync(resynced);
    call(resynced);
    EXPECT_FALSE(resynced.Valid());
}

TEST_F(RuntimeVtxShadowTest, RememberedListsAreReadAgainOnAnyLayoutChange) {
    // The worker's list cache keys on the whole layout, so a change to a format the list does not
    // draw with makes it read the bytes again. The copy has to as well, or it misses a load the
    // bytes gained without a write notification.
    const std::vector<u8> draw{0x90, 0x00, 0x01, 0x00, 0x00, 0x00};
    const uint32_t addr = PlaceList(0x500, draw);
    const auto size = static_cast<u32>(draw.size());
    program(GX_VTXFMT0, {{GX_VA_POS, GX_DIRECT, {GX_POS_XYZ, GX_U8, 0}}});
    Tracker tracker;
    resync(tracker);
    tracker.CallGuestDisplayList(addr, size);
    tracker.CallGuestDisplayList(addr, size);
    ASSERT_TRUE(tracker.Valid());

    const auto load = CpLoad(0x50, GX_INDEX8 << 9);
    ASSERT_EQ(load.size(), draw.size());
    PlaceList(0x500, load);
    tracker.SetVtxAttrFmt(GX_VTXFMT1, GX_VA_POS, GX_POS_XYZ, GX_U8, 1);
    tracker.CallGuestDisplayList(addr, size);
    ASSERT_TRUE(tracker.Valid());
    EXPECT_EQ(tracker.VtxDesc()[GX_VA_POS], GX_INDEX8);
}

TEST_F(RuntimeVtxShadowTest, RememberedLoadListsApplyTheirLoadsAgain) {
    program(GX_VTXFMT0, {{GX_VA_POS, GX_DIRECT, {GX_POS_XYZ, GX_U8, 0}}});
    std::vector<u8> loads;
    Append(loads, CpLoad(0x50, static_cast<u32>(GX_INDEX16) << 9));
    Append(loads, CpLoad(0xA0, 0x00123400));
    Append(loads, CpLoad(0x70, 1u | (static_cast<u32>(GX_S16) << 1) | (3u << 4)));
    loads.push_back(0x00);
    const uint32_t addr = PlaceList(0x700, loads);
    const auto size = static_cast<u32>(loads.size());
    Tracker tracker;
    resync(tracker);
    for (int round = 0; round < 3; ++round) {
        SCOPED_TRACE(testing::Message() << "round " << round);
        // The game puts the layout back between calls.
        tracker.SetVtxDesc(GX_VA_POS, GX_DIRECT);
        tracker.SetVtxAttrFmt(GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_U8, 0);
        GxVtxShadow::ApplySetVtxDesc(g_hleGxState.vtxDesc, g_hleGxState.nbtSelected, GX_VA_POS, GX_DIRECT);
        GxVtxShadow::ApplySetVtxAttrFmt(g_hleGxState.vtxAttrFmt, GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_U8, 0);
        expect_matches_worker(tracker);
        tracker.CallGuestDisplayList(addr, size);
        GxCpDecode::ApplyCpRegWrite(0x50, static_cast<u32>(GX_INDEX16) << 9);
        GxCpDecode::ApplyCpRegWrite(0x70, 1u | (static_cast<u32>(GX_S16) << 1) | (3u << 4));
        expect_matches_worker(tracker);
        EXPECT_EQ(tracker.VtxDesc()[GX_VA_POS], GX_INDEX16);
        EXPECT_EQ(tracker.VtxAttrFmts()[GX_VTXFMT0][GX_VA_POS].frac, 3u);
    }
    // Called with a primitive open, the loads would change how the rest of it is framed.
    tracker.SetVtxDesc(GX_VA_POS, GX_DIRECT);
    GxVtxShadow::ApplySetVtxDesc(g_hleGxState.vtxDesc, g_hleGxState.nbtSelected, GX_VA_POS, GX_DIRECT);
    begin(GX_VTXFMT0, 1);
    tracker.Begin(GX_VTXFMT0, 1);
    ASSERT_GT(tracker.PayloadBytes(), 0u);
    tracker.CallGuestDisplayList(addr, size);
    EXPECT_FALSE(tracker.Valid());
}

TEST_F(RuntimeVtxShadowTest, RememberedListsWithoutDrawsAreComparedByTheirBytes) {
    // The worker reads a list without draws again on every call, so the copy does too: a VCD load
    // written into an all-NOP list without a write notification is applied.
    program(GX_VTXFMT0, {{GX_VA_POS, GX_DIRECT, {GX_POS_XYZ, GX_U8, 0}}});
    const std::vector<u8> nops(32, 0x00);
    const uint32_t addr = PlaceList(0x800, nops);
    Tracker tracker;
    resync(tracker);
    tracker.CallGuestDisplayList(addr, 32);
    tracker.CallGuestDisplayList(addr, 32);
    expect_matches_worker(tracker);
    std::vector<u8> loads;
    Append(loads, CpLoad(0x50, static_cast<u32>(GX_INDEX8) << 9));
    loads.resize(32, 0x00);
    PlaceList(0x800, loads);
    tracker.CallGuestDisplayList(addr, 32);
    GxCpDecode::ApplyCpRegWrite(0x50, static_cast<u32>(GX_INDEX8) << 9);
    EXPECT_TRUE(tracker.Valid());
    EXPECT_EQ(tracker.VtxDesc()[GX_VA_POS], GX_INDEX8);
    expect_matches_worker(tracker);
    // Put back, the list is remembered again by its bytes, whatever the write generation says.
    PlaceList(0x800, nops);
    GxGuestWrite::NotifyWrite(addr, 32);
    tracker.CallGuestDisplayList(addr, 32);
    expect_matches_worker(tracker);
}

TEST_F(RuntimeVtxShadowTest, GatherPipeListIsReadWhenTheLengthArrives) {
    Tracker tracker;
    resync(tracker);
    constexpr u32 size = 128;
    const uint32_t addr = PlaceList(0x800, std::vector<u8>(size, 0));
    tracker.CallGuestDisplayList(addr, size);
    fifo(tracker, 0x40, 1);
    fifo(tracker, addr, 4);
    auto load = CpLoad(0x50, static_cast<u32>(GX_INDEX16) << 9);
    load.resize(size, 0);
    PlaceList(0x800, load);
    fifo(tracker, size, 4);
    expect_matches_worker(tracker);
    EXPECT_EQ(tracker.VtxDesc()[GX_VA_POS], GX_INDEX16);
}

TEST_F(RuntimeVtxShadowTest, ChangingListOrderAndEvictionsKeepAllMemoizedLoads) {
    // The first three lists map to one two-way set. Each fills every CP write slot.
    struct List {
        u32 offset, size;
    };
    constexpr List lists[]{{0, 128}, {0x180, 76}, {0x2E0, 199}, {0x400, 64}};
    const auto place = [&](u32 index, u32 fraction) {
        std::vector<u8> bytes;
        for (u32 vf = 0; vf < GxVtxShadow::kMaxListMemoWrites; ++vf) {
            Append(bytes, CpLoad(static_cast<u8>(0x70 + vf), 1u | ((fraction + vf) << 4)));
        }
        bytes.resize(lists[index].size);
        PlaceList(lists[index].offset, bytes);
    };
    for (u32 index = 0; index < 4; ++index) place(index, index);
    Tracker tracker;
    resync(tracker);
    const auto call = [&](u32 index, u32 fraction) {
        tracker.CallGuestDisplayList(kDlBase + lists[index].offset, lists[index].size);
        ASSERT_TRUE(tracker.Valid());
        for (u32 vf = 0; vf < GxVtxShadow::kMaxListMemoWrites; ++vf) {
            EXPECT_EQ(tracker.VtxAttrFmts()[vf][GX_VA_POS].frac, fraction + vf);
        }
    };
    for (u32 index : {0u, 3u, 1u, 3u, 0u, 3u, 1u, 2u, 0u, 1u, 3u, 2u}) call(index, index);
    place(3, 10);
    call(3, 10);
}

TEST_F(RuntimeVtxShadowTest, LongXfLoadsEndWhereTheParserEndsThem) {
    // A 3x4 matrix load, its data shaped like VCD loads, then a real one, word by word and in
    // bursts split inside the matrix.
    std::vector<u8> stream{0x10, 0x00, 0x0B, 0x00, 0x00};
    for (u32 word = 0; word < 12; ++word) {
        Append(stream, {0x08, 0x50, 0x00, 0x00});
    }
    Append(stream, CpLoad(0x50, static_cast<u32>(GX_INDEX8) << 9));
    for (u32 split : {0u, 3u, 7u, 30u}) {
        SCOPED_TRACE(testing::Message() << "split " << split);
        reset_runtime();
        program(GX_VTXFMT0, {{GX_VA_POS, GX_DIRECT, {GX_POS_XYZ, GX_F32, 0}}});
        Tracker tracker;
        resync(tracker);
        if (split == 0) {
            fifo_bytes(tracker, stream, 4);
        } else {
            burst(tracker, std::vector<u8>(stream.begin(), stream.begin() + split));
            burst(tracker, std::vector<u8>(stream.begin() + split, stream.end()));
        }
        EXPECT_EQ(g_hleGxState.fifoByteCount, 0u);
        EXPECT_EQ(g_hleGxState.vtxDesc[GX_VA_POS], GX_INDEX8);
        expect_matches_worker(tracker);
    }
}

TEST_F(RuntimeVtxShadowTest, XfLoadsLongerThanTheParserBufferInvalidate) {
    // A split XF load the parser cannot buffer whole: it drops it, then reads the rest as commands.
    const u32 words = GxVtxShadow::kFifoParserBufferBytes / 4;
    std::vector<u8> stream{0x10, static_cast<u8>((words - 1) >> 8), static_cast<u8>(words - 1), 0x00, 0x00};
    for (u32 word = 0; word < words; ++word) {
        Append(stream, {0x08, 0x50, 0x00, 0x00});
    }
    program(GX_VTXFMT0, {{GX_VA_POS, GX_DIRECT, {GX_POS_XYZ, GX_F32, 0}}});
    Tracker tracker;
    resync(tracker);
    fifo_bytes(tracker, stream, 4);
    EXPECT_FALSE(tracker.Valid());

    // The longest load the parser still buffers keeps the copy valid.
    const u32 fits = (GxVtxShadow::kFifoParserBufferBytes - 3 - 5) / 4;
    std::vector<u8> shorter{0x10, static_cast<u8>((fits - 1) >> 8), static_cast<u8>(fits - 1), 0x00, 0x00};
    for (u32 word = 0; word < fits; ++word) {
        Append(shorter, {0x08, 0x50, 0x00, 0x00});
    }
    reset_runtime();
    program(GX_VTXFMT0, {{GX_VA_POS, GX_DIRECT, {GX_POS_XYZ, GX_F32, 0}}});
    resync(tracker);
    fifo_bytes(tracker, shorter, 4);
    EXPECT_TRUE(tracker.Valid());
    EXPECT_EQ(g_hleGxState.fifoByteCount, 0u);
    expect_matches_worker(tracker);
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
TEST_F(RuntimeVtxShadowTest, RememberedListsFollowEveryRowOfTheLayout) {
    // A remembered draw list is read again after any write to any row of the tables, however it
    // is written, and is remembered again once the layout is back to the one it was stored with.
    // Every write below leaves format 0's vertex at five bytes, so only the layout key can tell.
    const std::vector<u8> draw{0x90, 0x00, 0x01, 0x01, 0x02, 0x03, 0x04, 0x05};
    std::vector<u8> load = CpLoad(0x50, (static_cast<u32>(GX_INDEX8) << 9) | (static_cast<u32>(GX_DIRECT) << 13));
    load.resize(draw.size(), 0x00);
    const uint32_t addr = PlaceList(0x500, draw);
    const auto size = static_cast<u32>(draw.size());
    const std::vector<Attr> layout{{GX_VA_POS, GX_DIRECT, {GX_POS_XYZ, GX_U8, 0}},
                                   {GX_VA_CLR0, GX_DIRECT, {GX_CLR_RGB, GX_RGB565, 0}}};

    // A load of each register family, as a changed and an original value. VCD_LO switches colour 0
    // between direct RGB565 and indexed16 (two bytes either way). The VAT_A values keep colour 0
    // RGB565 and position xyz u8 and change the position's fraction; VAT_B and VAT_C change a
    // texture coordinate's fraction in formats the list does not draw with.
    struct Row {
        u8 reg;
        u32 changed;
        u32 original;
    };
    const u32 vcdDirect = (static_cast<u32>(GX_DIRECT) << 9) | (static_cast<u32>(GX_DIRECT) << 13);
    const u32 vcdIndexed = (static_cast<u32>(GX_DIRECT) << 9) | (static_cast<u32>(GX_INDEX16) << 13);
    const std::vector<Row> rows{{0x50, vcdIndexed, vcdDirect},
                                {0x70, 1u | (3u << 4), 1u},
                                {0x75, 1u | (3u << 4), 1u},
                                {0x83, 1u | (5u << 4), 1u},
                                {0x96, 4u, 0u}};

    struct Way {
        const char* name;
        std::function<void(Tracker&, const Row&, bool changed)> write;
    };
    // The fixture's guest RAM ends at offset 0x1000.
    uint32_t listOffset = 0xA00;
    std::vector<std::pair<u32, uint32_t>> remembered;
    const std::vector<Way> ways{
        {"setter",
         [](Tracker& t, const Row& row, bool changed) {
             // The setters write the same row: the descriptor, or the register's format.
             if (row.reg == 0x50) {
                 t.SetVtxDesc(GX_VA_CLR0, changed ? GX_INDEX16 : GX_DIRECT);
             } else {
                 t.SetVtxAttrFmt(row.reg & 0x0Fu, GX_VA_TEX7, GX_TEX_ST, GX_U8, changed ? 9u : 0u);
             }
         }},
        {"gather pipe",
         [](Tracker& t, const Row& row, bool changed) { burst(t, CpLoad(row.reg, changed ? row.changed : row.original)); }},
        {"list",
         [&listOffset](Tracker& t, const Row& row, bool changed) {
             const auto list = CpLoad(row.reg, changed ? row.changed : row.original);
             listOffset += 0x10;
             t.CallGuestDisplayList(PlaceList(listOffset, list), static_cast<u32>(list.size()));
         }},
        {"remembered list",
         [&remembered](Tracker& t, const Row& row, bool changed) {
             // One list per load, so all but its first call replay it.
             const u32 value = changed ? row.changed : row.original;
             const u32 key = (static_cast<u32>(row.reg) << 24) ^ value;
             auto it = std::find_if(remembered.begin(), remembered.end(), [key](const auto& e) { return e.first == key; });
             if (it == remembered.end()) {
                 const auto list = CpLoad(row.reg, value);
                 remembered.emplace_back(key, PlaceList(0xC00 + 0x10u * static_cast<u32>(remembered.size()), list));
                 it = remembered.end() - 1;
             }
             t.CallGuestDisplayList(it->second, 6);
         }},
    };
    for (const auto& row : rows) {
        for (const auto& way : ways) {
            SCOPED_TRACE(testing::Message() << "row 0x" << std::hex << static_cast<u32>(row.reg) << " " << way.name);
            reset_runtime();
            PlaceList(0x500, draw);
            program(GX_VTXFMT0, layout);
            Tracker tracker;
            resync(tracker);
            way.write(tracker, row, true);
            way.write(tracker, row, false);
            tracker.CallGuestDisplayList(addr, size);
            tracker.CallGuestDisplayList(addr, size);
            ASSERT_TRUE(tracker.Valid());

            // Changed and put back: the bytes rewritten without a notification are not read.
            way.write(tracker, row, true);
            way.write(tracker, row, false);
            PlaceList(0x500, load);
            tracker.CallGuestDisplayList(addr, size);
            ASSERT_TRUE(tracker.Valid());
            EXPECT_EQ(tracker.VtxDesc()[GX_VA_POS], GX_DIRECT);

            // Changed: they are, and the load they now hold is applied.
            way.write(tracker, row, true);
            tracker.CallGuestDisplayList(addr, size);
            ASSERT_TRUE(tracker.Valid());
            EXPECT_EQ(tracker.VtxDesc()[GX_VA_POS], GX_INDEX8);
        }
    }

    // A resync to tables that differ in a row the list does not draw with.
    reset_runtime();
    PlaceList(0x500, draw);
    program(GX_VTXFMT0, layout);
    Tracker resynced;
    resync(resynced);
    resynced.CallGuestDisplayList(addr, size);
    resync(resynced);
    PlaceList(0x500, load);
    resynced.CallGuestDisplayList(addr, size);
    EXPECT_EQ(resynced.VtxDesc()[GX_VA_POS], GX_DIRECT);
    PlaceList(0x500, draw);
    resynced.CallGuestDisplayList(addr, size);
    GxVtxShadow::ApplySetVtxAttrFmt(g_hleGxState.vtxAttrFmt, GX_VTXFMT7, GX_VA_TEX0, GX_TEX_ST, GX_S16, 7);
    resync(resynced);
    PlaceList(0x500, load);
    resynced.CallGuestDisplayList(addr, size);
    ASSERT_TRUE(resynced.Valid());
    EXPECT_EQ(resynced.VtxDesc()[GX_VA_POS], GX_INDEX8);
}
TEST_F(RuntimeVtxShadowTest, BurstsSplitAnywhereFrameLikeTheParser) {
    // Every kind of command the copy frames, as one burst and split at every byte: whole commands
    // inside a burst are framed in place, the rest byte by byte, and both have to agree with the
    // parser. The list call loads a VCD, the raw draw's payload is shaped like VCD loads.
    const std::vector<u8> listLoad = CpLoad(0x50, (static_cast<u32>(GX_DIRECT) << 9) | (static_cast<u32>(GX_DIRECT) << 13));
    std::vector<u8> stream{0x00, 0x48};
    Append(stream, {0x61, 0x40, 0x00, 0x00, 0x17});
    Append(stream, {0x10, 0x00, 0x01, 0x10, 0x00, 0x08, 0x50, 0x00, 0x00, 0x08, 0x50, 0x00, 0x00});
    Append(stream, {0x20, 0x00, 0x05, 0xB0, 0x00});
    Append(stream, CpLoad(0x50, static_cast<u32>(GX_DIRECT) << 9));
    Append(stream, CpLoad(0x70, 1u | (static_cast<u32>(GX_S16) << 1) | (2u << 4)));
    Append(stream, CpLoad(0xA0, 0x00123400));
    Append(stream, {static_cast<u8>(0x90 | GX_VTXFMT0), 0x00, 0x02});
    Append(stream, cp_lookalike(12));
    Append(stream, {static_cast<u8>(0x98 | GX_VTXFMT0), 0x00, 0x00});
    const size_t callAt = stream.size();
    Append(stream, CallDlPacket(0, static_cast<u32>(listLoad.size())));
    Append(stream, CpLoad(0x60, static_cast<u32>(GX_INDEX8) << 2));
    for (size_t split = 0; split <= stream.size(); ++split) {
        SCOPED_TRACE(testing::Message() << "split " << split);
        reset_runtime();
        auto bytes = stream;
        BigEndian::Write32(bytes.data() + callAt + 1, PlaceList(0x900, listLoad));
        program(GX_VTXFMT0, {{GX_VA_POS, GX_DIRECT, {GX_POS_XYZ, GX_U8, 0}}});
        Tracker tracker;
        resync(tracker);
        if (split != 0) {
            burst(tracker, std::vector<u8>(bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(split)));
        }
        if (split != bytes.size()) {
            burst(tracker, std::vector<u8>(bytes.begin() + static_cast<std::ptrdiff_t>(split), bytes.end()));
        }
        // The fixture forwards list calls to Aurora only, so the list's load is applied here.
        GxCpDecode::ApplyCpRegWrite(0x50, (static_cast<u32>(GX_DIRECT) << 9) | (static_cast<u32>(GX_DIRECT) << 13));
        EXPECT_EQ(g_hleGxState.fifoByteCount, 0u);
        EXPECT_FALSE(g_hleGxState.inBegin);
        EXPECT_EQ(tracker.PayloadBytes(), 0u);
        expect_matches_worker(tracker);
        EXPECT_EQ(tracker.VtxDesc()[GX_VA_CLR0], GX_DIRECT);
        EXPECT_EQ(tracker.VtxDesc()[GX_VA_TEX1], GX_INDEX8);
        EXPECT_EQ(tracker.VtxAttrFmts()[GX_VTXFMT0][GX_VA_POS].type, GX_S16);
    }

    // The same stream as gather-pipe writes of mixed widths, which straddle command boundaries.
    const std::vector<std::vector<u32>> widthPatterns{
        {4}, {2}, {1}, {1, 4}, {4, 2, 1}, {2, 4, 4, 1}, {4, 4, 4, 2}, {1, 2, 2, 4, 4}, {1, 4, 4}};
    for (const auto& widths : widthPatterns) {
        SCOPED_TRACE(testing::Message() << "widths from " << widths.front() << " of " << widths.size());
        reset_runtime();
        auto bytes = stream;
        BigEndian::Write32(bytes.data() + callAt + 1, PlaceList(0x900, listLoad));
        program(GX_VTXFMT0, {{GX_VA_POS, GX_DIRECT, {GX_POS_XYZ, GX_U8, 0}}});
        Tracker tracker;
        resync(tracker);
        size_t pos = 0;
        for (size_t n = 0; pos < bytes.size(); ++n) {
            const u32 width = std::min<u32>(widths[n % widths.size()], static_cast<u32>(bytes.size() - pos));
            const u32 use = width == 3 ? 2u : width;
            u32 value = 0;
            for (u32 k = 0; k < use; ++k) {
                value = (value << 8) | bytes[pos + k];
            }
            fifo(tracker, value, use);
            pos += use;
        }
        GxCpDecode::ApplyCpRegWrite(0x50, (static_cast<u32>(GX_DIRECT) << 9) | (static_cast<u32>(GX_DIRECT) << 13));
        EXPECT_EQ(g_hleGxState.fifoByteCount, 0u);
        EXPECT_FALSE(g_hleGxState.inBegin);
        EXPECT_EQ(tracker.PayloadBytes(), 0u);
        expect_matches_worker(tracker);
        EXPECT_EQ(tracker.VtxDesc()[GX_VA_CLR0], GX_DIRECT);
        EXPECT_EQ(tracker.VtxDesc()[GX_VA_TEX1], GX_INDEX8);
        EXPECT_EQ(tracker.VtxAttrFmts()[GX_VTXFMT0][GX_VA_POS].type, GX_S16);
    }

    // An XF load longer than the parser's buffer, whole inside one burst, still invalidates.
    const u32 words = GxVtxShadow::kFifoParserBufferBytes / 4;
    std::vector<u8> longXf{0x10, static_cast<u8>((words - 1) >> 8), static_cast<u8>(words - 1), 0x00, 0x00};
    longXf.resize(longXf.size() + words * 4, 0x00);
    reset_runtime();
    program(GX_VTXFMT0, {{GX_VA_POS, GX_DIRECT, {GX_POS_XYZ, GX_U8, 0}}});
    Tracker tracker;
    resync(tracker);
    tracker.FifoBytes(longXf.data(), static_cast<u32>(longXf.size()));
    EXPECT_FALSE(tracker.Valid());
}
TEST_F(RuntimeVtxShadowTest, RepeatedCpLoadsAreAppliedAgainAfterOtherWrites) {
    // A load of the value its register's fields were last loaded with leaves them alone, so the
    // copy may skip it, but not once anything else has written those fields since.
    struct Load {
        u8 reg;
        u32 value;
    };
    const std::vector<Load> loads{{0x50, static_cast<u32>(GX_INDEX8) << 9},
                                  {0x70, 1u | (static_cast<u32>(GX_S16) << 1) | (4u << 4)},
                                  {0x80, 1u | (static_cast<u32>(GX_U16) << 1) | (6u << 4)},
                                  {0x90, 3u | (1u << 5) | (static_cast<u32>(GX_S8) << 6)}};
    struct Write {
        const char* name;
        std::function<void(Tracker&)> apply;
    };
    uint32_t listOffset = 0x900;
    const std::vector<Write> writes{
        {"descriptor setter",
         [](Tracker& t) {
             t.SetVtxDesc(GX_VA_POS, GX_DIRECT);
             GxVtxShadow::ApplySetVtxDesc(g_hleGxState.vtxDesc, g_hleGxState.nbtSelected, GX_VA_POS, GX_DIRECT);
         }},
        {"clear",
         [](Tracker& t) {
             t.ClearVtxDesc();
             GxVtxShadow::ApplyClearVtxDesc(g_hleGxState.vtxDesc, g_hleGxState.nbtSelected);
         }},
        {"format setter",
         [](Tracker& t) {
             for (u32 attr : {GX_VA_POS, GX_VA_TEX1, GX_VA_TEX4, GX_VA_TEX5}) {
                 t.SetVtxAttrFmt(GX_VTXFMT0, attr, GX_POS_XY, GX_F32, 0);
                 GxVtxShadow::ApplySetVtxAttrFmt(g_hleGxState.vtxAttrFmt, GX_VTXFMT0, attr, GX_POS_XY, GX_F32, 0);
             }
         }},
        {"list",
         [&listOffset](Tracker& t) {
             std::vector<u8> list;
             Append(list, CpLoad(0x50, static_cast<u32>(GX_INDEX16) << 9));
             Append(list, CpLoad(0x70, 0));
             Append(list, CpLoad(0x80, 0));
             Append(list, CpLoad(0x90, 0));
             listOffset += 0x20;
             t.CallGuestDisplayList(PlaceList(listOffset, list), static_cast<u32>(list.size()));
             GxCpDecode::ApplyCpRegWrite(0x50, static_cast<u32>(GX_INDEX16) << 9);
             GxCpDecode::ApplyCpRegWrite(0x70, 0);
             GxCpDecode::ApplyCpRegWrite(0x80, 0);
             GxCpDecode::ApplyCpRegWrite(0x90, 0);
         }},
        {"resync",
         [](Tracker& t) {
             GxVtxShadow::ApplySetVtxDesc(g_hleGxState.vtxDesc, g_hleGxState.nbtSelected, GX_VA_POS, GX_INDEX16);
             for (u32 attr : {GX_VA_POS, GX_VA_TEX1, GX_VA_TEX4, GX_VA_TEX5}) {
                 GxVtxShadow::ApplySetVtxAttrFmt(g_hleGxState.vtxAttrFmt, GX_VTXFMT0, attr, GX_POS_XY, GX_F32, 0);
             }
             resync(t);
         }},
    };
    for (bool viaList : {false, true}) {
        for (const auto& write : writes) {
            SCOPED_TRACE(testing::Message() << write.name << (viaList ? " remembered list" : " gather pipe"));
            reset_runtime();
            program(GX_VTXFMT0, {{GX_VA_POS, GX_DIRECT, {GX_POS_XYZ, GX_U8, 0}}});
            Tracker tracker;
            resync(tracker);
            std::vector<u8> list;
            for (const auto& load : loads) {
                Append(list, CpLoad(load.reg, load.value));
            }
            const uint32_t listAddr = PlaceList(0x700, list);
            const auto loadAll = [&] {
                if (viaList) {
                    tracker.CallGuestDisplayList(listAddr, static_cast<u32>(list.size()));
                    for (const auto& load : loads) {
                        GxCpDecode::ApplyCpRegWrite(load.reg, load.value);
                    }
                } else {
                    burst(tracker, list);
                }
            };
            loadAll();
            loadAll();
            expect_matches_worker(tracker);
            write.apply(tracker);
            expect_matches_worker(tracker);
            loadAll();
            expect_matches_worker(tracker);
            EXPECT_EQ(tracker.VtxDesc()[GX_VA_POS], GX_INDEX8);
            EXPECT_EQ(tracker.VtxAttrFmts()[GX_VTXFMT0][GX_VA_POS].type, GX_S16);
            EXPECT_EQ(tracker.VtxAttrFmts()[GX_VTXFMT0][GX_VA_TEX1].frac, 6u);
            EXPECT_EQ(tracker.VtxAttrFmts()[GX_VTXFMT0][GX_VA_TEX4].frac, 3u);
            EXPECT_EQ(tracker.VtxAttrFmts()[GX_VTXFMT0][GX_VA_TEX5].type, GX_S8);
        }
    }
}

// Frame interpolation knows the matrices of an array by the model that GXSetArray named for it. A list that puts the
// array elsewhere does not say whose it is then.
TEST_F(RuntimeVtxShadowTest, ArrayPutElsewhereByCpWriteHasNoModel) {
    constexpr uint8_t kPosMtxArrayBase = 0xA0 + GX_POS_MTX_ARRAY - GX_VA_POS;
    aurora::gx::detail::g_frameInterpolationFps = 120;
    GxCpDecode::ApplyCpRegWrite(kPosMtxArrayBase, 0x1000);
    GXSetPosMtxArrayObject(7);
    GxCpDecode::ApplyCpRegWrite(kPosMtxArrayBase, 0x1000);
    decode_fifo(capture_fifo());
    EXPECT_EQ(gxState().pnMtxArrayObject, 7u);
    GxCpDecode::ApplyCpRegWrite(kPosMtxArrayBase, 0x2000);
    decode_fifo(capture_fifo());
    EXPECT_EQ(gxState().pnMtxArrayObject, 0u);
    aurora::gx::detail::g_frameInterpolationFps = 0;
}
} // namespace
