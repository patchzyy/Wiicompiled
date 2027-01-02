#include "gx_test_common.hpp"
#include "../src/hle/gx/gx_internal.h"
#include "../src/hle/gx/gx_display_copy.h"
#include "gx_sync_support/copy_observation.h"
#include "memory_slow_test_support.h"
#include "gfx/clear.hpp"
#include "gfx/readback/readback.hpp"
#include "gx/readback.hpp"
#include "gx/texture.hpp"
#include "__gx.h"

#include <atomic>
#include <chrono>
#include <set>
#include <stdexcept>
#include <thread>

// Exercise the wrappers without registering guest ABI entry points in the host fixture.
#undef REGISTER_NATIVE_FUNCTION
#define REGISTER_NATIVE_FUNCTION(symbol, fn)
#include "../src/hle/gx/gx_copy.cpp"
#include "../src/hle/gx/gx_copy_readback.cpp"
#include "../src/hle/gx/gx_pixel.cpp"

extern "C" void AuroraResetCopyProbesForTesting();

namespace aurora::gfx {
extern uint32_t g_testDrawCount;
namespace testing {
extern std::atomic<uint32_t> resolvePassCount;
extern std::vector<std::shared_ptr<readback::Job>> readbackJobs;
extern std::vector<uint32_t> readbackJobCopies;
std::vector<CopyObservation> copyObservations;

void observe_copy(TextureHandle target, ClipRect rect, bool clearColor, bool clearAlpha, bool clearDepth,
                  GXTexFmt format, const ResolveOptions& options) {
    copyObservations.push_back({std::move(target), rect, clearColor, clearAlpha, clearDepth, format, options,
                                g_testDrawCount});
}
} // namespace testing
} // namespace aurora::gfx

extern "C" {
int g_gxFrameCount = 0;
}
TexCopyState g_texCopyState;
bool g_alphaCompareValid = false;
GxDisplayListState g_dlRecordState{};

namespace {
constexpr uint32_t kGuestBase = 0x80001000;
std::array<uint8_t, 10 * 4096> g_guestBytes{};
std::set<uint32_t> g_heldPages;
Memory::HeldAccessHandler g_heldHandler = nullptr;
std::atomic<uint32_t> g_drawDoneCallbacks{0};
uint32_t g_frameJoins = 0;
uint32_t g_readyXfb = 0;
XfbCopy g_xfbCopy;
uint32_t g_presents = 0;
XfbPresent g_present = XfbPresent::Paced;
uint32_t g_downloads = 0;
uint32_t g_overlayDraws = 0;
bool g_interrupts = true;
bool g_presentCouldRunGuestCode = false;

void DrawDoneCallback() { ++g_drawDoneCallbacks; }
} // namespace

void* GuestToHostPtr(uint32_t address, size_t length) {
    const uint32_t canonical = CanonicalizeGxMainRamAddress(address);
    const uint32_t base = CanonicalizeGxMainRamAddress(kGuestBase);
    if (canonical < base || canonical - base >= g_guestBytes.size() ||
        length > g_guestBytes.size() - (canonical - base)) {
        return nullptr;
    }
    return g_guestBytes.data() + (canonical - base);
}
void Memory::SetHeldAccessHandler(HeldAccessHandler handler) { g_heldHandler = handler; }
void Memory::HoldPages(uint32_t address, size_t length) {
    for (uint32_t page = address >> 12; page <= (address + length - 1) >> 12; ++page) g_heldPages.insert(page);
}
void Memory::OpenPages(uint32_t address, size_t length) {
    for (uint32_t page = address >> 12; page <= (address + length - 1) >> 12; ++page) g_heldPages.erase(page);
}
#if !defined(MKW_GUEST_FLAT_FIXED_PAGE_SIZE)
bool GuestFlat::g_requiresCheckedAccess = false;
#endif
bool Memory::Contains(uint32_t address, size_t length) { return GuestToHostPtr(address, length) != nullptr; }
void MemoryInline::Write32Slow(uint32_t address, uint32_t value) { BigEndian::Write32(static_cast<uint8_t*>(GuestToHostPtr(address, 4)), value); }
uint32_t MemoryInline::Read32Slow(uint32_t address) {
    const auto* data = static_cast<const uint8_t*>(GuestToHostPtr(address, 4));
    if (!data) throw std::out_of_range("unmapped gx read");
    return BigEndian::Read32(data);
}
GXColor DecodeGxColor(uint32_t word) {
    return {u8(word >> 24), u8(word >> 16), u8(word >> 8), u8(word)};
}
void EnsureAuroraFrameActive() {
    if (Netplay::Clock::Enabled()) g_auroraFrameActive = true;
}
static unsigned g_pokeSnapshots;
static uint32_t g_pokeChannels;
extern "C" uint32_t AuroraRefreshPokes() {
    ++g_pokeSnapshots;
    return g_pokeChannels;
}
bool OS_HLE_InterruptsEnabled() noexcept { return g_interrupts; }
void OS_HLE_RestoreInterruptMirror(bool enabled) noexcept { g_interrupts = enabled; }
// every byte of a download names its copy's place in guest memory
extern "C" GXBool AuroraReadbackCopyToRam(const void* copy, void* dest, u32 size) {
    ++g_downloads;
    std::memset(dest, 0x50 + static_cast<int>((static_cast<const uint8_t*>(copy) - g_guestBytes.data()) >> 8), size);
    return GX_TRUE;
}
extern "C" GXBool AuroraReadbackWaitDisplay(AuroraReadbackStream stream, void* dest, u32 size) {
    AuroraReadbackDest result{.key = 0, .dest = dest, .size = size};
    return AuroraReadbackGet(stream, &result, 1);
}
static bool g_displayFailed;
extern "C" GXBool AuroraReadbackDisplayToRam(u32 address, void* dest, u32 size) {
    ++g_downloads;
    if (g_displayFailed) return GX_FALSE;
    std::memset(dest, 0x80 + (address >> 12), size);
    return GX_TRUE;
}
XfbPresent VI_HLE_SetXfbReady(const XfbCopy& copy, bool) {
    g_readyXfb = copy.address;
    g_xfbCopy = copy;
    return g_present;
}
void VI_HLE_PresentFrame(bool presentedXfb, bool paceToRetrace) {
    EXPECT_TRUE(presentedXfb);
    EXPECT_EQ(paceToRetrace, g_present == XfbPresent::Paced);
    g_presentCouldRunGuestCode = g_interrupts || !GuestWait::t_callbacksBlocked;
    GxWorker::Sync();
    aurora::gx::fifo::drain();
    ++g_presents;
}
extern "C" void aurora_wait_for_frame_worker() { ++g_frameJoins; }
namespace settings_overlay {
void Draw() noexcept { ++g_overlayDraws; }
} // namespace settings_overlay

namespace aurora::gfx::testing {
extern std::vector<clear::DrawData> clearDraws;
} // namespace aurora::gfx::testing

