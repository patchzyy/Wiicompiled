// OSAlarm queue HLE.

#include <cstdint>
#include <iostream>
#include <mutex>

#include "abi_bridge.h"
#include "memory.h"
#include "netplay_clock.h"
#include "guest_callback_state.h"
#include "guest_interrupt_context.h"
#include "hle_stubs.h"
#include "ppc_runtime.h"
#include "runtime_log.h"
#include "hle/bluetooth_hle.h"
#include "hle/gx/gx_interrupts.h"
#include "hle/net/network.h"
#include "game_info.h"
#include "game_hooks.h"
#include "os_internal.h"
#include "guest_interrupt_scope.h"
#include "fiber_manager.h"
#include "guest_function_imports.h"

// ============================================================================
// Alarm queue helpers
// ============================================================================
extern bool NandProcessPendingCallbacks(CpuContext* cpu, int maxToProcess);

namespace {
// OSAlarm link layout matches InsertAlarm in the original RVL OS:
//   0x10 = prev
//   0x14 = next
constexpr uint32_t kAlarmPrevOffset = 0x10u;
constexpr uint32_t kAlarmNextOffset = 0x14u;
thread_local int g_alarmProcessDepth = 0;

struct AlarmProcessScope {
    AlarmProcessScope() { ++g_alarmProcessDepth; }
    ~AlarmProcessScope() { --g_alarmProcessDepth; }
};

struct AlarmInterruptScope {
    const int32_t level = OS__DisableInterrupts();
    ~AlarmInterruptScope() { OS__RestoreInterrupts(level); }
};

// Translated code can leave r13 pointing somewhere else, and the alarm queue is
// addressed relative to the SDA1 base, so restore it before touching the queue.
// `logOnce` fires the one-shot notice OS_HLE_ProcessAlarms has always emitted;
// the other call sites have never logged.
void EnsureSda1Base(CpuContext* cpu, bool logOnce = false)
{
    if (cpu->gpr[13] == kGame.sdaBase) {
        return;
    }

    if (logOnce) {
        static std::once_flag r13_fix_once;
        std::call_once(r13_fix_once, []() {
            RT_LOG(RT_TAG_OS) << "OS_HLE_ProcessAlarms: fixing r13 to SDA1 base" << std::endl;
        });
    }
    cpu->gpr[13] = kGame.sdaBase;
}

void IncrementSchedulerDisableCount()
{
    if (!IsGuestSymbolKnown(kSchedulerIdleFlagAddr)) {
        return;
    }
    const uint32_t count = ::Memory::Read32(kSchedulerIdleFlagAddr);
    ::Memory::Write32(kSchedulerIdleFlagAddr, count + 1u);
}

void DecrementSchedulerDisableCount()
{
    if (!IsGuestSymbolKnown(kSchedulerIdleFlagAddr)) {
        return;
    }
    const uint32_t count = ::Memory::Read32(kSchedulerIdleFlagAddr);
    ::Memory::Write32(kSchedulerIdleFlagAddr, count - 1u);
}

struct SchedulerDisableScope {
    SchedulerDisableScope() { IncrementSchedulerDisableCount(); }
    ~SchedulerDisableScope() { DecrementSchedulerDisableCount(); }
};

void RunDeferredReschedule(CpuContext* cpu)
{
    if (!cpu || !HasSchedulerGlobals()) {
        return;
    }

    // AdvanceRetrace owns renderer/VI host state across guest callbacks. A
    // completion may make a thread READY here, but switching fibers before the
    // retrace frame unwinds would let unrelated guest work run under the live
    // retrace guard. Leave the pending bit for the next safe scheduler point,
    // matching OSWakeupThread's established behavior below.
    if (VI_HLE_IsAdvancingRetrace()) {
        return;
    }

    if (::Memory::Read32(kSchedulerReschedCounterAddr) == 0) {
        return;
    }

    cpu->gpr[3] = 0;
    SelectThread_HLE(cpu);
}

void SanitizeAlarmQueue(CpuContext* cpu)
{
    if (!cpu || !IsGuestSymbolKnown(kAlarmQueueAddr)) {
        return;
    }

    const uint32_t queueBase = kAlarmQueueAddr;
    try {
        const uint32_t head = ::Memory::Read32(queueBase);
        const uint32_t tail = ::Memory::Read32(queueBase + 4u);
        if (head == 0) {
            return;
        }

        const uint32_t prev = ::Memory::Read32(head + kAlarmPrevOffset);
        const uint32_t next = ::Memory::Read32(head + kAlarmNextOffset);

        // Some builds initialize the alarm list as a self-referential node.
        // Treat that as an empty list so InsertAlarm doesn't spin forever.
        if (next == head && prev == head && head == tail) {
            RT_LOG(RT_TAG_OS) << "Alarm queue sentinel detected; resetting to empty before InsertAlarm" << std::endl;
            ::Memory::Write32(queueBase, 0);
            ::Memory::Write32(queueBase + 4u, 0);
            ::Memory::Write32(head + kAlarmPrevOffset, 0);
            ::Memory::Write32(head + kAlarmNextOffset, 0);
        }
    } catch (const ::Memory::AccessViolation& e) {
        LogMemoryError(RT_TAG_OS, "SanitizeAlarmQueue", e);
    }
}

constexpr uint32_t kAlarmHandlerOffset = 0x00u;
constexpr uint32_t kAlarmFireTimeOffset = 0x08u;
constexpr uint32_t kAlarmPeriodOffset = 0x18u;
constexpr uint32_t kAlarmStartOffset = 0x20u;

int64_t AlarmFireTime(uint32_t alarm)
{
    return static_cast<int64_t>(::Memory::Read64(alarm + kAlarmFireTimeOffset));
}

void LinkAlarm(uint32_t alarm, uint64_t fireTime, uint32_t handler)
{
    uint32_t prev = 0;
    uint32_t next = Memory::Read32(kAlarmQueueAddr);
    while (next && AlarmFireTime(next) <= static_cast<int64_t>(fireTime)) {
        prev = next;
        next = Memory::Read32(next + kAlarmNextOffset);
    }

    Memory::Write32(alarm + kAlarmHandlerOffset, handler);
    Memory::Write64(alarm + kAlarmFireTimeOffset, fireTime);
    Memory::Write32(alarm + kAlarmPrevOffset, prev);
    Memory::Write32(alarm + kAlarmNextOffset, next);
    Memory::Write32(prev ? prev + kAlarmNextOffset : kAlarmQueueAddr, alarm);
    Memory::Write32(next ? next + kAlarmPrevOffset : kAlarmQueueAddr + 4u, alarm);
}

void InsertPeriodicAlarm(CpuContext* cpu, uint32_t alarm, uint32_t handler)
{
    if (IsGuestSymbolKnown(GUEST_ADDRESS(InsertAlarm))) {
        cpu->gpr[3] = alarm;
        cpu->gpr[5] = 0;
        cpu->gpr[6] = 0;
        cpu->gpr[7] = handler;
        GUEST_FUNC(InsertAlarm)(cpu);
        return;
    }

    // the private helper can be unnamed even when the sdk queue is mapped
    const uint64_t period = Memory::Read64(alarm + kAlarmPeriodOffset);
    const uint64_t now = ReadSystemTime();
    uint64_t fire = 0;
    if (static_cast<int64_t>(period) > 0) {
        fire = Memory::Read64(alarm + kAlarmStartOffset);
        if (static_cast<int64_t>(fire) < static_cast<int64_t>(now)) {
            // the sdk subtracts in 64 bits before dividing the wrapped difference as signed
            const auto elapsed = static_cast<int64_t>(now - fire);
            const auto intervals = elapsed / static_cast<int64_t>(period);
            fire += (static_cast<uint64_t>(intervals) + 1u) * period;
        }
    }
    LinkAlarm(alarm, fire, handler);
    if (Memory::Read32(kAlarmQueueAddr) == alarm) PPCMtdec_HLE();
}

bool PumpAlarmCallbacks(CpuContext* cpu, int maxToProcess)
{
    if (!cpu || maxToProcess <= 0 || !OS_HLE_InterruptsEnabled()) {
        return false;
    }

    if (g_alarmProcessDepth != 0) {
        return false;
    }

    EnsureSda1Base(cpu);

    if (cpu->gpr[13] == 0) {
        return false;
    }

    bool handledAny = false;

    // Keep the alarm recursion guard scoped to alarm dispatch itself. IOS
    // completion may wake and immediately switch into a guest fiber; carrying
    // g_alarmProcessDepth across that switch would make the resumed fiber skip
    // all alarm/network/callback pumping until this host frame ran again.
    if (IsGuestSymbolKnown(kAlarmQueueAddr)) {
        AlarmProcessScope alarmProcessScope;
        SanitizeAlarmQueue(cpu);
        const uint32_t queueBase = kAlarmQueueAddr;

        try {
            for (int i = 0; i < maxToProcess; ++i) {
                const uint32_t alarm = ::Memory::Read32(queueBase);
                if (alarm == 0) {
                    break;
                }

                if (static_cast<int64_t>(ReadSystemTime()) < AlarmFireTime(alarm)) {
                    break;
                }

                handledAny = true;

                AlarmInterruptScope interrupt;
                const uint32_t handler = ::Memory::Read32(alarm + kAlarmHandlerOffset);
                const uint32_t next = ::Memory::Read32(alarm + kAlarmNextOffset);

                ::Memory::Write32(queueBase, next);
                if (next == 0) {
                    ::Memory::Write32(queueBase + 4u, 0);
                } else {
                    ::Memory::Write32(next + kAlarmPrevOffset, 0);
                }

                ::Memory::Write32(alarm + kAlarmHandlerOffset, 0);

                if (static_cast<int64_t>(::Memory::Read64(alarm + kAlarmPeriodOffset)) > 0) {
                    InsertPeriodicAlarm(cpu, alarm, handler);
                }

                if (handler != 0) {
                    SchedulerDisableScope scheduler;
                    GuestOSInterruptContext context(cpu);
                    cpu->gpr[3] = alarm;
                    cpu->gpr[4] = context.interrupted();
                    InvokeIndirectCpu(handler, cpu);
                }
            }
        } catch (const ::Memory::AccessViolation& e) {
            LogMemoryError(RT_TAG_OS, "ProcessAlarmQueue", e);
        }
    }

    {
        GuestInterruptScope interrupt;
        handledAny |= GxInterrupts::Process(cpu);
    }

    // commit worker output before draining queued ios callbacks on the scheduler thread
    handledAny |= Network_HLE_ProcessCompletions(cpu);
    handledAny |= Bluetooth_HLE_ProcessCompletions(cpu);
    handledAny |= NandProcessPendingCallbacks(cpu, maxToProcess);
    if (GuestCallbacks::completionPump) handledAny |= GuestCallbacks::completionPump();
    return handledAny;
}
} // namespace

