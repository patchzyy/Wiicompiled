// OsHostCall: one guest call at a time runs on a host worker while its guest thread is parked
// with OSSuspendThread. The scheduler pump (ProcessSleepTimers) resumes the thread once the
// worker is done, and the thread copies the worker's register file back before returning.

#include "os_host_call.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <exception>
#include <mutex>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "abi_bridge.h"
#include "fiber_manager.h"
#include "guest_abi/exec_guard.h"
#include "hle_stubs.h"
#include "memory.h"
#include "netplay_clock.h"
#include "ppc_runtime.h"
#include "runtime_log.h"
#include "os_context.h"
#include "os_internal.h"

extern "C" void GxNotifyGuestRamDmaWrite(uint32_t addr, uint32_t size);
extern "C" void GxNotifyGuestCacheOp(uint32_t addr, uint32_t size, bool invalidate);

namespace {

// Guest stack left below the park stack for the scheduler and the callbacks it runs there.
constexpr uint32_t kParkStackHeadroom = 0x800u;

struct DmaWrite {
    uint32_t addr;
    uint32_t size;
};

thread_local std::vector<DmaWrite>* t_deferredDmaWrites = nullptr;
thread_local bool t_onWorker = false;

// Owned by the worker while g_running, by the guest thread otherwise.
struct Call {
    CpuContext cpu{};
    std::function<void(CpuContext*)> entry;
    std::function<void()> onCancel;
    uint32_t address = 0;
    uint32_t hostFpControl = 0;
    std::exception_ptr error;
    std::vector<DmaWrite> dmaWrites;
};

std::mutex g_mutex;
std::condition_variable g_cv;
Call g_call;
bool g_submitted = false;
bool g_running = false;
bool g_stop = false;
bool g_workerStarted = false;
uint32_t g_owner = 0;
bool g_parked = false;
// Accessed only by the guest scheduler thread.
bool g_crossedPresent = false;
bool g_resumedByPump = false;
// Lets the scheduler pump skip the lock until a call has finished.
std::atomic<bool> g_completed{false};

void RunCall(Call& call)
{
    MkwRestoreHostMxcsr(call.hostFpControl);
    t_deferredDmaWrites = &call.dmaWrites;
    try {
        CpuContextScope scope(&call.cpu);
        RecompMod::ScopedTranslatedExecutionAddress executing(call.address);
        call.entry(&call.cpu);
    } catch (...) {
        call.error = std::current_exception();
    }
    call.entry = nullptr;
    t_deferredDmaWrites = nullptr;
}

void WorkerMain()
{
    t_onWorker = true;
    std::unique_lock<std::mutex> lock(g_mutex);
    for (;;) {
        g_cv.wait(lock, [] { return g_submitted || g_stop; });
        if (!g_submitted) {
            return;
        }
        g_submitted = false;
        lock.unlock();
        RunCall(g_call);
        lock.lock();
        g_running = false;
        g_completed.store(true, std::memory_order_release);
        g_cv.notify_all();
    }
}

struct WorkerThread {
    std::thread thread;

    ~WorkerThread() { Stop(); }

    void Stop()
    {
        {
            std::unique_lock<std::mutex> lock(g_mutex);
            if (!t_onWorker) {
                g_cv.wait(lock, [] { return !g_running && !g_submitted; });
            }
            g_stop = true;
        }
        g_cv.notify_all();
        if (!thread.joinable()) {
            return;
        }
        if (t_onWorker) {
            thread.detach();
        } else {
            thread.join();
        }
    }
};

// Constructed on first use, so it is destroyed before the memory statics the worker relies on.
WorkerThread& Worker()
{
    static WorkerThread worker;
    return worker;
}

bool EnsureWorker()
{
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_stop) {
            return false;
        }
        if (g_workerStarted) {
            return true;
        }
    }
    WorkerThread& worker = Worker();
    try {
        worker.thread = std::thread(WorkerMain);
    } catch (const std::system_error& e) {
        RT_LOG(RT_TAG_OS) << "OsHostCall: worker thread failed to start (" << e.what()
                          << "); running calls inline" << std::endl;
        std::lock_guard<std::mutex> lock(g_mutex);
        g_stop = true;
        return false;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    g_workerStarted = true;
    return true;
}

