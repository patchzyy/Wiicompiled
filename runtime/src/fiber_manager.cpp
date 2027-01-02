#include "fiber_manager.h"
#include "memory.h"
#include "abi_bridge.h"
#include "hle_stubs.h"
#include "host_context.h"
#include "guest_callback_state.h"
#include "hle/os/os_context.h"
#include "runtime_log.h"

extern "C" void OSExitThread_HLE(CpuContext* ctx);
extern "C" int32_t OS__RestoreInterrupts(int32_t level);
void OS_HLE_RestoreInterruptMirror(bool enabled) noexcept;

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <iomanip>
#include <sstream>

namespace Fiber {

std::mutex GuestFiberManager::s_mutex;
std::unordered_map<uint32_t, GuestFiber> GuestFiberManager::s_fibers;
std::unordered_map<uint32_t, uint64_t> GuestFiberManager::s_threadGenerations;
uint64_t GuestFiberManager::s_nextThreadGeneration = 1;
std::vector<void*> GuestFiberManager::s_fibersPendingDelete;
std::unordered_map<void*, GuestFiberManager::ThreadStack> GuestFiberManager::s_threadStacks;
std::atomic<void (*)(void*)> GuestFiberManager::s_stackRetired{nullptr};
void* GuestFiberManager::s_schedulerFiber = nullptr;
uint32_t GuestFiberManager::s_currentGuestThread = 0;
bool GuestFiberManager::s_initialized = false;

namespace {
// The host stack models only translated host calls; the guest stack is separate
// and starts at the guest SP. 64 KiB is too small for deep
// translated/HLE call chains (notably NW4R's sound worker), and on macOS
// it can exhaust the guarded coroutine stack as unrelated host work (such
// as a window resize) adds a little more nesting. Keep enough headroom for
// those chains while the guest stack remains separately bounded.
constexpr size_t kHostStackSize = 1024 * 1024;

void SwitchKeepingAmbientContext(void* target) {
    CpuContext* const ambient = TryGetCpuContext();
    const uint32_t fpControl = MkwGetHostFpControl();
    const bool nandDraining = GuestCallbacks::nandDraining;
    HostContext::Switch(target);
    GuestCallbacks::nandDraining = nandDraining;
    g_currentCpuContext = ambient;
    if (ambient) {
        MkwApplyHostNiMode(ambient->fpscr);
    } else {
        MkwRestoreHostMxcsr(fpControl);
    }
}
} // namespace

void GuestFiberManager::PurgePendingFibers() {
    std::vector<void*> toDelete;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        toDelete.swap(s_fibersPendingDelete);
    }
    std::vector<void*> stillRunning;
    for (void* f : toDelete) {
        if (f && HostContext::IsCurrent(f)) {
            stillRunning.push_back(f);
        } else if (f) {
            HostContext::Destroy(f);
        }
    }
    if (!stillRunning.empty()) {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_fibersPendingDelete.insert(s_fibersPendingDelete.end(), stillRunning.begin(), stillRunning.end());
    }
}

// Global VI retrace counter
std::atomic<uint32_t> g_viRetracePendingCount{0};

