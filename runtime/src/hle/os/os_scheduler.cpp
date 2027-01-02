// SelectThread scheduler, OSWakeupThread and the OSMutex primitives.

#include <chrono>
#include <cstdint>
#include <iostream>
#include <utility>

#include "abi_bridge.h"
#include "memory.h"
#include "netplay_clock.h"
#include "netplay_probe.h"
#include "replay.h"
#include "hle_stubs.h"
#include "ppc_runtime.h"
#include "fiber_manager.h"
#include "runtime_log.h"
#include "os_internal.h"
#include "guest_function_imports.h"
#include "os_interrupt.h"

namespace {
// a thread polling shared state under a mutex may never yield to the idle loop.
void ServiceMutexPoll()
{
    using Clock = std::chrono::steady_clock;
    static thread_local Clock::time_point nextPoll{};
    Netplay::Clock::Poll();
    const auto now = Netplay::Clock::Now();
    if (now < nextPoll || VI_HLE_IsAdvancingRetrace() || !HasSchedulerGlobals() ||
        !Fiber::GuestFiberManager::IsInitialized() ||
        static_cast<int32_t>(Memory::Read32(kSchedulerIdleFlagAddr)) > 0 ||
        Memory::Read32(kOSCurrentContextAddr) != Memory::Read32(kOSRunningContextAddr)) {
        return;
    }
    nextPoll = now + std::chrono::milliseconds(1);
    VI_HLE_ProcessRetracesDeferred(8);
    OS_HLE_ProcessAlarmsDeferred(8);
    Audio_HLE_PollDeferred();
    OS_HLE_RescheduleAfterWait();
}

void LinkMutexToThread(uint32_t threadPtr, uint32_t mutexPtr)
{
    const uint32_t tail = ::Memory::Read32(threadPtr + kThreadMutexTailOffset);
    if (tail == 0) {
        ::Memory::Write32(threadPtr + kThreadMutexQueueOffset, mutexPtr);
    } else {
        ::Memory::Write32(tail + kMutexThreadNextOffset, mutexPtr);
    }

    ::Memory::Write32(mutexPtr + kMutexThreadPrevOffset, tail);
    ::Memory::Write32(mutexPtr + kMutexThreadNextOffset, 0);
    ::Memory::Write32(threadPtr + kThreadMutexTailOffset, mutexPtr);
}

void UnlinkMutexFromThread(uint32_t threadPtr, uint32_t mutexPtr)
{
    UnlinkGuestListNode(mutexPtr, kMutexThreadNextOffset, kMutexThreadPrevOffset,
                        threadPtr + kThreadMutexQueueOffset, threadPtr + kThreadMutexTailOffset);
}

// Tail-enqueue `thread` on the run queue for `priority` and record which queue
// it is linked into. Marking the priority pending is a separate step because
// OSWakeupThread runs its fiber bookkeeping between the two.
void LinkThreadOnRunQueue(uint32_t thread, int32_t priority)
{
    const uint32_t queueEntry = kThreadQueueArrayAddr + static_cast<uint32_t>(priority) * 8u;
    const uint32_t tail = ::Memory::Read32(queueEntry + 4u);
    if (tail == 0) {
        ::Memory::Write32(queueEntry, thread);
    } else {
        ::Memory::Write32(tail + kThreadNextOffset, thread);
    }
    ::Memory::Write32(thread + kThreadPrevOffset, tail);
    ::Memory::Write32(thread + kThreadNextOffset, 0);
    ::Memory::Write32(queueEntry + 4u, thread);
    ::Memory::Write32(thread + kThreadQueueOffset, queueEntry);
}

// Publish `priority` in the scheduler pending mask and request a reschedule.
void MarkRunQueuePending(int32_t priority)
{
    const uint32_t pending = ::Memory::Read32(kSchedulerPendingFlagAddr);
    ::Memory::Write32(kSchedulerPendingFlagAddr, pending | (1u << (31 - priority)));
    ::Memory::Write32(kSchedulerReschedCounterAddr, 1);
}

// Pop `head` off the front of the thread queue whose head/tail slots are
// `queueAddr`/`queueAddr + 4`, returning the new head.
uint32_t PopThreadQueueHead(uint32_t queueAddr, uint32_t head)
{
    const uint32_t next = ::Memory::Read32(head + kThreadNextOffset);
    if (next == 0) {
        ::Memory::Write32(queueAddr + 4u, 0);
    } else {
        ::Memory::Write32(next + kThreadPrevOffset, 0);
    }
    ::Memory::Write32(queueAddr, next);
    return next;
}

void PromoteThreadPriority(uint32_t threadPtr, int32_t priority)
{
    while (threadPtr != 0) {
        if (static_cast<int32_t>(::Memory::Read32(threadPtr + kThreadSuspendOffset)) > 0) {
            return;
        }

        const int32_t currentPriority =
            static_cast<int32_t>(::Memory::Read32(threadPtr + kThreadPriorityOffset));
        if (currentPriority <= priority) {
            return;
        }

        threadPtr = SetThreadEffectivePriority(threadPtr, priority);
    }
}
} // namespace

