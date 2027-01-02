// Translated code calls the pure GX natives without publishing r1 or guarding r14-r31. An
// interrupt callback run inside one would build its frame over the caller's saved registers.
#define MKW_TRANSLATED_CODE 1

#include "gx_test_common.hpp"
#include "../src/hle/gx/gx_internal.h"
#include "guest_abi/dispatch.h"
#include "guest_wait.h"

#undef PPC_NATIVE_OVERRIDE
#undef PPC_NATIVE_OVERRIDE_VOID
#define PPC_NATIVE_OVERRIDE(...)
#define PPC_NATIVE_OVERRIDE_VOID(...)
#include "../src/hle/gx/gx_worker.cpp"
#include "../src/hle/gx/gx_frame.cpp"
#include "../src/dynamic_aspect.cpp"
#include "../src/hle/gx/gx_utils.cpp"
#include "../src/hle/gx/gx_objects.cpp"
#include "../src/hle/gx/gx_texture.cpp"
#include "../src/hle/gx/gx_indirect.cpp"
#include "../src/hle/gx/gx_lighting.cpp"
#include "../src/hle/gx/gx_pixel.cpp"
#include "../src/hle/gx/gx_tev.cpp"
#include "../src/hle/gx/gx_transform.cpp"
#include "../src/hle/gx/gx_vertex.cpp"
#include "../src/hle/gx/gx_stubs.cpp"
#include "gx_texture_binding_support/guest_memory.h"

#include <bit>
#include <functional>
#include <string_view>
#include <utility>

// Everything outside the GX natives, the worker and the frame begin.
HleGxState g_hleGxState{};
void HleGxState::ResetVertex() {}
std::atomic_bool g_auroraFrameActive{false};
uint32_t aurora_get_frame_interpolation_fps() { return 0; }
float MemoryInline::ReadFloat32Slow(uint32_t address) { return std::bit_cast<float>(Read32Slow(address)); }
void GxStream::PrepareImmediateDirectDraw() {}
void GxWorkerReplayFifoWrite(uint32_t, uint32_t) {}
extern "C" void GX_HLE_FIFO_Write32(uint32_t) {}
void GxWorkerReplayFifoBurst(const uint8_t*, uint32_t) {}
void InvalidateEfbCopyDestinationsForRange(uint32_t, uint32_t, std::span<const uint32_t>) {}
void GxCopyReadback::Overwritten(uint32_t, uint32_t) {}
std::vector<uint32_t> GxCopyReadback::CacheOp(uint32_t, uint32_t, bool) { return {}; }
extern "C" void GxNotifyDisplayListMemoryWrite(uint32_t, uint32_t) {}
void VILockAspectRatio(int, int) {}
void VIUnlockAspectRatio() {}
void VI_HLE_PollRetrace(CpuContext*) {}
namespace Wiimote {
void SampleGamepad() {}
}
void Audio_HLE_PollDeferred() {}
static std::function<void()> g_onReschedule;
void OS_HLE_RescheduleAfterWait() {
    if (g_onReschedule) g_onReschedule();
}
extern "C" void OS_HLE_ProcessAlarmsDeferred(int) {}
bool Fiber::GuestFiberManager::IsInitialized() { return false; }
void VI_HLE_NoteDrawThread() {}
static bool g_interruptsEnabled = true;
extern "C" int32_t OS__DisableInterrupts() { return std::exchange(g_interruptsEnabled, false); }
extern "C" int32_t OS__RestoreInterrupts(int32_t level) { return std::exchange(g_interruptsEnabled, level != 0); }
extern "C" void OS_HLE_BeginDeferredGuestCallbacks() {}
extern "C" void OS_HLE_EndDeferredGuestCallbacks() {}
static std::function<void()> g_onFinishDraw;
void GxInterrupts::FinishDraw() { g_onFinishDraw(); }
void GxInterrupts::PostToken(uint16_t) {}
uint16_t GxInterrupts::LastToken() { return 0; }
uint16_t GxInterrupts::ArmBreakPoint(uint32_t, uint16_t) { return 0; }
void GxInterrupts::ReachBreakPoint(uint16_t) {}
void OsHostCall::Shutdown() {}
void NandCommit::WaitForPendingCommits() noexcept {}
void SteamInputLayout::HandleEvents(const AuroraEvent*) {}
void SteamInputLayout::Release() noexcept {}
void settings_overlay::HandleEvents(const AuroraEvent*) noexcept {}
void settings_overlay::ReleaseControllers() noexcept {}
bool PerfStats::Enabled() noexcept { return false; }
void PerfStats::AddWait(WaitSite, std::chrono::steady_clock::duration) noexcept {}
void PerfStats::FlushTrace() noexcept {}
void PerfStats::OnGxWorkerFrame() noexcept {}

// Aurora's own waits: handling a resize, and releasing or recreating the surface at a frame begin,
// join its render worker and run the registered callback meanwhile.
static AuroraFrameWorkerWaitCallback g_auroraWait = nullptr;
static bool g_presentable = true;
static unsigned g_failedBegins = 0;
static unsigned g_eventPumps = 0;
static void JoinRenderWorker() {
    if (g_auroraWait != nullptr) {
        g_auroraWait();
    }
}
const AuroraEvent* aurora_update() {
    ++g_eventPumps;
    JoinRenderWorker();
    static const AuroraEvent none{};
    return &none;
}
AuroraDisplayMode aurora_get_display_mode() { return AURORA_DISPLAY_MODE_WINDOWED; }
bool aurora_begin_frame() {
    if (!g_failedBegins) return true;
    --g_failedBegins;
    return false;
}
bool aurora_begin_frame_window() {
    JoinRenderWorker();
    return g_presentable;
}
bool aurora_begin_frame_gx() { return true; }
void aurora_end_frame_gx(AuroraImguiFrame*) {}
void aurora_release_imgui_frame(AuroraImguiFrame*) {}

namespace {
constexpr uint32_t kStaleSp = 0x80101000;
constexpr uint32_t kSavedGprs = kStaleSp - 18 * 4;
constexpr uint32_t kMatrix = 0x80110000;

constexpr bool TakesMatrixPointer(uint32_t address) {
    return address == GUEST_ADDRESS(GXLoadPosMtxImm) || address == GUEST_ADDRESS(GXLoadNrmMtxImm) ||
           address == GUEST_ADDRESS(GXLoadTexMtxImm);
}

CpuContext g_cpu{};
std::atomic<bool> g_interrupted{false};

struct PureNative {
    uint32_t address;
    void (*invoke)(CpuContext*);
};

std::vector<PureNative> PureGxNatives() {
    std::vector<PureNative> natives;
    auto add = [&]<GuestSymbolName Name, uint32_t Address>() {
        using Native = KnownTypedNativeCpuCall<Address>;
        if constexpr (std::string_view(Name.text).starts_with("GX") && IsPureTypedNativeCpuCall<Native>::value) {
            natives.push_back({Address, &Native::Invoke});
        }
    };
#define GUEST_SYMBOL(name, value) add.operator()<#name, value>();
#include "generated/guest_symbols.inc"
#undef GUEST_SYMBOL
    return natives;
}
} // namespace