// =============================================================================
// Guest OS memory layout constants
// =============================================================================
namespace {
constexpr uint32_t kOSCurrentContextAddr = 0x800000d4u;
constexpr uint32_t kOSRunningContextAddr = 0x800000e4u;  // OSGetCurrentThread reads this
const uint32_t kThreadQueueArrayAddr = GUEST_ADDRESS(OS::sRunQueue);
const uint32_t kSchedulerPendingFlagAddr = GUEST_ADDRESS(OS::sRunQueueBits);
const uint32_t kSchedulerReschedCounterAddr = GUEST_ADDRESS(OS::sRunQueueHint);
const uint32_t kSchedulerIdleFlagAddr = GUEST_ADDRESS(OS::sReschedule);

// OSThread structure offsets
constexpr uint32_t kThreadStateOffset = 0x2C8u;
constexpr uint32_t kThreadAttrOffset = 0x2CAu;
constexpr uint32_t kThreadSuspendOffset = 0x2CCu;
constexpr uint32_t kThreadPriorityOffset = 0x2D0u;
constexpr uint32_t kThreadExitValueOffset = 0x2D8u;
constexpr uint32_t kThreadNextOffset = 0x2E0u;
constexpr uint32_t kThreadPrevOffset = 0x2E4u;
constexpr uint32_t kThreadQueueOffset = 0x2DCu;
constexpr uint32_t kThreadJoinQueueOffset = 0x2E8u;

// OSContext offsets (for saving/loading fiber context)
constexpr uint32_t kCtxGprOffset = 0x00u;
constexpr uint32_t kCtxCrOffset = 0x80u;
constexpr uint32_t kCtxLrOffset = 0x84u;
constexpr uint32_t kCtxCtrOffset = 0x88u;
constexpr uint32_t kCtxXerOffset = 0x8Cu;
constexpr uint32_t kCtxSrr0Offset = 0x198u;
constexpr uint32_t kCtxSrr1Offset = 0x19Cu;
constexpr uint32_t kCtxGqrOffset = 0x1A8u;

void ClearPendingMaskForEmptyGuestQueue(uint32_t queueEntry)
{
    if (queueEntry < kThreadQueueArrayAddr ||
        ((queueEntry - kThreadQueueArrayAddr) % 8u) != 0) {
        return;
    }

    const uint32_t priority = (queueEntry - kThreadQueueArrayAddr) / 8u;
    if (priority >= 32 || Memory::Read32(queueEntry) != 0) {
        return;
    }

    const uint32_t pending = Memory::Read32(kSchedulerPendingFlagAddr);
    Memory::Write32(kSchedulerPendingFlagAddr, pending & ~(1u << (31u - priority)));
}

void RemoveGuestThreadFromQueue(uint32_t threadPtr)
{
    const uint32_t queuePtr = Memory::Read32(threadPtr + kThreadQueueOffset);
    if (queuePtr == 0) {
        return;
    }

    const uint32_t next = Memory::Read32(threadPtr + kThreadNextOffset);
    const uint32_t prev = Memory::Read32(threadPtr + kThreadPrevOffset);

    if (next != 0) {
        Memory::Write32(next + kThreadPrevOffset, prev);
    } else {
        Memory::Write32(queuePtr + 4u, prev);
    }

    if (prev != 0) {
        Memory::Write32(prev + kThreadNextOffset, next);
    } else {
        Memory::Write32(queuePtr, next);
    }

    Memory::Write32(threadPtr + kThreadQueueOffset, 0);
    Memory::Write32(threadPtr + kThreadNextOffset, 0);
    Memory::Write32(threadPtr + kThreadPrevOffset, 0);
    ClearPendingMaskForEmptyGuestQueue(queuePtr);
}

void WakeGuestThreadsOnQueueNoSwitch(uint32_t queueAddr)
{
    constexpr int kMaxWake = 256;

    for (int woke = 0; woke < kMaxWake; ++woke) {
        const uint32_t thread = Memory::Read32(queueAddr);
        if (thread == 0) {
            return;
        }

        const uint32_t next = Memory::Read32(thread + kThreadNextOffset);
        if (next == 0) {
            Memory::Write32(queueAddr + 4u, 0);
        } else {
            Memory::Write32(next + kThreadPrevOffset, 0);
        }
        Memory::Write32(queueAddr, next);
        Memory::Write32(thread + kThreadNextOffset, 0);
        Memory::Write32(thread + kThreadPrevOffset, 0);

        const uint16_t state = Memory::Read16(thread + kThreadStateOffset);
        if (state == 0 || state == 8) {
            Memory::Write32(thread + kThreadQueueOffset, 0);
            continue;
        }

        Memory::Write16(thread + kThreadStateOffset, 1);
        const int32_t suspend = static_cast<int32_t>(Memory::Read32(thread + kThreadSuspendOffset));
        if (suspend >= 1) {
            Memory::Write32(thread + kThreadQueueOffset, 0);
            continue;
        }

        int32_t priority = static_cast<int32_t>(Memory::Read32(thread + kThreadPriorityOffset));
        priority = std::clamp(priority, 0, 31);

        const uint32_t runQueue = kThreadQueueArrayAddr + static_cast<uint32_t>(priority) * 8u;
        const uint32_t tail = Memory::Read32(runQueue + 4u);
        if (tail == 0) {
            Memory::Write32(runQueue, thread);
        } else {
            Memory::Write32(tail + kThreadNextOffset, thread);
        }
        Memory::Write32(thread + kThreadPrevOffset, tail);
        Memory::Write32(thread + kThreadNextOffset, 0);
        Memory::Write32(runQueue + 4u, thread);
        Memory::Write32(thread + kThreadQueueOffset, runQueue);

        const uint32_t pending = Memory::Read32(kSchedulerPendingFlagAddr);
        Memory::Write32(kSchedulerPendingFlagAddr, pending | (1u << (31u - static_cast<uint32_t>(priority))));
        Memory::Write32(kSchedulerReschedCounterAddr, 1);

        GuestFiberManager::ResumeGuestThread(thread);
    }

    RT_LOG(RT_TAG_OS) << "WakeGuestThreadsOnQueueNoSwitch: hit safety limit at 0x"
              << std::hex << queueAddr << std::dec << std::endl;
}
} // namespace