extern "C" void OSWakeupThread_HLE(CpuContext* ctx);
extern "C" void OSSleepThread_HLE(CpuContext* ctx);

static void TryInvokeSwitchCallback(uint32_t newCtx, CpuContext* cpu)
{
    try {
        uint32_t callbackAddr = 0;
        if (!::Memory::TryRead32(kSwitchThreadCallbackPtrAddr, callbackAddr) || callbackAddr == 0) {
            return;
        }

        if (TranslatedFunctionRegistry::FindByAddressPtr(callbackAddr)) {
            const CpuContext* live = cpu ? cpu : &GetPersistentCpuContext();
            CpuContext callbackCpu = *live;
            // the previous thread is null when leaving idle
            callbackCpu.gpr[3] = ::Memory::Read32(kOSRunningContextAddr);
            callbackCpu.gpr[4] = newCtx;
            CpuContextScope scope(&callbackCpu);
            InvokeIndirectCpu(callbackAddr, &callbackCpu);
            return;
        }

        RT_LOG(RT_TAG_OS) << "__OSThreadInit: switchThreadCallback 0x" << std::hex << callbackAddr
                  << std::dec << " not registered; skipping" << std::endl;
    } catch (const ::Memory::AccessViolation& e) {
        RT_LOG(RT_TAG_OS) << "__OSThreadInit: failed to read callback pointer (0x" << std::hex
                  << e.address() << std::dec << ")" << std::endl;
    }
}

// Forward declare for SelectThread to use
extern "C" void OS__SetCurrentContext(uint32_t contextAddr);

// ============================================================================
// SelectThread HLE - Thread Scheduler (Fiber-Aware)
// Picks the next runnable thread; switches via Windows
// Fibers instead of blocking InvokeIndirectJump.
// ============================================================================

