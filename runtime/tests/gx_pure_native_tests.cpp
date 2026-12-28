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
float MemoryInline::ReadFloat32Slow(uint32_t address) { return std::bit_cast<float>(Read32Slow(address)); }
void GxStream::PrepareImmediateDirectDraw() {}
void GxWorkerReplayFifoWrite(uint32_t, uint32_t) {}
extern "C" void GX_HLE_FIFO_Write32(uint32_t) {}
void GxWorkerReplayFifoBurst(const uint8_t*, uint32_t) {}
void InvalidateEfbCopyDestinationsForRange(uint32_t, uint32_t) {}
extern "C" void GxNotifyDisplayListMemoryWrite(uint32_t, uint32_t) {}
void UpdateMkwDynamicAspectSurface(uint32_t, uint32_t) {}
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
static void JoinRenderWorker() {
    if (g_auroraWait != nullptr) {
        g_auroraWait();
    }
}
const AuroraEvent* aurora_update() {
    JoinRenderWorker();
    static const AuroraEvent none{};
    return &none;
}
AuroraDisplayMode aurora_get_display_mode() { return AURORA_DISPLAY_MODE_WINDOWED; }
bool aurora_begin_frame() { return true; }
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
        GxWorker::g_testEnabled = true;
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

// Copies, draws and lists publish r1, so audio and alarms keep running through their waits.
TEST_F(GxPureNativeTest, OtherFrameBeginsKeepServicingGuestCallbacks) {
    CallDuringPreviousFrame(true, [] { EnsureAuroraFrameActive(); });
    EXPECT_TRUE(g_interrupted);
    EXPECT_TRUE(g_auroraFrameActive);
    EXPECT_FALSE(GuestWait::t_callbacksBlocked);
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