// =============================================================================
// GuestFiberManager Implementation
// =============================================================================

void GuestFiberManager::Initialize() {
    std::lock_guard<std::mutex> lock(s_mutex);
    
    if (s_initialized) {
        return;
    }
    
    if (!HostContext::InitializeScheduler(&s_schedulerFiber)) {
        RT_LOG(RT_TAG_OS) << "FATAL: Failed to initialize scheduler context!" << std::endl;
        ShowRuntimeFatalPopup("guest scheduler initialization failed",
                              "The host could not create the scheduler context required to run guest threads.");
        std::abort();
    }
    
    s_currentGuestThread = 0;
    s_initialized = true;
}

void GuestFiberManager::Shutdown() {
    PurgePendingFibers();
    std::lock_guard<std::mutex> lock(s_mutex);

    for (auto& [addr, fiber] : s_fibers) {
        if (fiber.fiber && !fiber.isSchedulerFiber) {
            RetireStacks(fiber.fiber);
            fiber.fiber = nullptr;
        }
    }
    s_fibers.clear();
    // Only the scheduler's are left, and one of them runs this. Its home is the host thread's own
    // stack, which is never ours to free.
    for (const auto& [stack, info] : s_threadStacks) {
        if (stack != info.home && !HostContext::IsCurrent(stack)) {
            RetireStack(stack);
        }
    }
    s_threadStacks.clear();
    s_threadGenerations.clear();

    if (s_schedulerFiber) {
        HostContext::ShutdownScheduler(s_schedulerFiber);
        s_schedulerFiber = nullptr;
    }

    s_initialized = false;
}

bool GuestFiberManager::IsInitialized() {
    return s_initialized;
}

bool GuestFiberManager::CreateGuestFiber(uint32_t guestThreadAddr, uint32_t entryPoint,
                                          uint32_t entryArg, uint32_t stackBase) {
    if (!s_initialized) {
        RT_LOG(RT_TAG_OS) << "CreateGuestFiber called before initialization!" << std::endl;
        return false;
    }
    
    std::lock_guard<std::mutex> lock(s_mutex);
    
    // Check if fiber already exists for this thread - if so, reset it
    s_threadGenerations.erase(guestThreadAddr);
    auto existingIt = s_fibers.find(guestThreadAddr);
    if (existingIt != s_fibers.end()) {
        // Delete the old fiber if it exists and is not the scheduler fiber
        if (existingIt->second.fiber && !existingIt->second.isSchedulerFiber) {
            if (HostContext::IsCurrent(existingIt->second.fiber)) {
                s_currentGuestThread = 0;
            }
            RetireStacks(existingIt->second.fiber);
        }
        s_fibers.erase(existingIt);
    }
    
    GuestFiber gf;
    gf.entryPoint = entryPoint;
    gf.entryArg = entryArg;
    gf.state = ThreadState::WAITING; // Starts suspended
    gf.terminated = false;
    gf.isSchedulerFiber = false;
    
    // Initialize CPU context with entry point info
    std::memset(&gf.cpuContext, 0, sizeof(CpuContext));
    gf.cpuContext.gpr[1] = stackBase; // Stack pointer
    gf.cpuContext.gpr[3] = entryArg;  // First argument
    gf.cpuContext.lr = 0;             // No return address
    gf.cpuContext.pc = entryPoint;
    gf.cpuContext.srr0 = entryPoint;
    
    gf.fiber = HostContext::Create(kHostStackSize, FiberProc,
                                   reinterpret_cast<void*>(static_cast<uintptr_t>(guestThreadAddr)));
    
    if (!gf.fiber) {
        RT_LOG(RT_TAG_OS) << "Failed to create host context for thread 0x"
                  << std::hex << guestThreadAddr << std::dec << std::endl;
        return false;
    }

    s_fibers[guestThreadAddr] = gf;
    
    
    return true;
}