extern "C" void SelectThread_HLE(CpuContext* ctx)
{
    CpuContext* cpu = ctx ? ctx : &GetPersistentCpuContext();
    const uint32_t forceSwitch = cpu->gpr[3];

    ProcessSleepTimers(cpu);

    // the sdk allows scheduling when the signed disable count is nonpositive
    if (static_cast<int32_t>(::Memory::Read32(kSchedulerIdleFlagAddr)) > 0) {
        cpu->gpr[3] = 0;
        return;
    }

    // Get current context
    const uint32_t currentContext = ::Memory::Read32(kOSCurrentContextAddr);
    const uint32_t runningContext = ::Memory::Read32(kOSRunningContextAddr);
    
    // Early exit if no thread system is initialized yet
        // (both current and running contexts are 0)
        if (currentContext == 0 && runningContext == 0) {
            cpu->gpr[3] = 0;
            return;
        }

    if (currentContext != runningContext) {
        // Not in the running thread's context, return 0
        cpu->gpr[3] = 0;
        return;
    }

    // Check if we have a running thread
    if (runningContext != 0) {
        // Read thread state at offset 0x2C8 (state field)
        const uint16_t threadState = ::Memory::Read16(runningContext + 0x2C8u);
        
        if (threadState == 2) { // RUNNING state
            // Check if we need to reschedule
            const uint32_t reschedPending = ::Memory::Read32(kSchedulerPendingFlagAddr);
            
            if (forceSwitch == 0) {
                // Get thread priority from offset 0x2D0
                const int32_t threadPriority = static_cast<int32_t>(::Memory::Read32(runningContext + 0x2D0u));
                
                // countLeadingZeros equivalent - find highest priority pending
                uint32_t pendingClz = 32;
                if (reschedPending != 0) {
                    pendingClz = PPC_Cntlzw(reschedPending);
                }
                
                if (threadPriority <= static_cast<int32_t>(pendingClz)) {
                    // Current thread has higher or equal priority, don't switch
                    cpu->gpr[3] = 0;
                    return;
                }
            }
            
            // Mark thread as READY (state = 1)
            ::Memory::Write16(runningContext + 0x2C8u, 1);
            
            // Add running thread back to its priority queue
            const int32_t prio = static_cast<int32_t>(::Memory::Read32(runningContext + 0x2D0u));
            LinkThreadOnRunQueue(runningContext, prio);
            MarkRunQueuePending(prio);
        }

        // If the context is not preemptible, save it and return when it resumes.
        // This matches OSSaveContext semantics used by the original scheduler.
        try {
            const uint16_t modeFlags = ::Memory::Read16(runningContext + 0x1A2u);
            if ((modeFlags & 0x0002u) == 0) {
                cpu->gpr[3] = runningContext;
                GUEST_FUNC(OSSaveContext)(cpu);
                if (cpu->gpr[3] != 0) {
                    cpu->gpr[3] = 0;
                    return;
                }
            }
        } catch (const ::Memory::AccessViolation& e) {
            RT_LOG(RT_TAG_OS) << "SelectThread: failed to read mode flags @0x"
                      << std::hex << e.address() << std::dec << std::endl;
        }
    }

    // Check if there are any runnable threads
    uint32_t reschedPending = ::Memory::Read32(kSchedulerPendingFlagAddr);
    if (reschedPending == 0) {
        // No threads to run - enter idle loop
        TryInvokeSwitchCallback(0, cpu);
        ::Memory::Write32(kOSRunningContextAddr, 0);
        
        // Set current context to idle thread context
        OS__SetCurrentContext(kIdleThreadContextAddr);
        
        while (true) {
            // Enable interrupts and idle until something becomes runnable.
            OS__EnableInterrupts();

            while (::Memory::Read32(kSchedulerPendingFlagAddr) == 0) {
                ProcessSleepTimers(cpu);
                // Dolphin models DSP audio DMA as an independent 4 kHz timing
                // event.  Poll it from the guest scheduler instead of batching
                // completed 3 ms DMA blocks at VI retrace cadence.  A completed
                // block wakes SoundThread and sets the scheduler pending mask.
                Audio_HLE_Poll(cpu);
                if (::Memory::Read32(kSchedulerPendingFlagAddr) != 0) {
                    break;
                }
                VI_HLE_PollRetrace(cpu);
                if (!Netplay::Clock::Enabled() && Fiber::GuestFiberManager::IsInitialized()) {
                    Fiber::GuestFiberManager::ProcessTimerEvents(cpu);
                }
                ProcessAlarmQueue(cpu, 8);
                if (::Memory::Read32(kSchedulerPendingFlagAddr) != 0) {
                    break;
                }
                if (GuestCallbacks::completionPump && !std::exchange(GuestCallbacks::allAsleep, true)) continue;
                VI_HLE_WaitForNextRetracePoll();
            }

            OS__DisableInterrupts();
            reschedPending = ::Memory::Read32(kSchedulerPendingFlagAddr);
            if (reschedPending != 0) {
                break;
            }
        }

        OS__ClearContext(kIdleThreadContextAddr);
    }

    // Clear reschedule counter
    ::Memory::Write32(kSchedulerReschedCounterAddr, 0);

    // Note: When the current thread is already in WAITING state (not RUNNING),
    // we skip the preemptibility check entirely, matching the original OS behavior.
    // The preemptibility check only applies when the thread is RUNNING and we're
    // deciding whether to preempt it.

    // Find highest priority thread
    uint32_t pendingMask = ::Memory::Read32(kSchedulerPendingFlagAddr);
    
    if (pendingMask == 0) {
        // No runnable threads in the run queue at this point
        cpu->gpr[3] = 0;
        return;
    }
    
    uint32_t priorityLevel = 0;
    uint32_t queueEntry = 0;
    uint32_t nextThread = 0;
    while (true) {
        priorityLevel = PPC_Cntlzw(pendingMask);
        queueEntry = kThreadQueueArrayAddr + (priorityLevel * 8);
        nextThread = ::Memory::Read32(queueEntry);

        if (nextThread == 0) {
            RT_LOG(RT_TAG_OS) << "SelectThread: ERROR - pending bit set but no thread in queue!" << std::endl;
            const uint32_t mask = ~(1u << (31 - priorityLevel));
            ::Memory::Write32(kSchedulerPendingFlagAddr, pendingMask & mask);
            pendingMask = ::Memory::Read32(kSchedulerPendingFlagAddr);
            if (pendingMask == 0) {
                cpu->gpr[3] = 0;
                return;
            }
            continue;
        }

        const uint16_t state = ::Memory::Read16(nextThread + kThreadStateOffset);
        if (ThreadStateIsTerminated(state) || Fiber::GuestFiberManager::IsTerminated(nextThread)) {
            RemoveThreadFromQueue(nextThread);
            pendingMask = ::Memory::Read32(kSchedulerPendingFlagAddr);
            if (pendingMask == 0) {
                cpu->gpr[3] = 0;
                return;
            }
            continue;
        }

        break;
    }

    // Remove thread from queue head
    const uint32_t threadNext = PopThreadQueueHead(queueEntry, nextThread);

    // If queue is now empty, clear the pending bit
    if (threadNext == 0) {
        const uint32_t mask = ~(1u << (31 - priorityLevel));
        ::Memory::Write32(kSchedulerPendingFlagAddr, pendingMask & mask);
    }

    // Clear thread's queue pointer
    ::Memory::Write32(nextThread + 0x2DCu, 0);
    
    // Set thread to RUNNING state
    ::Memory::Write16(nextThread + 0x2C8u, 2);

    TryInvokeSwitchCallback(nextThread, cpu);

    // Update running context
    ::Memory::Write32(kOSRunningContextAddr, nextThread);
    if (auto* probe = Netplay::Probe::current) probe->Add(nextThread);
    if (Replay::observer) Replay::observer->Switch(runningContext, nextThread, *cpu);
    
    // Set as current context
    OS__SetCurrentContext(nextThread);

    // Use fiber-based context switch if available
    if (Fiber::GuestFiberManager::IsInitialized()) {
        uint32_t currentGuestThread = Fiber::GuestFiberManager::GetCurrentGuestThread();
        
        // If we don't have a current guest fiber but we DO have a running context,
        // register the running context as the "main thread" fiber.
        // This allows the main thread to participate in fiber switching.
        if (currentGuestThread == 0 && runningContext != 0) {
            if (!Fiber::GuestFiberManager::HasFiber(runningContext)) {
                Fiber::GuestFiberManager::RegisterMainThreadAsFiber(runningContext, cpu);
            }
            // Whether we registered it or it already existed, use it as the current thread
            currentGuestThread = runningContext;
        }
        
        const bool hasFiber = Fiber::GuestFiberManager::HasFiber(nextThread);
        if (!hasFiber && nextThread != kDefaultThreadContextAddr) {
            // the game's own OSCreateThread made this thread, so start it from its saved context
            Fiber::GuestFiberManager::CreateGuestFiber(nextThread, ::Memory::Read32(nextThread + 0x198u),
                                                       ::Memory::Read32(nextThread + 0x0Cu),
                                                       ::Memory::Read32(nextThread + 0x04u));
            Fiber::GuestFiberManager::ResumeGuestThread(nextThread);
        } else if (!hasFiber) {
            cpu->gpr[3] = nextThread;
            OS__LoadContext_HLE(cpu);
            return;
        }
        
        // If we still don't have a current guest thread (no running context),
        // we can't do a proper fiber switch. Just return and let the caller handle it.
        if (currentGuestThread == 0) {
            Fiber::GuestFiberManager::SwitchToThread(nextThread, cpu);
            return;
        }
        
        // Perform the fiber switch!
        Fiber::GuestFiberManager::SwitchToThread(nextThread, cpu);
        // When we return here, we've been switched back
        return;
    }
    
    // Fallback to blocking InvokeIndirectJump (original behavior)
    cpu->gpr[3] = nextThread;
    OS__LoadContext_HLE(cpu);
}