namespace {
namespace stub = aurora::gfx::testing;

class GxCopyTest : public GXFifoTest, public ::testing::WithParamInterface<bool> {
protected:
    void SetUp() override {
        aurora::gx::fifo::init();
        GXFifoTest::SetUp();
        AuroraResetCopyProbesForTesting();
        AuroraSetGxProducerThread();
        g_texCopyState = {};
        g_dispCopyState = {};
        g_pokesPending = 0;
        g_pokeChannels = AURORA_PEEK_COLOR | AURORA_PEEK_DEPTH;
        g_pokeSnapshots = 0;
        g_copyRegs = {};
        g_copyClamp = GX_CLAMP_NONE;
        g_interrupts = true;
        g_presentCouldRunGuestCode = false;
        g_gxFrameCount = 0;
        g_present = XfbPresent::Paced;
        g_downloads = 0;
        GxCopyReadback::Overwritten(kGuestBase, g_guestBytes.size());
        g_guestBytes.fill(0);
        GuestWait::t_runningGuest = true;
        g_drawDoneCallbacks = 0;
        g_frameJoins = g_readyXfb = g_presents = g_overlayDraws = 0;
        g_efbCopyDestinations.clear();
        g_efbCopyBuckets.clear();
        g_largestEfbCopyDestination = 0;
        stub::copyObservations.clear();
        stub::resolvePassCount = 0;
        stub::readbackJobs.clear();
        stub::readbackJobCopies.clear();
        aurora::gfx::g_testDrawCount = 0;
        aurora::gfx::readback::set_supported(true);
        GXSetDrawDoneCallback(DrawDoneCallback);
        aurora::gx::fifo::begin_frame();
        g_auroraFrameActive = true;
        if (GetParam()) {
            GxWorker::Start();
        }
        GxWorker::Run([] {
            GXSetColorUpdate(GX_TRUE);
            GXSetAlphaUpdate(GX_TRUE);
            GXSetZMode(GX_TRUE, GX_ALWAYS, GX_TRUE);
            GXSetPixelFmt(GX_PF_RGBA6_Z24, GX_ZC_LINEAR);
        });
    }
    void TearDown() override {
        GxWorker::Sync();
        aurora::g_config.inlineFifo = false;
        Netplay::Clock::ticks = 0;
        Netplay::invalidFrame = false;
        g_displayFailed = false;
        GxWorker::Stop();
        aurora::gx::fifo::drain();
        aurora::gx::fifo::end_frame();
        g_auroraFrameActive = false;
        GXSetDrawDoneCallback(nullptr);
        AuroraResetCopyProbesForTesting();
        aurora::gx::texture::shutdown();
        aurora::gfx::readback::shutdown();
        aurora::gfx::readback::set_supported(false);
        GXFifoTest::TearDown();
    }
    void Drain() {
        GxWorker::Sync();
        AuroraGXSync();
    }
    void Draw() {
        GxWorker::Run([] {
            GXClearVtxDesc();
            GXSetVtxDesc(GX_VA_POS, GX_DIRECT);
            GXSetVtxAttrFmt(GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_U8, 0);
            GXBegin(GX_TRIANGLES, GX_VTXFMT0, 3);
            GXPosition3u8(0, 1, 2);
            GXPosition3u8(3, 4, 5);
            GXPosition3u8(6, 7, 8);
            GXEnd();
        });
    }
    static void Touch(uint32_t address, bool write) {
        if (g_heldPages.erase(address >> 12)) g_heldHandler(address, write);
    }
    static uint8_t Read(uint32_t address) {
        Touch(address, false);
        return *static_cast<uint8_t*>(GuestToHostPtr(address, 1));
    }
    static void Write(uint32_t address, uint8_t value) {
        Touch(address, true);
        *static_cast<uint8_t*>(GuestToHostPtr(address, 1)) = value;
    }
    static void Flush(uint32_t address, uint32_t size, bool invalidate = false) {
        auto keep = GxCopyReadback::CacheOp(address, size, invalidate);
        GxWorker::Run([=] { InvalidateEfbCopyDestinationsForRange(address, size, keep); });
    }
    static bool HasTexture(uint32_t address) {
        return aurora::gx::g_gxState.copyTextures.contains(GuestToHostPtr(address, 1));
    }
    void CopyUntilUnheld(uint32_t address, u16 width, u16 height, u16 pitch = 0) {
        Flush(kGuestBase + 0x3000, 32, true);
        GX__SetTexCopySrc(2, 4, width, height);
        GX__SetTexCopyDst(pitch ? pitch : width, height, GX_TF_RGBA8, GX_FALSE);
        GX__CopyTex(address, GX_FALSE);
        for (int i = 0; !g_heldPages.empty() && i < 99; ++i) {
            Write(kGuestBase + 16, 1);
            GX__CopyTex(address, GX_FALSE);
        }
        ASSERT_TRUE(g_heldPages.empty());
        ASSERT_EQ(g_downloads, 0u);
    }
    void Copy(uint32_t address, GXBool clear, GXTexFmt format = GX_TF_RGBA8, u16 width = 8, u16 height = 8) {
        GX__SetTexCopySrc(2, 4, width, height);
        GX__SetTexCopyDst(width, height, format, GX_FALSE);
        GX__CopyTex(address, clear);
    }
};

TEST_P(GxCopyTest, CopyFilterOnlyReadsEnabledArraysAtCallTime) {
    constexpr uint32_t unmapped = kGuestBase + sizeof(g_guestBytes);
    const auto& regs = aurora::gx::g_gxState.bpRegCache;
    std::fill_n(g_guestBytes.begin(), 24, 3);
    GX__SetCopyFilter(GX_TRUE, kGuestBase, GX_FALSE, unmapped);
    std::fill_n(g_guestBytes.begin(), 7, 8);
    Drain();
    EXPECT_EQ(regs[0x01] & 0xffffffu, 0x333333u);
    EXPECT_EQ(regs[0x53] & 0xffffffu, (21u << 12) | (22u << 18));
    EXPECT_EQ(regs[0x54] & 0xffffffu, 21u);

    GX__SetCopyFilter(GX_FALSE, unmapped, GX_TRUE, kGuestBase);
    std::fill_n(g_guestBytes.begin(), 7, 0);
    Drain();
    EXPECT_EQ(regs[0x01] & 0xffffffu, 0x666666u);
    EXPECT_EQ(regs[0x53] & 0xffffffu, 8u | (8u << 6) | (8u << 12) | (8u << 18));
    EXPECT_EQ(regs[0x54] & 0xffffffu, 8u | (8u << 6) | (8u << 12));
}

TEST_P(GxCopyTest, PeekZReturnsCompletedDepthInGuestOrderAndRequestsAnotherSnapshot) {
    namespace peek = aurora::gfx::depth_peek::testing;
    g_guestBytes.fill(0x55);
    GX__PeekZ(0, 0, kGuestBase + 4);
    EXPECT_TRUE(peek::snapshot_requested());
    EXPECT_EQ(BigEndian::Read32(g_guestBytes.data() + 4), 0u);
    peek::reset();
    peek::set_latest(2, 2, {1, 2, 3, 0xff123456});
    GX__PeekZ(0x401, 0x801, kGuestBase + 4);
    EXPECT_TRUE(peek::snapshot_requested());
    EXPECT_EQ(BigEndian::Read32(g_guestBytes.data() + 4), 0x00123456u);
    EXPECT_EQ(g_guestBytes[3], 0x55u);
    EXPECT_EQ(g_guestBytes[8], 0x55u);
    GX__PeekZ(2, 1, kGuestBase + 4);
    EXPECT_EQ(BigEndian::Read32(g_guestBytes.data() + 4), 0u);
    EXPECT_EQ(g_drawDoneCallbacks.load(), 0u);
    EXPECT_EQ(g_frameJoins, 0u);
}

TEST_P(GxCopyTest, PeekARGBReturnsTheColorInGuestOrder) {
    g_guestBytes.fill(0x55);
    GX__PokeAlphaRead(GX_READ_NONE);
    GX__PeekARGB(0x412, 0x822, kGuestBase + 4);
    EXPECT_EQ(BigEndian::Read32(g_guestBytes.data() + 4), 0x44122233u);
    GX__PokeAlphaRead(GX_READ_FF);
    GX__PeekARGB(0x12, 0x22, kGuestBase + 4);
    EXPECT_EQ(BigEndian::Read32(g_guestBytes.data() + 4), 0xff122233u);
    EXPECT_EQ(g_guestBytes[3], 0x55u);
    EXPECT_EQ(g_guestBytes[8], 0x55u);
}

TEST_P(GxCopyTest, NetplayPeeksRequestCurrentPixelsAndStopOnFailure) {
    Netplay::Clock::Start();
    GX__PeekARGB(0, 0, kGuestBase);
    EXPECT_EQ(g_pokeSnapshots, 1u);
    EXPECT_FALSE(Netplay::invalidFrame);
    g_pokeChannels = AURORA_PEEK_COLOR;
    GX__PeekZ(0, 0, kGuestBase);
    EXPECT_EQ(g_pokeSnapshots, 2u);
    EXPECT_TRUE(Netplay::invalidFrame);
}

TEST_P(GxCopyTest, FirstPeekAfterPokesRefreshesBothChannelsOnce) {
    GX__PeekZ(0, 0, kGuestBase);
    EXPECT_EQ(g_pokeSnapshots, 0u);
    GX__PokeARGB(0, 0, 0x11223344);
    GX__PokeZ(0, 0, 0x818181);
    GX__PeekARGB(0, 0, kGuestBase);
    EXPECT_EQ(g_pokeSnapshots, 1u);
    GX__PeekZ(0, 0, kGuestBase);
    EXPECT_EQ(g_pokeSnapshots, 1u);
    GX__PokeZ(0, 0, 0x123456);
    GX__PeekZ(0, 0, kGuestBase);
    EXPECT_EQ(g_pokeSnapshots, 2u);
}

TEST_P(GxCopyTest, DeferredDisplayCopyDoesNotConsumePokesOrFailedCaptures) {
    g_present = XfbPresent::Wait;
    GX__PokeZ(0, 0, 0x414141);
    GX__CopyDisp(kGuestBase, GX_FALSE);
    EXPECT_EQ(g_presents, 0u);
    g_pokeChannels = 0;
    GX__PeekZ(0, 0, kGuestBase);
    EXPECT_EQ(g_pokeSnapshots, 1u);
    g_pokeChannels = AURORA_PEEK_COLOR;
    GX__PeekARGB(0, 0, kGuestBase);
    GX__PeekARGB(0, 0, kGuestBase);
    EXPECT_EQ(g_pokeSnapshots, 2u);
    g_pokeChannels |= AURORA_PEEK_DEPTH;
    GX__PeekZ(0, 0, kGuestBase);
    GX__PeekZ(0, 0, kGuestBase);
    EXPECT_EQ(g_pokeSnapshots, 3u);
}

TEST_P(GxCopyTest, PokesReachOnePixelInGuestOrder) {
    stub::clearDraws.clear();
    GX__PokeARGB(0x403, 0x804, 0x33FF0000);
    GX__PokeZ(5, 6, 0xFF000000);
    Drain();
    ASSERT_EQ(stub::clearDraws.size(), 2u);
    const auto& color = stub::clearDraws[0];
    EXPECT_EQ(color.rect, (aurora::gfx::ClipRect{3, 4, 1, 1}));
    EXPECT_DOUBLE_EQ(color.color.r, 1.0);
    EXPECT_DOUBLE_EQ(color.color.g, 0.0);
    EXPECT_DOUBLE_EQ(color.color.a, 0x30 / 255.0);
    const auto& depth = stub::clearDraws[1];
    EXPECT_EQ(depth.rect, (aurora::gfx::ClipRect{5, 6, 1, 1}));
    EXPECT_FLOAT_EQ(depth.depth, 1.f); // the nearest one, reversed
}

TEST_P(GxCopyTest, PokesCaptureTheirOwnWriteMasksInWorkerOrder) {
    constexpr uint32_t Color = 1, Alpha = 2, Depth = 4;
    stub::clearDraws.clear();
    GX__PokeColorUpdate(GX_FALSE);
    GX__PokeARGB(1, 0, 0x11223344);
    GX__PokeAlphaUpdate(GX_FALSE);
    GX__PokeARGB(2, 0, 0x11223344);
    GX__PokeZ(3, 0, 0x123456);
    GX__PokeColorUpdate(GX_TRUE);
    GX__PokeARGB(4, 0, 0x11223344);
    Drain();

    ASSERT_EQ(stub::clearDraws.size(), 3u);
    EXPECT_EQ(stub::clearDraws[0].pipeline, Alpha);
    EXPECT_EQ(stub::clearDraws[0].rect.x, 1);
    EXPECT_EQ(stub::clearDraws[1].pipeline, Depth);
    EXPECT_EQ(stub::clearDraws[2].pipeline, Color);
    EXPECT_EQ(stub::clearDraws[2].rect.x, 4);
    EXPECT_TRUE(aurora::gx::g_gxState.colorUpdate);
    EXPECT_TRUE(aurora::gx::g_gxState.alphaUpdate);
}

TEST_P(GxCopyTest, PokeColorModesMatchAuroraInWorkerOrder) {
    Drain();
    GxWorker::Run([] {
        GXPokeDither(GX_TRUE);
        GXPokeBlendMode(GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_LO_COPY);
        GXPokeDstAlpha(GX_TRUE, 0x66);
        GXPokeARGB(1, 0, 0x11223344);
        GXPokeDither(GX_FALSE);
        GXPokeBlendMode(GX_BM_LOGIC, GX_BL_ONE, GX_BL_ZERO, GX_LO_XOR);
        GXPokeDstAlpha(GX_FALSE, 0);
        GXPokeARGB(2, 0, 0x55667788);
        GXPokeBlendMode(GX_BM_NONE, GX_BL_ZERO, GX_BL_ONE, GX_LO_SET);
    });
    GxWorker::Sync();
    const auto expected = capture_fifo();
    ASSERT_FALSE(expected.empty());

    GX__PokeDither(3);
    GX__PokeBlendMode(GX_BM_BLEND, GX_BL_SRCALPHA | 8u, GX_BL_INVSRCALPHA | 8u, GX_LO_COPY);
    GX__PokeDstAlpha(3, 0x166);
    GX__PokeARGB(1, 0, 0x11223344);
    GX__PokeDither(2);
    GX__PokeBlendMode(GX_BM_LOGIC, GX_BL_ONE, GX_BL_ZERO, GX_LO_XOR | 16u);
    GX__PokeDstAlpha(2, 0);
    GX__PokeARGB(2, 0, 0x55667788);
    GX__PokeBlendMode(GX_BM_NONE, GX_BL_ZERO, GX_BL_ONE, GX_LO_SET);
    GxWorker::Sync();
    EXPECT_EQ(capture_fifo(), expected);
}

TEST_P(GxCopyTest, PokeZModeMatchesAuroraInWorkerOrder) {
    Drain();
    GxWorker::Run([] {
        GXPokeZMode(GX_TRUE, GX_LESS, GX_FALSE);
        GXPokeZ(1, 0, 0x123456);
        GXPokeZMode(GX_FALSE, GX_GREATER, GX_TRUE);
        GXPokeZ(2, 0, 0x345678);
        GXPokeZMode(GX_TRUE, GX_GEQUAL, GX_TRUE);
        GXPokeZ(3, 0, 0x56789a);
        GXPokeZMode(GX_TRUE, GX_ALWAYS, GX_TRUE);
    });
    GxWorker::Sync();
    const auto expected = capture_fifo();
    ASSERT_FALSE(expected.empty());

    GX__PokeZMode(3, GX_LESS | 8u, 2);
    GX__PokeZ(1, 0, 0x123456);
    GX__PokeZMode(2, GX_GREATER | 8u, 3);
    GX__PokeZ(2, 0, 0x345678);
    GX__PokeZMode(3, GX_GEQUAL | 8u, 3);
    GX__PokeZ(3, 0, 0x56789a);
    GX__PokeZMode(GX_TRUE, GX_ALWAYS, GX_TRUE);
    GxWorker::Sync();
    EXPECT_EQ(capture_fifo(), expected);
}

TEST_P(GxCopyTest, CoPlanarReachesTheRenderer) {
    GX__SetCoPlanar(GX_TRUE);
    Drain();
    EXPECT_TRUE(aurora::gx::g_gxState.coplanar.enabled);
    GX__SetCoPlanar(GX_FALSE);
    Drain();
    EXPECT_FALSE(aurora::gx::g_gxState.coplanar.enabled);
}

TEST_P(GxCopyTest, InterleavedDrawsClearsAndReusedDestinationsNeedNoCompletionTokens) {
    Draw();
    Copy(kGuestBase, GX_TRUE);
    Draw();
    Copy(kGuestBase + 512, GX_FALSE);
    Copy(kGuestBase, GX_FALSE);
    Drain();
    ASSERT_EQ(stub::copyObservations.size(), 3u);
    EXPECT_EQ(stub::copyObservations[0].draws, 1u);
    EXPECT_EQ(stub::copyObservations[1].draws, 2u);
    EXPECT_EQ(stub::copyObservations[2].draws, 2u);
    const auto& first = stub::copyObservations[0];
    EXPECT_TRUE(first.clearColor);
    EXPECT_TRUE(first.clearAlpha);
    EXPECT_TRUE(first.clearDepth);
    EXPECT_FALSE(first.options.captureDepthSnapshot);
    EXPECT_EQ(first.rect.x, 2);
    EXPECT_EQ(first.rect.y, 4);
    EXPECT_EQ(first.rect.width, 8);
    EXPECT_EQ(first.rect.height, 8);
    EXPECT_FALSE(stub::copyObservations[1].clearColor);
    EXPECT_EQ(first.target, stub::copyObservations[2].target);
    EXPECT_EQ(g_drawDoneCallbacks.load(), 0u);
    EXPECT_EQ(g_frameJoins, 0u);
    EXPECT_EQ(g_efbCopyDestinations.size(), 2u);
    GXDrawDone();
    EXPECT_EQ(g_drawDoneCallbacks.load(), 1u);
}

TEST_P(GxCopyTest, ReadbackIsRecordedAfterItsCopyWithoutAnImplicitFence) {
    Draw();
    Copy(kGuestBase, GX_FALSE);
    const auto stream = AuroraReadbackCreateStream();
    ASSERT_NE(stream, 0u);
    // Aurora's FIFO belongs to the GX producer, so the capture is recorded behind the copy.
    std::atomic<bool> captured{false};
    GxWorker::Run([stream, &captured] {
        const AuroraReadbackCopySrc source{.key = 7, .src = GuestToHostPtr(kGuestBase)};
        captured = AuroraReadbackCaptureCopies(stream, &source, 1);
    });
    Drain();
    ASSERT_TRUE(captured);
    ASSERT_EQ(stub::readbackJobs.size(), 1u);
    ASSERT_EQ(stub::readbackJobCopies.size(), 1u);
    ASSERT_EQ(stub::copyObservations.size(), 1u);
    EXPECT_EQ(stub::readbackJobCopies[0], 1u);
    ASSERT_EQ(stub::readbackJobs[0]->copies.size(), 1u);
    EXPECT_EQ(stub::readbackJobs[0]->copies[0].texture, stub::copyObservations[0].target);
    EXPECT_EQ(g_drawDoneCallbacks.load(), 0u);
    AuroraReadbackDestroyStream(stream);
}

TEST_P(GxCopyTest, CopyStillFlushesUnpublishedDirtyState) {
    GxWorker::Run([] {
        GXClearVtxDesc();
        GXSetVtxDesc(GX_VA_POS, GX_DIRECT);
    });
    GxWorker::Sync();
    ASSERT_NE(__gx->dirtyState, 0u);
    Copy(kGuestBase, GX_FALSE);
    GxWorker::Sync();
    EXPECT_EQ(__gx->dirtyState, 0u);
    Drain();
    EXPECT_EQ(g_drawDoneCallbacks.load(), 0u);
}

// Production invalidation (GxNotifyGuestRamDmaWrite) is recorded for the worker like the copies.
void InvalidateInOrder(uint32_t address, uint32_t size) {
    GxCopyReadback::Overwritten(address, size);
    GxWorker::Run([address, size] { InvalidateEfbCopyDestinationsForRange(address, size); });
}

TEST_P(GxCopyTest, CopyReachesMemoryOnceTheGameReadsIt) {
    Draw();
    Copy(kGuestBase, GX_FALSE);
    Drain();
    EXPECT_EQ(g_downloads, 0u);
    EXPECT_EQ(g_guestBytes[255], 0);
    EXPECT_EQ(Read(kGuestBase + 255), 0x50);
    EXPECT_EQ(g_guestBytes[0], 0x50);
    EXPECT_EQ(g_guestBytes[256], 0);
    EXPECT_EQ(Read(kGuestBase + 3), 0x50);
    EXPECT_EQ(g_downloads, 1u);
    EXPECT_TRUE(g_heldPages.empty());
    Copy(kGuestBase, GX_FALSE);
    EXPECT_EQ(Read(kGuestBase + 0x40000000), 0x50) << "the uncached view missed the copy";
    EXPECT_EQ(g_downloads, 2u);
}

TEST_P(GxCopyTest, DirectLoadsFetchTheRequestedDisplayBufferWithoutAnInvalidate) {
    constexpr uint32_t other = kGuestBase + 8192;
    GX__SetDispCopySrc(0, 0, 640, 4);
    GX__SetDispCopyDst(640, 4);
    GX__SetDispCopyYScale(1.0f);
    for (int i = 0; i < 10; ++i) {
        GX__CopyDisp(kGuestBase, GX_FALSE);
        GX__CopyDisp(other, GX_FALSE);
    }
    Drain();
    EXPECT_EQ(g_downloads, 0u);
    EXPECT_EQ(Read(kGuestBase | 0x40000000u), 0x81);
    EXPECT_EQ(Read(kGuestBase + 4 * 1280 - 1), 0x81);
    EXPECT_EQ(Read(kGuestBase + 4 * 1280), 0);
    EXPECT_EQ(g_downloads, 1u);
    EXPECT_EQ(Read(other), 0x83);
    EXPECT_EQ(g_downloads, 2u);
}

TEST_P(GxCopyTest, FailedDisplayReadCannotSilentlyContinueNetplay) {
    GX__SetDispCopySrc(0, 0, 16, 4);
    GX__SetDispCopyDst(16, 4);
    GX__SetDispCopyYScale(1.0f);
    g_displayFailed = true;
    GX__CopyDisp(kGuestBase, GX_FALSE);
    Read(kGuestBase);
    EXPECT_FALSE(Netplay::invalidFrame);
    Netplay::Clock::Start();
    GX__CopyDisp(kGuestBase, GX_FALSE);
    Read(kGuestBase);
    EXPECT_TRUE(Netplay::invalidFrame);
}

TEST_P(GxCopyTest, BusyDisplayPageUsesOnlyTheLatestCompletedCopy) {
    constexpr uint32_t size = 4 * 1280;
    constexpr uint32_t neighbour = kGuestBase + size + 96;
    GX__SetDispCopySrc(0, 0, 640, 4);
    GX__SetDispCopyDst(640, 4);
    GX__SetDispCopyYScale(1.0f);
    Netplay::Clock::Start();
    GX__CopyDisp(kGuestBase, GX_FALSE);
    EXPECT_EQ(Read(neighbour), 0);
    EXPECT_EQ(g_downloads, 1u);
    EXPECT_EQ(g_frameJoins, 0u);
    EXPECT_TRUE(stub::readbackJobs.empty());

    GX__CopyDisp(kGuestBase, GX_FALSE);
    if (GetParam()) {
        Drain();
        EXPECT_TRUE(stub::readbackJobs.empty());
        EXPECT_EQ(Read(kGuestBase), 0x81);
        EXPECT_EQ(g_downloads, 2u);
        return;
    }
    namespace rb = aurora::gfx::readback;
    ASSERT_EQ(stub::readbackJobs.size(), 1u);
    rb::complete_job(*stub::readbackJobs.back(), std::vector<uint8_t>(size, 0x63));
    Write(neighbour, 0x22);
    EXPECT_EQ(Read(kGuestBase), 0x63);
    EXPECT_EQ(Read(kGuestBase + size - 1), 0x63);
    EXPECT_EQ(Read(neighbour), 0x22);
    EXPECT_EQ(g_downloads, 1u);

    GX__CopyDisp(kGuestBase, GX_FALSE);
    GX__CopyDisp(kGuestBase, GX_FALSE);
    ASSERT_EQ(stub::readbackJobs.size(), 3u);
    rb::complete_job(*stub::readbackJobs[1], std::vector<uint8_t>(size, 0x44));
    EXPECT_EQ(Read(kGuestBase | 0x40000000u), 0x81);
    EXPECT_EQ(g_downloads, 2u) << "early read must wait for the current pixels";
    rb::complete_job(*stub::readbackJobs[2], std::vector<uint8_t>(size, 0x99));
    EXPECT_EQ(Read(kGuestBase), 0x81);

    for (unsigned i = 0; i < kReadMemory + 5; ++i) GX__CopyDisp(kGuestBase, GX_FALSE);
    EXPECT_EQ(stub::readbackJobs.size(), 3u + kReadMemory);
    EXPECT_EQ(Read(neighbour), 0x22);
    EXPECT_EQ(g_downloads, 3u);
}

TEST_P(GxCopyTest, DisplayCopiesPreserveRowPadding) {
    GX__SetDispCopySrc(0, 0, 16, 4);
    GX__SetDispCopyDst(32, 4);
    GX__SetDispCopyYScale(1.0f);
    GX__CopyDisp(kGuestBase, GX_FALSE);
    EXPECT_EQ(Read(kGuestBase + 32), 0);
    EXPECT_EQ(Read(kGuestBase), 0x81);
    for (uint32_t row = 0; row < 4; ++row) {
        EXPECT_EQ(g_guestBytes[row * 64 + 31], 0x81);
        EXPECT_EQ(g_guestBytes[row * 64 + 32], 0);
    }
}

TEST_P(GxCopyTest, DisplayBufferIsWrittenBackBeforeItsTextureIsRecycled) {
    GX__SetDispCopySrc(0, 0, 16, 8);
    GX__SetDispCopyDst(16, 6);
    EXPECT_EQ(GX__SetDispCopyYScale(0.75f), 6u);
    for (uint32_t i = 0; i < 8; ++i) GX__CopyDisp(kGuestBase + i * 4096, GX_FALSE);
    GX__CopyDisp(kGuestBase, GX_FALSE);
    EXPECT_EQ(g_downloads, 0u);
    GX__CopyDisp(kGuestBase + 8 * 4096, GX_FALSE);
    EXPECT_EQ(g_downloads, 1u);
    EXPECT_EQ(g_guestBytes[4096 + 6 * 32 - 1], 0x82);
    EXPECT_EQ(g_guestBytes[4096 + 6 * 32], 0);
    EXPECT_EQ(Read(kGuestBase), 0x81);
    EXPECT_EQ(Read(kGuestBase + 8 * 4096), 0x89);
}

TEST_P(GxCopyTest, EveryCopyFormatReachesMemory) {
    for (const auto format : {GX_TF_I4, GX_TF_I8, GX_TF_IA8, GX_TF_RGB565, GX_TF_RGB5A3, GX_TF_Z24X8}) {
        g_guestBytes.fill(0);
        Copy(kGuestBase, GX_FALSE, format, 64, 64);
        const auto size = GXGetTexBufferSize(64, 64, format, GX_FALSE, 0);
        EXPECT_EQ(Read(kGuestBase + size - 1), 0x50) << format;
        if (size < g_guestBytes.size()) EXPECT_EQ(g_guestBytes[size], 0) << format;
    }
}

TEST_P(GxCopyTest, StridedCopyLeavesItsPaddingAlone) {
    GX__SetTexCopySrc(0, 0, 8, 8);
    GX__SetTexCopyDst(16, 8, GX_TF_RGB565, GX_FALSE);
    GX__CopyTex(kGuestBase, GX_FALSE);
    EXPECT_EQ(Read(kGuestBase), 0x50);
    EXPECT_EQ(g_guestBytes[63], 0x50);
    EXPECT_EQ(g_guestBytes[64], 0);
    EXPECT_EQ(g_guestBytes[127], 0);
    EXPECT_EQ(g_guestBytes[128], 0x50);
    EXPECT_EQ(g_guestBytes[191], 0x50);
    EXPECT_EQ(g_guestBytes[192], 0);
}

TEST_P(GxCopyTest, StridedDepthIsFetchedAtItsOwnSize) {
    GX__SetTexCopySrc(0, 0, 32, 32);
    GX__SetTexCopyDst(64, 32, GX_TF_Z24X8, GX_FALSE);
    GX__CopyTex(kGuestBase, GX_FALSE);
    Drain();
    EXPECT_EQ(aurora::gx::g_gxState.copyTextures.at(GuestToHostPtr(kGuestBase)).width, 32u);
    EXPECT_EQ(Read(kGuestBase), 0x50);
    EXPECT_EQ(g_guestBytes[512], 0);
}

TEST_P(GxCopyTest, SmallDepthProbesKeepTheirOwnReadback) {
    Copy(kGuestBase, GX_FALSE, GX_TF_Z24X8, 8, 8);
    EXPECT_TRUE(g_heldPages.empty());
    Copy(kGuestBase, GX_FALSE, GX_TF_Z24X8, 16, 8);
    EXPECT_FALSE(g_heldPages.empty());
}

TEST_P(GxCopyTest, NeighboursOfACopyDoNotFetchIt) {
    constexpr uint32_t copy = kGuestBase + 0x800; // spans pages 0 to 2
    Copy(copy, GX_FALSE, GX_TF_RGBA8, 48, 40);
    ASSERT_EQ(g_heldPages.size(), 6u);
    Write(kGuestBase + 16, 1);
    Read(kGuestBase + 0x2ff0);
    EXPECT_EQ(g_downloads, 0u);
    EXPECT_EQ(g_heldPages.size(), 2u);
    // the outer pages are busy, so the next copy leaves them open
    Copy(copy, GX_FALSE, GX_TF_RGBA8, 48, 40);
    EXPECT_EQ(g_heldPages.size(), 2u);
    EXPECT_EQ(Read(kGuestBase + 0x1000), 0x58);
    EXPECT_EQ(g_guestBytes[0x800], 0x58);
    EXPECT_EQ(g_guestBytes[16], 1);
    EXPECT_EQ(g_downloads, 1u);
    // a destination the game reads is held whole, and a busy neighbour may not hide the next read
    g_guestBytes[0x800] = 0;
    Copy(copy, GX_FALSE, GX_TF_RGBA8, 48, 40);
    EXPECT_EQ(g_heldPages.size(), 6u);
    Write(kGuestBase + 16, 2);
    EXPECT_EQ(Read(copy), 0x58);
}

TEST_P(GxCopyTest, InvalidateRearmsAPageOpenedByANeighbour) {
    constexpr uint32_t address = kGuestBase + 0x800;
    Copy(address, GX_FALSE);
    for (int i = 0; i < 2; ++i) {
        Write(kGuestBase + 16, 1);
        ASSERT_TRUE(g_heldPages.empty());
        Flush(address, 256, true);
        EXPECT_EQ(g_heldPages.size(), 2u);
    }
    EXPECT_EQ(Read(address), 0x58);
    EXPECT_EQ(g_guestBytes[16], 1);
    EXPECT_EQ(g_downloads, 1u);
    EXPECT_TRUE(g_heldPages.empty());
}

TEST_P(GxCopyTest, ANewCopyReplacesCpuDataThatPredatesTheInvalidate) {
    constexpr uint32_t address = kGuestBase + 0x800;
    CopyUntilUnheld(address, 32, 32);
    Write(address + 0xf8, 0x81);
    Flush(address + 0x800, 32, true);
    Copy(address, GX_FALSE, GX_TF_RGBA8, 32, 32);
    EXPECT_EQ(Read(address + 0xf8), 0x58);
}

TEST_P(GxCopyTest, ReusedBufferKeepsBytesWrittenBeforeRearming) {
    constexpr uint32_t address = kGuestBase + 0x800;
    Copy(address, GX_FALSE, GX_TF_RGBA8, 32, 32);
    Write(kGuestBase + 16, 1);
    Write(address + 0x10, 0);
    Flush(address + 0x800, 32, true);
    Write(address + 0x800, 7);
    Flush(address + 0x800, 32);
    EXPECT_EQ(Read(address + 0x10), 0);
    EXPECT_EQ(Read(address + 0x800), 7);
}

TEST_P(GxCopyTest, AnOldInvalidateDoesNotSurviveOpeningThePage) {
    constexpr uint32_t address = kGuestBase + 0x800;
    for (bool rearm : {false, true}) {
        Copy(address, GX_FALSE, GX_TF_RGBA8, 32, 32);
        Flush(address, 0x1000, true);
        Write(kGuestBase + 16, 1);
        Write(address + 0x10, 0);
        if (rearm) Flush(address + 0x200, 32, true);
        Write(address + 0x800, 7);
        Flush(address + 0x800, 32);
        EXPECT_EQ(Read(address + 0x10), 0);
    }
}

TEST_P(GxCopyTest, SplitInvalidationOfAReusedCopyDownloadsOnce) {
    constexpr uint32_t address = kGuestBase + 0x800;
    Copy(address, GX_FALSE, GX_TF_RGBA8, 32, 32);
    Write(kGuestBase + 16, 1);
    Write(address + 0xf8, 0x81);
    Write(kGuestBase + 0x1900, 1);
    Flush(address, 0x800, true);
    // the renderer has retired the texture and samples the untouched half from ram
    EXPECT_EQ(g_guestBytes[0x1000], 0x58);
    Write(address + 0x900, 0x12);
    Flush(address + 0x800, 0x800);
    Flush(address + 0x800, 0x800, true);
    EXPECT_EQ(Read(address + 0xf8), 0x81);
    EXPECT_EQ(Read(address + 0x800), 0x58);
    EXPECT_EQ(Read(address + 0x900), 0x12);
    EXPECT_EQ(Read(address + 0x940), 0x58);
    EXPECT_EQ(g_downloads, 1u);
}

TEST_P(GxCopyTest, UnheldCopyLosesOnlyWrittenCacheLinesAfterDownload) {
    constexpr uint32_t address = kGuestBase + 0x800;
    CopyUntilUnheld(address, 32, 32);
    Write(address + 0xf8, 0x81);
    Flush(address + 0x800, 32, true);
    ASSERT_EQ(Read(address + 0x800), 0x58);
    Write(address + 0x900, 0x12);
    InvalidateInOrder(address + 0xfe0, 32);
    Flush(address + 0x900, 0x700, true);
    EXPECT_EQ(Read(address + 0x900), 0x12);
    EXPECT_EQ(Read(address + 0x940), 0x58);
    EXPECT_EQ(Read(address + 0xfc0), 0x58);
    EXPECT_EQ(Read(address + 0xfe0), 0);
    EXPECT_EQ(g_downloads, 1u);
}

TEST_P(GxCopyTest, RearmingCleanMiddleDoesNotLoseDrawnOnTexturesLastPage) {
    constexpr uint32_t address = kGuestBase + 0x800;
    Copy(address, GX_FALSE, GX_TF_RGBA8, 48, 40);
    Write(kGuestBase + 16, 1);
    Write(kGuestBase + 0x2ff0, 1);
    Flush(address + 0x1000, 32, true);
    Write(address + 0x10, 7);
    Flush(address, 0x1e00);
    EXPECT_EQ(Read(address + 0x10), 7);
    EXPECT_EQ(Read(kGuestBase + 0x2000), 0x58);
}

TEST_P(GxCopyTest, FlushRetiresPixelsDeferredByTheSameWriteBack) {
    constexpr uint32_t address = kGuestBase + 0x800;
    Copy(address, GX_FALSE, GX_TF_RGBA8, 32, 32);
    Write(kGuestBase + 16, 1);
    Write(address + 0x10, 0);
    Write(address + 0x800, 7);
    Flush(address, 0x1000);
    Flush(address, 0x1000, true);
    EXPECT_EQ(Read(address + 0x10), 0);
    EXPECT_EQ(Read(address + 0x800), 7);
}

TEST_P(GxCopyTest, SplitFlushPublishesOnlyItsRangesBeforeWriteBack) {
    constexpr uint32_t address = kGuestBase + 0x800;
    Copy(address, GX_FALSE, GX_TF_RGBA8, 32, 32);
    Write(kGuestBase + 16, 1);
    Write(address + 0x10, 0);
    Write(address + 0x800, 7);
    Flush(address, 32);
    Flush(address + 0x40, 0x7c0);
    Flush(address + 0x800, 0x800);
    Flush(address, 0x1000, true);
    EXPECT_EQ(Read(address + 0x10), 0);
    EXPECT_EQ(Read(address + 0x20), 0x58);
    EXPECT_EQ(Read(address + 0x40), 0);
    EXPECT_EQ(Read(address + 0x800), 7);
}

TEST_P(GxCopyTest, DrawingAfterRearmingACleanCopyPreservesOtherPages) {
    constexpr uint32_t address = kGuestBase + 0x800;
    CopyUntilUnheld(address, 32, 32);
    Flush(address, 32, true);
    Write(address + 0x10, 7);
    Flush(address, 32);
    EXPECT_EQ(g_guestBytes[0x1000], 0x58);
    EXPECT_EQ(Read(address + 0x10), 7);
}

TEST_P(GxCopyTest, ReuseAfterRearmingACleanCopyLeavesTheOpenPageAlone) {
    constexpr uint32_t address = kGuestBase + 0x800;
    CopyUntilUnheld(address, 32, 32);
    Flush(address, 32, true);
    Write(kGuestBase + 16, 1);
    Write(address + 0x10, 0);
    Write(address + 0x800, 7);
    Flush(address + 0x800, 32);
    EXPECT_EQ(Read(address + 0x10), 0);
    EXPECT_EQ(Read(address + 0x800), 7);
}

TEST_P(GxCopyTest, AnotherCopyHoldingARearmedPageExposesBufferReuse) {
    constexpr uint32_t a = kGuestBase + 0x800;
    Copy(a, GX_FALSE, GX_TF_RGBA8, 32, 32);
    Write(kGuestBase + 0x1900, 1);
    Flush(a + 0x800, 32, true);
    Copy(kGuestBase + 0x1a00, GX_FALSE);
    Write(kGuestBase + 16, 1);
    Write(a + 0x10, 0);
    Write(a + 0x800, 7);
    Flush(a, 32);
    Flush(a + 0x800, 32);
    EXPECT_EQ(Read(a + 0x10), 0);
}

TEST_P(GxCopyTest, AnotherHoldExposesReuseAfterAWriteToTheRearmedPage) {
    constexpr uint32_t a = kGuestBase + 0x800;
    Copy(a, GX_FALSE, GX_TF_RGBA8, 32, 32);
    Write(kGuestBase + 0x1900, 1);
    Flush(a + 0x800, 32, true);
    Write(a + 0x820, 9);
    Copy(kGuestBase + 0x1a00, GX_FALSE);
    Write(kGuestBase + 16, 1);
    Write(a + 0x10, 0);
    Write(a + 0x800, 7);
    Flush(a, 32);
    Flush(a + 0x800, 32);
    EXPECT_EQ(Read(a + 0x10), 0);
    EXPECT_EQ(Read(a + 0x820), 9);
}

TEST_P(GxCopyTest, AWriteOutsideTheRearmedCopyDoesNotSignalReuse) {
    constexpr uint32_t a = kGuestBase + 0x800;
    Copy(a, GX_FALSE, GX_TF_RGBA8, 32, 32);
    Write(kGuestBase + 0x1900, 1);
    Flush(a + 0x800, 32, true);
    Write(a + 0x820, 9);
    Copy(kGuestBase + 0x1a00, GX_FALSE);
    Write(kGuestBase + 16, 1);
    Write(kGuestBase + 0x1900, 2);
    Write(a + 0x800, 7);
    Flush(a, 32);
    Flush(a + 0x800, 32);
    EXPECT_EQ(Read(a + 0x10), 0x58);
    EXPECT_EQ(Read(a + 0x820), 9);
}

TEST_P(GxCopyTest, FirstHoldOfADirtyUnheldCopyExposesReuseOnTheSharedPage) {
    constexpr uint32_t b = kGuestBase + 0x400, a = kGuestBase + 0x1800;
    CopyUntilUnheld(b, 32, 32);
    Write(b + 0x10, 7);
    Write(a + 0x810, 0x33);
    Copy(a, GX_FALSE, GX_TF_RGBA8, 32, 32);
    Write(kGuestBase + 0x1700, 1);
    Flush(b + 0xc00, 32, true);
    Write(kGuestBase + 0x2900, 1);
    Write(a + 0x810, 0x33);
    Write(a, 7);
    Flush(a + 0x800, 32);
    Flush(a, 32);
    EXPECT_EQ(Read(a + 0x810), 0x33);
    EXPECT_EQ(Read(a), 7);
    EXPECT_TRUE(g_heldPages.empty());
    EXPECT_EQ(Read(b + 0x10), 7);
}

TEST_P(GxCopyTest, FirstHoldOfABusyEdgeDoesNotImplyReuseOfItsNeighbour) {
    constexpr uint32_t b = kGuestBase + 0x400, a = kGuestBase + 0x2800;
    Flush(kGuestBase + 0x5000, 32, true);
    Copy(b, GX_FALSE, GX_TF_RGBA8, 48, 40);
    for (int i = 0; !g_heldPages.empty() && i < 99; ++i) {
        Write(kGuestBase + 16, 1);
        Write(b + 0x1000, 7);
        Copy(b, GX_FALSE, GX_TF_RGBA8, 48, 40);
    }
    ASSERT_TRUE(g_heldPages.empty());
    Copy(a, GX_FALSE, GX_TF_RGBA8, 32, 32);
    Write(kGuestBase + 0x2700, 1);
    Write(b + 0x10, 7);
    Flush(b + 0x1000, 32, true);
    Write(kGuestBase + 0x3900, 1);
    Write(a, 7);
    Flush(a, 32);
    EXPECT_EQ(Read(a), 7);
    EXPECT_EQ(Read(kGuestBase + 0x3000), 0x78);
}

TEST_P(GxCopyTest, ReleasingADirtyCopyLeavesOtherHoldsOnTheSharedPage) {
    constexpr uint32_t b = kGuestBase + 0x400, c = kGuestBase + 0x1500, a = kGuestBase + 0x1800;
    CopyUntilUnheld(b, 32, 32);
    Write(b + 0xc10, 7);
    Copy(c, GX_FALSE);
    Copy(a, GX_FALSE, GX_TF_RGBA8, 32, 32);
    Write(kGuestBase + 0x1700, 1);
    Flush(c, 32, true);
    Flush(a, 32, true);
    Flush(b, 32, true);
    ASSERT_EQ(g_heldPages.size(), 6u);

    InvalidateInOrder(b, 32);
    EXPECT_EQ(g_heldPages.size(), 4u);
    InvalidateInOrder(c, 32);
    EXPECT_EQ(g_heldPages.size(), 4u);
    Write(kGuestBase + 0x2900, 1);
    Write(a, 7);
    Flush(a, 32);
    EXPECT_EQ(Read(a + 0x810), 0x68);
    EXPECT_EQ(Read(b + 0xc10), 7);
    EXPECT_TRUE(g_heldPages.empty());
}

TEST_P(GxCopyTest, OnlyIndependentHoldsCountWhenSeveralCopiesRearmTheSamePage) {
    constexpr uint32_t a = kGuestBase + 0x800;
    for (bool release : {false, true}) {
        Copy(a, GX_FALSE, GX_TF_RGBA8, 32, 32);
        Copy(kGuestBase + 0x200, GX_FALSE);
        Write(kGuestBase + 16, 1);
        Flush(kGuestBase + 0x200, 32, true);
        Flush(a, 32, true);
        Copy(kGuestBase + 0x400, GX_FALSE);
        if (release) InvalidateInOrder(kGuestBase + 0x400, 256);

        Write(kGuestBase + 0x1900, 1);
        Write(a + 0x810, 0);
        Write(a, 7);
        Flush(a + 0x800, 32);
        Flush(a, 32);
        EXPECT_EQ(Read(a + 0x810), release ? 0x58 : 0);
    }
}

TEST_P(GxCopyTest, StridedReplacementKeepsPendingPixelsBetweenItsRows) {
    constexpr uint32_t a = kGuestBase + 0x800;
    CopyUntilUnheld(a, 32, 32);
    Write(a + 0xf8, 0x81);
    Flush(a + 0x800, 32, true);
    ASSERT_EQ(Read(a + 0x800), 0x58);

    GX__SetTexCopySrc(0, 0, 8, 40);
    GX__SetTexCopyDst(16, 40, GX_TF_RGBA8, GX_FALSE);
    GX__CopyTex(a, GX_FALSE);
    Flush(a + 0x880, 32, true);
    EXPECT_EQ(Read(a + 0x880), 0x58);
}

TEST_P(GxCopyTest, SuccessiveReplacementsKeepOnlyUnclaimedPixels) {
    constexpr uint32_t a = kGuestBase + 0x800;
    CopyUntilUnheld(a, 32, 32);
    Write(a + 0xf8, 0x81);
    Flush(a + 0x800, 32, true);
    ASSERT_EQ(Read(a + 0x800), 0x58);

    GX__SetTexCopySrc(0, 0, 8, 40);
    GX__SetTexCopyDst(16, 40, GX_TF_RGBA8, GX_FALSE);
    GX__CopyTex(a, GX_FALSE);
    Copy(a, GX_FALSE);
    Copy(a + 0x8c0, GX_FALSE, GX_TF_RGBA8, 4, 4);
    InvalidateInOrder(a + 0x8a0, 32);
    Flush(a + 0x820, 0xe0, true);
    EXPECT_EQ(Read(a + 0x8c0), 0x60);
    EXPECT_EQ(Read(a + 0x820), 0);
    EXPECT_EQ(Read(a + 0x880), 0x58);
    EXPECT_EQ(Read(a + 0x8a0), 0);
}

TEST_P(GxCopyTest, PendingPixelsNeverReplaceANewerOverlappingCopy) {
    constexpr uint32_t newer = kGuestBase + 0x400, older = kGuestBase + 0x800;
    CopyUntilUnheld(newer, 32, 32);
    Copy(older, GX_FALSE, GX_TF_RGBA8, 32, 32);
    Copy(newer, GX_FALSE, GX_TF_RGBA8, 32, 32);
    Write(kGuestBase + 16, 1);
    Write(kGuestBase + 0x1700, 7);
    Flush(kGuestBase + 0x1700, 32);
    Flush(newer, 0x1000, true);
    EXPECT_EQ(Read(kGuestBase + 0x900), 0x54);
    EXPECT_EQ(Read(kGuestBase + 0x1700), 7);
}

TEST_P(GxCopyTest, LateReadOfAnOlderUnheldCopyKeepsNewerPendingPixels) {
    constexpr uint32_t older = kGuestBase + 0x400, newer = kGuestBase + 0x800;
    CopyUntilUnheld(older, 32, 32);
    Copy(newer, GX_FALSE, GX_TF_RGBA8, 32, 32);
    Write(kGuestBase + 16, 1);
    Write(kGuestBase + 0x1700, 7);
    Flush(kGuestBase + 0x1700, 32);

    Flush(older, 32, true);
    EXPECT_EQ(Read(older), 0x54);
    Flush(newer + 0x100, 32, true);
    EXPECT_EQ(Read(newer + 0x100), 0x58);
    EXPECT_EQ(Read(newer + 0x120), 0);
}

TEST_P(GxCopyTest, NewerReadbackKeepsTheUncoveredPartOfAnOlderUnheldCopy) {
    constexpr uint32_t older = kGuestBase + 0x400, newer = kGuestBase + 0x800;
    CopyUntilUnheld(older, 32, 32);
    Copy(newer, GX_FALSE, GX_TF_RGBA8, 32, 32);
    ASSERT_EQ(Read(newer), 0x58);
    Flush(older, 32, true);
    EXPECT_EQ(Read(older), 0x54);
    EXPECT_EQ(Read(newer), 0x58);
    EXPECT_EQ(Read(older + 0xfff), 0x58);
}

TEST_P(GxCopyTest, PendingReadbackKeepsTheOlderCopyRearmedByTheSameInvalidate) {
    constexpr uint32_t older = kGuestBase + 0x400, newer = kGuestBase + 0x800;
    CopyUntilUnheld(older, 32, 32);
    Copy(newer, GX_FALSE, GX_TF_RGBA8, 32, 32);
    Write(kGuestBase + 16, 1);
    Write(kGuestBase + 0x1700, 7);
    Flush(kGuestBase + 0x1700, 32);

    Flush(newer + 0x100, 32, true);
    Flush(older, 32, true);
    EXPECT_EQ(Read(older), 0x54);
    EXPECT_EQ(Read(newer + 0x100), 0x58);
    EXPECT_EQ(Read(newer + 0x120), 0);
}

TEST_P(GxCopyTest, StridedReadbackPreservesDirtyPagesAndLeavesCleanGapsForTheOlderCopy) {
    constexpr uint32_t older = kGuestBase + 0x400, newer = kGuestBase + 0x800;
    CopyUntilUnheld(older, 32, 32);
    Write(older + 16, 7);
    GX__SetTexCopySrc(0, 0, 8, 40);
    GX__SetTexCopyDst(16, 40, GX_TF_RGBA8, GX_FALSE);
    GX__CopyTex(newer, GX_FALSE);
    ASSERT_EQ(Read(newer), 0x58);
    Flush(newer + 0x800, 0x100, true);
    EXPECT_EQ(Read(newer + 0x880), 0x54);
    EXPECT_EQ(Read(newer + 0x800), 0x58);
    EXPECT_EQ(Read(newer + 0x980), 0);
    EXPECT_EQ(Read(older + 16), 7);
    EXPECT_EQ(Read(older), 0);
}

TEST_P(GxCopyTest, PlainFlushKeepsAnInvalidateOnAStillHeldPage) {
    constexpr uint32_t a = kGuestBase + 0x800;
    CopyUntilUnheld(a, 32, 32);
    Write(a + 0xf8, 0x81);
    Flush(a + 0x800, 32, true);
    Flush(a + 0x800, 32);
    EXPECT_EQ(Read(a + 0x800), 0x58);
    EXPECT_EQ(Read(a + 0xf8), 0x81);
}

TEST_P(GxCopyTest, WiderFlushPublishesOnlyTheGapsBetweenHeldRequests) {
    constexpr uint32_t a = kGuestBase + 0x800;
    CopyUntilUnheld(a, 32, 32);
    Write(a + 0xf8, 0x81);
    Flush(a + 0x820, 32, true);
    Flush(a + 0x860, 32, true);
    Flush(a + 0x800, 0xa0);
    EXPECT_EQ(Read(a + 0x820), 0x58);
    EXPECT_EQ(Read(a + 0x860), 0x58);
    Flush(a + 0x800, 0xc0, true);
    EXPECT_EQ(Read(a + 0x800), 0);
    EXPECT_EQ(Read(a + 0x840), 0);
    EXPECT_EQ(Read(a + 0x880), 0);
    EXPECT_EQ(Read(a + 0x8a0), 0x58);
}

TEST_P(GxCopyTest, LaterInvalidatesOnlyFillRequestedAndUnchangedPixels) {
    constexpr uint32_t address = kGuestBase + 0x800;
    CopyUntilUnheld(address, 32, 32);
    Write(address + 0xf8, 0x81);
    Flush(address + 0x800, 32, true);
    EXPECT_EQ(Read(address + 0x800), 0x58);
    EXPECT_EQ(Read(address + 0x820), 0);
    Write(address + 0x808, 0);
    Flush(address + 0x810, 48, true);
    EXPECT_EQ(Read(address + 0x808), 0);
    EXPECT_EQ(Read(address + 0x820), 0x58);
    Write(address + 0x840, 0x12);
    Flush(address + 0x840, 32, true);
    EXPECT_EQ(Read(address + 0x840), 0x12);
    EXPECT_EQ(g_downloads, 1u);
}

TEST_P(GxCopyTest, FlushOfADrawnOnBufferKeepsTheCleanOpenEdge) {
    constexpr uint32_t address = kGuestBase + 0x800;
    Copy(address, GX_FALSE, GX_TF_RGBA8, 48, 40);
    Write(kGuestBase + 16, 1);
    Write(kGuestBase + 0x2ff0, 1);
    Write(address + 0x10, 7);
    Flush(address, 0x1e00);
    EXPECT_EQ(Read(address + 0x10), 7);
    EXPECT_EQ(Read(kGuestBase + 0x2000), 0x58);
}

TEST_P(GxCopyTest, PartialInvalidationDoesNotReleaseTheRestOfAReusedPage) {
    constexpr uint32_t address = kGuestBase + 0x800;
    Copy(address, GX_FALSE, GX_TF_RGBA8, 32, 32);
    Write(kGuestBase + 16, 1);
    Write(address + 0x10, 0);
    Flush(address + 0x200, 32, true);
    Flush(address + 0x230, 16, true);
    Flush(address + 0x210, 32, true);
    Write(address + 0x800, 7);
    Flush(address + 0x800, 32);
    EXPECT_EQ(Read(address + 0x10), 0);
    EXPECT_EQ(Read(address + 0x1ff), 0);
    EXPECT_EQ(Read(address + 0x200), 0x58);
    EXPECT_EQ(Read(address + 0x23f), 0x58);
    EXPECT_EQ(Read(address + 0x240), 0);
    EXPECT_EQ(Read(address + 0x800), 7);
}

TEST_P(GxCopyTest, InvalidateAcrossDirtyAndCleanPagesStillFetchesCleanBytes) {
    constexpr uint32_t address = kGuestBase + 0x800;
    Copy(address, GX_FALSE, GX_TF_RGBA8, 32, 32);
    Write(kGuestBase + 16, 1);
    Write(address + 0xf8, 0x81);
    Write(kGuestBase + 0x1900, 1);
    Flush(address, 0x1000, true);
    EXPECT_EQ(Read(address + 0xf8), 0x81);
    EXPECT_EQ(Read(address + 0x800), 0x58);
}

TEST_P(GxCopyTest, InvalidateRestoresTheTrapAfterAHostRead) {
    constexpr uint32_t address = kGuestBase + 0x800;
    Copy(address, GX_FALSE);
    GuestWait::t_runningGuest = false;
    Read(address);
    GuestWait::t_runningGuest = true;
    EXPECT_EQ(g_downloads, 0u);
    Flush(address, 32, true);
    EXPECT_EQ(Read(address), 0x58);
}

TEST_P(GxCopyTest, RepeatingACopyAfterOneBusyEdgeReleasesTheOtherEdge) {
    constexpr uint32_t address = kGuestBase + 0x800;
    for (const uint32_t neighbour : {kGuestBase + 16, kGuestBase + 0x2ff0}) {
        Copy(address, GX_FALSE, GX_TF_RGBA8, 48, 40);
        ASSERT_EQ(g_heldPages.size(), 6u);
        Write(neighbour, 1);
        ASSERT_EQ(g_heldPages.size(), 4u);
        Copy(address, GX_FALSE, GX_TF_RGBA8, 48, 40);
        EXPECT_EQ(g_heldPages.size(), 2u);
        InvalidateInOrder(address, 32);
        EXPECT_TRUE(g_heldPages.empty());
    }
    EXPECT_EQ(g_downloads, 0u);
}

TEST_P(GxCopyTest, ACopyNobodyReadsIsNotHeldForever) {
    constexpr uint32_t address = kGuestBase + 0x800;
    CopyUntilUnheld(address, 8, 8);
    Write(address, 7);
    Copy(address, GX_FALSE);
    EXPECT_TRUE(g_heldPages.empty());
    EXPECT_EQ(g_downloads, 0u);
    // the usual warning before a read brings back the newest copy
    Flush(address, 256, true);
    EXPECT_EQ(Read(address), 0x58);
    Copy(address, GX_FALSE);
    EXPECT_FALSE(g_heldPages.empty());
}

TEST_P(GxCopyTest, LateInvalidateDoesNotOverwriteAReusedAllocation) {
    constexpr uint32_t address = kGuestBase + 0x800;
    CopyUntilUnheld(address, 16, 16);
    // the new object sets its pointers before invalidating the first matrix buffer
    Write(address + 0xf8, 0x81);
    Write(address + 0x340, 0x46);
    Flush(address + 0x200, 0x80, true);
    EXPECT_EQ(Read(address + 0xf8), 0x81);
    EXPECT_EQ(Read(address + 0x340), 0x46);
    EXPECT_EQ(g_downloads, 0u);
    EXPECT_TRUE(g_heldPages.empty());
}

TEST_P(GxCopyTest, LateInvalidatePreservesUntouchedPagesOfAnUnheldCopy) {
    constexpr uint32_t address = kGuestBase + 0x800;
    CopyUntilUnheld(address, 32, 32);
    Write(address + 0xf8, 0x81);
    Flush(address + 0x800, 32, true);
    EXPECT_EQ(Read(address + 0x800), 0x58);
    EXPECT_EQ(Read(address + 0xf8), 0x81);
    EXPECT_EQ(g_downloads, 1u);
}

TEST_P(GxCopyTest, WritingBackAnOlderCopyDoesNotCancelTheNewerUnheldOne) {
    constexpr uint32_t address = kGuestBase + 0x800;
    CopyUntilUnheld(address, 32, 32);
    Copy(kGuestBase, GX_FALSE, GX_TF_RGBA8, 32, 32);
    Copy(address, GX_FALSE, GX_TF_RGBA8, 32, 32);
    EXPECT_EQ(Read(kGuestBase), 0x50);
    Flush(address, 32, true);
    EXPECT_EQ(Read(address), 0x58);
}

TEST_P(GxCopyTest, LateInvalidateOfADirtyPagePreservesAReusedBuffer) {
    constexpr uint32_t address = kGuestBase + 0x800;
    CopyUntilUnheld(address, 32, 32);
    Write(address + 0xf8, 0x81);
    Write(address + 0x900, 0);
    Flush(address, 0x80, true);
    EXPECT_EQ(Read(address + 0x900), 0);
    EXPECT_EQ(Read(address + 0xf8), 0x81);
}

TEST_P(GxCopyTest, ReadingADirtyPageFirstStillFetchesTheInvalidatedPage) {
    constexpr uint32_t address = kGuestBase + 0x800;
    CopyUntilUnheld(address, 32, 32);
    Write(address + 0xf8, 0x81);
    Flush(address + 0x800, 32, true);
    EXPECT_EQ(Read(address + 0xf8), 0x81);
    EXPECT_EQ(Read(address + 0x800), 0x58);
}

TEST_P(GxCopyTest, LateInvalidateIgnoresWritesToTileRowPadding) {
    constexpr uint32_t address = kGuestBase + 0x800;
    CopyUntilUnheld(address, 8, 8, 16);
    Write(address + 128, 7);
    Flush(address, 32, true);
    EXPECT_EQ(Read(address), 0x58);
    EXPECT_EQ(Read(address + 128), 7);
    EXPECT_EQ(Read(address + 256), 0x58);
    EXPECT_EQ(g_downloads, 1u);
}

TEST_P(GxCopyTest, CpuWritesSurviveALaterFetch) {
    Copy(kGuestBase, GX_FALSE, GX_TF_RGBA8, 48, 64);
    Write(kGuestBase + 0x1010, 7);
    EXPECT_EQ(g_downloads, 0u);
    EXPECT_EQ(Read(kGuestBase), 0x50);
    EXPECT_EQ(g_guestBytes[0x1010], 7);
    EXPECT_EQ(g_guestBytes[0x2000], 0x50);

    // a native writes through the host's view, which has no traps
    Copy(kGuestBase, GX_FALSE, GX_TF_RGBA8, 48, 64);
    g_guestBytes[0x1020] = 9;
    EXPECT_EQ(Read(kGuestBase + 0x1020), 9);
    EXPECT_EQ(g_downloads, 1u);
    EXPECT_EQ(Read(kGuestBase + 0x2000), 0x50);
    EXPECT_EQ(g_guestBytes[0x1020], 9);
}

TEST_P(GxCopyTest, DrawingOnACopyTheGameReadsKeepsTheRestOfThePage) {
    Copy(kGuestBase, GX_FALSE, GX_TF_RGBA8, 48, 64);
    EXPECT_EQ(Read(kGuestBase), 0x50);
    g_guestBytes.fill(0);
    Copy(kGuestBase, GX_FALSE, GX_TF_RGBA8, 48, 64);
    Write(kGuestBase + 0x1010, 7);
    EXPECT_EQ(Read(kGuestBase + 0x1010), 7);
    EXPECT_EQ(Read(kGuestBase + 0x1011), 0x50);
    EXPECT_EQ(Read(kGuestBase + 0x2000), 0x50);
}

TEST_P(GxCopyTest, WorkerDoesNotWaitForItselfNextToACopy) {
    if (!GetParam()) GTEST_SKIP() << "only the worker can wait for itself";
#if defined(MKW_GUEST_FLAT_FIXED_PAGE_SIZE)
    GTEST_SKIP() << "the worker never meets a held page here";
#else
    Copy(kGuestBase, GX_FALSE, GX_TF_RGBA8, 48, 64);
    const auto held = g_heldPages.size();
    GuestFlat::g_requiresCheckedAccess = true;
    GxWorker::Run([] { g_heldHandler(kGuestBase + 0x10, false); });
    GxWorker::Sync();
    GuestFlat::g_requiresCheckedAccess = false;
    EXPECT_EQ(g_heldPages.size(), held);
    EXPECT_EQ(g_downloads, 0u);
    EXPECT_EQ(Read(kGuestBase), 0x50);
#endif
}

TEST_P(GxCopyTest, CacheOpsOnlyRetireCopiesTheCpuWroteOver) {
    Copy(kGuestBase, GX_FALSE, GX_TF_RGBA8, 48, 64);
    Flush(kGuestBase, 0x3000);
    Flush(kGuestBase, 0x3000, true);
    Drain();
    EXPECT_TRUE(HasTexture(kGuestBase));
    EXPECT_EQ(g_downloads, 0u);
    // the gpu has to see both the copy and what the cpu drew over it
    Write(kGuestBase + 0x1010, 7);
    Flush(kGuestBase, 0x3000);
    Drain();
    EXPECT_FALSE(HasTexture(kGuestBase));
    EXPECT_EQ(g_downloads, 1u);
    EXPECT_EQ(g_guestBytes[0], 0x50);
    EXPECT_EQ(g_guestBytes[0x1010], 7);
}

TEST_P(GxCopyTest, ReplacedCopiesAreNeverFetched) {
    Copy(kGuestBase, GX_FALSE, GX_TF_RGBA8, 48, 64);
    InvalidateInOrder(kGuestBase + 0x100, 32);
    EXPECT_TRUE(g_heldPages.empty());
    Copy(kGuestBase + 0x1000, GX_FALSE);
    Copy(kGuestBase, GX_FALSE, GX_TF_RGBA8, 48, 64);
    EXPECT_EQ(Read(kGuestBase + 0x1000), 0x50);
    EXPECT_EQ(g_downloads, 1u);
    Drain();
    EXPECT_FALSE(HasTexture(kGuestBase + 0x1000));
}

TEST_P(GxCopyTest, DisplayNeighbourDoesNotForceAnotherBufferOnAnUntouchedPage) {
    constexpr uint32_t size = 4 * 1280;
    constexpr uint32_t other = kGuestBase + size + 32;
    GX__SetDispCopySrc(0, 0, 640, 4);
    GX__SetDispCopyDst(640, 4);
    GX__SetDispCopyYScale(1.0f);
    GX__CopyDisp(kGuestBase, GX_FALSE);
    GX__CopyDisp(other, GX_FALSE);
    Drain();
    EXPECT_EQ(Read(other + size + 32), 0);
    EXPECT_EQ(g_downloads, 1u);
    EXPECT_EQ(Read(other + size - 1), 0x82);
    EXPECT_EQ(g_guestBytes[size - 1], 0);
    EXPECT_EQ(Read(kGuestBase + size - 1), 0x81);
    EXPECT_EQ(g_downloads, 2u);
    EXPECT_TRUE(g_heldPages.empty());
}

TEST_P(GxCopyTest, CopiesThatShareAPageArriveTogether) {
    Copy(kGuestBase, GX_FALSE);
    Copy(kGuestBase + 0x100, GX_FALSE);
    EXPECT_EQ(Read(kGuestBase), 0x50);
    EXPECT_EQ(g_guestBytes[0x100], 0x51);
    EXPECT_EQ(g_downloads, 2u);
    // where they overlap, the later copy wins
    Copy(kGuestBase + 0x100, GX_FALSE, GX_TF_RGBA8, 8, 16);
    Copy(kGuestBase, GX_FALSE, GX_TF_RGBA8, 8, 12);
    EXPECT_EQ(Read(kGuestBase + 0x2f0), 0x51);
    EXPECT_EQ(g_guestBytes[0x17f], 0x50);
    EXPECT_EQ(g_guestBytes[0x180], 0x51);
}

TEST_P(GxCopyTest, ACopyThatReachedMemoryIsNotFetchedForItsNeighbour) {
    // the second buffer starts on the last page of the first one
    Copy(kGuestBase + 0x1800, GX_FALSE, GX_TF_RGBA8, 8, 16);
    EXPECT_EQ(Read(kGuestBase + 0x1800), 0x68);
    Write(kGuestBase + 0x1800, 7);
    Flush(kGuestBase + 0x1800, 0x200);
    Copy(kGuestBase, GX_FALSE, GX_TF_RGBA8, 32, 48);
    EXPECT_EQ(Read(kGuestBase), 0x50);
    EXPECT_EQ(g_downloads, 2u);
    EXPECT_EQ(g_guestBytes[0x1800], 7);
    EXPECT_EQ(g_guestBytes[0x1801], 0x68);
}

TEST_P(GxCopyTest, RetraceCopyPresentsOnceAfterRecording) {
    g_present = XfbPresent::OnCopy;
    Draw();
    GX__CopyDisp(kGuestBase, GX_TRUE);
    ASSERT_EQ(stub::copyObservations.size(), 1u);
    EXPECT_EQ(g_presents, 1u);
    EXPECT_EQ(g_overlayDraws, 1u);
    EXPECT_EQ(g_gxFrameCount, 1);
}

TEST_P(GxCopyTest, CopyIsRecordedBehindABusyWorkerWithItsCallTimeState) {
    if (!GetParam()) {
        GTEST_SKIP() << "only the worker defers copies";
    }
    std::atomic<bool> release{false};
    GxWorker::Submit([&release] {
        while (!release.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
    });
    // Unblocks a copy that wrongly waits for the worker, so the failure is an assertion, not a hang.
    std::thread watchdog([&release] {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!release.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        release.store(true, std::memory_order_release);
    });
    Draw();
    Copy(kGuestBase, GX_TRUE);
    GX__PeekZ(0, 0, kGuestBase + 2048);
    const bool returnedWhileBlocked = !release.load(std::memory_order_acquire);
    // Later setters must not leak into the queued copy.
    GX__SetTexCopySrc(0, 0, 16, 16);
    GX__SetTexCopyDst(16, 16, GX_TF_RGBA8, GX_FALSE);
    Draw();
    Copy(kGuestBase + 1024, GX_FALSE, GX_TF_RGBA8, 4, 4);
    EXPECT_TRUE(returnedWhileBlocked);
    release.store(true, std::memory_order_release);
    watchdog.join();
    Drain();
    ASSERT_EQ(stub::copyObservations.size(), 2u);
    const auto& first = stub::copyObservations[0];
    EXPECT_EQ(first.draws, 1u);
    EXPECT_TRUE(first.clearColor);
    EXPECT_EQ(first.rect.x, 2);
    EXPECT_EQ(first.rect.y, 4);
    EXPECT_EQ(first.rect.width, 8);
    EXPECT_EQ(first.rect.height, 8);
    const auto& second = stub::copyObservations[1];
    EXPECT_EQ(second.draws, 2u);
    EXPECT_FALSE(second.clearColor);
    EXPECT_EQ(second.rect.width, 4);
    EXPECT_EQ(second.rect.height, 4);
    ASSERT_EQ(g_efbCopyDestinations.size(), 2u);
    EXPECT_EQ(g_efbCopyDestinations.at(CanonicalizeGxMainRamAddress(kGuestBase)).span,
              GXGetTexBufferSize(8, 8, GX_TF_RGBA8, GX_FALSE, 0));
    EXPECT_EQ(g_efbCopyDestinations.at(CanonicalizeGxMainRamAddress(kGuestBase + 1024)).span,
              GXGetTexBufferSize(4, 4, GX_TF_RGBA8, GX_FALSE, 0));
    EXPECT_EQ(g_drawDoneCallbacks.load(), 0u);
}

TEST_P(GxCopyTest, CopyAfterAnInvalidationRegistersTheDestinationAgain) {
    Copy(kGuestBase, GX_FALSE);
    InvalidateInOrder(kGuestBase, 256);
    Copy(kGuestBase, GX_FALSE, GX_TF_RGBA8, 4, 4);
    Drain();
    EXPECT_TRUE(aurora::gx::g_gxState.copyTextures.contains(GuestToHostPtr(kGuestBase)));
    ASSERT_EQ(g_efbCopyDestinations.size(), 1u);
    EXPECT_EQ(g_efbCopyDestinations.at(CanonicalizeGxMainRamAddress(kGuestBase)).span,
              GXGetTexBufferSize(4, 4, GX_TF_RGBA8, GX_FALSE, 0));
}

TEST_P(GxCopyTest, FullCopyRetiresOnlyCompletelyOverwrittenDestinations) {
    Copy(kGuestBase + 64, GX_FALSE, GX_TF_RGBA8, 4, 4);
    Copy(kGuestBase + 192, GX_FALSE, GX_TF_RGBA8, 4, 8);
    Copy(kGuestBase + 320, GX_FALSE, GX_TF_RGBA8, 4, 4);
    Copy(0xc0001000, GX_FALSE, GX_TF_RGBA8, 8, 8);
    Drain();
    const auto& copies = aurora::gx::g_gxState.copyTextures;
    EXPECT_TRUE(copies.contains(GuestToHostPtr(kGuestBase)));
    EXPECT_FALSE(copies.contains(GuestToHostPtr(kGuestBase + 64)));
    EXPECT_TRUE(copies.contains(GuestToHostPtr(kGuestBase + 192)));
    EXPECT_TRUE(copies.contains(GuestToHostPtr(kGuestBase + 320)));
    EXPECT_EQ(g_efbCopyDestinations.size(), 3u);
    InvalidateInOrder(kGuestBase, 384);
    Drain();
    std::lock_guard guard(g_efbCopyDestinationsMutex);
    EXPECT_TRUE(g_efbCopyDestinations.empty());
    EXPECT_FALSE(AnyEfbCopyBucketLocked(CanonicalizeGxMainRamAddress(kGuestBase), 384));
}

TEST_P(GxCopyTest, StridedCopyIgnoresUnwrittenRowsAndAdjacentTiles) {
    constexpr uint32_t stride = 8192;
    constexpr uint32_t rowBytes = 256;
    constexpr uint32_t second = kGuestBase + rowBytes;
    GX__SetTexCopySrc(0, 0, 32, 32);
    GX__SetTexCopyDst(1024, 1024, GX_TF_RGB5A3, GX_FALSE);
    GX__CopyTex(kGuestBase, GX_FALSE);
    GX__CopyTex(second, GX_FALSE);
    InvalidateInOrder(kGuestBase + 255 * stride, 64);
    InvalidateInOrder(second + 7 * stride + rowBytes, 32);
    InvalidateInOrder(second + rowBytes, stride - 2 * rowBytes);
    Drain();
    EXPECT_EQ(g_efbCopyDestinations.size(), 2u);

    InvalidateInOrder(second + 7 * stride - 1, 1);
    Drain();
    EXPECT_FALSE(g_efbCopyDestinations.contains(CanonicalizeGxMainRamAddress(kGuestBase)));
    EXPECT_TRUE(g_efbCopyDestinations.contains(CanonicalizeGxMainRamAddress(second)));

    InvalidateInOrder(kGuestBase + stride, rowBytes + 1);
    Drain();
    EXPECT_TRUE(g_efbCopyDestinations.empty());
}

TEST_P(GxCopyTest, ReusingSameSpanReplacesRowLayout) {
    GX__SetTexCopySrc(0, 0, 4, 8);
    GX__SetTexCopyDst(12, 8, GX_TF_RGBA8, GX_FALSE);
    GX__CopyTex(kGuestBase, GX_FALSE);
    InvalidateInOrder(kGuestBase + 64, 128);
    Drain();
    EXPECT_EQ(g_efbCopyDestinations.size(), 1u);

    Copy(kGuestBase, GX_FALSE, GX_TF_RGBA8, 8, 8);
    InvalidateInOrder(kGuestBase + 64, 128);
    Drain();
    EXPECT_TRUE(g_efbCopyDestinations.empty());
}

TEST_P(GxCopyTest, HalfScaleUsesSourceDimensionsAndKeepsDestinationPitch) {
    GX__SetTexCopySrc(0, 0, 17, 17);
    GX__SetTexCopyDst(16, 16, GX_TF_RGBA8, 3);
    GX__CopyTex(kGuestBase, GX_FALSE);
    Drain();
    const auto& copy = aurora::gx::g_gxState.copyTextures.at(GuestToHostPtr(kGuestBase));
    EXPECT_EQ(copy.width, 8u);
    EXPECT_EQ(copy.height, 8u);
    EXPECT_EQ(gxState().texCopyDstWidth, 16u);
    EXPECT_EQ(gxState().texCopyDstHeight, 16u);
    ASSERT_EQ(stub::copyObservations.size(), 1u);
    EXPECT_EQ(stub::copyObservations.front().rect.width, 17);
    const auto& range = g_efbCopyDestinations.at(CanonicalizeGxMainRamAddress(kGuestBase));
    EXPECT_EQ(range.stride, 256u);
    EXPECT_EQ(range.rowBytes, 128u);
    EXPECT_EQ(range.span, 384u);
    InvalidateInOrder(kGuestBase + 128, 128);
    InvalidateInOrder(kGuestBase + 384, 1);
    Drain();
    EXPECT_EQ(g_efbCopyDestinations.size(), 1u);
    InvalidateInOrder(kGuestBase + 383, 1);
    Drain();
    EXPECT_TRUE(g_efbCopyDestinations.empty());
}

TEST_P(GxCopyTest, ShorterSourceLeavesTheNextTileRowAlone) {
    Copy(kGuestBase + 128, GX_FALSE, GX_TF_RGBA8, 4, 4);
    GX__SetTexCopySrc(0, 0, 8, 4);
    GX__SetTexCopyDst(8, 16, GX_TF_RGBA8, GX_FALSE);
    GX__CopyTex(kGuestBase, GX_FALSE);
    InvalidateInOrder(kGuestBase + 192, 32);
    Drain();
    ASSERT_EQ(g_efbCopyDestinations.size(), 2u);
    EXPECT_EQ(g_efbCopyDestinations.at(CanonicalizeGxMainRamAddress(kGuestBase)).span, 128u);
    EXPECT_EQ(gxState().copyTextures.at(GuestToHostPtr(kGuestBase)).height, 4u);
}

TEST_P(GxCopyTest, IntensityCopyClipsToEfbBeforeComputingTileRows) {
    GX__SetTexCopySrc(1024 + 632, 1024 + 520, 1024 + 16, 16);
    GX__SetTexCopyDst(32, 32, GX_TF_I8, 2);
    GX__CopyTex(kGuestBase, GX_FALSE);
    GX__SetTexCopySrc(328, 1020, 4, 4);
    GX__CopyTex(kGuestBase + 512, GX_TRUE);
    Drain();
    ASSERT_EQ(stub::copyObservations.size(), 1u);
    const auto& rect = stub::copyObservations.front().rect;
    EXPECT_EQ(rect.x, 632);
    EXPECT_EQ(rect.y, 520);
    EXPECT_EQ(rect.width, 8);
    EXPECT_EQ(rect.height, 8);
    const auto& copy = aurora::gx::g_gxState.copyTextures.at(GuestToHostPtr(kGuestBase));
    EXPECT_EQ(copy.width, 8u);
    EXPECT_EQ(copy.height, 8u);
    ASSERT_EQ(g_efbCopyDestinations.size(), 1u);
    const auto& range = g_efbCopyDestinations.begin()->second;
    EXPECT_EQ(range.stride, 128u);
    EXPECT_EQ(range.rowBytes, 32u);
    EXPECT_EQ(range.span, 160u);
}

TEST_P(GxCopyTest, PixelWriteMasksAndCopyClearUseBitZero) {
    GX__SetDither(2);
    GX__SetZCompLoc(2);
    GX__SetDstAlpha(2, 0x134);
    GX__SetZTexture(6, GX_TF_Z16, 0xff123456);
    GX__SetColorUpdate(2);
    GX__SetAlphaUpdate(3);
    GX__SetZMode(3, GX_ALWAYS, 2);
    Copy(kGuestBase, GX_TRUE);
    GX__SetColorUpdate(3);
    GX__SetAlphaUpdate(2);
    GX__SetZMode(2, GX_ALWAYS, 3);
    Copy(kGuestBase + 512, GX_TRUE);
    GX__CopyTex(kGuestBase + 1024, 2);
    Drain();
    ASSERT_EQ(stub::copyObservations.size(), 3u);
    const auto& first = stub::copyObservations[0];
    EXPECT_FALSE(first.clearColor);
    EXPECT_TRUE(first.clearAlpha);
    EXPECT_FALSE(first.clearDepth);
    const auto& second = stub::copyObservations[1];
    EXPECT_TRUE(second.clearColor);
    EXPECT_FALSE(second.clearAlpha);
    EXPECT_TRUE(second.clearDepth);
    EXPECT_FALSE(stub::copyObservations[2].clearColor);
    EXPECT_FALSE(stub::copyObservations[2].clearDepth);
    const auto& regs = gxState().bpRegCache;
    EXPECT_EQ(regs[0x41] & 4u, 0u);
    EXPECT_EQ(regs[0x42] & 0x1ffu, 0x34u);
    EXPECT_EQ(regs[0x43] & 0x40u, 0u);
    EXPECT_EQ(regs[0xf4] & 0xffffffu, 0x123456u);
    EXPECT_EQ(regs[0xf5] & 0xffffffu, 9u);
}

TEST_P(GxCopyTest, InvalidationRetiresTheQueuedCopyBeforeLaterConsumers) {
    Copy(kGuestBase, GX_FALSE);
    Copy(kGuestBase + 512, GX_FALSE);
    InvalidateInOrder(kGuestBase, 256);
    Drain();
    EXPECT_FALSE(aurora::gx::g_gxState.copyTextures.contains(GuestToHostPtr(kGuestBase)));
    EXPECT_TRUE(aurora::gx::g_gxState.copyTextures.contains(GuestToHostPtr(kGuestBase + 512)));
    EXPECT_EQ(g_efbCopyDestinations.size(), 1u);
    EXPECT_EQ(g_drawDoneCallbacks.load(), 0u);
}

TEST_P(GxCopyTest, DepthProbeReadsBackWithoutTheWait) {
    const auto probe = kGuestBase + (GetParam() ? 2048u : 3072u);
    Copy(probe, GX_FALSE, GX_TF_Z8, 4, 4);
    Drain();
    ASSERT_EQ(stub::copyObservations.size(), 1u);
    EXPECT_FALSE(stub::readbackJobs.empty());
    EXPECT_EQ(g_guestBytes[probe - kGuestBase], 0xff);
    EXPECT_EQ(g_drawDoneCallbacks.load(), 0u);
}

TEST_P(GxCopyTest, NetplayDepthProbesBelongToTheirOwnCopy) {
    Netplay::Clock::Start();
    aurora::g_config.inlineFifo = true;
    g_guestBytes.fill(0x55);
#if !defined(MKW_GUEST_FLAT_FIXED_PAGE_SIZE)
    GuestFlat::g_requiresCheckedAccess = true;
#endif
    GX__SetTexCopySrc(0, 0, 8, 8);
    GX__SetTexCopyDst(64, 64, GX_TF_Z8, GX_FALSE);
    GX__CopyTex(kGuestBase, GX_FALSE);
    Drain();
#if !defined(MKW_GUEST_FLAT_FIXED_PAGE_SIZE)
    GuestFlat::g_requiresCheckedAccess = false;
#endif
    EXPECT_TRUE(stub::readbackJobs.empty());
    EXPECT_EQ(g_guestBytes[0], 0x55);
    EXPECT_EQ(aurora::gx::g_gxState.copyTextures.at(GuestToHostPtr(kGuestBase)).width, 8u);
    EXPECT_EQ(Read(kGuestBase + 0x400), 0x55);
    EXPECT_EQ(Read(kGuestBase), 0x50);
    EXPECT_EQ(Read(kGuestBase + 32), 0x55);
    EXPECT_EQ(Read(kGuestBase + 256), 0x50);
    EXPECT_EQ(g_downloads, 1u);
    EXPECT_FALSE(Netplay::invalidFrame);
}

TEST_P(GxCopyTest, StridedDepthDoesNotBecomeAPackedProbe) {
    g_guestBytes.fill(0x55);
    GX__SetTexCopySrc(0, 0, 8, 8);
    GX__SetTexCopyDst(64, 64, GX_TF_Z8, GX_FALSE);
    GX__CopyTex(kGuestBase, GX_FALSE);
    Drain();
    ASSERT_EQ(g_efbCopyDestinations.size(), 1u);
    const auto& range = g_efbCopyDestinations.begin()->second;
    EXPECT_EQ(range.stride, 256u);
    EXPECT_EQ(range.rowBytes, 32u);
    EXPECT_EQ(range.span, 288u);
    EXPECT_EQ(g_guestBytes[32], 0x55u);
    EXPECT_TRUE(stub::readbackJobs.empty());
}

TEST(GxDisplayCopyTest, RetraceCallbacksAndWakeupEachSeeTheInterruptedRegisterFile) {
    CpuContext caller{};
    caller.gpr[1] = 0x81000000;
    caller.gpr[3] = 0x1234;
    caller.gpr[29] = 0x5678;
    caller.lr = 0x80001020;
    CpuContextScope outer(&caller);
    for (uint32_t argument : {42u, 42u, 0x80001800u}) {
        InvokeViInterrupt(caller, argument, [&](CpuContext* cpu) {
            EXPECT_EQ(TryGetCpuContext(), cpu);
            EXPECT_NE(cpu, &caller);
            EXPECT_EQ(cpu->gpr[1], 0x81000000u);
            EXPECT_EQ(cpu->gpr[3], argument);
            EXPECT_EQ(cpu->gpr[29], 0x5678u);
            EXPECT_EQ(cpu->lr, 0x80001020u);
            cpu->gpr[1] = cpu->gpr[3] = cpu->gpr[29] = cpu->lr = 0;
        });
        EXPECT_EQ(TryGetCpuContext(), &caller);
        EXPECT_EQ(caller.gpr[3], 0x1234u);
        EXPECT_EQ(caller.gpr[29], 0x5678u);
    }
}

TEST(GxDisplayCopyTest, RetraceExceptionRestoresTheAmbientContext) {
    CpuContext caller{};
    CpuContextScope outer(&caller);
    EXPECT_THROW(InvokeViInterrupt(caller, 7, [](CpuContext*) { throw std::runtime_error("callback"); }),
                 std::runtime_error);
    EXPECT_EQ(TryGetCpuContext(), &caller);
}

TEST(GxDisplayCopyTest, BootModeFollowsTheConsoleFormatAndPal60Setting) {
    EXPECT_EQ(GxDisplayCopy::BootMode(VI_NTSC, false), VI_TVMODE_NTSC_INT);
    EXPECT_EQ(GxDisplayCopy::BootMode(VI_NTSC, true), VI_TVMODE_NTSC_INT);
    EXPECT_EQ(GxDisplayCopy::BootMode(VI_PAL, false), VI_TVMODE_PAL_INT);
    EXPECT_EQ(GxDisplayCopy::BootMode(VI_PAL, true), VI_TVMODE_EURGB60_INT);
    EXPECT_EQ(GxDisplayCopy::BootMode(VI_EURGB60, false), VI_TVMODE_EURGB60_INT);
    EXPECT_EQ(GxDisplayCopy::BootMode(0xFFFFFFFFu, false), VI_TVMODE_NTSC_INT);
}

TEST(GxDisplayCopyTest, BootFormatAndConfiguredScanModeLatchTogether) {
    using namespace std::chrono_literals;
    GxDisplayCopy state;
    state.InitMode(VI_TVMODE_PAL_INT);
    EXPECT_EQ(state.current.Interval(), 20000us);
    state.Latch(true);
    EXPECT_EQ(state.current.TvFormat(), VI_PAL);
    state.ConfigureMode(VI_TVMODE(VI_EURGB60, VI_PROGRESSIVE), VI_PAL);
    state.Flush();
    EXPECT_EQ(state.current.TvFormat(), VI_PAL);
    EXPECT_EQ(state.current.ScanMode(), VI_INTERLACE);
    state.Latch(false);
    EXPECT_EQ(state.current.TvFormat(), VI_EURGB60);
    EXPECT_EQ(state.current.ScanMode(), VI_PROGRESSIVE);
    EXPECT_EQ(state.current.Interval(), 16666us);
}

TEST(GxDisplayCopyTest, ScanSwitchHoldsTheEntireFlushUntilFirstField) {
    GxDisplayCopy state;
    state.ConfigureMode(VI_TVMODE_NTSC_PROG, VI_NTSC);
    state.pending.viYOrigin = 1;
    state.pending.black = true;
    state.Select(kGuestBase);
    EXPECT_FALSE(state.Copy({kGuestBase}));
    EXPECT_FALSE(state.Flush());
    EXPECT_FALSE(state.Flush());
    EXPECT_FALSE(state.Copy({kGuestBase}));
    EXPECT_FALSE(state.Latch(true));
    EXPECT_EQ(state.current.ScanMode(), VI_INTERLACE);
    EXPECT_FALSE(state.current.black);
    EXPECT_EQ(state.current.frameBuffer, 0u);
    EXPECT_EQ(state.flushed.frameBuffer, kGuestBase);
    EXPECT_TRUE(state.Latch(false));
    EXPECT_EQ(state.current.ScanMode(), VI_PROGRESSIVE);
    EXPECT_TRUE(state.current.black);
    EXPECT_EQ(state.current.frameBuffer, kGuestBase);
}

TEST(GxDisplayCopyTest, TvFormatAloneCanSwitchOnEitherField) {
    GxDisplayCopy state;
    state.InitMode(VI_TVMODE_PAL_INT);
    state.ConfigureMode(VI_TVMODE_EURGB60_INT, VI_PAL);
    state.Flush();
    state.Latch(true);
    EXPECT_EQ(state.current.TvFormat(), VI_EURGB60);
}

TEST(GxDisplayCopyTest, NtscAndMpalUseTheBootSignalAndDebugFormatsReportTheirFamily) {
    GxDisplayCopy state;
    const auto& mode = state.pending;
    state.ConfigureMode(VI_TVMODE_NTSC_DS, VI_MPAL);
    EXPECT_EQ(mode.TvFormat(), VI_MPAL);
    EXPECT_EQ(mode.ScanMode(), VI_NON_INTERLACE);
    state.ConfigureMode(VI_TVMODE_MPAL_INT, VI_NTSC);
    EXPECT_EQ(mode.TvFormat(), VI_NTSC);
    state.ConfigureMode(VI_TVMODE_DEBUG_PAL_INT, VI_PAL);
    EXPECT_EQ(mode.TvFormat(), VI_PAL);
    state.ConfigureMode(VI_TVMODE(8, VI_PROGRESSIVE), VI_NTSC);
    EXPECT_EQ(mode.TvFormat(), VI_NTSC);
    EXPECT_EQ(mode.ScanMode(), VI_NON_INTERLACE);
}

TEST(GxDisplayCopyTest, LineCounterUsesTheScanModeAndWrapsAtRetrace) {
    using namespace std::chrono_literals;
    GxDisplayCopy::Output mode;
    mode.xfbHeight = 240;
    EXPECT_EQ(mode.CurrentLine(-1us), 0u);
    EXPECT_EQ(mode.CurrentLine(8333us), 131u);
    EXPECT_EQ(mode.CurrentLine(16665us), 262u);
    EXPECT_EQ(mode.CurrentLine(16666us), 0u);
    mode.scanMode = VI_PROGRESSIVE;
    EXPECT_EQ(mode.CurrentLine(16665us), 524u);
    mode.tvFormat = VI_PAL;
    EXPECT_EQ(mode.CurrentLine(19999us), 624u);
    mode.scanMode = VI_INTERLACE;
    EXPECT_EQ(mode.CurrentLine(19999us), 312u);
    mode.viYOrigin = 1;
    EXPECT_TRUE(mode.NextField(false));
    mode.scanMode = VI_NON_INTERLACE;
    EXPECT_EQ(mode.CurrentLine(19999us), 311u);
    EXPECT_FALSE(mode.NextField(false));
    mode.tvFormat = VI_EURGB60;
    EXPECT_EQ(mode.CurrentLine(16665us), 262u);
}

TEST(GxDisplayCopyTest, OnlyTheFlushedSelectionAndModeLatchAtRetrace) {
    GxDisplayCopy state;
    state.Select(kGuestBase);
    state.pending.xfbHeight = 528;
    EXPECT_FALSE(state.Copy({kGuestBase}));
    EXPECT_EQ(state.flushed.frameBuffer, 0u);
    EXPECT_TRUE(state.Flush());
    state.Select(kGuestBase + 512);
    state.pending.black = true;
    state.pending.xfbHeight = 480;
    EXPECT_EQ(state.current.frameBuffer, 0u);
    EXPECT_TRUE(state.Latch(true));
    EXPECT_EQ(state.current.frameBuffer, kGuestBase);
    EXPECT_EQ(state.current.xfbHeight, 528u);
    EXPECT_FALSE(state.current.black);

    EXPECT_FALSE(state.Flush());
    EXPECT_FALSE(state.Latch(false));
    EXPECT_EQ(state.current.frameBuffer, kGuestBase + 512);
    EXPECT_EQ(state.current.xfbHeight, 480u);
    EXPECT_TRUE(state.current.black);
}

TEST(GxDisplayCopyTest, CachedAndUncachedBufferAliasesKeepGuestPointerIdentity) {
    GxDisplayCopy state;
    state.Select(0xc0001000);
    EXPECT_FALSE(state.Flush());
    EXPECT_TRUE(state.Copy({kGuestBase}));
    EXPECT_TRUE(state.Latch(true));
    EXPECT_EQ(state.current.frameBuffer, 0xc0001000u);
    EXPECT_FALSE(state.Copy({0x90002000}));
    state.Select(0xd0002000);
    EXPECT_TRUE(state.Flush());
    EXPECT_TRUE(state.Latch(false));
    EXPECT_EQ(state.current.frameBuffer, 0xd0002000u);
}

constexpr uint32_t kLine = 1280;
constexpr uint32_t kFrame = 480 * kLine;
constexpr uint32_t kFirst = 0x80400000, kSecond = kFirst + kFrame;

XfbCopy Lines(uint32_t address, uint32_t lines, bool antialiased = true) {
    return {address, kLine, lines, antialiased};
}

TEST(GxDisplayCopyTest, HalvesInAnyOrderAreOnePictureOfTheSelectedBuffer) {
    for (const bool bottomFirst : {false, true}) {
        GxDisplayCopy state;
        state.Select(0x80300000);
        state.Flush();
        for (const uint32_t buffer : {kFirst, kSecond, kFirst, kSecond}) {
            const auto top = Lines(buffer, 240), bottom = Lines(buffer + 238 * kLine, 242);
            state.Copy(bottomFirst ? bottom : top);
            EXPECT_FALSE(state.Latch(true));
            EXPECT_FALSE(state.Copy(bottomFirst ? top : bottom));
            EXPECT_FALSE(state.Copy(Lines(0x80200000, 2))); // clears the last lines
            state.Select(buffer);
            EXPECT_TRUE(state.Flush());
            EXPECT_EQ(state.TakeSplit(), CanonicalizeGxMainRamAddress(buffer));
            state.display.Presented();
            EXPECT_FALSE(state.Latch(false));
            EXPECT_EQ(state.current.frameBuffer, buffer);
        }
    }
}

TEST(GxDisplayCopyTest, ImplicitPresentsWaitForBothHalves) {
    for (const bool bottomFirst : {false, true}) {
        GxDisplayCopy state;
        for (const uint32_t buffer : {kFirst, kSecond, kFirst}) {
            const auto top = Lines(buffer, 240), bottom = Lines(buffer + 238 * kLine, 242);
            EXPECT_FALSE(state.Copy(bottomFirst ? bottom : top));
            EXPECT_FALSE(state.Latch(true));
            EXPECT_TRUE(state.Copy(bottomFirst ? top : bottom));
            EXPECT_EQ(state.flushed.frameBuffer, buffer);
            EXPECT_EQ(state.TakeSplit(), CanonicalizeGxMainRamAddress(buffer));
            state.display.Presented();
            EXPECT_FALSE(state.Copy(Lines(0x80200000, 2)));
            EXPECT_EQ(state.flushed.frameBuffer, buffer);
        }
    }
}

TEST(GxDisplayCopyTest, AShortAntialiasedPictureIsStillShown) {
    GxDisplayCopy state;
    EXPECT_FALSE(state.Copy(Lines(kFirst, 240)));
    int retraces = 1;
    while (!state.Latch(true) && retraces < 10) ++retraces;
    EXPECT_EQ(retraces, 4);
    EXPECT_EQ(state.TakeSplit(), 0u);
}

TEST(GxDisplayCopyTest, AShortPictureDrawnEveryRetraceIsStillShown) {
    GxDisplayCopy state;
    int retraces = 0;
    bool shown = false;
    while (!shown && retraces < 10) {
        EXPECT_FALSE(state.Copy(Lines(kFirst, 240)));
        shown = state.Latch(true);
        ++retraces;
    }
    EXPECT_EQ(retraces, 4);
}

TEST(GxDisplayCopyTest, APictureCopiedDuringAPresentIsNotLost) {
    GxDisplayCopy state;
    state.Select(kFirst);
    state.Flush();
    EXPECT_TRUE(state.Copy(Lines(kFirst, 480, false)));
    state.TakeSplit();
    state.display.Presented();
    EXPECT_FALSE(state.Copy(Lines(kSecond, 480, false)));
    state.Select(kSecond);
    EXPECT_TRUE(state.Flush());
}

TEST(GxDisplayCopyTest, AdjacentWholeBuffersStaySeparate) {
    GxDisplayCopy state;
    for (const uint32_t buffer : {kFirst, kSecond, kFirst}) {
        EXPECT_TRUE(state.Copy(Lines(buffer, 480, false)));
        EXPECT_EQ(state.flushed.frameBuffer, buffer);
        EXPECT_EQ(state.TakeSplit(), 0u);
        state.display.Presented();
    }
    state.Select(kFirst);
    state.Flush();
    EXPECT_FALSE(state.Copy(Lines(kSecond, 480, false)));
    EXPECT_FALSE(state.Latch(true));
    // every other line of a field picture goes one line in, with twice the stride
    EXPECT_FALSE(state.Copy({kFirst + kLine, 2 * kLine, 240}));
}

TEST_P(GxCopyTest, DisplayScaleUsesTheLastDisplaySourceHeight) {
    GX__SetDispCopySrc(0, 0, 640, 1024 + 240);
    EXPECT_EQ(GX__SetDispCopyYScale(1.0f), 240u);
    GX__SetDispCopySrc(0, 0, 640, 480);
    EXPECT_EQ(GX__SetDispCopyYScale(1.0f), 480u);
    GX__SetDispCopySrc(0, 8, 640, 240);
    GX__SetTexCopySrc(0, 0, 16, 16);
    EXPECT_EQ(GX__SetDispCopyYScale(2.0f), 479u);
    Drain();
    EXPECT_EQ(aurora::gx::g_gxState.bpRegCache[0x4e] & 0x1ffu, 128u);
}

TEST_P(GxCopyTest, DisplayCopyWithoutAFrameDrainsCommandsAndSkipsPresentation) {
    g_auroraFrameActive = false;
    GxWorker::Run([] { GXSetDrawDone(); });
    GX__CopyDisp(kGuestBase, GX_FALSE);
    GxWorker::Sync();
    EXPECT_EQ(g_readyXfb, kGuestBase);
    EXPECT_EQ(g_drawDoneCallbacks.load(), 1u);
    EXPECT_EQ(aurora::gx::fifo::get_buffer_size(), 0u);
    EXPECT_EQ(g_overlayDraws, 0u);
    EXPECT_EQ(g_presents, 0u);

    g_auroraFrameActive = true;
    GX__CopyDisp(kGuestBase + 512, GX_FALSE);
    EXPECT_EQ(g_overlayDraws, 1u);
    EXPECT_EQ(g_presents, 1u);
}

TEST_P(GxCopyTest, NetplayReacquiresFrameForLatchedDisplayCopy) {
    g_auroraFrameActive = false;
    GxWorker::Run([] { GXSetDrawDone(); });
    Netplay::Clock::Start();
    GX_HLE_PresentDisplayCopy(true);
    Netplay::Clock::ticks = 0;
    EXPECT_EQ(g_drawDoneCallbacks.load(), 1u);
    EXPECT_EQ(g_overlayDraws, 1u);
    EXPECT_EQ(g_presents, 1u);
    EXPECT_EQ(g_gxFrameCount, 1);
}

TEST_P(GxCopyTest, DisplayCopyRetainsPresentationAndInlineRenderWorkerJoin) {
    Draw();
    GxWorker::Run([] {
        GXSetDispCopySrc(0, 0, 640, 480);
        GXSetDispCopyDst(640, 480);
    });
    GX__CopyDisp(kGuestBase, GX_TRUE);
    ASSERT_EQ(stub::copyObservations.size(), 1u);
    EXPECT_TRUE(stub::copyObservations.front().options.captureDepthSnapshot);
    EXPECT_TRUE(stub::copyObservations.front().clearDepth);
    EXPECT_EQ(stub::copyObservations.front().draws, 1u);
    EXPECT_EQ(g_readyXfb, kGuestBase);
    EXPECT_EQ(g_presents, 1u);
    EXPECT_EQ(g_overlayDraws, 1u);
    EXPECT_EQ(g_gxFrameCount, 1);
    EXPECT_EQ(g_frameJoins, GetParam() ? 0u : 1u);
    EXPECT_EQ(g_drawDoneCallbacks.load(), 0u);
}

struct RawCopy {
    uint32_t left, top, width, height, strideBytes, trigger;
    uint32_t pixelFormat = GX_PF_RGBA6_Z24;
};

constexpr uint32_t RawCopyFormat(uint32_t format) { return (format & 8u) | ((format & 7u) << 4); }
constexpr uint32_t kRawClear = 1u << 11;
constexpr uint32_t kRawDisplay = 1u << 14;

void StartRawCopy(uint32_t address, const RawCopy& copy) {
    GxCopyRegs regs;
    EXPECT_FALSE(regs.Load(0x43000000u | copy.pixelFormat));
    EXPECT_FALSE(regs.Load(0x49000000u | copy.left | (copy.top << 10)));
    EXPECT_FALSE(regs.Load(0x4a000000u | (copy.width - 1u) | ((copy.height - 1u) << 10)));
    EXPECT_FALSE(regs.Load(0x4b000000u | ((address & 0x3fffffffu) >> 5)));
    EXPECT_FALSE(regs.Load(0x4d000000u | (copy.strideBytes >> 5)));
    EXPECT_FALSE(regs.Load(0x4e000100u));
    EXPECT_TRUE(regs.Load(0x52000000u | copy.trigger));
    GxCopyFromRegisters(regs);
}

TEST_P(GxCopyTest, RawDisplayReadbackUsesTheRegisterWidthAndPitch) {
    GX__SetDispCopySrc(0, 0, 640, 480);
    StartRawCopy(kGuestBase, {0, 0, 16, 4, 64, kRawDisplay});
    EXPECT_EQ(Read(kGuestBase + 3 * 64 + 31), 0x81);
    EXPECT_EQ(g_guestBytes[32], 0);
    EXPECT_EQ(g_guestBytes[3 * 64 + 32], 0);
}

TEST_P(GxCopyTest, DisplayCopiesTellTheirPlaceInTheFrameBuffer) {
    g_copyRegs.SetPixelFormat(GX_PF_RGB565_Z16);
    GX__SetDispCopySrc(0, 0, 640, 242);
    GX__SetDispCopyDst(640, 480);
    GX__SetDispCopyYScale(1.0f);
    GX__CopyDisp(kGuestBase + 1024, GX_TRUE);
    Drain();
    EXPECT_EQ(g_xfbCopy.stride, 1280u);
    EXPECT_EQ(g_xfbCopy.lines, 242u);
    EXPECT_TRUE(g_xfbCopy.antialiased);
    EXPECT_EQ(aurora::gx::g_gxState.bpRegCache[0x4b] & 0xffffffu,
              CanonicalizeGxMainRamAddress(kGuestBase + 1024) >> 5);

    g_copyRegs.SetPixelFormat(GX_PF_RGB8_Z24);
    GX__SetDispCopySrc(0, 0, 640, 240);
    GX__SetDispCopyYScale(2.0f);
    GX__CopyDisp(kGuestBase, GX_TRUE);
    EXPECT_EQ(g_xfbCopy.lines, 479u);
    EXPECT_FALSE(g_xfbCopy.antialiased);
    StartRawCopy(kGuestBase + 512, {0, 0, 640, 200, 1280, kRawDisplay});
    Drain();
    EXPECT_EQ(g_xfbCopy.lines, 200u);
    EXPECT_EQ(g_xfbCopy.stride, 1280u);
    EXPECT_EQ(aurora::gx::g_gxState.bpRegCache[0x4b] & 0xffffffu,
              CanonicalizeGxMainRamAddress(kGuestBase + 512) >> 5);
}

TEST_P(GxCopyTest, RawDisplayCopyPresentsOnceAndKeepsTheSdkState) {
    GX__SetDispCopySrc(0, 0, 640, 480);
    GX__SetDispCopyDst(640, 480);
    GX__SetDispCopyYScale(1.0f);
    Draw();
    StartRawCopy(kGuestBase, {0, 16, 320, 240, 640, kRawDisplay | kRawClear | GX_CLAMP_BOTTOM});
    ASSERT_EQ(stub::copyObservations.size(), 1u);
    const auto raw = stub::copyObservations.front();
    EXPECT_EQ(raw.draws, 1u);
    EXPECT_EQ(raw.rect.y, 16);
    EXPECT_EQ(raw.rect.width, 320);
    EXPECT_EQ(raw.rect.height, 240);
    EXPECT_TRUE(raw.clearColor);
    EXPECT_TRUE(raw.clearDepth);
    EXPECT_FALSE(raw.options.clampTop);
    EXPECT_TRUE(raw.options.clampBottom);
    EXPECT_EQ(g_readyXfb, kGuestBase);
    EXPECT_EQ(g_presents, 1u);
    EXPECT_EQ(g_gxFrameCount, 1);
    EXPECT_FALSE(g_presentCouldRunGuestCode);
    EXPECT_TRUE(g_interrupts);
    EXPECT_FALSE(GuestWait::t_callbacksBlocked);

    GX__CopyDisp(kGuestBase + 512, GX_FALSE);
    ASSERT_EQ(stub::copyObservations.size(), 2u);
    const auto& sdk = stub::copyObservations.back();
    EXPECT_EQ(sdk.rect.y, 0);
    EXPECT_EQ(sdk.rect.width, 640);
    EXPECT_EQ(sdk.rect.height, 480);
    EXPECT_EQ(gxState().bpRegCache[0x4d] & 0x3ffu, 40u);
    EXPECT_EQ(g_presents, 2u);
}

TEST_P(GxCopyTest, RawCopyKeepsInterruptsOffWhenTheyWereOff) {
    g_interrupts = false;
    StartRawCopy(kGuestBase, {0, 0, 640, 480, 1280, kRawDisplay});
    EXPECT_EQ(g_presents, 1u);
    EXPECT_FALSE(g_interrupts);
}

TEST_P(GxCopyTest, RawTextureCopyUsesItsRegistersAndKeepsTheSdkState) {
    GX__SetTexCopySrc(0, 0, 16, 16);
    GX__SetTexCopyDst(16, 16, GX_TF_RGB565, GX_FALSE);
    Draw();
    constexpr uint32_t convert = (1u << 15) | (1u << 16) | (GX_GM_1_7 << 7);
    StartRawCopy(kGuestBase, {2, 4, 8, 8, 128, RawCopyFormat(GX_TF_RGBA8) | kRawClear | convert});
    GX__CopyTex(kGuestBase + 1024, GX_FALSE);
    Drain();
    ASSERT_EQ(stub::copyObservations.size(), 2u);
    const auto& raw = stub::copyObservations[0];
    EXPECT_EQ(raw.draws, 1u);
    EXPECT_EQ(raw.rect.x, 2);
    EXPECT_EQ(raw.rect.y, 4);
    EXPECT_EQ(raw.rect.width, 8);
    EXPECT_EQ(raw.rect.height, 8);
    EXPECT_EQ(raw.format, GX_TF_RGBA8);
    EXPECT_EQ(raw.options.gamma, GX_GM_1_7);
    EXPECT_TRUE(raw.options.convertToYuv);
    EXPECT_TRUE(raw.clearColor);
    EXPECT_TRUE(raw.clearDepth);
    const auto& sdk = stub::copyObservations[1];
    EXPECT_EQ(sdk.options.gamma, GX_GM_1_0);
    EXPECT_FALSE(sdk.options.convertToYuv);
    EXPECT_EQ(sdk.rect.width, 16);
    EXPECT_EQ(sdk.format, GX_TF_RGB565);
    EXPECT_FALSE(sdk.clearColor);
    EXPECT_TRUE(gxState().copyTextures.contains(GuestToHostPtr(kGuestBase)));
    EXPECT_TRUE(gxState().copyTextures.contains(GuestToHostPtr(kGuestBase + 1024)));
    EXPECT_EQ(g_efbCopyDestinations.at(CanonicalizeGxMainRamAddress(kGuestBase)).span, 256u);
    EXPECT_EQ(g_presents, 0u);
    EXPECT_EQ(g_readyXfb, 0u);
    EXPECT_TRUE(g_interrupts);
}

TEST_P(GxCopyTest, RawTextureCopyKeepsItsPitchAndHalfScale) {
    StartRawCopy(kGuestBase, {0, 0, 4, 8, 64, RawCopyFormat(GX_TF_RGB565)});
    StartRawCopy(kGuestBase + 1024, {0, 0, 17, 17, 128, RawCopyFormat(GX_TF_RGBA8) | (1u << 9)});
    Drain();
    ASSERT_EQ(stub::copyObservations.size(), 2u);
    const auto& strided = g_efbCopyDestinations.at(CanonicalizeGxMainRamAddress(kGuestBase));
    EXPECT_EQ(strided.stride, 64u);
    EXPECT_EQ(strided.rowBytes, 32u);
    EXPECT_EQ(strided.span, 96u);
    const auto& half = gxState().copyTextures.at(GuestToHostPtr(kGuestBase + 1024));
    EXPECT_EQ(half.width, 8u);
    EXPECT_EQ(half.height, 8u);
    EXPECT_EQ(g_efbCopyDestinations.at(CanonicalizeGxMainRamAddress(kGuestBase + 1024)).span, 256u);
}

TEST_P(GxCopyTest, RawTextureCopyIsReadyForItsCpuConsumer) {
    StartRawCopy(kGuestBase, {0, 0, 8, 8, 128, RawCopyFormat(GX_TF_RGBA8)});
    EXPECT_EQ(g_downloads, 0u);
    EXPECT_EQ(Read(kGuestBase + 255), 0x50);
    EXPECT_EQ(g_downloads, 1u);
}

TEST_P(GxCopyTest, RawCopyOfADepthBufferReadsDepth) {
    StartRawCopy(kGuestBase, {0, 0, 16, 16, 128, RawCopyFormat(3), GX_PF_Z24});
    Drain();
    ASSERT_EQ(stub::copyObservations.size(), 1u);
    EXPECT_EQ(stub::copyObservations.front().format, GX_TF_Z16);
}

TEST(GxDisplayCopyTest, RawCopyFormatsMatchTheSdkOnes) {
    constexpr uint32_t intensity = 1u << 15;
    for (const auto& [format, flags, expected] : std::initializer_list<std::array<uint32_t, 3>>{
             {0x0, intensity, GX_TF_I4}, {0x1, intensity, GX_TF_I8}, {0x2, intensity, GX_TF_IA4},
             {0x3, intensity, GX_TF_IA8}, {0x6, intensity, GX_TF_RGBA8}, {0x0, 0, GX_CTF_R4},
             {0x1, 0, GX_CTF_R8}, {0x3, 0, GX_CTF_RA8}, {0x4, 0, GX_TF_RGB565}, {0x5, 0, GX_TF_RGB5A3},
             {0x6, 0, GX_TF_RGBA8}, {0x7, 0, GX_CTF_A8}, {0x8, 0, GX_CTF_R8}, {0xc, 0, GX_CTF_GB8}}) {
        EXPECT_EQ(CopyFormatFromTrigger(RawCopyFormat(format) | flags, false), expected) << format;
    }
    for (const auto& [format, expected] : std::initializer_list<std::array<uint32_t, 2>>{
             {0x0, GX_CTF_Z4}, {0x1, GX_TF_Z8}, {0x3, GX_TF_Z16}, {0x6, GX_TF_Z24X8}, {0x8, GX_TF_Z8},
             {0x9, GX_CTF_Z8M}, {0xa, GX_CTF_Z8L}, {0xb, GX_TF_Z16}, {0xc, GX_CTF_Z16L}}) {
        EXPECT_EQ(CopyFormatFromTrigger(RawCopyFormat(format), true), expected) << format;
    }
}

bool WaitForDrawDones(uint32_t count) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (g_drawDoneCallbacks.load() < count) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::yield();
    }
    return g_drawDoneCallbacks.load() == count;
}