// The guest interrupt: it builds its frame below the published r1.
void VI_HLE_ProcessRetracesDeferred(int) {
    g_interrupted = true;
    for (uint32_t offset = 4; offset <= 0x90; offset += 4) {
        Memory::Write32(g_cpu.gpr[1] - offset, 0xDEADBEEF);
    }
}

namespace {

class GxPureNativeTest : public GXFifoTest {
protected:
    void SetUp() override {
        GXFifoTest::SetUp();
        TextureBindingTest::memory.fill(0);
        Memory::Write32(kGXDataPtrAddr, 0x80003000);
        RuntimeConfigFile::Mutable().gxWorker = true;
        GxWorker::Start();
        g_presentable = true;
    }
    void TearDown() override {
        GxWorker::Stop();
        g_auroraFrameActive = false;
        g_auroraFrameBeginDeferred = false;
        GXFifoTest::TearDown();
    }

    // Calls it while the worker still finishes the previous frame, serviced the way main.cpp does.
    template <typename F>
    void CallDuringPreviousFrame(bool deferBegin, F&& call) {
        g_auroraFrameActive = false;
        g_interrupted = false;
        GxWorker::Submit([] {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds{40};
            while (!g_interrupted && std::chrono::steady_clock::now() < deadline) {
                std::this_thread::yield();
            }
        });
        GxWorker::Kick();
        if (deferBegin) {
            DeferAuroraFrameBegin();
        }
        g_cpu = {};
        g_cpu.gpr[1] = kStaleSp;
        for (uint32_t reg = 14; reg < 32; ++reg) {
            Memory::Write32(kSavedGprs + (reg - 14) * 4, 0x5AFE0000 + reg);
        }
        GxWorker::SetWaitCallback(GuestWait::ServiceGuestTiming);
        g_auroraWait = GuestWait::ServiceGuestTiming;
        {
            GuestWait::GuestThreadScope guest;
            call();
        }
        GxWorker::SetWaitCallback(nullptr);
        g_auroraWait = nullptr;
        began += !g_auroraFrameBeginDeferred;
        GxWorker::Sync();
    }

    template <typename F>
    void ExpectSavedGprsSurvive(bool deferBegin, F&& call) {
        CallDuringPreviousFrame(deferBegin, call);
        for (uint32_t reg = 14; reg < 32; ++reg) {
            EXPECT_EQ(Memory::Read32(kSavedGprs + (reg - 14) * 4), 0x5AFE0000 + reg) << "r" << reg;
        }
        EXPECT_FALSE(g_interrupted);
    }