// The current guest thread may park here only when it could block in OSSleepThread, and its
// stack has room for the call below r1 plus the park stack below that.
bool CanPark(const CpuContext* cpu, uint32_t stackReserve, uint32_t& thread, uint32_t& parkSp)
{
    if (!CurrentThreadCanBlock(thread)) return false;
    try {
        const uint32_t sp = cpu->gpr[1];
        const uint32_t stackBase = ::Memory::Read32(thread + kThreadStackBaseOffset);
        const uint32_t stackEnd = ::Memory::Read32(thread + kThreadStackEndOffset);
        if (sp > stackBase || sp < stackReserve) {
            return false;
        }
        parkSp = (sp - stackReserve) & ~0xfu;
        return parkSp >= stackEnd && parkSp - stackEnd >= kParkStackHeadroom;
    } catch (const ::Memory::AccessViolation&) {
        return false;
    }
}

// A park whose suspension never switched away (the scheduler refused) leaves this thread running
// with a positive count. Undo it the way OSSleepTicks does. A count already at zero means a
// foreign OSResumeThread woke the thread first and there is nothing to undo.
void UndoUnusedPark(uint32_t thread)
{
    const int32_t count = static_cast<int32_t>(::Memory::Read32(thread + kThreadSuspendOffset));
    if (count <= 0) {
        return;
    }
    ::Memory::Write32(thread + kThreadSuspendOffset, static_cast<uint32_t>(count - 1));
    if (count != 1) {
        return;
    }
    if (::Memory::Read16(thread + kThreadStateOffset) == kThreadStateReady &&
        ::Memory::Read32(thread + kThreadQueueOffset) == 0) {
        ::Memory::Write16(thread + kThreadStateOffset, kThreadStateRunning);
    }
    if (Fiber::GuestFiberManager::HasFiber(thread)) {
        Fiber::GuestFiberManager::ResumeGuestThread(thread);
    }
}

void ReplayDmaWrites(const std::vector<DmaWrite>& writes)
{
    for (const DmaWrite& write : writes) {
        GxNotifyGuestRamDmaWrite(write.addr, write.size);
    }
}

} // namespace

bool OsHleInternal::CurrentThreadCanBlock(uint32_t& thread)
{
    if (!HasSchedulerGlobals() || !IsGuestSymbolKnown(kIdleThreadContextAddr) ||
        !IsGuestSymbolKnown(GUEST_ADDRESS(OSSaveContext)) || !Fiber::GuestFiberManager::IsInitialized()) {
        return false;
    }
    try {
        thread = ::Memory::Read32(kOSRunningContextAddr);
        return thread != 0 && Fiber::GuestFiberManager::GetCurrentGuestThread() == thread &&
               ::Memory::Read32(kOSCurrentContextAddr) == thread &&
               ::Memory::Read32(kSchedulerIdleFlagAddr) == 0 && OS_HLE_InterruptsEnabled() &&
               ::Memory::Read16(thread + kThreadStateOffset) == kThreadStateRunning &&
               ::Memory::Read32(thread + kThreadSuspendOffset) == 0;
    } catch (const ::Memory::AccessViolation&) {
        return false;
    }
}

namespace OsHostCall {

bool Run(CpuContext* cpu, uint32_t address, std::function<void(CpuContext*)> entry, uint32_t stackReserve,
         std::function<void()> onCancel)
{
    // let the caller run inline so worker completion cannot change the wakeup order.
    if (Netplay::Clock::Enabled()) return false;
    uint32_t thread = 0;
    uint32_t parkSp = 0;
    if (cpu != &GetPersistentCpuContext() || cpu != TryGetCpuContext() || entry == nullptr ||
        !CanPark(cpu, stackReserve, thread, parkSp) || !EnsureWorker()) {
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_stop || g_owner != 0 || g_running) {
            return false;
        }
        g_call.cpu = *cpu;
        // Interrupts and window callbacks can seed their stack from either the
        // ambient CPU or the persistent one. Keep both below the worker stack.
        cpu->gpr[1] = parkSp;
        g_call.entry = std::move(entry);
        g_call.onCancel = std::move(onCancel);
        g_call.address = address;
        g_call.hostFpControl = MkwGetHostFpControl();
        g_call.error = nullptr;
        g_call.dmaWrites.clear();
        g_owner = thread;
        g_parked = true;
        g_crossedPresent = false;
        g_resumedByPump = false;
        g_completed.store(false, std::memory_order_relaxed);
        g_running = true;
        g_submitted = true;
    }
    g_cv.notify_all();

