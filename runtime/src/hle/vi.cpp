#include "hle_stubs.h"
#include "game_hooks.h"
#include "gx/gx_interrupts.h"
#include "os/guest_interrupt_scope.h"
#include "os/os_interrupt.h"
#include "game_info.h"
#include "sc_settings.h"
#include "os/os_host_call.h"
#include "memory.h"
#include "netplay_clock.h"
#include "netplay_session.h"
#include "abi_bridge.h"
#include "guest_interrupt_context.h"
#include "gx/gx_display_copy.h"
#include "ppc_runtime.h"
#include "aurora_events.h"
#include "settings_overlay.h"
#include "fiber_manager.h"
#include "platform/host_platform.h"
#include "runtime_log.h"
#include "perf_stats.h"
#include "late_tick_start.h"
#include "vi_frame_cadence.h"

#include <dolphin/gx/GXAurora.h>
#include <dolphin/vi.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <iostream>
#include <mutex>
#include <thread>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include <aurora/aurora.h>
#include <aurora/gfx.h>

// Forward declaration for OSWakeupThread - used to wake threads on VI retrace queue
extern "C" void OSWakeupThread_HLE(CpuContext* ctx);

// Forward declaration for OSSleepThread - used by VIWaitForRetrace HLE
extern "C" void OSSleepThread_HLE(CpuContext* cpu);
extern "C" int g_gxFrameCount;
extern "C" int32_t OS__DisableInterrupts();
extern "C" int32_t OS__RestoreInterrupts(int32_t level);

// Aurora frame cycle tracking - needs external linkage for the GX HLE
// (declared in gx_internal.h, consumed by gx_frame.cpp). We need to call
// aurora_begin_frame() before GX commands and aurora_end_frame() after.
// Each flag gets its own cache line: the game thread reads g_auroraFrameActive on every FIFO write,
// while the GX worker marks g_auroraFrameHadWork as it parses draws.
alignas(64) std::atomic_bool g_auroraFrameActive{false};
alignas(64) std::atomic_bool g_auroraFrameHadWork{false};

namespace {

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

constexpr uint32_t kGuestGxRenderModeCopyBytes = 0x39;

bool ReadGuestRenderModeObj(uint32_t guestPtr, GXRenderModeObj& out) {
    if (guestPtr == 0 || !Memory::Contains(guestPtr, kGuestGxRenderModeCopyBytes)) {
        return false;
    }

    try {
        out.viTVmode = static_cast<VITVMode>(Memory::Read32(guestPtr + 0x00));
        out.fbWidth = Memory::Read16(guestPtr + 0x04);
        out.efbHeight = Memory::Read16(guestPtr + 0x06);
        out.xfbHeight = Memory::Read16(guestPtr + 0x08);
        out.viXOrigin = Memory::Read16(guestPtr + 0x0a);
        out.viYOrigin = Memory::Read16(guestPtr + 0x0c);
        out.viWidth = Memory::Read16(guestPtr + 0x0e);
        out.viHeight = Memory::Read16(guestPtr + 0x10);
        out.xFBmode = static_cast<VIXFBMode>(Memory::Read32(guestPtr + 0x14));
        out.field_rendering = Memory::Read8(guestPtr + 0x18);
        out.aa = Memory::Read8(guestPtr + 0x19);

        for (size_t i = 0; i < 12; ++i) {
            out.sample_pattern[i][0] = Memory::Read8(guestPtr + 0x1a + static_cast<uint32_t>(i * 2));
            out.sample_pattern[i][1] = Memory::Read8(guestPtr + 0x1a + static_cast<uint32_t>(i * 2) + 1);
        }
        for (size_t i = 0; i < 7; ++i) {
            out.vfilter[i] = Memory::Read8(guestPtr + 0x32 + static_cast<uint32_t>(i));
        }
    } catch (const Memory::AccessViolation&) {
        return false;
    }

    return true;
}

struct ViState {
    bool initialized = false;
    uint32_t retraceCount = 0;
    ViFrameCadence cadence;
    ViRetraceCopies copies;
    uint32_t preRetraceCallback = 0;
    uint32_t postRetraceCallback = 0;
    bool secondField = false;
    Clock::time_point lastRetrace = Clock::now();
    Netplay::Clock::Pacing pacing;
    Netplay::Clock::Retrace guestRetrace;
    std::chrono::microseconds retraceInterval{16666us}; // ~60 Hz
    GxDisplayCopy output;
    bool latchedUnshown = false; // the last retrace latched a copy that hasn't been presented

    uint64_t GuestDeadline() const {
        return guestRetrace.Deadline(output.current.Pal50());
    }