// The display-list cache hands Aurora its stored prompt-publish answer instead of a rescan.
TEST_P(GxCopyTest, PromptPublishHintAppliesOnlyToTheNextCallOfItsList) {
    if (GetParam()) {
        GTEST_SKIP() << "drives Aurora's FIFO from the test thread";
    }
    alignas(32) std::array<u8, 64> drawDoneList{};
    GXBeginDisplayList(drawDoneList.data(), static_cast<u32>(drawDoneList.size()));
    GXSetDrawDone();
    const u32 drawDoneSize = GXEndDisplayList();
    alignas(32) std::array<u8, 64> plainList{};
    GXBeginDisplayList(plainList.data(), static_cast<u32>(plainList.size()));
    GXSetColorUpdate(GX_ENABLE);
    const u32 plainSize = GXEndDisplayList();
    ASSERT_TRUE(AuroraDisplayListNeedsPromptPublish(drawDoneList.data(), drawDoneSize));
    ASSERT_FALSE(AuroraDisplayListNeedsPromptPublish(plainList.data(), plainSize));

    // A hint for another list is ignored: the draw done still publishes at once.
    AuroraHintDisplayListPromptPublish(plainList.data(), plainSize, false);
    GXCallDisplayList(drawDoneList.data(), drawDoneSize);
    ASSERT_TRUE(WaitForDrawDones(1));

    // A hint for this list replaces the scan, so the list batches until the drain.
    AuroraHintDisplayListPromptPublish(drawDoneList.data(), drawDoneSize, false);
    GXCallDisplayList(drawDoneList.data(), drawDoneSize);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    EXPECT_EQ(g_drawDoneCallbacks.load(), 1u);
    Drain();
    EXPECT_EQ(g_drawDoneCallbacks.load(), 2u);

    // Any call consumes the hint, so it cannot reach a later call of its list.
    AuroraHintDisplayListPromptPublish(drawDoneList.data(), drawDoneSize, false);
    GXCallDisplayList(plainList.data(), plainSize);
    GXCallDisplayList(drawDoneList.data(), drawDoneSize);
    EXPECT_TRUE(WaitForDrawDones(3));
    Drain();
}

INSTANTIATE_TEST_SUITE_P(WorkerDisabledAndEnabled, GxCopyTest, ::testing::Bool());
} // namespace
