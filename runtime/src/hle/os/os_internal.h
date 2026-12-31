#pragma once

// Shared internals for the OS HLE files in this directory. Everything here was
// file-local state in the single OS HLE translation unit; it lives in a named
// namespace so the split files can share one definition instead of duplicating
// it, and the using-directive below keeps every call site unchanged.

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iostream>

#include "abi_bridge.h"
#include "memory.h"
#include "os_interrupt.h"
#include "runtime_log.h"

namespace OsHleInternal {

extern std::atomic<bool> g_interrupts_enabled;
const uint32_t kInterruptHandlerTablePtrAddr = GUEST_ADDRESS(OS::sInterruptHandlerTable);
constexpr uint32_t kInterruptHandlerTableAddr = 0x80003040u;
constexpr size_t kInterruptHandlerTableBytes = 0x80u;
constexpr uint32_t kGlobalInterruptMaskAddr = 0x800000c4u;
constexpr uint32_t kLocalInterruptMaskAddr = 0x800000c8u;
constexpr uint32_t kOSPhysicalContextAddr = 0x800000c0u;
constexpr uint32_t kOSCurrentContextAddr = 0x800000d4u;
constexpr uint32_t kOSExceptionContextAddr = 0x800000d8u;
constexpr uint32_t kThreadListHeadAddr = 0x800000dcu;    // First thread in thread list (for iteration)
constexpr uint32_t kThreadListTailAddr = 0x800000e0u;    // Last added thread (tail of thread list)
constexpr uint32_t kOSRunningContextAddr = 0x800000e4u;  // Currently running thread context

const uint32_t kDefaultThreadContextAddr = GUEST_ADDRESS(OS::sDefaultThread);
const uint32_t kIdleThreadContextAddr = GUEST_ADDRESS(OS::sIdleThread);
const uint32_t kThreadQueueArrayAddr = GUEST_ADDRESS(OS::sRunQueue);
constexpr size_t kThreadQueueArrayBytes = 0x100u;
const uint32_t kSwitchThreadCallbackPtrAddr = GUEST_ADDRESS(OS::sSwitchThreadCallback);
const uint32_t kSchedulerReschedCounterAddr = GUEST_ADDRESS(OS::sRunQueueHint);
const uint32_t kSchedulerPendingFlagAddr = GUEST_ADDRESS(OS::sRunQueueBits);
// RVL OS uses this as the OSDisableScheduler/OSEnableScheduler nesting count.
// SelectThread exits early while the count is non-zero.
const uint32_t kSchedulerIdleFlagAddr = GUEST_ADDRESS(OS::sReschedule);
const uint32_t kAlarmQueueAddr = GUEST_ADDRESS(OS::sAlarmQueue);

static inline bool HasSchedulerGlobals()
{
    return IsGuestSymbolKnown(kSchedulerIdleFlagAddr) && IsGuestSymbolKnown(kSchedulerPendingFlagAddr) &&
           IsGuestSymbolKnown(kSchedulerReschedCounterAddr) && IsGuestSymbolKnown(kThreadQueueArrayAddr);
}

constexpr uint32_t kThreadStateOffset = 0x2C8u;
constexpr uint32_t kThreadAttrOffset = 0x2CAu;
constexpr uint32_t kThreadSuspendOffset = 0x2CCu;
constexpr uint32_t kThreadPriorityOffset = 0x2D0u;
constexpr uint32_t kThreadBasePriorityOffset = 0x2D4u;
constexpr uint32_t kThreadExitValueOffset = 0x2D8u;
constexpr uint32_t kThreadQueueOffset = 0x2DCu;
constexpr uint32_t kThreadNextOffset = 0x2E0u;
constexpr uint32_t kThreadPrevOffset = 0x2E4u;
constexpr uint32_t kThreadJoinQueueOffset = 0x2E8u;
constexpr uint32_t kThreadMutexOffset = 0x2F0u;
constexpr uint32_t kThreadMutexQueueOffset = 0x2F4u;
constexpr uint32_t kThreadMutexTailOffset = 0x2F8u;
constexpr uint32_t kThreadListNextOffset = 0x2FCu;
constexpr uint32_t kThreadListPrevOffset = 0x300u;
constexpr uint32_t kThreadStackBaseOffset = 0x304u;
constexpr uint32_t kThreadStackEndOffset = 0x308u;

constexpr uint16_t kThreadStateReady = 1u;
constexpr uint16_t kThreadStateRunning = 2u;
constexpr uint16_t kThreadStateWaiting = 4u;
constexpr uint16_t kThreadStateMoribund = 8u;
constexpr int32_t kSuspendedWaitPriority = 32;

// OSMessageQueue layout (Wii SDK): sendQueue@0x00, recvQueue@0x08 (OSThreadQueue head/tail),
// msgArray@0x10, msgCount@0x14, firstIndex@0x18, usedCount@0x1C.
constexpr uint32_t kMsgQueueSendOffset = 0x00u;
constexpr uint32_t kMsgQueueRecvOffset = 0x08u;
constexpr uint32_t kMsgQueueArrayOffset = 0x10u;
constexpr uint32_t kMsgQueueCountOffset = 0x14u;
constexpr uint32_t kMsgQueueFirstOffset = 0x18u;
constexpr uint32_t kMsgQueueUsedOffset = 0x1Cu;

constexpr uint32_t kMutexWaitQueueHeadOffset = 0x00u;
constexpr uint32_t kMutexOwnerOffset = 0x08u;
constexpr uint32_t kMutexCountOffset = 0x0Cu;
constexpr uint32_t kMutexThreadNextOffset = 0x10u;
constexpr uint32_t kMutexThreadPrevOffset = 0x14u;

struct SleepTimerEntry {
    uint32_t threadPtr;
    std::chrono::steady_clock::time_point deadline;
};

inline bool ThreadStateIsTerminated(uint16_t state)
{
    return state == 0 || state == kThreadStateMoribund;
}

// Unlink `node` from a doubly linked guest list. `nextOff`/`prevOff` are the
// node's link field offsets; `headAddr`/`tailAddr` are the list's head and tail
// slots (a fixed OS global for the thread list, `queue`/`queue + 4` for an
// OSThreadQueue, a thread field pair for the owned-mutex list).
inline void UnlinkGuestListNode(uint32_t node, uint32_t nextOff, uint32_t prevOff,
                                uint32_t headAddr, uint32_t tailAddr)
{
    const uint32_t next = ::Memory::Read32(node + nextOff);
    const uint32_t prev = ::Memory::Read32(node + prevOff);

    if (next != 0) {
        ::Memory::Write32(next + prevOff, prev);
    } else {
        ::Memory::Write32(tailAddr, prev);
    }

    if (prev != 0) {
        ::Memory::Write32(prev + nextOff, next);
    } else {
        ::Memory::Write32(headAddr, next);
    }

    ::Memory::Write32(node + nextOff, 0);
    ::Memory::Write32(node + prevOff, 0);
}

// Defined in os_thread.cpp.
void RemoveThreadFromQueue(uint32_t threadPtr);
int32_t ComputeThreadEffectivePriority(uint32_t threadPtr);
void InsertThreadIntoQueueByPriority(uint32_t queuePtr, uint32_t threadPtr, int32_t priority);
uint32_t SetThreadEffectivePriority(uint32_t threadPtr, int32_t priority);

// Defined in os_sleep.cpp.
void CancelSleepTimer(uint32_t threadPtr);
void ClearOutstandingPark(uint32_t threadPtr);
bool ProcessSleepTimers(CpuContext* cpu);

// Defined in os_host_call.cpp: whether the running guest thread could sleep in OSSleepThread right now.
bool CurrentThreadCanBlock(uint32_t& thread);

// Defined in os_alarm.cpp.
bool ProcessAlarmQueue(CpuContext* cpu, int maxToProcess);

// Defined in os_time.cpp.
uint64_t TimeToSystemTime(uint64_t ticks);
uint64_t ReadSystemTime();

} // namespace OsHleInternal

using namespace OsHleInternal;

// Cross-file HLE entry points, declared here for the same reason they were
// declared at the top of the old single OS translation unit: the OS subsystems
// call into each other.
extern "C" void OS__ClearContext(uint32_t contextAddr);
extern "C" void OS__SetCurrentContext(uint32_t contextAddr);
extern "C" [[noreturn]] void OS__LoadContext_HLE(CpuContext* ctx);
extern "C" void OSSuspendThread_HLE(CpuContext* ctx);
extern "C" void OSResumeThread_HLE(CpuContext* ctx);
extern "C" void OSWakeupThread_HLE(CpuContext* ctx);
extern "C" void OSSleepThread_HLE(CpuContext* ctx);
extern "C" void SelectThread_HLE(CpuContext* ctx);