    bool RetraceDue(Clock::time_point now) const {
        if (Netplay::Clock::Enabled()) return Netplay::Clock::Peek() >= GuestDeadline();
        return now >= lastRetrace + retraceInterval;
    }
};

std::mutex g_viMutex;
ViState g_vi;


// Guest-side state addresses used by the SDK's VI globals.
constexpr uint32_t kBootTvFormatAddr = 0x800000CCu;
const uint32_t kViInitializedFlagAddr   = GUEST_ADDRESS(VI::sInitialized);
const uint32_t kViTvFormatAddr          = GUEST_ADDRESS(VI::sTvFormat);
const uint32_t kViRenderWidthAddr       = GUEST_ADDRESS(VI::sHorVer);
const uint32_t kViRenderHeightAddr      = (GUEST_ADDRESS(VI::sHorVer) + 0x2u);
const uint32_t kViXfbWidthAddr          = (GUEST_ADDRESS(VI::sHorVer) + 0xEu);
const uint32_t kViXfbHeightAddr         = (GUEST_ADDRESS(VI::sHorVer) + 0x18u);
const uint32_t kViRetraceCountAddr      = GUEST_ADDRESS(VI::sRetraceCount); // matches VIWaitForRetrace/handler
const uint32_t kViTimingGuardAddr       = GUEST_ADDRESS(VI::sFlushFlag);
const uint32_t kViPreRetraceCallback    = GUEST_ADDRESS(VI::sPreRetraceCallback);
const uint32_t kViPostRetraceCallback   = GUEST_ADDRESS(VI::sPostRetraceCallback);
const uint32_t kViNextFrameBufferAddr   = GUEST_ADDRESS(VI::sNextFrameBuffer);
const uint32_t kViNextFrameBufferHwAddr = GUEST_ADDRESS(VI::sNextFrameRegs);
// thread queue for VIWaitForRetrace. without the SDK's own one, use free memory above the exception vectors.
const uint32_t kViRetraceQueueAddr      = IsGuestSymbolKnown(GUEST_ADDRESS(VI::sRetraceQueue))
                                              ? GUEST_ADDRESS(VI::sRetraceQueue) : 0x80001800u;

// EGG::BaseSystem::sSystem pointer - must be non-null before an EGG game's post-retrace callback is valid
const uint32_t kEggSSystemAddr = GUEST_ADDRESS(EGG::BaseSystem::sSystem);

// Shared busy-wait budget for deadline-precise sleeps (matches Aurora's
// presenter spin window). Larger windows burn a core for no visible gain.
constexpr std::chrono::microseconds kFinalSpinWindow{500};

void SleepPreciselyUntil(Clock::time_point deadline, bool finishWithSpin = false,
                         std::chrono::microseconds spinWindow = 750us) {
    PerfStats::WaitScope wait{PerfStats::WaitSite::VI};
    const auto now = Clock::now();
    if (now >= deadline) {
        return;
    }
    const auto timerDeadline =
        finishWithSpin && deadline - now > spinWindow ? deadline - spinWindow : deadline;
#if defined(_WIN32)
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
    struct HighResolutionTimer {
        HANDLE handle = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                               TIMER_MODIFY_STATE | SYNCHRONIZE);
        ~HighResolutionTimer() {
            if (handle != nullptr) {
                CloseHandle(handle);
            }
        }
    };
    static thread_local HighResolutionTimer timer;
    if (timer.handle != nullptr) {
        const auto remaining100ns =
            std::chrono::duration_cast<std::chrono::duration<int64_t, std::ratio<1, 10000000>>>(timerDeadline - now);
        LARGE_INTEGER due{};
        due.QuadPart = -std::max<int64_t>(remaining100ns.count(), 1);
        if (SetWaitableTimerEx(timer.handle, &due, 0, nullptr, nullptr, nullptr, 0) != FALSE) {
            WaitForSingleObject(timer.handle, INFINITE);
            if (!finishWithSpin) {
                return;
            }
        }
    }
#endif
    if (!finishWithSpin) {
        std::this_thread::sleep_until(deadline);
        return;
    }
    if (Clock::now() < timerDeadline) {
        std::this_thread::sleep_until(timerDeadline);
    }
    // This runs only for the final fraction of a VI interval. Do not yield the
    // host thread here: a scheduler quantum is larger than the remaining
    // budget and would recreate the 17-18 ms sawtooth this path removes.
    while (Clock::now() < deadline) {
#if defined(_WIN32)
        YieldProcessor();
#endif
    }
}

void ViSetR3(CpuContext* ctx, uint32_t value)
{
    if (ctx) {
        ctx->gpr[3] = value;
    }
}

// not every game's map names all of the SDK's VI globals
template <auto Write>
void WriteKnown(uint32_t address, uint32_t value) {
    if (IsGuestSymbolKnown(address)) {
        Write(address, value);
    }
}

void WriteGuestStateLocked(bool initializing = false) {
    try {
        if (initializing) {
            WriteKnown<Memory::Write32>(kViInitializedFlagAddr, 1);
            WriteKnown<Memory::Write32>(kViTimingGuardAddr, 1);
        }
        WriteKnown<Memory::Write32>(kViTvFormatAddr, g_vi.output.current.tvFormat);
        WriteKnown<Memory::Write16>(kViRenderWidthAddr, static_cast<uint16_t>(g_vi.output.current.renderWidth));
        WriteKnown<Memory::Write16>(kViRenderHeightAddr, static_cast<uint16_t>(g_vi.output.current.renderHeight));
        WriteKnown<Memory::Write16>(kViXfbWidthAddr, static_cast<uint16_t>(g_vi.output.current.xfbWidth));
        WriteKnown<Memory::Write16>(kViXfbHeightAddr, static_cast<uint16_t>(g_vi.output.current.xfbHeight));
        WriteKnown<Memory::Write32>(kViRetraceCountAddr, g_vi.retraceCount);
        WriteKnown<Memory::Write32>(kViPreRetraceCallback, g_vi.preRetraceCallback);
        WriteKnown<Memory::Write32>(kViPostRetraceCallback, g_vi.postRetraceCallback);
        WriteKnown<Memory::Write32>(kViNextFrameBufferAddr, g_vi.output.current.frameBuffer);
        WriteKnown<Memory::Write32>(kViNextFrameBufferHwAddr, g_vi.output.pending.frameBuffer);
    } catch (const ::Memory::AccessViolation& e) {
        LogMemoryError(RT_TAG_VI, "WriteGuestStateLocked", e);
    }
}

void InitModeLocked(uint32_t mode) {
    g_vi.output.InitMode(mode);
    g_vi.secondField = false;
    g_vi.initialized = true;
    g_vi.retraceInterval = g_vi.output.current.Interval();
    g_vi.lastRetrace = Clock::now();
    g_vi.pacing = {};
    g_vi.guestRetrace.last = Netplay::Clock::Peek();
    WriteGuestStateLocked(true);
}

void InitHardwareLocked(uint32_t mode) {
    Memory::Write32(kBootTvFormatAddr, mode >> 2);
    InitModeLocked(mode);
}

void EnsureInitializedLocked() {
    if (g_vi.initialized) return;
    const bool pal60 = RuntimeSc::EuRgb60Mode(kGame.RegionLetter()) != 0;
    InitModeLocked(GxDisplayCopy::BootMode(Memory::Read32(kBootTvFormatAddr), pal60));
}

// Re-entry guard to prevent AdvanceRetrace calling itself via OSWakeupThread -> SelectThread
static std::atomic<bool> s_inAdvanceRetrace{false};

// Set while VI_HLE_PresentFrame runs its seal/pace/pre-warm sequence. Guest callbacks
// serviced during that window (pace-loop alarms, GX timing polls) still see the stale
// ready xfb and g_auroraFrameActive flags; a retrace-context present fired from them would
// end the freshly pre-warmed empty frame and show it as a black frame group.
static std::atomic<bool> s_presentSequenceActive{false};

struct RetraceState {
    uint32_t postCb = 0;
    uint32_t retraceValue = 0;
    bool xfbMatches = false;
    bool holdXfb = false;
    bool isBlack = false;
};

thread_local RetraceState* s_pendingSwap = nullptr;