namespace OsHleInternal {
bool ProcessAlarmQueue(CpuContext* cpu, int maxToProcess)
{
    if (!PumpAlarmCallbacks(cpu, maxToProcess)) return false;
    RunDeferredReschedule(cpu);
    return true;
}
} // namespace OsHleInternal

extern "C" void OSSetAlarm_HLE(CpuContext* ctx)
{
    CpuContext* cpu = ctx ? ctx : &GetPersistentCpuContext();
    if (!cpu) {
        return;
    }

    const uint32_t alarm = cpu->gpr[3];
    uint64_t offset = (static_cast<uint64_t>(cpu->gpr[5]) << 32) | cpu->gpr[6];
    const uint32_t handler = cpu->gpr[7];

    if (alarm == 0) {
        return;
    }

    const int32_t level = OS__DisableInterrupts();
    SanitizeAlarmQueue(cpu);

    uint64_t now = 0;
    try {
        now = ReadSystemTime();
    } catch (const ::Memory::AccessViolation&) {
        now = PPC_ReadTimeBase();
    }

    // RFL splits its in-memory RFL_DB.dat CRC16 check into 5 KB chunks separated by 19 ms alarms.
    if (handler == GUEST_ADDRESS(alarmCheckCb_)) {
        offset = 0;
    }

    const uint64_t fireTime = now + offset;

    try {
        ::Memory::Write64(alarm + kAlarmPeriodOffset, 0);
        LinkAlarm(alarm, fireTime, handler);
    } catch (const ::Memory::AccessViolation&) {
    }

    OS__RestoreInterrupts(level);
}
PPC_NATIVE_OVERRIDE_VOID(OSSetAlarm, OSSetAlarm_HLE, (CpuContext* ctx), (ctx));