    size_t began = 0;
};

TEST_F(GxPureNativeTest, NetplayRetriesInlineFrameAcquisitionWithoutAdvancingGuestTime) {
    GxWorker::Stop();
    g_failedBegins = 3;
    g_eventPumps = 0;
    EXPECT_FALSE(BeginAuroraFrame());
    EXPECT_EQ(g_eventPumps, 0u);

    Netplay::Clock::Start();
    EXPECT_TRUE(BeginAuroraFrame());
    EXPECT_TRUE(g_auroraFrameActive);
    EXPECT_EQ(g_eventPumps, 2u);
    EXPECT_EQ(Netplay::Clock::Peek(), Netplay::Clock::kEpoch);
    Netplay::Clock::ticks = 0;
    SetAuroraFrameGxBegun(false);
}

TEST_F(GxPureNativeTest, NetplayKeepsGuestCanvasFixedAcrossLocalAspectChanges) {
    static std::vector<std::array<uint32_t, 3>> calls;
    calls.clear();
    g_gameHooks.fitCanvas = [](uint32_t width, uint32_t height, bool wide) {
        calls.push_back({width, height, wide});
    };
    Netplay::Clock::Start();
    ConfigureMkwDynamicAspect(false, true, 640, 480);
    SetMkwForceAspect(false);
    UpdateMkwDynamicAspectSurface(3440, 1440);
    UpdateMkwDynamicAspectSurface(0, 0);
    Netplay::Clock::ticks = 0;
    ConfigureMkwDynamicAspect(true, false, 1920, 1200);
    g_gameHooks.fitCanvas = nullptr;

    EXPECT_EQ(calls, (std::vector<std::array<uint32_t, 3>>{
        {1280, 720, 1}, {1280, 720, 1}, {1280, 720, 1}, {1920, 1200, 1}}));
}

TEST_F(GxPureNativeTest, ArrayStrideIsOneByteAndZeroKeepsTheBase) {
    uint32_t base = 0, stride = 0;
    for (const auto attr : {GX_POS_MTX_ARRAY, GX_NRM_MTX_ARRAY}) {
        GX__SetArray(attr, kMatrix, 0x100);
        EXPECT_TRUE(ApiVtxArray(attr, base, stride));
        EXPECT_EQ(base, kMatrix);
        EXPECT_EQ(stride, 0u);
        GxWorker::Sync();
        EXPECT_EQ(g_hleGxState.vtxArray[attr].base, kMatrix);
        EXPECT_EQ(g_hleGxState.vtxArray[attr].stride, 0u);
        GX__SetArray(attr, 0, 0);
        EXPECT_FALSE(ApiVtxArray(attr, base, stride));
    }
}

TEST_F(GxPureNativeTest, MaterialListKeepsTextureAndChannelStateUntilReplay) {
    GxWorker::InlineScope scope;
    constexpr uint32_t object = kMatrix + 512;
    constexpr uint32_t image = kMatrix + 1024;
    WriteGuestTexObj(object, image, 32, 16, GX_TF_CMPR, GX_CLAMP, GX_REPEAT, false, false, 0);
    Memory::Write32(object + 32, 0x12345678);
    flush_and_capture();
    BeginDisplayListRecording(kMatrix, 512);
    GX__LoadTexObj(object, GX_TEXMAP5);
    GX__SetChanMatColor(GX_COLOR0A0, object + 32);
    GX__SetNumTevStages(2);
    GX__SetTevOrder(0, GX_TEXCOORD0, GX_TEXMAP5, GX_COLOR0A0);
    GX__SetTevOp(0, GX_MODULATE);
    EndDisplayListRecording();
    ASSERT_FALSE(g_dlRecordState.overflow);
    EXPECT_TRUE(capture_fifo().empty());
    const auto* list = TextureBindingTest::Pointer(kMatrix, 512);
    EXPECT_EQ(list[0], GX_CMD_LOAD_BP_REG);
    EXPECT_EQ(list[1], 0xa1);
    EXPECT_EQ(GxStream::ReadBE32(list + 26), 0xb5000000u | ((image & 0x1fffffffu) >> 5));
    EXPECT_EQ(list[30], 0x10);
    EXPECT_EQ(GxStream::ReadBE32(list + 35), 0x12345678u);
    Memory::Write32(object + 12, 0);
    GXCallDisplayList(list, g_dlRecordState.count);
    decode_fifo(capture_fifo());
    EXPECT_EQ(gxState().numTevStages, 2u);
    EXPECT_EQ(gxState().loadedTextures[5].width(), 32u);
    EXPECT_EQ(gxState().loadedTextures[5].height(), 16u);
    EXPECT_EQ(gxState().loadedTextures[5].format(), GX_TF_CMPR);
}

TEST_F(GxPureNativeTest, CullOnlyListRecordsTheLastModeAndPreservesTevStages) {
    GxWorker::InlineScope scope;
    GXSetNumTevStages(4);
    flush_and_capture();
    constexpr uint32_t expected[] = {0, 0x8000, 0x4000, 0xc000};
    for (uint32_t mode = 0; mode < 4; ++mode) {
        BeginDisplayListRecording(kMatrix, 32);
        GX__SetCullMode(GX_CULL_ALL);
        GX__SetCullMode(mode);
        EndDisplayListRecording();
        ASSERT_FALSE(g_dlRecordState.overflow);
        ASSERT_EQ(g_dlRecordState.count, 32u);
        const auto* list = TextureBindingTest::Pointer(kMatrix, 32);
        EXPECT_EQ(list[0], GX_CMD_LOAD_BP_REG);
        EXPECT_EQ(GxStream::ReadBE32(list + 1) & 0xc000u, expected[mode]);
        for (int i = 5; i < 32; ++i) EXPECT_EQ(list[i], 0);
        GXCallDisplayList(list, 32);
        decode_fifo(capture_fifo());
        EXPECT_EQ(gxState().cullMode, mode);
        EXPECT_EQ(gxState().numTevStages, 4u);
    }
}

TEST_F(GxPureNativeTest, CullModeFitsAfterFiveIndexedLoads) {
    GxWorker::InlineScope scope;
    BeginDisplayListRecording(kMatrix, 32);
    for (int i = 0; i < 5; ++i) GX__LoadPosMtxIndx(i, GX_PNMTX0);
    GX__SetCullMode(GX_CULL_BACK);
    EndDisplayListRecording();
    ASSERT_FALSE(g_dlRecordState.overflow);
    EXPECT_EQ(g_dlRecordState.count, 32u);
    EXPECT_EQ(Memory::Read8(kMatrix + 25), GX_CMD_LOAD_BP_REG);
}

TEST_F(GxPureNativeTest, RecordedCullModeFollowsContextSaveAcrossLaterStateChanges) {
    GxWorker::InlineScope scope;
    for (bool save : {true, false}) {
        GXSetCullMode(GX_CULL_FRONT);
        flush_and_capture();
        BeginDisplayListRecording(kMatrix, 32);
        GX__SetCullMode(GX_CULL_BACK);
        EndDisplayListRecording(save);
        GXCallDisplayList(TextureBindingTest::Pointer(kMatrix, 32), 32);
        decode_fifo(capture_fifo());
        EXPECT_EQ(gxState().cullMode, GX_CULL_BACK);
        GXSetNumTevStages(3);
        decode_fifo(flush_and_capture());
        EXPECT_EQ(gxState().cullMode, save ? GX_CULL_FRONT : GX_CULL_BACK);
    }
}

TEST_F(GxPureNativeTest, RecordedCullModeDoesNotLeakIntoLiveFlushes) {
    GxWorker::InlineScope scope;
    GXSetCullMode(GX_CULL_FRONT);
    decode_fifo(flush_and_capture());
    BeginDisplayListRecording(kMatrix, 32);
    GX__SetCullMode(GX_CULL_BACK);
    GX__Begin_HLE(GX_TRIANGLES, GX_VTXFMT0, 0);
    GX__SetNumTevStages(3);
    GXFlush();
    EndDisplayListRecording();
    EXPECT_TRUE(capture_fifo().empty());
    EXPECT_EQ(gxState().cullMode, GX_CULL_FRONT);
}

TEST_F(GxPureNativeTest, CullChangesPrecedeTheirDrawAndRespectListCapacity) {
    GxWorker::InlineScope scope;
    BeginDisplayListRecording(kMatrix, 32);
    GX__SetCullMode(GX_CULL_FRONT);
    GX__Begin_HLE(GX_TRIANGLES, GX_VTXFMT0, 0);
    GX__SetCullMode(GX_CULL_BACK);
    EndDisplayListRecording();
    ASSERT_FALSE(g_dlRecordState.overflow);
    const auto* list = TextureBindingTest::Pointer(kMatrix, 32);
    EXPECT_EQ(GxStream::ReadBE32(list + 1) & 0xc000u, 0x8000u);
    EXPECT_EQ(list[5], GX_TRIANGLES);
    EXPECT_EQ(GxStream::ReadBE32(list + 9) & 0xc000u, 0x4000u);

    Memory::Write32(kMatrix + 32, 0x12345678u);
    BeginDisplayListRecording(kMatrix, 32);
    for (int i = 0; i < 7; ++i) WriteDisplayListData(0, 4);
    GX__SetCullMode(GX_CULL_NONE);
    EndDisplayListRecording();
    EXPECT_TRUE(g_dlRecordState.overflow);
    EXPECT_EQ(Memory::Read32(kMatrix + 32), 0x12345678u);
}

TEST_F(GxPureNativeTest, RecordedArrayKeepsTheSdkAddressUntilCpReplay) {
    constexpr uint32_t address = kMatrix | 0x20000000u;
    GxWorker::InlineScope scope;
    GX__SetArray(GX_VA_NBT, address, 0x10c);
    auto& normal = g_hleGxState.vtxArray[GX_VA_NRM];
    EXPECT_EQ(CanonicalizeGxMainRamAddress(normal.base), 0x110000u);
    EXPECT_EQ(normal.stride, 12u);

    BeginDisplayListRecording(kMatrix, 64);
    GX__SetArray(GX_VA_NBT, address, 0x10c);
    EndDisplayListRecording();
    const auto* list = TextureBindingTest::Pointer(kMatrix, 12);
    EXPECT_EQ(list[0], 0x08);
    EXPECT_EQ(list[1], 0xa1);
    EXPECT_EQ(GxStream::ReadBE32(list + 2), 0x20110000u);
    EXPECT_EQ(list[6], 0x08);
    EXPECT_EQ(list[7], 0xb1);
    EXPECT_EQ(GxStream::ReadBE32(list + 8), 0x10cu);
    GX__SetArray(GX_VA_NRM, kMatrix + 64, 8);
    for (size_t offset : {0, 6}) {
        GxCpDecode::ApplyCpRegWrite(list[offset + 1], GxStream::ReadBE32(list + offset + 2));
    }
    EXPECT_EQ(CanonicalizeGxMainRamAddress(normal.base), 0x110000u);
    EXPECT_EQ(normal.stride, 12u);
}

TEST_F(GxPureNativeTest, BeginUsesTheDrawOpcodeAndSixteenBitCount) {
    GX__ClearVtxDesc();
    GX__Begin_HLE(GX_TRIANGLES | 1u, GX_VTXFMT2, 0x10001);
    GxWorker::Sync();
    EXPECT_EQ(g_hleGxState.currentPrim, GX_TRIANGLES);
    EXPECT_EQ(g_hleGxState.currentVtxFmt, GX_VTXFMT3);
    EXPECT_EQ(g_hleGxState.vertsRemaining, 1u);
    GX__End_HLE();

    GxWorker::InlineScope scope;
    BeginDisplayListRecording(kMatrix, 32);
    GX__Begin_HLE(GX_TRIANGLES | 1u, GX_VTXFMT2, 0x10001);
    EndDisplayListRecording();
    EXPECT_EQ(Memory::Read8(kMatrix), 0x93);
    EXPECT_EQ(Memory::Read16(kMatrix + 1), 1);
    GX__Begin_HLE(GX_TRIANGLES | 1u, GX_VTXFMT2, 0x10000);
    EXPECT_EQ(g_hleGxState.vertsRemaining, 0u);
    EXPECT_FALSE(g_hleGxState.inBegin);
    GX__End_HLE();
}

TEST_F(GxPureNativeTest, VertexDescriptorFieldsMatchTheSdkRegisterWidths) {
    GX__ClearVtxDesc();
    GX__SetVtxDesc(GX_VA_PNMTXIDX, GX_INDEX8);
    GX__SetVtxDesc(GX_VA_NBT, GX_INDEX8);
    Memory::Write32(kMatrix, GX_VA_TEX7MTXIDX);
    Memory::Write32(kMatrix + 4, GX_INDEX16);
    Memory::Write32(kMatrix + 8, GX_VA_TEX7);
    Memory::Write32(kMatrix + 12, 6);
    Memory::Write32(kMatrix + 16, GX_VA_NRM);
    Memory::Write32(kMatrix + 20, 4);
    Memory::Write32(kMatrix + 24, GX_VA_NULL);
    GX__SetVtxDescv(kMatrix);
    GX__GetVtxDescv(kMatrix);
    EXPECT_EQ(Memory::Read32(kMatrix + GX_VA_PNMTXIDX * 8 + 4), GX_NONE);
    EXPECT_EQ(Memory::Read32(kMatrix + GX_VA_TEX7MTXIDX * 8 + 4), GX_DIRECT);
    EXPECT_EQ(Memory::Read32(kMatrix + GX_VA_TEX7 * 8 + 4), GX_INDEX8);
    GX__GetVtxDesc(GX_VA_NBT, kMatrix);
    EXPECT_EQ(Memory::Read32(kMatrix), GX_NONE);
    GxWorker::Sync();
    EXPECT_EQ(g_hleGxState.vtxDesc[GX_VA_NRM], GX_NONE);
    EXPECT_EQ(g_hleGxState.vtxDesc[GX_VA_TEX7], GX_INDEX8);
}

TEST_F(GxPureNativeTest, VertexFormatsUsePackedFieldsAndSdkNormalFractions) {
    GX__SetVtxAttrFmt(2, GX_VA_POS, 3, 11, 0x25);
    GX__SetVtxAttrFmt(2, GX_VA_NBT, GX_NRM_NBT3, GX_U16, 8);
    Memory::Write32(kMatrix, GX_VA_TEX4);
    Memory::Write32(kMatrix + 4, 2);
    Memory::Write32(kMatrix + 8, 9);
    Memory::Write8(kMatrix + 12, 0xff);
    Memory::Write32(kMatrix + 16, GX_VA_NULL);
    GX__SetVtxAttrFmtv(2, kMatrix);
    GX__GetVtxAttrFmtv(2, kMatrix);
    EXPECT_EQ(Memory::Read32(kMatrix + 4), GX_POS_XYZ);
    EXPECT_EQ(Memory::Read32(kMatrix + 8), GX_S16);
    EXPECT_EQ(Memory::Read8(kMatrix + 12), 5);
    EXPECT_EQ(Memory::Read32(kMatrix + 16 + 4), GX_NRM_NBT3);
    EXPECT_EQ(Memory::Read8(kMatrix + 16 + 12), 0);
    constexpr uint32_t tex4 = kMatrix + (GX_VA_TEX4 - GX_VA_POS) * 16;
    EXPECT_EQ(Memory::Read32(tex4 + 4), GX_TEX_S);
    EXPECT_EQ(Memory::Read32(tex4 + 8), GX_S8);
    EXPECT_EQ(Memory::Read8(tex4 + 12), 31);
    GX__GetVtxAttrFmt(2, GX_VA_NBT, kMatrix, kMatrix + 4, kMatrix + 8);
    EXPECT_EQ(Memory::Read8(kMatrix + 8), 0);
    GX__SetVtxAttrFmt(2, GX_VA_NRM, GX_NRM_XYZ, GX_S16, 0);
    GX__GetVtxAttrFmt(2, GX_VA_NBT, kMatrix, kMatrix + 4, kMatrix + 8);
    EXPECT_EQ(Memory::Read8(kMatrix + 8), 14);
    GX__GetVtxAttrFmt(2, GX_POS_MTX_ARRAY, kMatrix, kMatrix + 4, kMatrix + 8);
    EXPECT_EQ(Memory::Read32(kMatrix), 1u);
    EXPECT_EQ(Memory::Read32(kMatrix + 4), 0u);
    EXPECT_EQ(Memory::Read8(kMatrix + 8), 0);
}

TEST_F(GxPureNativeTest, RecordedLayoutAppliesOnlyOnReplay) {
    GxWorker::BeginInline();
    GX__ClearVtxDesc();
    GX__SetVtxDesc(GX_VA_TEX0, GX_DIRECT);
    GX__SetVtxAttrFmt(0, GX_VA_POS, GX_POS_XYZ, GX_F32, 0);
    GX__SetVtxAttrFmt(0, GX_VA_TEX0, GX_TEX_ST, GX_F32, 0);
    BeginDisplayListRecording(kMatrix, 128);
    GX__ClearVtxDesc();
    GX__SetVtxDesc(GX_VA_POS, GX_DIRECT);
    GX__SetVtxAttrFmt(0, GX_VA_POS, GX_POS_XYZ, GX_F32, 0);
    EndDisplayListRecording();
    GxWorker::EndInline();

    auto& g = g_hleGxState;
    EXPECT_EQ(GxVtxShadow::FifoVertexBytes(g.vtxDesc, g.vtxAttrFmt[0]), 20u);
    ASSERT_EQ(g_dlRecordState.count, 64u);
    const auto* list = TextureBindingTest::Pointer(kMatrix, 64);
    for (size_t offset : {0, 6, 21, 27, 33}) {
        ASSERT_EQ(list[offset], 0x08);
        GxCpDecode::ApplyCpRegWrite(list[offset + 1], GxStream::ReadBE32(list + offset + 2));
    }
    EXPECT_EQ(GxVtxShadow::FifoVertexBytes(g.vtxDesc, g.vtxAttrFmt[0]), 12u);
}

TEST_F(GxPureNativeTest, RecordedArraysRebindOnEachReplay) {
    GxWorker::BeginInline();
    GX__SetArray(GX_VA_POS, kMatrix + 128, 12);
    BeginDisplayListRecording(kMatrix, 64);
    GX__SetArray(GX_VA_POS, kMatrix + 64, 8);
    GX__ClearVtxDesc();
    GX__SetVtxDesc(GX_VA_POS, GX_INDEX8);
    EndDisplayListRecording(false);
    auto& g = g_hleGxState;
    EXPECT_EQ(g.vtxDesc[GX_VA_POS], GX_INDEX8);
    auto& pos = g.vtxArray[GX_VA_POS];
    EXPECT_EQ(pos.base, kMatrix + 128);
    const auto* list = TextureBindingTest::Pointer(kMatrix, 64);
    for (int i = 0; i < 2; ++i) {
        GX__SetArray(GX_VA_POS, kMatrix + 128, 12);
        for (size_t offset : {0, 6}) {
            EXPECT_EQ(list[offset], 0x08);
            GxCpDecode::ApplyCpRegWrite(list[offset + 1], GxStream::ReadBE32(list + offset + 2));
        }
        EXPECT_EQ(pos.base, DecodeCpArrayBaseGuestAddress(kMatrix + 64));
        EXPECT_EQ(pos.stride, 8u);
    }
    GxWorker::EndInline();
}

TEST_F(GxPureNativeTest, RecordedLayoutDoesNotOverwriteTheNextList) {
    Memory::Write32(kMatrix + 32, 0x12345678);
    GxWorker::BeginInline();
    BeginDisplayListRecording(kMatrix, 32);
    GX__ClearVtxDesc();
    GX__SetVtxAttrFmt(0, GX_VA_POS, GX_POS_XYZ, GX_F32, 0);
    EndDisplayListRecording();
    EXPECT_TRUE(g_dlRecordState.overflow);
    EXPECT_LE(g_dlRecordState.count, 32u);
    EXPECT_EQ(Memory::Read32(kMatrix + 32), 0x12345678u);
    BeginDisplayListRecording(kMatrix, 32);
    GX__ClearVtxDesc();
    EndDisplayListRecording();
    GxWorker::EndInline();
    EXPECT_FALSE(g_dlRecordState.overflow);
    EXPECT_EQ(g_dlRecordState.count, 32u);
    EXPECT_EQ(Memory::Read32(kMatrix + 32), 0x12345678u);
}

TEST_F(GxPureNativeTest, ZeroStrideIndexedMatricesSnapshotTheBaseBeforeDeferral) {
    ASSERT_TRUE(GxWorker::ShouldDefer());
    GX__SetArray(GX_POS_MTX_ARRAY, kMatrix, 0);
    GX__SetArray(GX_NRM_MTX_ARRAY, kMatrix + 64, 0);
    GxWorker::Submit([] { GxCpDecode::ApplyCpRegWrite(0xac, kMatrix & 0x1fffffffu); });
    Memory::WriteFloat32(kMatrix + 44, 13.f);
    Memory::WriteFloat32(kMatrix + 64 + 32, 17.f);
    GxWorker::SetBeforeNextRecord([] { Memory::WriteFloat32(kMatrix + 44, -1.f); });
    GX__LoadPosMtxIndx(0xffff, GX_PNMTX1);
    GxWorker::SetBeforeNextRecord([] { Memory::WriteFloat32(kMatrix + 64 + 32, -2.f); });
    GX__LoadNrmMtxIndx3x3(0x1234, GX_PNMTX1);
    GxWorker::SetBeforeNextRecord(nullptr);
    GxWorker::Sync();
    EXPECT_EQ(Memory::ReadFloat32(kMatrix + 44), -1.f);
    EXPECT_EQ(Memory::ReadFloat32(kMatrix + 64 + 32), -2.f);
    const auto bytes = capture_fifo();
    ASSERT_EQ(bytes.size(), 53u + 41u);
    decode_fifo(bytes);
    EXPECT_EQ(gxState().pnMtx[1].pos.m2[3], 13.f);
    EXPECT_EQ(gxState().pnMtx[1].nrm.m2[2], 17.f);
}

TEST_F(GxPureNativeTest, DeferredIndexedMatricesFollowQueuedCpRebindings) {
    ASSERT_TRUE(GxWorker::ShouldDefer());
    for (uint32_t oldBase : {kMatrix, 0u, 0x80f00000u}) {
        GX__SetArray(GX_POS_MTX_ARRAY, oldBase, 0);
        GX__SetArray(GX_NRM_MTX_ARRAY, oldBase, 0);
        Memory::WriteFloat32(kMatrix + 128 + 48, 23.f);
        Memory::WriteFloat32(kMatrix + 256 + 36, 31.f);
        GxWorker::Submit([] {
            GxCpDecode::ApplyCpRegWrite(0xac, kMatrix + 128);
            GxCpDecode::ApplyCpRegWrite(0xbc, 48);
            GxCpDecode::ApplyCpRegWrite(0xad, kMatrix + 256);
            GxCpDecode::ApplyCpRegWrite(0xbd, 36);
        });
        GX__LoadPosMtxIndx(0x10001, GX_PNMTX1);
        GX__LoadNrmMtxIndx3x3(0x10001, GX_PNMTX1);
        GxWorker::Sync();
        const auto bytes = capture_fifo();
        ASSERT_EQ(bytes.size(), 53u + 41u);
        reset_gx_state();
        decode_fifo(bytes);
        EXPECT_EQ(gxState().pnMtx[1].pos.m0[0], 23.f);
        EXPECT_EQ(gxState().pnMtx[1].nrm.m0[0], 31.f);
    }
    GX__SetArray(GX_POS_MTX_ARRAY, 0, 0);
    GX__SetArray(GX_NRM_MTX_ARRAY, 0, 0);
}

TEST_F(GxPureNativeTest, ImmediateNormalEndsAtLastUsedColumn) {
    GxWorker::InlineScope scope;
    const uint32_t src = 0x80000000u + static_cast<uint32_t>(TextureBindingTest::memory.size()) - 44;
    Memory::WriteFloat32(src + 40, 19.f);
    GX__LoadPosMtxImm(src, GX_PNMTX0);
    GX__LoadNrmMtxImm(src, GX_PNMTX0);
    const auto bytes = capture_fifo();
    ASSERT_EQ(bytes.size(), 41u);
    decode_fifo(bytes);
    EXPECT_EQ(gxState().pnMtx[0].nrm.m2[2], 19.f);
}

TEST_F(GxPureNativeTest, RecordedIndexedMatricesResolveArraysOnEachReplay) {
    GxWorker::InlineScope scope;
    BeginDisplayListRecording(kMatrix, 32);
    GX__LoadPosMtxIndx(0x12345, GX_PNMTX2);
    GX__LoadNrmMtxIndx3x3(0xabcd, GX_PNMTX2);
    EndDisplayListRecording();
    EXPECT_TRUE(capture_fifo().empty());
    ASSERT_EQ(g_dlRecordState.count, 32u);
    const auto* list = TextureBindingTest::Pointer(kMatrix, 32);
    EXPECT_EQ(list[0], 0x20);
    EXPECT_EQ(GxStream::ReadBE32(list + 1), 0x2345b018u);
    EXPECT_EQ(list[5], 0x28);
    EXPECT_EQ(GxStream::ReadBE32(list + 6), 0xabcd8412u);
    for (uint32_t offset : {64u, 128u}) {
        Memory::WriteFloat32(kMatrix + offset + 12, float(offset));
        Memory::WriteFloat32(kMatrix + offset + 32, -float(offset));
        const auto* source = TextureBindingTest::Pointer(kMatrix + offset, 48);
        GXSetArray(GX_POS_MTX_ARRAY, source, 48, 0, false);
        GXSetArray(GX_NRM_MTX_ARRAY, source, 36, 0, false);
        decode_fifo(capture_fifo());
        decode_fifo(std::vector<u8>(list, list + 32));
        EXPECT_EQ(gxState().pnMtx[2].pos.m0[3], float(offset));
        EXPECT_EQ(gxState().pnMtx[2].nrm.m2[2], -float(offset));
    }
}

TEST_F(GxPureNativeTest, RecordedImmediateMatricesKeepTheirOriginalWords) {
    GxWorker::InlineScope scope;
    constexpr uint32_t src = kMatrix + 256;
    for (uint32_t i = 0; i < 12; ++i) Memory::WriteFloat32(src + i * 4, float(i + 1));
    BeginDisplayListRecording(kMatrix, 192);
    GX__LoadPosMtxImm(src, GX_PNMTX1);
    GX__LoadNrmMtxImm(src, GX_PNMTX1);
    GX__LoadTexMtxImm(src, GX_TEXMTX0, GX_MTX2x4);
    GX__LoadTexMtxImm(src, GX_PTTEXMTX0, GX_MTX3x4);
    EndDisplayListRecording();
    EXPECT_TRUE(capture_fifo().empty());
    ASSERT_EQ(g_dlRecordState.count, 192u);
    const auto* list = TextureBindingTest::Pointer(kMatrix, 192);
    EXPECT_EQ(GxStream::ReadBE32(list + 1), 0x000b000cu);
    EXPECT_EQ(GxStream::ReadBE32(list + 53 + 1), 0x00080409u);
    EXPECT_EQ(GxStream::ReadBE32(list + 94 + 1), 0x00070078u);
    EXPECT_EQ(GxStream::ReadBE32(list + 131 + 1), 0x000b0500u);
    Memory::WriteFloat32(src + 40, -1.f);
    decode_fifo(std::vector<u8>(list, list + 192));
    EXPECT_EQ(gxState().pnMtx[1].pos.m2[3], 12.f);
    EXPECT_EQ(gxState().pnMtx[1].nrm.m2[2], 11.f);
}

TEST_F(GxPureNativeTest, ProjectionVectorNormalizesOnlyTheType) {
    for (float type : {-0.f, -2.f}) {
        Memory::WriteFloat32(kMatrix, type);
        for (uint32_t i = 1; i <= 6; ++i) Memory::WriteFloat32(kMatrix + i * 4, float(i));
        GX__SetProjectionv(kMatrix);
        GX__GetProjectionv(kMatrix + 32);
        EXPECT_EQ(Memory::Read32(kMatrix + 32), type == 0.f ? 0u : 0x3f800000u);
        for (uint32_t i = 1; i <= 6; ++i) EXPECT_EQ(Memory::ReadFloat32(kMatrix + 32 + i * 4), float(i));
    }
}

TEST_F(GxPureNativeTest, ViewportGetterIncludesTheFieldOffset) {
    for (uint32_t field : {0u, 1u}) {
        GX__SetViewportJitter(6, 4, 640, 240, 0, 1, field);
        GX__GetViewportv(kMatrix);
        EXPECT_EQ(Memory::ReadFloat32(kMatrix + 4), field ? 4.0f : 3.5f);
        EXPECT_EQ(Memory::ReadFloat32(kMatrix + 12), 240.0f);
    }
    GX__SetViewport(6, 4, 640, 480, 0, 1);
    GX__GetViewportv(kMatrix);
    EXPECT_EQ(Memory::ReadFloat32(kMatrix + 4), 4.0f);
}

TEST_F(GxPureNativeTest, LightLoadsRecordTheSameXfPacketWithoutChangingLiveState) {
    GxWorker::InlineScope scope;
    const uint32_t gd = Memory::Read32(kGXDataPtrAddr);
    constexpr uint32_t light = kMatrix + 128;
    for (uint32_t i = 0; i < 16; ++i) Memory::Write32(light + i * 4, 0x3f800000u + i);
    Memory::Write32(light + 12, 0x12345678);
    Memory::WriteFloat32(light + 52, -2.0f);
    for (auto [mask, slot] : {std::pair{1u, 0u}, std::pair{0u, 7u}, std::pair{0x24u, 5u}, std::pair{0x401u, 2u}}) {
        Memory::Write16(gd + 2, 0);
        BeginDisplayListRecording(kMatrix, 96);
        GX__LoadLightObjImm(light, mask);
        EndDisplayListRecording();
        EXPECT_EQ(Memory::Read16(gd + 2), 1u);
        EXPECT_EQ(g_dlRecordState.count, 96u);
        EXPECT_TRUE(capture_fifo().empty());
        const auto* list = TextureBindingTest::Pointer(kMatrix, 96);
        EXPECT_EQ(list[0], 0x10);
        EXPECT_EQ(GxStream::ReadBE32(list + 1), 0x000f0600u + slot * 16);
        for (uint32_t i = 0; i < 16; ++i) {
            EXPECT_EQ(GxStream::ReadBE32(list + 5 + i * 4), i < 3 ? 0u : Memory::Read32(light + i * 4));
        }
        Memory::Write16(gd + 2, 0);
        GX__LoadLightObjImm(light, mask);
        EXPECT_EQ(Memory::Read16(gd + 2), 1u);
        EXPECT_EQ(capture_fifo(), std::vector<uint8_t>(list, list + 69));
        decode_fifo(std::vector<uint8_t>(list, list + 96));
        EXPECT_FLOAT_EQ(gxState().lights[slot].dir[0], -2.0f);
    }
}

TEST_F(GxPureNativeTest, ChannelColorsPreserveUntouchedComponentsAndIgnoreUnknownIds) {
    const uint32_t gd = Memory::Read32(kGXDataPtrAddr);
    Memory::Write32(gd + 0x5fc, 0x80);
    Memory::Write32(kMatrix, 0x12345678);
    GX__SetChanAmbColor(GX_COLOR1A1, kMatrix);
    GX__SetChanMatColor(GX_COLOR0A0, kMatrix);
    Memory::Write32(kMatrix, 0xabcdef90);
    GX__SetChanAmbColor(GX_COLOR1, kMatrix);
    GX__SetChanMatColor(GX_ALPHA0, kMatrix);
    GX__SetChanAmbColor(6, 0xdeadbeef);
    GX__SetChanMatColor(0xffffffff, 0xdeadbeef);
    EXPECT_EQ(Memory::Read32(gd + 0xac), 0xabcdef78u);
    EXPECT_EQ(Memory::Read32(gd + 0xb0), 0x12345690u);
    EXPECT_EQ(Memory::Read32(gd + 0x5fc), 0x680u);
    GxWorker::Sync();
    const auto bytes = capture_fifo();
    ASSERT_EQ(bytes.size(), 36u);
    EXPECT_EQ(GxStream::ReadBE32(bytes.data() + 23), 0xabcdef78u);
    EXPECT_EQ(GxStream::ReadBE32(bytes.data() + 32), 0x12345690u);
}

TEST_F(GxPureNativeTest, ChannelControlMirrorsThePackedXfFieldsBeforeWorkerReplay) {
    const uint32_t gd = Memory::Read32(kGXDataPtrAddr);
    Memory::Write32(gd + 0x254, 0x12345678);
    Memory::Write32(gd + 0x5fc, 1);
    GX__SetNumChans(10);
    EXPECT_EQ(Memory::Read32(gd + 0x254), 0x12345628u);
    GX__SetChanCtrl(GX_COLOR1A1, 1, GX_SRC_VTX, GX_SRC_REG, 0xa5, GX_DF_CLAMP, GX_AF_SPEC);
    EXPECT_EQ(Memory::Read32(gd + 0xbc), 0x5256u);
    EXPECT_EQ(Memory::Read32(gd + 0xc4), 0x5256u);
    GX__SetChanCtrl(GX_ALPHA1, 2, GX_SRC_REG, GX_SRC_VTX, 0x12, GX_DF_SIGN, GX_AF_NONE);
    EXPECT_EQ(Memory::Read32(gd + 0xbc), 0x5256u);
    EXPECT_EQ(Memory::Read32(gd + 0xc4), 0x0c89u);
    EXPECT_EQ(Memory::Read32(gd + 0x5fc), 0x0100a005u);
    GxWorker::Sync();
    const auto bytes = capture_fifo();
    ASSERT_EQ(bytes.size(), 36u);
    EXPECT_EQ(GxStream::ReadBE32(bytes.data() + 5), 2u);
    EXPECT_EQ(GxStream::ReadBE32(bytes.data() + 14), 0x5256u);
    EXPECT_EQ(GxStream::ReadBE32(bytes.data() + 23), 0x5256u);
    EXPECT_EQ(GxStream::ReadBE32(bytes.data() + 32), 0x0c89u);
    decode_fifo(bytes);
    EXPECT_TRUE(gxState().colorChannelConfig[GX_COLOR1].lightingEnabled);
    EXPECT_FALSE(gxState().colorChannelConfig[GX_ALPHA1].lightingEnabled);
}

TEST_F(GxPureNativeTest, FirstCallOfAFrameKeepsTheCallersSavedGprs) {
    const auto natives = PureGxNatives();
    ASSERT_FALSE(natives.empty());
    for (const bool presentable : {true, false}) {
        g_presentable = presentable;
        began = 0;
        for (const auto& native : natives) {
            SCOPED_TRACE(::testing::Message() << "0x" << std::hex << native.address << " presentable " << presentable);
            ExpectSavedGprsSurvive(true, [&] {
                g_cpu.gpr[3] = TakesMatrixPointer(native.address) ? kMatrix : 0;
                native.invoke(&g_cpu);
            });
        }
        // Setters that only touch shadow state never begin the frame; most do record.
        EXPECT_GT(began, natives.size() / 2);
    }
}

TEST_F(GxPureNativeTest, FirstFifoStoreOfAFrameKeepsTheCallersSavedGprs) {
    for (const bool deferBegin : {true, false}) {
        SCOPED_TRACE(::testing::Message() << "deferred begin " << deferBegin);
        ++g_gxFrameCount;
        ExpectSavedGprsSurvive(deferBegin, [] {
            EnsureAuroraFrameForFifo();
            GxWorker::FifoWrite(0x61, 1);
        });
        EXPECT_TRUE(g_auroraFrameActive);
    }
}

TEST_F(GxPureNativeTest, RecordedTevColorsPreserveSdkPacketOffsets) {
    GxWorker::InlineScope scope;
    const uint32_t flag = Memory::Read32(kGXDataPtrAddr) + 2;
    Memory::Write32(kMatrix, 0x12345678);
    Memory::Write32(kMatrix + 4, 0xfffffc00);
    Memory::Write32(kMatrix + 8, 0x03fffffe);
    BeginDisplayListRecording(kMatrix + 32, 64);
    Memory::Write16(flag, 1);
    GX__SetTevColor(GX_TEVPREV, kMatrix);
    EXPECT_EQ(Memory::Read16(flag), 0);
    Memory::Write16(flag, 1);
    GX__SetTevColorS10(GX_TEVREG0, kMatrix + 4);
    EXPECT_EQ(Memory::Read16(flag), 0);
    Memory::Write16(flag, 1);
    GX__SetTevKColor(GX_KCOLOR3, kMatrix);
    EXPECT_EQ(Memory::Read16(flag), 0);
    EndDisplayListRecording();

    EXPECT_TRUE(capture_fifo().empty());
    ASSERT_EQ(g_dlRecordState.count, 64u);
    uint32_t pos = kMatrix + 32;
    for (uint32_t word : {0xe0078012u, 0xe1034056u, 0xe1034056u, 0xe1034056u,
                          0xe27fe7ffu, 0xe34003ffu, 0xe34003ffu, 0xe34003ffu,
                          0xe6878012u, 0xe7834056u}) {
        EXPECT_EQ(Memory::Read8(pos), 0x61);
        EXPECT_EQ(Memory::Read32(pos + 1), word);
        pos += 5;
    }
    const auto* list = TextureBindingTest::Pointer(kMatrix + 32, 64);
    decode_fifo(std::vector<uint8_t>(list, list + 64));
    EXPECT_FLOAT_EQ(gxState().colorRegs[GX_TEVPREV][0], 18.f / 255.f);
    EXPECT_FLOAT_EQ(gxState().colorRegs[GX_TEVREG0][1], -1024.f / 255.f);
    EXPECT_FLOAT_EQ(gxState().kcolors[GX_KCOLOR3][3], 120.f / 255.f);
}

TEST_F(GxPureNativeTest, IndirectMatrixSelectorsShareStorageOnBothFifos) {
    GxWorker::InlineScope scope;
    const uint32_t flag = Memory::Read32(kGXDataPtrAddr) + 2;
    constexpr float matrix[] = {0.5f, -0.25f, 0.125f, -0.5f, 0.25f, -0.125f};
    for (uint32_t i = 0; i < 6; ++i) Memory::WriteFloat32(kMatrix + i * 4, matrix[i]);
    for (uint32_t slot = 0; slot < 3; ++slot) {
        for (auto base : {GX_ITM_0, GX_ITM_S0, GX_ITM_T0}) {
            SCOPED_TRACE(base + slot);
            GX__SetIndTexMtx(base + slot, kMatrix, 0xfcu);
            const auto fifo = capture_fifo();
            ASSERT_EQ(fifo.size(), 15u);
            BeginDisplayListRecording(kMatrix + 32, 32);
            Memory::Write16(flag, 1);
            GX__SetIndTexMtx(base + slot, kMatrix, 0xfcu);
            EXPECT_EQ(Memory::Read16(flag), 0);
            EndDisplayListRecording();
            EXPECT_TRUE(capture_fifo().empty());
            EXPECT_EQ(g_dlRecordState.count, 32u);
            uint32_t offset = 0;
            for (uint32_t word : {0x06700200u, 0x07c80700u, 0x083c0080u}) {
                const uint32_t expected = word + ((3 * slot) << 24);
                EXPECT_EQ(fifo[offset], 0x61);
                EXPECT_EQ(GxStream::ReadBE32(fifo.data() + offset + 1), expected);
                EXPECT_EQ(Memory::Read8(kMatrix + 32 + offset), 0x61);
                EXPECT_EQ(Memory::Read32(kMatrix + 33 + offset), expected);
                offset += 5;
            }
        }
    }
    for (uint32_t id : {0u, 4u, 8u, 13u}) {
        GX__SetIndTexMtx(id, kMatrix, 0);
        const auto fifo = capture_fifo();
        ASSERT_EQ(fifo.size(), 15u);
        EXPECT_EQ(fifo[1], 0x06);
    }
}

TEST_F(GxPureNativeTest, RecordedIndirectStagesKeepDynamicMatrixModes) {
    GxWorker::InlineScope scope;
    const uint32_t flag = Memory::Read32(kGXDataPtrAddr) + 2;
    const auto setStages = [] {
        GX__SetTevIndirect(3, 5, GX_ITF_4, GX_ITB_ST, GX_ITM_T1, GX_ITW_128, GX_ITW_32, 2, 3, GX_ITBA_U);
        GX__SetTevIndWarp(15, 2, 1, 1, GX_ITM_S0);
        GX__SetTevDirect(3);
    };
    BeginDisplayListRecording(kMatrix, 32);
    Memory::Write16(flag, 1);
    setStages();
    EXPECT_EQ(Memory::Read16(flag), 0);
    EndDisplayListRecording();
    EXPECT_TRUE(capture_fifo().empty());
    ASSERT_EQ(g_dlRecordState.count, 32u);
    uint32_t pos = kMatrix;
    for (uint32_t word : {0x130c55b9u, 0x1f06ca72u, 0x13000000u}) {
        EXPECT_EQ(Memory::Read8(pos), 0x61);
        EXPECT_EQ(Memory::Read32(pos + 1), word);
        pos += 5;
    }
    setStages();
    const auto* list = TextureBindingTest::Pointer(kMatrix, 15);
    EXPECT_EQ(capture_fifo(), std::vector<uint8_t>(list, list + 15));
    decode_fifo(std::vector<uint8_t>(list, list + 15));
    EXPECT_EQ(gxState().tevStages[3].indTexMtxId, GX_ITM_OFF);
    EXPECT_EQ(gxState().tevStages[15].indTexMtxId, GX_ITM_S0);
}

TEST_F(GxPureNativeTest, TevClampUsesOnlyTheLowBit) {
    GxWorker::InlineScope scope;
    GX__SetTevColorOp(0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, 2, GX_TEVPREV);
    GX__SetTevAlphaOp(0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, 2, GX_TEVPREV);
    const auto fifo = capture_fifo();
    ASSERT_EQ(fifo.size(), 10u);
    EXPECT_EQ(GxStream::ReadBE32(fifo.data() + 1) & (1u << 19), 0u);
    EXPECT_EQ(GxStream::ReadBE32(fifo.data() + 6) & (1u << 19), 0u);
}

// Copies, draws and lists publish r1, so audio and alarms keep running through their waits.
TEST_F(GxPureNativeTest, OtherFrameBeginsKeepServicingGuestCallbacks) {
    CallDuringPreviousFrame(true, [] { EnsureAuroraFrameActive(); });
    EXPECT_TRUE(g_interrupted);
    EXPECT_TRUE(g_auroraFrameActive);
    EXPECT_FALSE(GuestWait::t_callbacksBlocked);
}

// games save and restore state through the sdk's getters, which read these.
TEST_F(GxPureNativeTest, SettersUpdateTheRegistersTheGettersRead) {
    const uint32_t gd = Memory::Read32(kGXDataPtrAddr);
    const auto field = [gd](uint32_t offset, unsigned shift, uint32_t mask) {
        return (Memory::Read32(gd + offset) >> shift) & mask;
    };
    for (uint32_t offset : {0x7cu, 0x220u, 0x22cu, 0x254u}) Memory::Write32(gd + offset, 0xa5a5a5a5);

    for (uint32_t on : {1u, 0u}) {
        GX__SetColorUpdate(on);
        GX__SetAlphaUpdate(on ^ 1);
        GX__SetDither(on);
        EXPECT_EQ(field(0x220, 2, 7), on ? 3u : 4u);
    }
    EXPECT_EQ(Memory::Read32(gd + 0x220) & ~0x1cu, 0xa5a5a5a5 & ~0x1cu);

    GX__SetPixelFmt(GX_PF_YUV420, GX_ZC_FAR);
    EXPECT_EQ(field(0x22c, 0, 0x3f), 5u | GX_ZC_FAR << 3);
    GX__SetPixelFmt(GX_PF_RGBA6_Z24, GX_ZC_LINEAR);
    EXPECT_EQ(Memory::Read32(gd + 0x22c), (0xa5a5a5a5 & ~0x3fu) | 1u);

    constexpr uint32_t cull[] = {0, 2, 1, 3};
    for (uint32_t mode = 0; mode < 4; ++mode) {
        GX__SetCullMode(mode);
        EXPECT_EQ(field(0x254, 14, 3), cull[mode]);
    }
    GX__SetLineWidth(18, GX_TO_ONE);
    GX__SetPointSize(33, GX_TO_HALF);
    EXPECT_EQ(Memory::Read32(gd + 0x7c), (0xa5a5a5a5 & ~0x3fffffu) | GX_TO_HALF << 19 | GX_TO_ONE << 16 | 33u << 8 | 18u);
}

TEST_F(GxPureNativeTest, DrawDoneFlushesChannelStateBeforeTheInstalledHandler) {
    const uint32_t gd = Memory::Read32(kGXDataPtrAddr);
    Memory::Write32(0x80003040u + 4u * 0x13u, 0x80006004u);
    Memory::Write8(kGxDrawDoneFlagAddr, 1);
    GX__SetNumChans(1);
    EXPECT_NE(Memory::Read32(gd + 0x5fc), 0u);
    bool handled = false;
    g_onFinishDraw = [gd, &handled] {
        EXPECT_EQ(Memory::Read32(gd + 0x5fc), 0u);
        EXPECT_EQ(Memory::Read8(kGxDrawDoneFlagAddr), 0);
        Memory::Write8(kGxDrawDoneFlagAddr, 1);
        handled = true;
    };
    GX__DrawDone();
    g_onFinishDraw = nullptr;
    EXPECT_TRUE(handled);
    EXPECT_EQ(Memory::Read8(kGxDrawDoneFlagAddr), 1);
}

// a draw done handler can flip buffers, which ends the frame and starts the next one.
TEST_F(GxPureNativeTest, DrawDoneHandlerAndReschedulingKeepTheWorker) {
    std::atomic<bool> drawn{false};
    bool handled = false;
    bool rescheduled = false;
    g_onFinishDraw = [&] {
        handled = true;
        EXPECT_TRUE(drawn);
        EXPECT_TRUE(GxWorker::ShouldDefer());
        EXPECT_FALSE(g_interruptsEnabled);
        EXPECT_EQ(Memory::Read8(kGxDrawDoneFlagAddr), 0);
    };
    g_onReschedule = [&] {
        if (!handled) return;
        rescheduled = true;
        EXPECT_TRUE(GxWorker::ShouldDefer());
        EXPECT_TRUE(g_interruptsEnabled);
        EXPECT_EQ(Memory::Read8(kGxDrawDoneFlagAddr), 1);
    };
    GxWorker::Submit([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds{5});
        drawn = true;
    });
    GX__DrawDone();
    g_onFinishDraw = nullptr;
    g_onReschedule = nullptr;
    EXPECT_TRUE(handled);
    EXPECT_TRUE(rescheduled);
}
} // namespace