void LatchRetrace(CpuContext* ctx, Clock::time_point retraceStamp, RetraceState& state) {
    // a swap polled inside the post callback can also latch a retrace. exchange
    // inputs once here, before either callback and without holding the vi lock.
    if (Netplay::Active()) {
        const auto due = std::max(retraceStamp, Clock::now());
        {
            PerfStats::WaitScope wait{PerfStats::WaitSite::Netplay};
            Netplay::Synchronize();
        }
        // only the part that displaced a retrace can slow the measured game cadence.
        if (const auto resumed = Clock::now(); resumed > due) {
            aurora_report_producer_wait(std::chrono::duration_cast<std::chrono::nanoseconds>(resumed - due).count());
        }
        SleepPreciselyUntil(retraceStamp, true);
    }
    auto& [postCb, retraceValue, xfbMatches, holdXfb, isBlack] = state;
    uint32_t preCb = 0;
    {
        std::lock_guard<std::mutex> lock(g_viMutex);
        EnsureInitializedLocked();
        if (Netplay::Clock::Enabled()) {
            retraceStamp = g_vi.pacing.Stamp(retraceStamp, Clock::now(), g_vi.retraceInterval);
            g_vi.guestRetrace.Latch(g_vi.output.current.Pal50());
        }
        g_vi.retraceCount++;
        g_vi.secondField = !g_vi.secondField;
        g_vi.lastRetrace = retraceStamp;
        retraceValue = g_vi.retraceCount;
        preCb = g_vi.preRetraceCallback;
        if (ctx && preCb) WriteGuestStateLocked();
    }

    if (ctx && preCb) {
        InvokeViInterrupt(*ctx, retraceValue, [preCb](CpuContext* cpu) { InvokeIndirectCpu(preCb, cpu); });
    }

    {
        std::lock_guard<std::mutex> lock(g_viMutex);
        const auto& output = g_vi.output.current;
        const auto oldFormat = output.tvFormat;
        const auto oldScan = output.scanMode;
        xfbMatches = g_vi.output.Latch(g_vi.secondField);
        if (output.black || g_vi.output.waitForFirstField || output.tvFormat != oldFormat || output.scanMode != oldScan) {
            g_vi.copies = {};
        } else {
            g_vi.copies.Latch(CanonicalizeGxMainRamAddress(output.frameBuffer));
        }
        holdXfb = g_vi.output.waitForFirstField && g_vi.output.display.ready;
        const auto interval = output.Interval();
        if (g_vi.retraceInterval != interval) g_vi.cadence = {};
        g_vi.retraceInterval = interval;
        postCb = g_vi.postRetraceCallback;
        isBlack = output.black;
        g_vi.latchedUnshown = xfbMatches && !isBlack;
        WriteGuestStateLocked();
    }
}

void AdvanceRetrace(CpuContext* ctx, Clock::time_point retraceStamp, bool serviceAurora) {
    // Prevent re-entry - this can happen if OSWakeupThread triggers SelectThread
    // which goes idle and calls ProcessTimerEvents again
    if (s_inAdvanceRetrace.exchange(true)) {
        return;
    }
    struct RetraceGuard {
        ~RetraceGuard() { s_inAdvanceRetrace.store(false, std::memory_order_release); }
    } guard;

    RetraceState state;
    LatchRetrace(ctx, retraceStamp, state);
    auto& [postCb, retraceValue, xfbMatches, holdXfb, isBlack] = state;

    if (serviceAurora) {
        // Process window events (but don't present - that happens in GXCopyDisp)
        UpdateAuroraAndProcessEvents();

        // Start a new Aurora frame if one isn't already active. A begin deferred behind the worker
        // only waits for it here when a black present needs the frame.
        if (!g_auroraFrameActive.load(std::memory_order_acquire)) {
            if (g_auroraFrameBeginDeferred) {
                if (isBlack) {
                    BeginDeferredAuroraFrame();
                } else {
                    BeginDeferredAuroraFrameIfCaughtUp();
                }
            } else {
                BeginAuroraFrame();
            }
        }
    }

    if (ctx) {
        if (postCb) {
            // Guard: only invoke callback if sSystem is initialized
            // EGG's callback dereferences sSystem which must be non-null
            if (!IsGuestSymbolKnown(kEggSSystemAddr) || Memory::Read32(kEggSSystemAddr) != 0) {
                struct PostScope {
                    ~PostScope() { s_pendingSwap = nullptr; }
                } post;
                if (g_gameHooks.pollSwapDuringPostRetrace) s_pendingSwap = &state;
                InvokeViInterrupt(*ctx, retraceValue, [postCb](CpuContext* cpu) { InvokeIndirectCpu(postCb, cpu); });
            }
        }
        InvokeViInterrupt(*ctx, kViRetraceQueueAddr, OSWakeupThread_HLE);
    }

    // VISetBlack(TRUE) keeps frame submission running but shows only the clear color: GX render work is
    // skipped and Aurora's end_frame() clears to black, matching the hardware manual's "signal continues,
    // pixels go black" behavior. When not black, submission waits for the selected buffer to be ready.
    if (serviceAurora && !s_presentSequenceActive.load(std::memory_order_acquire)) {
        const bool frameActive = g_auroraFrameActive.load(std::memory_order_acquire);
        const bool shouldPresentXfb = !isBlack && xfbMatches;
        const bool shouldPresentBlack = isBlack && frameActive && !holdXfb;
        const bool shouldSubmit = frameActive && (shouldPresentXfb || shouldPresentBlack);

        if (shouldSubmit) {
            if (!isBlack || settings_overlay::StartupScreenVisible()) {
                // Normal presentation: draw overlay on top of GX content
                settings_overlay::Draw();
            }
            // Outside startup, VI black remains a pure black presentation.
            // Unpaced: this present already runs in retrace context.
            VI_HLE_PresentFrame(shouldPresentXfb, false);
        } else if (g_auroraFrameHadWork.load(std::memory_order_acquire) && !shouldPresentXfb && !isBlack) {
            // GX work is in progress but frame not complete - just poll window events
            // Don't call aurora_end_frame() as that would present incomplete work
            UpdateAuroraAndProcessEvents();
        }
    }
}

bool AdvanceDueRetraces(CpuContext* ctx, int maxToProcess, bool serviceAurora)
{
    bool advancedAny = false;

    for (int catchUpCount = 0; catchUpCount < maxToProcess; ++catchUpCount) {
        Clock::time_point target;
        auto now = Clock::now();
        {
            std::lock_guard<std::mutex> lock(g_viMutex);
            if (!g_vi.initialized) {
                return advancedAny;
            }
            target = g_vi.lastRetrace + g_vi.retraceInterval;
            if (!g_vi.RetraceDue(now)) {
                return advancedAny;
            }
        }


        AdvanceRetrace(ctx, target, serviceAurora);
        advancedAny = true;
        if (Netplay::Clock::Enabled()) break;
    }

    return advancedAny;
}

} // namespace