void GuestFiberManager::ResumeGuestThread(uint32_t guestThreadAddr) {
    std::lock_guard<std::mutex> lock(s_mutex);
    auto it = s_fibers.find(guestThreadAddr);
    if (it == s_fibers.end()) {
        RT_LOG(RT_TAG_OS) << "ResumeGuestThread: no fiber for 0x"
                  << std::hex << guestThreadAddr << std::dec << std::endl;
        return;
    }
    
    if (it->second.terminated) {
        RT_LOG(RT_TAG_OS) << "ResumeGuestThread: thread 0x"
                  << std::hex << guestThreadAddr << " already terminated" << std::dec << std::endl;
        return;
    }
    
    it->second.state = ThreadState::READY;

}

void GuestFiberManager::SuspendGuestThread(uint32_t guestThreadAddr) {
    std::lock_guard<std::mutex> lock(s_mutex);
    
    auto it = s_fibers.find(guestThreadAddr);
    if (it == s_fibers.end()) {
        return;
    }
    
    it->second.state = ThreadState::WAITING;
    
}

void GuestFiberManager::ExitGuestThread(uint32_t guestThreadAddr, ThreadState finalState) {
    std::lock_guard<std::mutex> lock(s_mutex);
    s_threadGenerations.erase(guestThreadAddr);
    
    auto it = s_fibers.find(guestThreadAddr);
    if (it == s_fibers.end()) {
        return;
    }
    
    it->second.state = finalState;
    it->second.terminated = true;
    if (s_currentGuestThread == guestThreadAddr) {
        s_currentGuestThread = 0;
    }
    
    if (it->second.fiber && !it->second.isSchedulerFiber) {
        RetireStacks(it->second.fiber);
        it->second.fiber = nullptr;
    }
}