PPC_NATIVE_OVERRIDE_VOID(SelectThread, SelectThread_HLE, (CpuContext* ctx), (ctx));

extern "C" void OSYieldThread_HLE(CpuContext* ctx)
{
    CpuContext* cpu = ctx ? ctx : &GetPersistentCpuContext();
    const int32_t level = OS__DisableInterrupts();
    cpu->gpr[3] = 1;
    SelectThread_HLE(cpu);
    OS__RestoreInterrupts(level);

    // a yield can pick the same thread indefinitely without entering the idle loop.
    if (level && IsGuestSymbolKnown(kSchedulerIdleFlagAddr)) {
        Netplay::Clock::Poll();
        VI_HLE_ProcessRetracesDeferred(8);
        OS_HLE_ProcessAlarmsDeferred(8);
        Audio_HLE_PollDeferred();
    }
}
PPC_NATIVE_OVERRIDE_VOID(OSYieldThread, OSYieldThread_HLE, (CpuContext* ctx), (ctx));

// ============================================================================
// OSWakeupThread HLE - drain a thread queue and mark threads runnable
// ============================================================================
static void WakeupThreadQueue(CpuContext* ctx, bool allowImmediateReschedule)
{
    CpuContext* cpu = ctx ? ctx : &GetPersistentCpuContext();
    const uint32_t queueAddr = cpu->gpr[3];
    if (queueAddr == 0) {
        return;
    }

    const int32_t irqState = OS__DisableInterrupts();
    while (const uint32_t thread = ::Memory::Read32(queueAddr)) {
        const uint16_t state = ::Memory::Read16(thread + kThreadStateOffset);
        // a cycle leads back to a waiter already moved to ready
        if (state == kThreadStateReady) {
            RT_LOG(RT_TAG_OS) << "OSWakeupThread: ready thread on wait queue 0x"
                              << std::hex << queueAddr << std::dec << std::endl;
            ::Memory::Write32(queueAddr, 0);
            ::Memory::Write32(queueAddr + 4, 0);
            break;
        }

        PopThreadQueueHead(queueAddr, thread);

        if (ThreadStateIsTerminated(state) || Fiber::GuestFiberManager::IsTerminated(thread)) {
            ::Memory::Write32(thread + kThreadQueueOffset, 0);
            ::Memory::Write32(thread + kThreadNextOffset, 0);
            ::Memory::Write32(thread + kThreadPrevOffset, 0);
            continue;
        }

        ::Memory::Write16(thread + kThreadStateOffset, kThreadStateReady);

        const int32_t suspend = static_cast<int32_t>(::Memory::Read32(thread + 0x2CCu));
        if (suspend < 1) {
            int32_t prio = static_cast<int32_t>(::Memory::Read32(thread + 0x2D0u));
            if (prio < 0) prio = 0;
            if (prio > 31) prio = 31;
            LinkThreadOnRunQueue(thread, prio);

            if (Fiber::GuestFiberManager::IsInitialized()) {
                if (thread == kDefaultThreadContextAddr && !Fiber::GuestFiberManager::HasFiber(thread)) {
                    Fiber::GuestFiberManager::RegisterMainThreadAsFiber(thread, cpu);
                }
                Fiber::GuestFiberManager::ResumeGuestThread(thread);
            }

            MarkRunQueuePending(prio);
        }
    }

    // an earlier wakeup may have left a reschedule pending even if this queue was empty
    if (allowImmediateReschedule && HasSchedulerGlobals() &&
        ::Memory::Read32(kSchedulerReschedCounterAddr) != 0 && !VI_HLE_IsAdvancingRetrace()) {
        cpu->gpr[3] = 0;
        SelectThread_HLE(cpu);
    }

    OS__RestoreInterrupts(irqState);
}