// Force one retrace boundary to pass, whether or not its wall-clock deadline
// has arrived, so the guest's retrace callbacks (AsyncDisplay's counters and
// friends) run. VI_HLE_PollRetrace below is the time-driven counterpart.
void VI_HLE_ForceRetrace(CpuContext* ctx) {
    Clock::time_point target;
    {
        std::lock_guard<std::mutex> lock(g_viMutex);
        EnsureInitializedLocked();
        target = g_vi.lastRetrace + g_vi.retraceInterval;
    }
    AdvanceRetrace(ctx, target, true);
}

bool VI_HLE_IsAdvancingRetrace() {
    return s_inAdvanceRetrace.load(std::memory_order_acquire);
}

// Advance every retrace whose interval has already elapsed. Safe to call from
// busy loops (GX drawing, the scheduler's idle spin) to keep VBlank ticking.
void VI_HLE_PollRetrace(CpuContext* ctx) {
    if (!OS_HLE_InterruptsEnabled()) return;
    if (VI_HLE_IsAdvancingRetrace()) {
        if (!s_pendingSwap || !ctx) return;
        // the outer callback owns presentation and the wakeup, even if a swap falls due inside it
        auto* pending = s_pendingSwap;
        s_pendingSwap = nullptr;
        {
            GuestInterruptScope scope;
            GxInterrupts::Process(ctx);
        }
        Clock::time_point due;
        bool ready;
        {
            std::lock_guard lock(g_viMutex);
            due = g_vi.lastRetrace + g_vi.retraceInterval;
            ready = g_vi.RetraceDue(Clock::now());
        }
        if (ready) LatchRetrace(ctx, due, *pending);
        s_pendingSwap = pending;
        return;
    }
    // Idle time: begin a deferred frame as soon as the worker has finished the last one, so the
    // worker's half of the begin overlaps the wait instead of the next draw.
    BeginDeferredAuroraFrameIfCaughtUp();
    AdvanceDueRetraces(ctx, 8, true);
}

void VI_HLE_ProcessRetracesDeferred(int maxToProcess) {
    if (maxToProcess <= 0 || !OS_HLE_InterruptsEnabled()) {
        return;
    }

    // This entry point runs from the middle of an arbitrary translated function
    // (GX__Begin's timing service, the host frame loop). Retrace callbacks are
    // an interrupt from that function's point of view, so they get a private
    // copy of its register file exactly as the hardware interrupt would.
    GuestInterruptCallbackContext interrupt;
    CpuContext* cpu = interrupt.get();

    // Host renderer ownership is not a guest critical section. Deliver due VI
    // callbacks at wall-clock cadence while suppressing thread switches and
    // all recursive Aurora/event work until the native GX call has unwound.
    OS_HLE_BeginDeferredGuestCallbacks();
    try {
        AdvanceDueRetraces(cpu, maxToProcess, false);
    } catch (...) {
        OS_HLE_EndDeferredGuestCallbacks();
        throw;
    }
    OS_HLE_EndDeferredGuestCallbacks();
}

void VI_HLE_WaitForNextRetracePoll() {
    if (OsHostCall::WaitForPendingCompletion()) {
        return;
    }
    Clock::time_point retraceDeadline;
    {
        std::lock_guard<std::mutex> lock(g_viMutex);
        EnsureInitializedLocked();
        if (Netplay::Clock::Enabled()) {
            // a callback waiting on a timer can outlive the next vi. the outer
            // retrace guard prevents delivering that vi until the callback exits.
            if (VI_HLE_IsAdvancingRetrace()) {
                Netplay::Clock::AdvanceTo(Netplay::Clock::Peek() + Netplay::Clock::kMillisecond);
            } else {
                Netplay::Clock::IdleUntilPoll(g_vi.GuestDeadline());
            }
            return;
        }
        retraceDeadline = g_vi.lastRetrace + g_vi.retraceInterval;
    }

    const auto now = Clock::now();
    if (now >= retraceDeadline) {
        return;
    }
    // Audio DMA and alarm queues still need regular service even when the VI
    // deadline is farther away. The high-resolution wait removes the 1 ms
    // scheduler overshoot when retrace is the next event.
    const bool retraceIsNext = retraceDeadline <= now + 1ms;
    SleepPreciselyUntil(retraceIsNext ? retraceDeadline : now + 1ms, retraceIsNext,
                        kFinalSpinWindow);
}

namespace {

// Last presentation anchor handed to Aurora, in nanoseconds on the VI retrace
// grid. Guarantees consecutive sealed frames never share an anchor (see the
// comment at the stamping site). Producer-thread only.
uint64_t s_lastPresentAnchorNanos = 0;

// Sleeps to the same VI retrace boundary VIWaitForRetrace targets, servicing alarms every 1 ms so audio
// DMA and timers keep running, then delivers that retrace so guest logic starts exactly on the grid.
// Holds the producer until `deadline` while keeping alarms and audio serviced.
void HoldUntil(Clock::time_point deadline) {
    constexpr auto kServiceSlice = 1ms;
    for (;;) {
        const auto now = Clock::now();
        if (now >= deadline) {
            break;
        }
        if (deadline - now > kServiceSlice + kFinalSpinWindow) {
            SleepPreciselyUntil(now + kServiceSlice);
            OS_HLE_ProcessAlarmsDeferred(8);
            // Audio DMA is a 3 ms cadence and this wait is up to a full display
            // period long. Without a pump here the blocks that came due during
            // the wait are all delivered at once when the guest next reaches
            // idle, which the guest observes as AI slack jitter.
            Audio_HLE_PollDeferred();
            // the frame is sealed. let the sound thread run before the next dma block.
            OS_HLE_RescheduleAfterWait();
            continue;
        }
        SleepPreciselyUntil(deadline, true, kFinalSpinWindow);
        break;
    }
}

void PaceToRetraceBoundary(Clock::time_point deadline, uint64_t guestDeadline) {
    if (Netplay::Clock::Enabled()) {
        // keep the same guest service points even if the host is already late.
        while (Netplay::Clock::Peek() < guestDeadline) {
            Netplay::Clock::IdleUntilPoll(guestDeadline);
            if (Netplay::Clock::Peek() >= guestDeadline) break;
            OS_HLE_ProcessAlarmsDeferred(8);
            Audio_HLE_PollDeferred();
            OS_HLE_RescheduleAfterWait();
        }
    } else {
        HoldUntil(deadline);
    }
    VI_HLE_ProcessRetracesDeferred(1);
}

std::atomic<bool> s_lateTickStart{false};
std::atomic<uint32_t> s_drawThread{0};
std::mutex s_lateTickMutex;
LateTickStart::WorkMeter s_lateTickWork;
double s_lateTickMissPenaltyMs = 0.0;

uint64_t SteadyNanos() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count());
}