void GuestFiberManager::SwitchToThread(uint32_t guestThreadAddr, CpuContext* cpu) {
    PurgePendingFibers();
    if (!s_initialized) {
        RT_LOG(RT_TAG_OS) << "SwitchToThread called before initialization!" << std::endl;
        return;
    }

    if (!cpu) {
        cpu = TryGetCpuContext();
        if (!cpu) {
            cpu = &GetPersistentCpuContext();
        }
    }
    CpuContext* const threadFile = &GetPersistentCpuContext();
    // Callback scratch registers do not replace the interrupted register file.
    const bool fromScratch = cpu != threadFile;
    CpuContext interruptedFile{};
    if (fromScratch) {
        interruptedFile = *threadFile;
    }
    const bool interruptsEnabledAtSwitch = OS_HLE_InterruptsEnabled();
    const uint32_t hostFpControl = MkwGetHostFpControl();
    
    void* fiberHandle = nullptr;
    uint32_t previousThread = 0;
    CpuContext callerContext{};
    const bool haveCallerContext = (cpu != nullptr);
    CpuContext targetContext{};
    bool haveTargetContext = false;

    if (cpu) {
        callerContext = *cpu;
    }
    
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        
        auto it = s_fibers.find(guestThreadAddr);
        if (it == s_fibers.end()) {
            RT_LOG(RT_TAG_OS) << "SwitchToThread: no fiber for 0x"
                      << std::hex << guestThreadAddr << std::dec << std::endl;
            return;
        }
        
        fiberHandle = it->second.fiber;
        
        if (!fiberHandle || it->second.terminated) {
            RT_LOG(RT_TAG_OS) << "SwitchToThread: invalid fiber for 0x"
                      << std::hex << guestThreadAddr << std::dec << std::endl;
            return;
        }
        
        // Remember what thread we're switching from
        previousThread = s_currentGuestThread;
        
        // Save current thread's CPU context if switching from a guest thread
        if (s_currentGuestThread != 0 && cpu) {
            auto currentIt = s_fibers.find(s_currentGuestThread);
            if (currentIt != s_fibers.end()) {
                currentIt->second.cpuContext = *cpu;
            }
        }
        
        // Update current thread
        s_currentGuestThread = guestThreadAddr;
        it->second.state = ThreadState::RUNNING;

        if (cpu) {
            OsHleInternal::RestoreThreadContext(targetContext, it->second.cpuContext, *cpu);
            haveTargetContext = true;
        }
    }
    
    // Check if we're already on the target fiber (e.g., switching to main thread
    // when we're already on the scheduler fiber)
    if (HostContext::IsCurrent(fiberHandle)) {
        // Already executing on the target host fiber. This is common for the
        // default guest thread, which also owns the scheduler fiber. Keep the
        // live CPU context instead of restoring a possibly stale saved copy
        // from before the guest thread slept.
        return;
    }

    if (cpu && haveTargetContext) {
        *threadFile = targetContext;
        // FPSCR travels with the guest-thread context, and its NI bit is
        // modeled through the per-host-thread MXCSR; every context restore
        // must re-mirror it.
        MkwApplyHostNiMode(targetContext.fpscr);
    }

    // Switch to the target fiber (the target fiber will load its own context)
    SwitchKeepingAmbientContext(fiberHandle);

    if (fromScratch) {
        OsHleInternal::RestoreThreadContext(*threadFile, interruptedFile, *threadFile);
    }

    // When we return here, the fiber that issued SwitchToThread has resumed.
    // That does not automatically mean the previous guest thread became runnable
    // again; a different thread may simply have yielded back to the scheduler.
    bool resumedPreviousThread = false;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        uint32_t runningContext = 0;
        uint32_t currentContext = 0;
        try {
            runningContext = Memory::Read32(kOSRunningContextAddr);
            currentContext = Memory::Read32(kOSCurrentContextAddr);
        } catch (const Memory::AccessViolation&) {
            runningContext = 0;
            currentContext = 0;
        }

        resumedPreviousThread =
            previousThread != 0 &&
            runningContext == previousThread &&
            currentContext == previousThread;

        if (resumedPreviousThread) {
            auto it = s_fibers.find(previousThread);
            if (it != s_fibers.end()) {
                if (cpu) {
                    OsHleInternal::RestoreThreadContext(*cpu, it->second.cpuContext, *threadFile);
                    MkwApplyHostNiMode(cpu->fpscr);
                }
                it->second.state = ThreadState::RUNNING;
            }
            s_currentGuestThread = previousThread;
        } else {
            if (cpu && haveCallerContext) {
                OsHleInternal::RestoreThreadContext(*cpu, callerContext, *threadFile);
                MkwApplyHostNiMode(cpu->fpscr);
            }
            s_currentGuestThread = 0;
        }
    }
    if (resumedPreviousThread) {
        OS__RestoreInterrupts(interruptsEnabledAtSwitch ? 1 : 0);
    } else {
        OS_HLE_RestoreInterruptMirror(interruptsEnabledAtSwitch);
    }
    if (CpuContext* ambient = TryGetCpuContext()) {
        MkwApplyHostNiMode(ambient->fpscr);
    } else {
        MkwRestoreHostMxcsr(hostFpControl);
    }
    PurgePendingFibers();
}

void GuestFiberManager::SwitchToScheduler() {
    CpuContext* const cpu = TryGetCpuContext();
    CpuContext* const threadFile = &GetPersistentCpuContext();
    const CpuContext savedThreadFile = *threadFile;
    const CpuContext savedContext = cpu ? *cpu : savedThreadFile;
    const uint32_t previousThread = s_currentGuestThread;
    const bool interruptsEnabledAtSwitch = OS_HLE_InterruptsEnabled();

    SwitchKeepingAmbientContext(s_schedulerFiber);

    OsHleInternal::RestoreThreadContext(*threadFile, savedThreadFile, *threadFile);
    if (cpu) {
        OsHleInternal::RestoreThreadContext(*cpu, savedContext, *threadFile);
        MkwApplyHostNiMode(cpu->fpscr);
    }
    s_currentGuestThread = previousThread;
    OS__RestoreInterrupts(interruptsEnabledAtSwitch ? 1 : 0);
    PurgePendingFibers();
}