extern "C" void OSWakeupThread_HLE(CpuContext* ctx)
{
    WakeupThreadQueue(ctx, true);
}

void OS_HLE_WakeupThreadNoReschedule(CpuContext* ctx, uint32_t waitQueue)
{
    CpuContext* cpu = ctx ? ctx : &GetPersistentCpuContext();
    const uint32_t savedR3 = cpu->gpr[3];
    cpu->gpr[3] = waitQueue;
    WakeupThreadQueue(cpu, false);
    cpu->gpr[3] = savedR3;
}

PPC_NATIVE_OVERRIDE_VOID(OSWakeupThread, OSWakeupThread_HLE, (CpuContext* ctx), (ctx));

extern "C" void OSSleepThread_HLE(CpuContext* ctx);

extern "C" void OSLockMutex_HLE(CpuContext* ctx)
{
    CpuContext* cpu = ctx ? ctx : &GetPersistentCpuContext();
    const uint32_t mutexPtr = cpu->gpr[3];
    if (mutexPtr == 0) {
        return;
    }

    const int32_t irqState = OS__DisableInterrupts();

    try {
        const uint32_t currentThread = ::Memory::Read32(kOSRunningContextAddr);
        if (currentThread == 0) {
            OS__RestoreInterrupts(irqState);
            return;
        }

        while (true) {
            const uint32_t ownerThread = ::Memory::Read32(mutexPtr + kMutexOwnerOffset);
            if (ownerThread == 0) {
                ::Memory::Write32(mutexPtr + kMutexOwnerOffset, currentThread);
                const uint32_t count = ::Memory::Read32(mutexPtr + kMutexCountOffset);
                ::Memory::Write32(mutexPtr + kMutexCountOffset, count + 1u);
                LinkMutexToThread(currentThread, mutexPtr);
                break;
            }

            if (ownerThread == currentThread) {
                const uint32_t count = ::Memory::Read32(mutexPtr + kMutexCountOffset);
                ::Memory::Write32(mutexPtr + kMutexCountOffset, count + 1u);
                break;
            }

            ::Memory::Write32(currentThread + kThreadMutexOffset, mutexPtr);
            const int32_t priority =
                static_cast<int32_t>(::Memory::Read32(currentThread + kThreadPriorityOffset));
            PromoteThreadPriority(ownerThread, priority);

            cpu->gpr[3] = mutexPtr;
            OSSleepThread_HLE(cpu);
            ::Memory::Write32(currentThread + kThreadMutexOffset, 0);
        }
    } catch (const ::Memory::AccessViolation& e) {
        LogMemoryError(RT_TAG_OS, "OSLockMutex", e);
    }

    OS__RestoreInterrupts(irqState);
}
PPC_NATIVE_OVERRIDE_VOID(OSLockMutex, OSLockMutex_HLE, (CpuContext* ctx), (ctx));