uint32_t CurrentGuestThread() {
    return Fiber::GuestFiberManager::IsInitialized() ? Fiber::GuestFiberManager::GetCurrentGuestThread() : 0;
}

// Starts the next tick late enough that its controller read lands shortly before the retrace the
// game will wait for. `retracesElapsed` describes the frame just sealed.
void HoldForLateTickStart(bool missedRetrace) {
    double workP99Ms = 0.0;
    bool haveWork = false;
    {
        std::lock_guard<std::mutex> lock(s_lateTickMutex);
        s_lateTickMissPenaltyMs = LateTickStart::NextMissPenalty(s_lateTickMissPenaltyMs, missedRetrace);
        haveWork = s_lateTickWork.P99(workP99Ms);
    }
    if (!haveWork) {
        return;
    }
    // Read after pacing: it may just have committed a new interval (50/60 Hz switch).
    Clock::time_point nextRetrace;
    uint64_t intervalNanos = 0;
    {
        std::lock_guard<std::mutex> lock(g_viMutex);
        nextRetrace = g_vi.lastRetrace + g_vi.retraceInterval;
        intervalNanos = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(g_vi.retraceInterval).count());
    }
    const uint64_t lead = LateTickStart::LeadNanos(workP99Ms, s_lateTickMissPenaltyMs, intervalNanos);
    if (lead == 0) {
        return;
    }
    const auto holdUntil = nextRetrace - std::chrono::nanoseconds(lead);
    if (holdUntil > Clock::now()) {
        HoldUntil(holdUntil);
    }
}

} // namespace

// Single owner of the Aurora frame presentation sequence: seals the active frame, optionally paces the
// producer to the VI retrace boundary, and pre-warms the next frame.
void VI_HLE_SetLateTickStart(bool enabled) { s_lateTickStart.store(enabled, std::memory_order_relaxed); }

void VI_HLE_NoteDrawThread() { s_drawThread.store(CurrentGuestThread(), std::memory_order_relaxed); }

void VI_HLE_NoteGuestWait() {
    const uint32_t thread = CurrentGuestThread();
    if (thread == 0 || thread != s_drawThread.load(std::memory_order_relaxed)) {
        return;
    }
    std::lock_guard<std::mutex> lock(s_lateTickMutex);
    s_lateTickWork.OnWaitStart(SteadyNanos());
}

void VI_HLE_PresentFrame(bool presentedXfb, bool paceToRetrace) {
    if (s_presentSequenceActive.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    struct SequenceGuard {
        ~SequenceGuard() { s_presentSequenceActive.store(false, std::memory_order_release); }
    } sequenceGuard;
    OsHostCall::OnPresent();
    const auto sequenceStart = Clock::now();
    Clock::time_point paceDeadline{};
    uint64_t guestDeadline = 0;
    bool paceThisFrame = false;
    bool yieldThisFrame = false;
    PerfStats::FrameTiming timing;
    if (paceToRetrace) {
        uint64_t baseNanos = 0;
        uint64_t intervalNanos = 0;
        ViFrameCadence::Frame frame;
        {
            std::lock_guard<std::mutex> lock(g_viMutex);
            EnsureInitializedLocked();
            paceDeadline = g_vi.lastRetrace + g_vi.retraceInterval;
            guestDeadline = g_vi.GuestDeadline();
            frame = g_vi.cadence.Present(CurrentGuestThread(), g_vi.retraceCount);
            baseNanos = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    g_vi.lastRetrace.time_since_epoch())
                    .count());
            intervalNanos = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(g_vi.retraceInterval)
                    .count());
        }
        // pace only frames that outran vi. a game can deliberately wait for two
        // retraces per draw without missing its own deadline.
        paceThisFrame = frame.elapsed == 0;
        // holding this thread here would starve the ready ones. the game's own retrace wait lets them run.
        yieldThisFrame = paceThisFrame && !frame.ahead && OS_HLE_HasReadyThreads();
        paceThisFrame &= !yieldThisFrame;
        timing.missedRetrace = frame.Late();
        timing.retracesElapsed = frame.elapsed;
        timing.slackMs = std::chrono::duration<float, std::milli>(paceDeadline - sequenceStart).count();
        uint64_t anchorNanos = baseNanos + intervalNanos;
        if (s_lastPresentAnchorNanos != 0 && anchorNanos <= s_lastPresentAnchorNanos) {
            anchorNanos = s_lastPresentAnchorNanos + intervalNanos;
        }
        s_lastPresentAnchorNanos = anchorNanos;
        // keep the first deadline on the next vi tick. spread replays across
        // the whole guest frame without moving the guest clock.
        const auto periods = aurora_get_frame_interpolation_fps() ? frame.periods : 1u;
        aurora_set_present_schedule(anchorNanos, intervalNanos * periods);
        aurora_report_producer_paced(!timing.missedRetrace);
    } else {
        // a buffer latched by vi is already paced. give the renderer its interval
        // without waiting for another retrace or interpolating a black screen.
        s_lastPresentAnchorNanos = 0;
        uint64_t anchorNanos = 0;
        uint64_t intervalNanos = 0;
        {
            std::lock_guard lock(g_viMutex);
            g_vi.cadence = {};
            if (presentedXfb && aurora_get_frame_interpolation_fps()) {
                intervalNanos = std::chrono::duration_cast<std::chrono::nanoseconds>(g_vi.retraceInterval).count();
                anchorNanos = std::chrono::duration_cast<std::chrono::nanoseconds>(
                    (g_vi.lastRetrace + g_vi.retraceInterval).time_since_epoch()).count();
            }
        }
        aurora_set_present_schedule(anchorNanos, intervalNanos);
    }

    const auto endFrameStart = Clock::now();
    // A paced present is GXCopyDisp's: the guest's next GXDrawDone is where it waits for the GPU.
    uint32_t split = 0;
    uint32_t splitLines = 0;
    {
        std::lock_guard<std::mutex> lock(g_viMutex);
        split = g_vi.output.TakeSplit();
        splitLines = g_vi.output.pending.xfbHeight;
        // the waits below can run a guest thread that copies the next picture
        if (presentedXfb) {
            g_vi.output.display.Presented();
            g_vi.latchedUnshown = false;
        }
    }
    if (split && presentedXfb) {
        GxWorker::Run([split, splitLines] { AuroraShowDisplayCopies(split, splitLines); });
    }
    if (!presentedXfb) GxWorker::Run([] { AuroraShowBlack(); });
    const bool beginDeferred = EndAuroraFrame(/*deferSync=*/paceToRetrace);
    // Pacing can run guest callbacks that record the next frame.
    g_auroraFrameActive.store(false, std::memory_order_release);
    g_auroraFrameHadWork.store(false, std::memory_order_release);
    if (beginDeferred) {
        DeferAuroraFrameBegin();
    }
    timing.endFrameMs = std::chrono::duration<float, std::milli>(Clock::now() - endFrameStart).count();
    timing.paced = paceThisFrame;
    if (paceThisFrame) {
        PaceToRetraceBoundary(paceDeadline, guestDeadline);
        timing.paceLateMs = std::chrono::duration<float, std::milli>(Clock::now() - paceDeadline).count();
        std::lock_guard<std::mutex> lock(g_viMutex);
        g_vi.cadence.Begin(g_vi.retraceCount);
    } else if (yieldThisFrame) {
        std::lock_guard<std::mutex> lock(g_viMutex);
        g_vi.cadence.LeaveWait(g_vi.retraceCount);
    }
    if (paceToRetrace && !paceThisFrame) {
        // late frames skip the wait loop that normally services audio.
        Audio_HLE_PollDeferred();
        OS_HLE_RescheduleAfterWait();
    }
    if (paceToRetrace && !yieldThisFrame && s_lateTickStart.load(std::memory_order_relaxed) &&
        !Netplay::Clock::Enabled()) {
        HoldForLateTickStart(timing.missedRetrace);
    }
    {
        std::lock_guard<std::mutex> lock(s_lateTickMutex);
        if (paceToRetrace) {
            // The next tick starts here.
            s_lateTickWork.OnTickStart(SteadyNanos());
        } else {
            // A retrace-context present (VI black, boot) is not a tick boundary: drop the measurement
            // instead of re-anchoring it, so the sample can be neither cut short nor stretched.
            s_lateTickWork.Discard();
        }
    }
    settings_overlay::AdvancePresentedFrame();
    PerfStats::OnFramePresented(timing);
    // Pre-warm the next frame so subsequent GX work has a valid frame context. While the worker is
    // still finishing this one, the begin waits for the next GX work instead, but the surface policy
    // (guest writes and callbacks) still runs here, outside any GX call. Armed first, so GX work those
    // callbacks record still begins the frame ahead of it.
    UpdateAuroraAndProcessEvents();
    if (beginDeferred) {
        ApplyPendingMkwDynamicAspectSurface();
    } else if (!g_auroraFrameActive.load(std::memory_order_acquire)) {
        BeginAuroraFrame();
    }
}