void* GuestFiberManager::CurrentStackLocked() {
    if (HostContext::IsCurrent(s_schedulerFiber)) {
        return s_schedulerFiber;
    }
    for (const auto& [addr, fiber] : s_fibers) {
        if (HostContext::IsCurrent(fiber.fiber)) {
            return fiber.fiber;
        }
    }
    return nullptr;
}

void* GuestFiberManager::CurrentStack() {
    std::lock_guard<std::mutex> lock(s_mutex);
    return CurrentStackLocked();
}

void* GuestFiberManager::CreateStack(void (*entry)(void*)) {
    std::lock_guard<std::mutex> lock(s_mutex);
    void* const current = CurrentStackLocked();
    if (!current) {
        return nullptr;
    }
    void* const home = s_threadStacks.try_emplace(current, ThreadStack{current, false}).first->second.home;
    void* const stack = HostContext::Create(kHostStackSize, entry, nullptr);
    if (stack) {
        s_threadStacks[stack] = {home, true};
    }
    return stack;
}

bool GuestFiberManager::SwitchStack(void* target) {
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        void* const current = CurrentStackLocked();
        const auto from = s_threadStacks.find(current);
        const auto to = s_threadStacks.find(target);
        if (from == s_threadStacks.end() || to == s_threadStacks.end() ||
            !to->second.parked || to->second.home != from->second.home) {
            return false;
        }
        from->second.parked = true;
        to->second.parked = false;

        // The scheduler resumes a guest thread on the stack it last ran on.
        for (auto& [addr, fiber] : s_fibers) {
            if (fiber.fiber == current) {
                fiber.fiber = target;
            }
        }
        if (s_schedulerFiber == current) {
            s_schedulerFiber = target;
        }
    }
    HostContext::Switch(target);
    return true;
}

void GuestFiberManager::PruneStacks(const std::function<bool(void*)>& keep) {
    std::lock_guard<std::mutex> lock(s_mutex);
    const auto current = s_threadStacks.find(CurrentStackLocked());
    if (current == s_threadStacks.end()) {
        return;
    }
    void* const home = current->second.home;
    std::erase_if(s_threadStacks, [&](const auto& entry) {
        const auto& [stack, info] = entry;
        if (info.home != home || stack == home || !info.parked || keep(stack)) {
            return false;
        }
        RetireStack(stack);
        return true;
    });
}

void GuestFiberManager::OnStackRetired(void (*handler)(void* stack)) {
    s_stackRetired.store(handler, std::memory_order_release);
}

void GuestFiberManager::RetireStack(void* stack) {
    if (const auto handler = s_stackRetired.load(std::memory_order_acquire)) {
        handler(stack);
    }
    if (HostContext::IsCurrent(stack)) {
        s_fibersPendingDelete.push_back(stack);
    } else {
        HostContext::Destroy(stack);
    }
}

void GuestFiberManager::RetireStacks(void* stack) {
    const auto found = s_threadStacks.find(stack);
    if (found == s_threadStacks.end()) {
        RetireStack(stack);
        return;
    }
    void* const home = found->second.home;
    std::erase_if(s_threadStacks, [&](const auto& entry) {
        if (entry.second.home != home) {
            return false;
        }
        RetireStack(entry.first);
        return true;
    });
}

uint32_t GuestFiberManager::GetCurrentGuestThread() {
    return s_currentGuestThread;
}

GuestFiber* GuestFiberManager::GetFiber(uint32_t guestThreadAddr) {
    std::lock_guard<std::mutex> lock(s_mutex);
    auto it = s_fibers.find(guestThreadAddr);
    return it != s_fibers.end() ? &it->second : nullptr;
}

bool GuestFiberManager::HasFiber(uint32_t guestThreadAddr) {
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_fibers.count(guestThreadAddr) > 0;
}

bool GuestFiberManager::IsTerminated(uint32_t guestThreadAddr) {
    std::lock_guard<std::mutex> lock(s_mutex);
    auto it = s_fibers.find(guestThreadAddr);
    return it != s_fibers.end() && it->second.terminated;
}

uint64_t GuestFiberManager::GetThreadGeneration(uint32_t guestThreadAddr) {
    std::lock_guard<std::mutex> lock(s_mutex);
    auto [it, inserted] = s_threadGenerations.try_emplace(guestThreadAddr, 0);
    if (inserted) {
        if (s_nextThreadGeneration == 0) std::abort();
        it->second = s_nextThreadGeneration++;
    }
    return it->second;
}