extern "C" void OS_HLE_ProcessAlarms(int maxToProcess)
{
    CpuContext* cpu = TryGetCpuContext();
    if (!cpu) {
        cpu = &GetPersistentCpuContext();
    }
    // R13 should always point at the SDA base; force it if translated code clobbered it.
    EnsureSda1Base(cpu, true);
    ProcessAlarmQueue(cpu, maxToProcess);
}

extern "C" void OS_HLE_ProcessAlarmsDeferred(int maxToProcess)
{
    if (maxToProcess <= 0 || !OS_HLE_InterruptsEnabled()) {
        return;
    }

    // Alarm handlers reached from here interrupt an arbitrary translated
    // function (GX__Begin's timing service, the host frame loop), so they run
    // on a private copy of that function's register file the way a decrementer
    // interrupt would. Guest memory and the alarm queue stay shared.
    GuestInterruptCallbackContext interrupt;
    CpuContext* cpu = interrupt.get();
    EnsureSda1Base(cpu);

    // Host renderer waits are not guest critical sections: on hardware, alarm
    // interrupts continue to run while the GPU is slow. Dispatch callbacks at
    // the timed wait boundary, but keep any resulting guest thread switch
    // deferred until the native GX call has unwound and renderer ownership is
    // safe again.
    SchedulerDisableScope scheduler;
    PumpAlarmCallbacks(cpu, maxToProcess);
}