// deferred retraces run guest callbacks but can't present. the frame they latched has to go out before
// the next copy replaces it.
static void PresentLatchedFrame() {
    // a retrace callback must leave submission to the retrace path.
    if (VI_HLE_IsAdvancingRetrace() || s_presentSequenceActive.load(std::memory_order_acquire) ||
        !g_auroraFrameActive.load(std::memory_order_acquire)) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(g_viMutex);
        if (!g_vi.latchedUnshown) return;
    }
    settings_overlay::Draw();
    VI_HLE_PresentFrame(/*presentedXfb=*/true, /*paceToRetrace=*/false);
}

// -----------------------------------------------------------------------------
// select the output before recording the next copy, but submit it only after gx has queued it
XfbPresent VI_HLE_SetXfbReady(const XfbCopy& copy, bool clear) {
    PresentLatchedFrame();
    std::lock_guard<std::mutex> lock(g_viMutex);
    const auto previous = g_vi.output.flushed.frameBuffer;
    const bool present = g_vi.output.Copy(copy);
    g_vi.latchedUnshown = false;
    if (previous != g_vi.output.flushed.frameBuffer) WriteGuestStateLocked();
    // interpolation may differ between peers. use the same copy and flip decisions on both.
    if (present || (!Netplay::Clock::Enabled() && !aurora_get_frame_interpolation_fps()) ||
        g_vi.output.pendingSelection ||
        g_vi.output.waitForFirstField || g_vi.output.current.black || VI_HLE_IsAdvancingRetrace()) {
        g_vi.copies = {};
        return present ? XfbPresent::Paced : XfbPresent::Wait;
    }
    return g_vi.copies.Copy(g_vi.output.display.ready, clear, g_vi.output.pieces) ? XfbPresent::OnCopy : XfbPresent::Wait;
}

extern "C" void VIInit_HLE(CpuContext* ctx)
{
    std::lock_guard<std::mutex> lock(g_viMutex);
    EnsureInitializedLocked();
    ViSetR3(ctx, 0);
}
PPC_NATIVE_OVERRIDE_VOID(VIInit, VIInit_HLE, (CpuContext* ctx), (ctx));

extern "C" void __VIInit_HLE(CpuContext* ctx)
{
    const uint32_t mode = ctx ? ctx->gpr[3] : VI_TVMODE_NTSC_INT;
    std::lock_guard<std::mutex> lock(g_viMutex);
    InitHardwareLocked(mode);
    ViSetR3(ctx, 0);
}
PPC_NATIVE_OVERRIDE_VOID(__VIInit, __VIInit_HLE, (CpuContext* ctx), (ctx));

// a retrace that is already due belongs to the callback before the new one. what a long stall leaves after that is
// dropped, as only one can be pending on the console.
static void DeliverDueRetraces() {
    if (!OS_HLE_InterruptsEnabled() || VI_HLE_IsAdvancingRetrace()) return;
    const auto cutoff = Clock::now();
    VI_HLE_ProcessRetracesDeferred(8);
    if (Netplay::Clock::Enabled()) return;
    std::lock_guard<std::mutex> lock(g_viMutex);
    if (!g_vi.initialized) return;
    const auto late = cutoff - g_vi.lastRetrace;
    if (late >= g_vi.retraceInterval) g_vi.lastRetrace += late / g_vi.retraceInterval * g_vi.retraceInterval;
}