bool GuestFiberManager::RegisterMainThreadAsFiber(uint32_t guestThreadAddr, CpuContext* cpu) {
    if (!s_initialized) {
        RT_LOG(RT_TAG_OS) << "RegisterMainThreadAsFiber called before initialization!" << std::endl;
        return false;
    }
    
    std::lock_guard<std::mutex> lock(s_mutex);
    
    // Check if already registered
    if (s_fibers.count(guestThreadAddr)) {
        return true;
    }
    
    // Register the current host fiber (scheduler fiber) as this guest thread's fiber
    GuestFiber gf;
    gf.fiber = s_schedulerFiber;  // The main fiber IS the scheduler fiber
    gf.entryPoint = 0;
    gf.entryArg = 0;
    gf.state = ThreadState::RUNNING;
    gf.terminated = false;
    gf.isSchedulerFiber = true;  // This is special - it's both scheduler AND main thread
    
    // Copy current CPU context
    if (cpu) {
        gf.cpuContext = *cpu;
    }
    
    s_fibers[guestThreadAddr] = gf;
    s_currentGuestThread = guestThreadAddr;
    
    return true;
}

void GuestFiberManager::ProcessTimerEvents(CpuContext* cpu) {
    constexpr uint32_t kMaxRetracesPerSlice = 16;
    const uint32_t pending = g_viRetracePendingCount.exchange(0, std::memory_order_acq_rel);
    if (pending == 0) {
        return;
    }

    const uint32_t retracesToProcess = std::min(pending, kMaxRetracesPerSlice);
    const uint32_t remaining = pending - retracesToProcess;
    if (remaining != 0) {
        g_viRetracePendingCount.fetch_add(remaining, std::memory_order_release);
    }

    for (uint32_t i = 0; i < retracesToProcess; ++i) {
        VI_HLE_ForceRetrace(cpu);
    }
}