extern "C" void OSUnlockMutex_HLE(CpuContext* ctx)
{
    CpuContext* cpu = ctx ? ctx : &GetPersistentCpuContext();
    const uint32_t mutexPtr = cpu->gpr[3];
    if (mutexPtr == 0) {
        return;
    }

    const int32_t irqState = OS__DisableInterrupts();
    bool released = false;

    try {
        const uint32_t currentThread = ::Memory::Read32(kOSRunningContextAddr);
        if (currentThread == 0) {
            OS__RestoreInterrupts(irqState);
            return;
        }

        if (::Memory::Read32(mutexPtr + kMutexOwnerOffset) == currentThread) {
            const uint32_t count = ::Memory::Read32(mutexPtr + kMutexCountOffset) - 1u;
            ::Memory::Write32(mutexPtr + kMutexCountOffset, count);
            if (count == 0) {
                UnlinkMutexFromThread(currentThread, mutexPtr);
                ::Memory::Write32(mutexPtr + kMutexOwnerOffset, 0);

                const int32_t effectivePriority =
                    static_cast<int32_t>(::Memory::Read32(currentThread + kThreadPriorityOffset));
                const int32_t basePriority =
                    static_cast<int32_t>(::Memory::Read32(currentThread + kThreadBasePriorityOffset));
                if (effectivePriority < basePriority) {
                    const int32_t recomputedPriority = ComputeThreadEffectivePriority(currentThread);
                    ::Memory::Write32(currentThread + kThreadPriorityOffset,
                                      static_cast<uint32_t>(recomputedPriority));
                }

                cpu->gpr[3] = mutexPtr;
                OSWakeupThread_HLE(cpu);
                released = true;
            }
        }
    } catch (const ::Memory::AccessViolation& e) {
        LogMemoryError(RT_TAG_OS, "OSUnlockMutex", e);
    }

    OS__RestoreInterrupts(irqState);
    if (released && irqState) ServiceMutexPoll();
}
PPC_NATIVE_OVERRIDE_VOID(OSUnlockMutex, OSUnlockMutex_HLE, (CpuContext* ctx), (ctx));