// -----------------------------------------------------------------------------
// VISetPreRetraceCallback
// -----------------------------------------------------------------------------
extern "C" void VISetPreRetraceCallback_HLE(CpuContext* ctx)
{
    DeliverDueRetraces();
    const uint32_t newCb = ctx ? ctx->gpr[3] : 0;
    uint32_t prev = 0;
    {
        std::lock_guard<std::mutex> lock(g_viMutex);
        EnsureInitializedLocked();
        prev = g_vi.preRetraceCallback;
        g_vi.preRetraceCallback = newCb;
        WriteGuestStateLocked();
    }
    ViSetR3(ctx, prev);
}
PPC_NATIVE_OVERRIDE_VOID(VISetPreRetraceCallback, VISetPreRetraceCallback_HLE, (CpuContext* ctx), (ctx));

// -----------------------------------------------------------------------------
// VISetPostRetraceCallback
// -----------------------------------------------------------------------------
extern "C" void VISetPostRetraceCallback_HLE(CpuContext* ctx)
{
    DeliverDueRetraces();
    const uint32_t newCb = ctx ? ctx->gpr[3] : 0;
    uint32_t prev = 0;
    {
        std::lock_guard<std::mutex> lock(g_viMutex);
        EnsureInitializedLocked();
        prev = g_vi.postRetraceCallback;
        g_vi.postRetraceCallback = newCb;
        WriteGuestStateLocked();
    }
    ViSetR3(ctx, prev);
}
PPC_NATIVE_OVERRIDE_VOID(VISetPostRetraceCallback, VISetPostRetraceCallback_HLE, (CpuContext* ctx), (ctx));

// -----------------------------------------------------------------------------
// VIGetDTVStatus
// -----------------------------------------------------------------------------
// bit 0 is a component cable and bit 1 a japanese console, which selects the system font.
extern "C" uint16_t VI_HLE_ReadCableStatus()
{
    return kGame.RegionLetter() == 'J' ? 2u : 0u;
}

extern "C" void VIGetDTVStatus_HLE(CpuContext* ctx)
{
    ViSetR3(ctx, VI_HLE_ReadCableStatus() & 1u);
}
PPC_NATIVE_OVERRIDE_VOID(VIGetDTVStatus, VIGetDTVStatus_HLE, (CpuContext* ctx), (ctx));

// settings for the chip that makes the analog video signal. it always answers.
extern "C" uint32_t VISendI2CData_HLE(uint32_t, uint32_t, uint32_t) { return 1; }
PPC_NATIVE_OVERRIDE(__VISendI2CData, VISendI2CData_HLE, uint32_t, (uint32_t device, uint32_t data, uint32_t length), (device, data, length));

// -----------------------------------------------------------------------------
// VIConfigure & related helpers: translate GXRenderModeObj into guest globals.
// -----------------------------------------------------------------------------
extern "C" void VIConfigure_HLE(CpuContext* ctx)
{
    // One read of the guest GXRenderModeObj serves both the VI pending state and
    // aurora, rather than unpacking the same 0x39 bytes twice.
    const uint32_t renderModePtr = ctx ? ctx->gpr[3] : 0;
    GXRenderModeObj renderMode{};
    if (!ReadGuestRenderModeObj(renderModePtr, renderMode)) {
        RT_LOG(RT_TAG_VI) << "VIConfigure: invalid GXRenderModeObj pointer 0x"
                  << std::hex << renderModePtr << std::dec << std::endl;
        ViSetR3(ctx, 0);
        return;
    }

    {
        std::lock_guard<std::mutex> lock(g_viMutex);
        EnsureInitializedLocked();

        // Write to PENDING state - will be committed on next retrace after VIFlush
        g_vi.output.ConfigureMode(renderMode.viTVmode, Memory::Read32(kBootTvFormatAddr));
        g_vi.output.pending.renderWidth =
            renderMode.viWidth != 0 ? renderMode.viWidth : renderMode.fbWidth;
        g_vi.output.pending.renderHeight =
            renderMode.viHeight != 0 ? renderMode.viHeight : renderMode.xfbHeight;
        g_vi.output.pending.viXOrigin = renderMode.viXOrigin;
        g_vi.output.pending.viYOrigin = renderMode.viYOrigin;
        g_vi.output.pending.xfbWidth = renderMode.fbWidth;
        g_vi.output.pending.xfbHeight =
            renderMode.xfbHeight != 0 ? renderMode.xfbHeight : renderMode.efbHeight;
    }

    {
        GX_SYNC_INLINE();
        ::VIConfigure(&renderMode);
    }

    ViSetR3(ctx, 0);
}
PPC_NATIVE_OVERRIDE_VOID(VIConfigure, VIConfigure_HLE, (CpuContext* ctx), (ctx));

extern "C" void VIFlush_HLE(CpuContext* ctx)
{
    bool present = false;
    {
        std::lock_guard<std::mutex> lock(g_viMutex);
        EnsureInitializedLocked();

        if (!g_vi.output.pendingSelection && g_vi.output.pending.frameBuffer == 0) {
            for (const auto addr : {kViNextFrameBufferHwAddr, kViNextFrameBufferAddr}) {
                if (!IsGuestSymbolKnown(addr) || !Memory::Contains(addr, sizeof(uint32_t))) continue;
                const auto buffer = Memory::Read32(addr);
                if (!buffer || (addr == kViNextFrameBufferAddr && buffer == g_vi.output.current.frameBuffer)) continue;
                g_vi.output.pending.frameBuffer = buffer;
                break;
            }
        }

        const auto previous = g_vi.output.flushed.frameBuffer;
        g_vi.copies.Flush(VI_HLE_IsAdvancingRetrace());
        present = g_vi.output.Flush();
        if (previous != g_vi.output.flushed.frameBuffer) WriteGuestStateLocked();
    }

    // a retrace callback must leave submission to the retrace path.
    if (present && !VI_HLE_IsAdvancingRetrace()) {
        GX_HLE_PresentDisplayCopy();
    }

    ViSetR3(ctx, 0);
}
PPC_NATIVE_OVERRIDE_VOID(VIFlush, VIFlush_HLE, (CpuContext* ctx), (ctx));

extern "C" void VISetNextFrameBuffer_HLE(CpuContext* ctx)
{
    const uint32_t fbPtr = ctx ? ctx->gpr[3] : 0;
    {
        std::lock_guard<std::mutex> lock(g_viMutex);
        EnsureInitializedLocked();
        // Write to PENDING state - will be committed on next retrace after VIFlush
        g_vi.copies.Select(CanonicalizeGxMainRamAddress(fbPtr), VI_HLE_IsAdvancingRetrace());
        g_vi.output.Select(fbPtr);
        // Also update guest memory for SDK code that reads this directly
        WriteGuestStateLocked();
    }
    ViSetR3(ctx, 0);
}
PPC_NATIVE_OVERRIDE_VOID(VISetNextFrameBuffer, VISetNextFrameBuffer_HLE, (CpuContext* ctx), (ctx));