#if defined(_WIN32)
void CALLBACK GuestFiberManager::FiberProc(void* param) noexcept
#else
void GuestFiberManager::FiberProc(void* param) noexcept
#endif
{
    uint32_t guestThreadAddr = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(param));


    // Get our fiber info
    void* fiberHandle = nullptr;
    uint32_t entryPoint = 0;
    uint32_t entryArg = 0;
    
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        auto it = s_fibers.find(guestThreadAddr);
        if (it == s_fibers.end()) {
            RT_LOG(RT_TAG_OS) << "FiberProc: fiber not found!" << std::endl;
        } else {
            fiberHandle = it->second.fiber;
            entryPoint = it->second.entryPoint;
            entryArg = it->second.entryArg;
        }
    }
    if (!fiberHandle) {
        SwitchToScheduler();
        std::abort();
    }
    
    // Get the CPU context
    CpuContext* cpu = &GetPersistentCpuContext();
    
    // Guest OSContext: r2 (TOC/SDA2) at 0x08, r13 (SDA) at 0x34. Both must load correctly or
    // translated code loses access to global/static data.
    try {
        // Load r2 (TOC/SDA2 pointer)
        cpu->gpr[2] = Memory::Read32(guestThreadAddr + 0x08u);
        // Load r13 (SDA pointer) - this is CRITICAL for global data access
        cpu->gpr[13] = Memory::Read32(guestThreadAddr + 0x34u);
        // Load stack pointer from guest context
        cpu->gpr[1] = Memory::Read32(guestThreadAddr + 0x04u);
        // Load saved LR
        cpu->lr = Memory::Read32(guestThreadAddr + 0x84u);
        cpu->srr1 = Memory::Read32(guestThreadAddr + kCtxSrr1Offset);
        
    } catch (const Memory::AccessViolation& e) {
        RT_LOG(RT_TAG_OS) << "Failed to load guest context from 0x" << std::hex << guestThreadAddr
                  << ": " << e.what() << std::dec << std::endl;
    }
    
    // Set up context for thread entry
    cpu->gpr[3] = entryArg;
    cpu->pc = entryPoint;
    cpu->srr0 = entryPoint;
    
    // Create a CpuContextScope for this fiber
    // A new host stack has no enclosing CPU scope.
    g_currentCpuContext = nullptr;
    GuestCallbacks::nandDraining = false;
    CpuContextScope scope(cpu);
    OS__RestoreInterrupts((cpu->srr1 & 0x8000u) != 0 ? 1 : 0);
    PurgePendingFibers();
    
    int startDeferAttempts = 0;
    while (entryPoint == GUEST_ADDRESS(EGG::Thread::Run)) { // EGG::Thread::start
        uint32_t vtable = 0;
        uint32_t startFn = 0;
        try {
            vtable = Memory::Read32(entryArg);
            if (vtable >= 0x80000000u) {
                startFn = Memory::Read32(vtable + 0x0Cu);
            }
        } catch (const Memory::AccessViolation&) {
            vtable = 0;
            startFn = 0;
        }


        if (vtable >= 0x80000000u && startFn >= 0x80000000u) {
            break;
        }

        if (startDeferAttempts++ > 50) {
            RT_LOG(RT_TAG_OS) << "EGG::Thread::start target still invalid (vtable=0x" << std::hex << vtable
                      << ", fn=0x" << startFn << ") after retries; continuing anyway." << std::dec << std::endl;
            break;
        }
        SwitchToScheduler();
    }

    cpu->gpr[3] = entryArg;
    cpu->pc = entryPoint;
    cpu->srr0 = entryPoint;

    
    // Call the translated thread entry function
    const auto* info = TranslatedFunctionRegistry::FindByAddressPtr(entryPoint);
    if (info) {
        InvokeIndirectCpu(entryPoint, cpu);
    } else {
        RT_LOG(RT_TAG_OS) << "Thread entry 0x" << std::hex << entryPoint
                  << " not found in registry!" << std::dec << std::endl;
    }
    
    bool ownsThread = false;
    bool alreadyTerminated = false;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        const auto it = s_fibers.find(guestThreadAddr);
        ownsThread = it != s_fibers.end() && it->second.fiber == fiberHandle;
        alreadyTerminated = it != s_fibers.end() && it->second.terminated;
    }
    // A reused OSThread belongs to its replacement, even while this stack retires.
    if (!ownsThread && !alreadyTerminated) {
        SwitchToScheduler();
        std::abort();
    }

    const uint32_t returnValue = cpu->gpr[3];
    bool isRunningThread = false;
    if (!alreadyTerminated) {
        try {
            isRunningThread = Memory::Read32(kOSRunningContextAddr) == guestThreadAddr;
        } catch (const Memory::AccessViolation& e) {
            LogMemoryError(RT_TAG_OS, "guest thread exit", e);
        }
    }
    if (isRunningThread) {
        OSExitThread_HLE(cpu);
    }

    try {
        if (!isRunningThread && !alreadyTerminated) {
            RemoveGuestThreadFromQueue(guestThreadAddr);
            const uint16_t attributes = Memory::Read16(guestThreadAddr + kThreadAttrOffset);
            const bool detached = (attributes & 1u) != 0;
            const uint16_t finalState = detached ? 0u : static_cast<uint16_t>(ThreadState::MORIBUND);
            if (!detached) {
                Memory::Write32(guestThreadAddr + kThreadExitValueOffset, returnValue);
            }
            Memory::Write16(guestThreadAddr + kThreadStateOffset, finalState);
            WakeGuestThreadsOnQueueNoSwitch(guestThreadAddr + kThreadJoinQueueOffset);
            ExitGuestThread(guestThreadAddr, detached ? ThreadState::WAITING : ThreadState::MORIBUND);
        }
        if (Memory::Read32(kOSRunningContextAddr) == guestThreadAddr) {
            Memory::Write32(kOSRunningContextAddr, 0);
        }
        if (Memory::Read32(kOSCurrentContextAddr) == guestThreadAddr) {
            Memory::Write32(kOSCurrentContextAddr, 0);
        }
        Memory::Write32(kSchedulerReschedCounterAddr, 1);
    } catch (const Memory::AccessViolation& e) {
        RT_LOG(RT_TAG_OS) << "Thread return cleanup failed for 0x" << std::hex
                  << guestThreadAddr << " at 0x" << e.address() << std::dec
                  << " (" << e.reason() << ")" << std::endl;
    }
    
    // Return to scheduler
    SwitchToScheduler();
    std::abort();
}

} // namespace Fiber
