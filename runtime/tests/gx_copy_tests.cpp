#include "gx_test_common.hpp"
#include "../src/hle/gx/gx_internal.h"
#include "gx_sync_support/copy_observation.h"
#include "gx/readback.hpp"
#include "gx/texture.hpp"
#include "__gx.h"

#include <atomic>
#include <chrono>
#include <thread>

// Exercise the wrappers without registering guest ABI entry points in the host fixture.
#undef REGISTER_NATIVE_FUNCTION
#define REGISTER_NATIVE_FUNCTION(symbol, fn)
#include "../src/hle/gx/gx_copy.cpp"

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

namespace {
constexpr uint32_t kGuestBase = 0x80001000;
std::array<uint8_t, 4096> g_guestBytes{};
std::atomic<uint32_t> g_drawDoneCallbacks{0};
uint32_t g_frameJoins = 0;
uint32_t g_readyXfb = 0;
uint32_t g_presents = 0;
uint32_t g_overlayDraws = 0;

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
void EnsureAuroraFrameActive() {}
bool VI_HLE_SetXfbReady(uint32_t address) { g_readyXfb = address; return true; }
void VI_HLE_PresentFrame(bool presentedXfb, bool paceToRetrace) {
    EXPECT_TRUE(presentedXfb);
    EXPECT_TRUE(paceToRetrace);
    GxWorker::Sync();
    aurora::gx::fifo::drain();
    ++g_presents;
}
extern "C" void aurora_wait_for_frame_worker() { ++g_frameJoins; }
namespace settings_overlay {
void Draw() noexcept { ++g_overlayDraws; }
} // namespace settings_overlay

namespace {
namespace stub = aurora::gfx::testing;
constexpr u32 kCopyWarmupFrames = 8;

class GxCopyTest : public GXFifoTest, public ::testing::WithParamInterface<bool> {
protected:
    void SetUp() override {
        aurora::gx::fifo::init();
        GXFifoTest::SetUp();
        AuroraResetCopyProbesForTesting();
        AuroraSetGxProducerThread();
        g_texCopyState = {};
        g_gxFrameCount = 0;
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
        GxWorker::Stop();
        aurora::gx::fifo::drain();
        aurora::gx::fifo::end_frame();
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
    void Copy(uint32_t address, GXBool clear, GXTexFmt format = GX_TF_RGBA8, u16 width = 8, u16 height = 8) {
        GX__SetTexCopySrc(2, 4, width, height);
        GX__SetTexCopyDst(width, height, format, GX_FALSE);
        GX__CopyTex(address, clear);
    }
    void WarmCopy(u16 width, u16 height) {
        for (u32 frame = 0; frame <= kCopyWarmupFrames; ++frame) {
            Copy(kGuestBase, GX_FALSE, GX_TF_RGBA8, width, height);
            Drain();
            aurora::gx::texture::end_frame();
        }
    }
};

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
    GxWorker::Run([address, size] { InvalidateEfbCopyDestinationsForRange(address, size); });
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

TEST_P(GxCopyTest, LargeCopyBecomesNonpersistentAfterWarmup) {
    WarmCopy(640, 480);
    ASSERT_EQ(stub::copyObservations.size(), kCopyWarmupFrames + 1);
    EXPECT_TRUE(stub::copyObservations[kCopyWarmupFrames - 1].options.persistent);
    EXPECT_FALSE(stub::copyObservations.back().options.persistent);
    EXPECT_EQ(g_drawDoneCallbacks.load(), 0u);
}

TEST_P(GxCopyTest, ChangingCopySizeStartsWithColdKey) {
    WarmCopy(8, 8);
    ASSERT_EQ(stub::copyObservations.size(), kCopyWarmupFrames + 1);
    const auto& copies = aurora::gx::g_gxState.copyTextures;
    const auto oldCopy = copies.find(GuestToHostPtr(kGuestBase));
    ASSERT_NE(oldCopy, copies.end());
    ASSERT_EQ(oldCopy->second.consecutiveFrames, kCopyWarmupFrames);
    EXPECT_TRUE(stub::copyObservations.back().options.persistent);
    Copy(kGuestBase, GX_FALSE, GX_TF_RGBA8, 640, 480);
    Drain();
    ASSERT_EQ(stub::copyObservations.size(), kCopyWarmupFrames + 2);
    EXPECT_TRUE(stub::copyObservations.back().options.persistent);
    EXPECT_EQ(g_drawDoneCallbacks.load(), 0u);
}

TEST_P(GxCopyTest, DepthProbeStaysNonpersistentWithoutTheWait) {
    const auto probe = kGuestBase + (GetParam() ? 2048u : 3072u);
    Copy(probe, GX_FALSE, GX_TF_Z8, 4, 4);
    Drain();
    ASSERT_EQ(stub::copyObservations.size(), 1u);
    EXPECT_FALSE(stub::copyObservations.back().options.persistent);
    EXPECT_FALSE(stub::readbackJobs.empty());
    EXPECT_EQ(g_guestBytes[probe - kGuestBase], 0xff);
    EXPECT_EQ(g_drawDoneCallbacks.load(), 0u);
}

TEST_P(GxCopyTest, DisplayCopyRetainsPresentationAndInlineRenderWorkerJoin) {
    Draw();
    GxWorker::Run([] {
        GXSetDispCopySrc(0, 0, 640, 480);
        GXSetDispCopyDst(640, 480);
    });
    GX__CopyDisp(kGuestBase, GX_TRUE);
    ASSERT_EQ(stub::copyObservations.size(), 1u);
    EXPECT_EQ(stub::copyObservations.front().draws, 1u);
    EXPECT_EQ(g_readyXfb, kGuestBase);
    EXPECT_EQ(g_presents, 1u);
    EXPECT_EQ(g_overlayDraws, 1u);
    EXPECT_EQ(g_gxFrameCount, 1);
    EXPECT_EQ(g_frameJoins, GetParam() ? 0u : 1u);
    EXPECT_EQ(g_drawDoneCallbacks.load(), 0u);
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
