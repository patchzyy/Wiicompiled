// Translated code calls the pure GX natives without publishing r1 or guarding r14-r31. An
// interrupt callback run inside one would build its frame over the caller's saved registers.
#define MKW_TRANSLATED_GUEST_REGION 0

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
#include "gx_texture_binding_support/guest_memory.h"

#include <bit>
#include <utility>

// Everything outside the GX natives, the worker and the frame begin.
HleGxState g_hleGxState{};
void HleGxState::ResetVertex() {}
std::atomic_bool g_auroraFrameActive{false};
uint32_t ModelOfMatrices(uint32_t) { return 0; }
uint32_t aurora_get_frame_interpolation_fps() { return 0; }
bool aurora_exit_needs_termination() { return false; }
float MemoryInline::ReadFloat32Slow(uint32_t address) { return std::bit_cast<float>(Read32Slow(address)); }
void GxStream::PrepareImmediateDirectDraw() {}
void GxWorkerReplayFifoWrite(uint32_t, uint32_t) {}
void GxWorkerReplayFifoBurst(const uint8_t*, uint32_t) {}
void InvalidateEfbCopyDestinationsForRange(uint32_t, uint32_t) {}
extern "C" void GxNotifyDisplayListMemoryWrite(uint32_t, uint32_t) {}
void AssertMkwOffscreenScreenBypass() {}
void UpdateMkwDynamicAspectSurface(uint32_t, uint32_t) {}
void VI_HLE_PollRetrace(CpuContext*) {}
void Audio_HLE_PollDeferred() {}
extern "C" void OS_HLE_ProcessAlarmsDeferred(int) {}
bool Fiber::GuestFiberManager::IsInitialized() { return false; }
void NandCommit::WaitForPendingCommits() noexcept {}
void FriendCodeKeyboard::HandleEvents(const AuroraEvent*) noexcept {}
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
constexpr uint32_t kGxBegin = 0x8016D000;
constexpr uint32_t kGxEnd = 0x80174000;
constexpr uint32_t kStaleSp = 0x80101000;
constexpr uint32_t kSavedGprs = kStaleSp - 18 * 4;
constexpr uint32_t kMatrix = 0x80110000;

constexpr bool TakesMatrixPointer(uint32_t address) {
    return address == MKW_GADDR_CT(8017310C) || address == MKW_GADDR_CT(80173188) ||
           address == MKW_GADDR_CT(80173234);
}

CpuContext g_cpu{};
std::atomic<bool> g_interrupted{false};

struct PureNative {
    uint32_t address;
    void (*invoke)(CpuContext*);
};

template <uint32_t Address>
constexpr PureNative PureNativeAt() {
    using Native = KnownTypedNativeCpuCall<Address>;
    if constexpr (IsPureTypedNativeCpuCall<Native>::value) {
        return {Address, &Native::Invoke};
    } else {
        return {};
    }
}

// Reads the catalog itself, so natives added to it later are covered too.
template <size_t... I>
std::vector<PureNative> PureGxNatives(std::index_sequence<I...>) {
    static constexpr PureNative kCatalog[] = {PureNativeAt<kGxBegin + static_cast<uint32_t>(I) * 4>()...};
    std::vector<PureNative> natives;
    std::copy_if(std::begin(kCatalog), std::end(kCatalog), std::back_inserter(natives),
                 [](const PureNative& native) { return native.invoke != nullptr; });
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

TEST_F(GxPureNativeTest, FirstCallOfAFrameKeepsTheCallersSavedGprs) {
    const auto natives = PureGxNatives(std::make_index_sequence<(kGxEnd - kGxBegin) / 4>{});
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
} // namespace