static GxDisplayCopy::Output CurrentViOutput(CpuContext* ctx) {
    Netplay::Clock::Poll();
    VI_HLE_PollRetrace(ctx);
    std::lock_guard<std::mutex> lock(g_viMutex);
    EnsureInitializedLocked();
    return g_vi.output.current;
}

extern "C" void VIGetCurrentFrameBuffer_HLE(CpuContext* ctx) {
    ViSetR3(ctx, CurrentViOutput(ctx).frameBuffer);
}
PPC_NATIVE_OVERRIDE_VOID(VIGetCurrentFrameBuffer, VIGetCurrentFrameBuffer_HLE, (CpuContext* ctx), (ctx));

// the buffer the last flush handed over
extern "C" void VIGetNextFrameBuffer_HLE(CpuContext* ctx) {
    std::lock_guard<std::mutex> lock(g_viMutex);
    EnsureInitializedLocked();
    ViSetR3(ctx, g_vi.output.flushed.frameBuffer);
}
PPC_NATIVE_OVERRIDE_VOID(VIGetNextFrameBuffer, VIGetNextFrameBuffer_HLE, (CpuContext* ctx), (ctx));

uint32_t VI_HLE_TvFormat() {
    std::lock_guard<std::mutex> lock(g_viMutex);
    EnsureInitializedLocked();
    return g_vi.output.current.TvFormat();
}

extern "C" void VIGetTvFormat_HLE(CpuContext* ctx) {
    ViSetR3(ctx, CurrentViOutput(ctx).TvFormat());
}
PPC_NATIVE_OVERRIDE_VOID(VIGetTvFormat, VIGetTvFormat_HLE, (CpuContext* ctx), (ctx));

extern "C" void VIGetScanMode_HLE(CpuContext* ctx) {
    ViSetR3(ctx, CurrentViOutput(ctx).ScanMode());
}
PPC_NATIVE_OVERRIDE_VOID(VIGetScanMode, VIGetScanMode_HLE, (CpuContext* ctx), (ctx));

extern "C" void VISetBlack_HLE(CpuContext* ctx)
{
    const bool makeBlack = ctx ? (ctx->gpr[3] != 0) : false;
    {
        std::lock_guard<std::mutex> lock(g_viMutex);
        EnsureInitializedLocked();
        // Write to PENDING state - will be committed on next retrace after VIFlush
        g_vi.output.pending.black = makeBlack;
    }
    ViSetR3(ctx, 0);
}
PPC_NATIVE_OVERRIDE_VOID(VISetBlack, VISetBlack_HLE, (CpuContext* ctx), (ctx));

extern "C" void VIGetRetraceCount_HLE(CpuContext* ctx)
{
    Netplay::Clock::Poll();
    VI_HLE_PollRetrace(ctx);
    uint32_t count = 0;
    {
        std::lock_guard<std::mutex> lock(g_viMutex);
        EnsureInitializedLocked();
        count = g_vi.retraceCount;
        if (!VI_HLE_IsAdvancingRetrace()) g_vi.cadence.Observe(CurrentGuestThread(), count);
    }
    ViSetR3(ctx, count);
}
PPC_NATIVE_OVERRIDE_VOID(VIGetRetraceCount, VIGetRetraceCount_HLE, (CpuContext* ctx), (ctx));

extern "C" void VIGetNextField_HLE(CpuContext* ctx)
{
    Netplay::Clock::Poll();
    VI_HLE_PollRetrace(ctx);
    bool fieldOdd = false;
    {
        std::lock_guard<std::mutex> lock(g_viMutex);
        EnsureInitializedLocked();
        fieldOdd = g_vi.output.pending.NextField(g_vi.secondField);
    }
    ViSetR3(ctx, fieldOdd ? 1 : 0);
}
PPC_NATIVE_OVERRIDE_VOID(VIGetNextField, VIGetNextField_HLE, (CpuContext* ctx), (ctx));

extern "C" void VIGetCurrentLine_HLE(CpuContext* ctx)
{
    std::lock_guard<std::mutex> lock(g_viMutex);
    EnsureInitializedLocked();
    const auto elapsed = Netplay::Clock::Enabled()
        ? std::chrono::duration_cast<std::chrono::microseconds>(
            TimeBaseContract::TicksToDuration(Netplay::Clock::Read() - g_vi.guestRetrace.last))
        : std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - g_vi.lastRetrace);
    ViSetR3(ctx, g_vi.output.current.CurrentLine(elapsed));
}
PPC_NATIVE_OVERRIDE_VOID(VIGetCurrentLine, VIGetCurrentLine_HLE, (CpuContext* ctx), (ctx));

extern "C" void VIWaitForRetrace_HLE(CpuContext* ctx)
{
    CpuContext* cpu = ctx ? ctx : &GetPersistentCpuContext();
    
    if (Fiber::GuestFiberManager::IsInitialized()) {
        const int32_t irqState = OS__DisableInterrupts();
        uint32_t retraceCount = 0;
        {
            std::lock_guard<std::mutex> lock(g_viMutex);
            EnsureInitializedLocked();
            retraceCount = g_vi.retraceCount;
            g_vi.cadence.Observe(CurrentGuestThread(), retraceCount, true);
        }

        do {
            cpu->gpr[3] = kViRetraceQueueAddr;
            OSSleepThread_HLE(cpu);

            {
                std::lock_guard<std::mutex> lock(g_viMutex);
                EnsureInitializedLocked();
                if (g_vi.retraceCount != retraceCount) {
                    break;
                }
            }
        } while (true);

        OS__RestoreInterrupts(irqState);
    } else {
        std::chrono::microseconds interval{16666us};
        Clock::time_point target;
        {
            std::lock_guard<std::mutex> lock(g_viMutex);
            EnsureInitializedLocked();
            interval = g_vi.retraceInterval;
            target = g_vi.lastRetrace + interval;
            g_vi.cadence.Observe(CurrentGuestThread(), g_vi.retraceCount, true);
        }

        const auto now = Clock::now();
        if (!Netplay::Clock::Enabled() && now < target) {
            SleepPreciselyUntil(target, true);
        }
        AdvanceRetrace(cpu, target, true);
    }
    ViSetR3(cpu, 0);
}
PPC_NATIVE_OVERRIDE_VOID(VIWaitForRetrace, VIWaitForRetrace_HLE, (CpuContext* ctx), (ctx));