bool OS_HLE_HasReadyThreads()
{
    return Fiber::GuestFiberManager::IsInitialized() && HasSchedulerGlobals() &&
           ::Memory::Read32(kSchedulerPendingFlagAddr) != 0;
}

void OS_HLE_RescheduleAfterWait()
{
    if (!OS_HLE_InterruptsEnabled() || !Fiber::GuestFiberManager::IsInitialized() || !HasSchedulerGlobals() ||
        VI_HLE_IsAdvancingRetrace()) {
        return;
    }

    const auto thread = Fiber::GuestFiberManager::GetCurrentGuestThread();
    if (!thread || thread != ::Memory::Read32(kOSRunningContextAddr) ||
        ::Memory::Read16(thread + kThreadStateOffset) != kThreadStateRunning) {
        return;
    }

    // also without a pending reschedule: a sleeping thread can be due by now
    GuestInterruptCallbackContext interrupt;
    interrupt.get()->gpr[3] = 0;
    SelectThread_HLE(interrupt.get());
}

// deliver interrupts on guest loop back edges. workers and clock readers must not sleep.
extern "C" void OS_HLE_ServicePollLoop(uint32_t mayIdle)
{
    if (!OS_HLE_InterruptsEnabled()) {
        return;
    }
    Netplay::Clock::Poll();
    if (VI_HLE_IsAdvancingRetrace()) {
        if (!mayIdle || !g_gameHooks.pollSwapDuringPostRetrace) return;
        GuestInterruptCallbackContext interrupt;
        VI_HLE_PollRetrace(interrupt.get());
        return;
    }

    // some loops only look like polling and leave on their next iteration
    constexpr int kSpinsBeforeService = 8;
    static int spins = 0;
    static auto lastSpin = std::chrono::steady_clock::time_point{};
    const auto now = Netplay::Clock::Now();
    static auto lastService = now;
    constexpr auto interval = std::chrono::microseconds(100);
    if (now - lastSpin >= interval) spins = 0;
    else if (spins < kSpinsBeforeService) ++spins;
    lastSpin = now;
    // throttle busy workers without starving loops slower than the spin threshold
    const bool idle = mayIdle && spins >= kSpinsBeforeService;
    if (!idle && now - lastService < interval) return;
    if (idle) {
        VI_HLE_WaitForNextRetracePoll();
    }

    GuestInterruptCallbackContext interrupt;
    CpuContext* cpu = interrupt.get();
    VI_HLE_PollRetrace(cpu);
    OS_HLE_ProcessAlarmsDeferred(8);
    Audio_HLE_PollDeferred();

    // like the end of an interrupt handler: only a higher priority thread takes over. a game whose
    // map does not name the scheduler's globals switches threads in its own code.
    if (HasSchedulerGlobals()) {
        cpu->gpr[3] = 0;
        SelectThread_HLE(cpu);
    }
    lastService = lastSpin = Netplay::Clock::Now();
}

extern "C" void OS_HLE_BeginDeferredGuestCallbacks()
{
    IncrementSchedulerDisableCount();
}

extern "C" void OS_HLE_EndDeferredGuestCallbacks()
{
    DecrementSchedulerDisableCount();
}

extern "C" void OS__SetPeriodicAlarm(CpuContext* ctx)
{
    CpuContext* cpu = ctx ? ctx : &GetPersistentCpuContext();
    if (!cpu) {
        return;
    }

    const uint32_t alarm = cpu->gpr[3];
    const uint64_t start = (static_cast<uint64_t>(cpu->gpr[5]) << 32) | cpu->gpr[6];
    const uint64_t period = (static_cast<uint64_t>(cpu->gpr[7]) << 32) | cpu->gpr[8];
    const uint32_t handler = cpu->gpr[9];

    const int32_t level = OS__DisableInterrupts();

    try {
        SanitizeAlarmQueue(cpu);
        Memory::Write64(alarm + kAlarmPeriodOffset, period);
        Memory::Write64(alarm + kAlarmStartOffset, TimeToSystemTime(start));
        InsertPeriodicAlarm(cpu, alarm, handler);
    } catch (...) {
        OS__RestoreInterrupts(level);
        throw;
    }

    cpu->gpr[3] = static_cast<uint32_t>(OS__RestoreInterrupts(level));
}

// Register the function
PPC_NATIVE_OVERRIDE_VOID(OSSetPeriodicAlarm, OS__SetPeriodicAlarm, (CpuContext* ctx), (ctx));