    cpu->gpr[3] = thread;
    try {
        OSSuspendThread_HLE(cpu);
    } catch (...) {
        // a scheduler callback can unwind the stack the worker still borrows.
        RetireForCancel(thread);
        throw;
    }

    bool resumedByPump = false;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_owner != thread) {
            // Cancelled while parked and retired by OSCancelThread; this thread is dead.
            return true;
        }
        resumedByPump = g_resumedByPump;
        g_parked = false;
    }
    if (!resumedByPump) {
        try {
            UndoUnusedPark(thread);
        } catch (const ::Memory::AccessViolation& e) {
            LogMemoryError(RT_TAG_OS, "OsHostCall park", e);
        }
    }

    std::vector<DmaWrite> writes;
    std::exception_ptr error;
    {
        std::unique_lock<std::mutex> lock(g_mutex);
        g_cv.wait(lock, [] { return !g_running; });
        RestoreThreadContext(*cpu, g_call.cpu, *cpu);
        error = std::exchange(g_call.error, nullptr);
        g_call.onCancel = nullptr;
        writes.swap(g_call.dmaWrites);
        g_owner = 0;
        g_resumedByPump = false;
        g_completed.store(false, std::memory_order_relaxed);
    }
    MkwApplyHostNiMode(cpu->fpscr);
    ReplayDmaWrites(writes);
    if (error) {
        std::rethrow_exception(error);
    }
    return true;
}

void ResumeCompleted(CpuContext* cpu)
{
    if (cpu == nullptr || !g_completed.load(std::memory_order_acquire)) {
        return;
    }
    uint32_t thread = 0;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_running || !g_parked || g_resumedByPump || g_owner == 0) {
            return;
        }
        thread = g_owner;
    }
    try {
        if (::Memory::Read16(thread + kThreadStateOffset) != kThreadStateReady ||
            static_cast<int32_t>(::Memory::Read32(thread + kThreadSuspendOffset)) < 1 ||
            Fiber::GuestFiberManager::IsTerminated(thread)) {
            return;
        }
    } catch (const ::Memory::AccessViolation&) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_resumedByPump = true;
    }
    cpu->gpr[3] = thread;
    OSResumeThread_HLE(cpu);
}

void OnPresent()
{
    g_crossedPresent = g_parked;
}

bool WaitForPendingCompletion()
{
    if (!g_crossedPresent || !g_parked || g_resumedByPump) {
        return false;
    }
    std::unique_lock lock(g_mutex);
    if (!g_running) {
        return false;
    }
    g_cv.wait_for(lock, std::chrono::milliseconds(1), [] { return !g_running; });
    return true;
}

void RetireForCancel(uint32_t threadPtr)
{
    std::function<void()> onCancel;
    std::vector<DmaWrite> writes;
    {
        std::unique_lock<std::mutex> lock(g_mutex);
        if (threadPtr == 0 || g_owner != threadPtr) {
            return;
        }
        g_cv.wait(lock, [] { return !g_running; });
        writes.swap(g_call.dmaWrites);
        onCancel = std::exchange(g_call.onCancel, nullptr);
        g_call.error = nullptr;
        g_owner = 0;
        g_parked = false;
        g_resumedByPump = false;
        g_completed.store(false, std::memory_order_relaxed);
    }
    if (onCancel) onCancel();
    ReplayDmaWrites(writes);
}

void Shutdown()
{
    bool started = false;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        started = g_workerStarted;
        if (!started) {
            g_stop = true;
        }
    }
    if (started) {
        Worker().Stop();
        if (!t_onWorker) {
            // the parked owner won't resume to claim its result.
            if (auto cancel = std::exchange(g_call.onCancel, nullptr)) cancel();
        }
    }
}

void NotifyGuestRamDmaWrite(uint32_t addr, uint32_t size)
{
    if (std::vector<DmaWrite>* deferred = t_deferredDmaWrites) {
        if (!deferred->empty() && deferred->back().addr + deferred->back().size == addr) {
            deferred->back().size += size;
        } else {
            deferred->push_back({addr, size});
        }
        return;
    }
    GxNotifyGuestRamDmaWrite(addr, size);
}

void NotifyGuestCacheOp(uint32_t addr, uint32_t size, bool invalidate)
{
    // the worker's own writes reached memory without the page traps
    if (t_deferredDmaWrites) {
        NotifyGuestRamDmaWrite(addr, size);
    } else {
        GxNotifyGuestCacheOp(addr, size, invalidate);
    }
}

} // namespace OsHostCall
