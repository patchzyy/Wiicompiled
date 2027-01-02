#include "abi_bridge.h"
#include "fiber_manager.h"
#include "game_info.h"
#include "guest_abi/guest_jump.h"
#include "guest_function_imports.h"
#include "hle/os/os_internal.h"
#include "hle/os/os_host_call.h"
#include <chrono>
#include <thread>
#include "hle_stubs.h"
#include "memory_slow_test_support.h"
#include "nand_commit.h"

// Count native stack lifetimes while exercising the platform's real handoff.
#define HostContext FiberTestBackend
#include "../src/host_context.cpp"
#undef HostContext

#include <array>
#include <cstdio>
#include <cstring>
#include <unordered_map>
#include <unordered_set>

extern "C" void OSExitThread_HLE(CpuContext*);
extern "C" void OSCancelThread_HLE(CpuContext*);
extern "C" void OSJoinThread_HLE(CpuContext*);
extern "C" void OSYieldThread_HLE(CpuContext*);
extern "C" void OSLockMutex_HLE(CpuContext*);
extern "C" void OSUnlockMutex_HLE(CpuContext*);
void OS_HLE_WakeupThreadNoReschedule(CpuContext*, uint32_t);
int32_t NandQueueCommandCallback(uint32_t, int32_t, uint32_t);
void NandQueueCommitCallback(uint32_t, uint32_t, std::shared_ptr<NandCommit::Pending>, uint32_t, uint8_t, int32_t);
void NandQueueIosCallback(uint32_t, int32_t, uint32_t);
bool NandProcessPendingCallbacks(CpuContext*, int);
void LogNandError(const char*, const char*, ...) { std::abort(); }

extern "C" uint32_t PPC_Cntlzw(uint32_t value) { return PPC_CntlzwInline(value); }

namespace {
void Check(bool condition, const char* expression, int line)
{
    if (!condition) {
        std::fprintf(stderr, "fiber regression at line %d: %s\n", line, expression);
        std::_Exit(1);
    }
}
#define CHECK(expression) Check((expression), #expression, __LINE__)

std::unordered_set<void*> g_liveStacks;
size_t g_created = 0;
size_t g_destroyed = 0;
std::array<uint8_t, 4 * 1024 * 1024> g_memory{};
CpuContext g_cpu{};
std::unordered_map<uint32_t, TranslatedFunctionInfo> g_entries;
int g_unlockCalls = 0;
int g_stage = 0;
uint32_t g_sleepTimer = 0;
uint32_t g_outstandingPark = 0;
bool g_advancingRetrace = false;
void (*g_onSleep)(CpuContext*) = nullptr;
bool g_reuseReturns = false;

constexpr uint32_t kMain = 0x80010000;
constexpr uint32_t kWorker = 0x80011000;
constexpr uint32_t kOther = 0x80012000;
constexpr uint32_t kJoiner = 0x80013000;
constexpr uint32_t kMutexWaiter = 0x80014000;
constexpr uint32_t kMutex = 0x80018000;
constexpr uint32_t kSecondMutex = 0x80018100;
constexpr uint32_t kOutput = 0x80019000;
constexpr uint32_t kObject = 0x8001a000;
constexpr uint32_t kVtable = 0x8001b000;
constexpr uint32_t kEntry = 0x80020000;
constexpr uint32_t kOtherEntry = 0x80020100;
constexpr uint32_t kCallback = 0x80020200;
constexpr uint32_t kExitValue = 0x1234abcd;

using Manager = Fiber::GuestFiberManager;

void Register(uint32_t address, void (*entry)(CpuContext*))
{
    g_entries[address] = {entry};
}

void SetIdentity(uint32_t thread)
{
    Memory::Write32(kOSCurrentContextAddr, thread);
    Memory::Write32(kOSRunningContextAddr, thread);
    Memory::Write16(thread + kThreadStateOffset, kThreadStateRunning);
}

void Switch(uint32_t thread, CpuContext* cpu)
{
    SetIdentity(thread);
    Manager::SwitchToThread(thread, cpu);
}

void SeedThread(uint32_t thread, uint32_t priority, uint32_t srr1 = 0x9032)
{
    std::memset(Memory::GetPointer(thread, 0x318), 0, 0x318);
    Memory::Write32(thread + 4, 0x80100000 - thread % 0x10000);
    Memory::Write32(thread + 8, kGame.sda2Base);
    Memory::Write32(thread + 0x34, kGame.sdaBase);
    Memory::Write32(thread + 0x84, GUEST_ADDRESS(OSExitThread));
    Memory::Write32(thread + 0x19c, srr1);
    Memory::Write32(thread + kThreadPriorityOffset, priority);
    Memory::Write32(thread + kThreadBasePriorityOffset, priority);
    Memory::Write16(thread + kThreadStateOffset, kThreadStateReady);
}

void Create(uint32_t thread, uint32_t entry, uint32_t argument, uint32_t priority,
            uint32_t srr1 = 0x9032)
{
    SeedThread(thread, priority, srr1);
    CHECK(Manager::CreateGuestFiber(thread, entry, argument, Memory::Read32(thread + 4)));
}

void Enqueue(uint32_t thread)
{
    Memory::Write16(thread + kThreadStateOffset, kThreadStateReady);
    const uint32_t priority = Memory::Read32(thread + kThreadPriorityOffset);
    InsertThreadIntoQueueByPriority(kThreadQueueArrayAddr + priority * 8, thread, priority);
    Manager::ResumeGuestThread(thread);
}

void WaitOn(uint32_t thread, uint32_t queue)
{
    Memory::Write16(thread + kThreadStateOffset, kThreadStateWaiting);
    Memory::Write32(thread + kThreadSuspendOffset, 1);
    Memory::Write32(thread + kThreadQueueOffset, queue);
    Memory::Write32(queue, thread);
    Memory::Write32(queue + 4, thread);
}

void UnlockAll(CpuContext* cpu)
{
    ++g_unlockCalls;
    const uint32_t thread = cpu->gpr[3];
    for (uint32_t mutex = Memory::Read32(thread + kThreadMutexQueueOffset); mutex != 0;) {
        const uint32_t next = Memory::Read32(mutex + kMutexThreadNextOffset);
        CHECK(Memory::Read32(mutex + kMutexOwnerOffset) == thread);
        Memory::Write32(thread + kThreadMutexQueueOffset, next);
        if (next == 0) {
            Memory::Write32(thread + kThreadMutexTailOffset, 0);
        } else {
            Memory::Write32(next + kMutexThreadPrevOffset, 0);
        }
        Memory::Write32(mutex + kMutexOwnerOffset, 0);
        Memory::Write32(mutex + kMutexCountOffset, 0);
        cpu->gpr[3] = mutex;
        OSWakeupThread_HLE(cpu);
        mutex = next;
    }
    Memory::Write32(thread + kThreadMutexQueueOffset, 0);
    Memory::Write32(thread + kThreadMutexTailOffset, 0);
}

struct Fixture {
    Fixture()
    {
        CHECK(g_liveStacks.empty());
        g_memory.fill(0);
        g_cpu = {};
        g_cpu.gpr[1] = 0x80100000;
        g_cpu.gpr[29] = 0x29292929;
        g_cpu.gpr[31] = 0x31313131;
        g_entries.clear();
        Register(GUEST_ADDRESS(__OSUnlockAllMutex), UnlockAll);
        g_unlockCalls = 0;
        g_stage = 0;
        g_currentCpuContext = &g_cpu;
        MkwApplyHostNiMode(0);
        g_interrupts_enabled.store(true);
        SeedThread(kMain, 10);
        SetIdentity(kMain);
        Manager::Initialize();
        const auto generation = Manager::GetThreadGeneration(kMain);
        CHECK(Manager::RegisterMainThreadAsFiber(kMain, &g_cpu));
        CHECK(Manager::GetThreadGeneration(kMain) == generation);
    }

    ~Fixture()
    {
        Manager::Shutdown();
        CHECK(g_liveStacks.empty());
        CHECK(g_created == g_destroyed);
        g_currentCpuContext = nullptr;
    }
};

std::atomic<bool> g_callEntered{false};
std::atomic<bool> g_releaseCall{false};
uint32_t g_parkSp = 0;
uint32_t g_dmaBytes = 0;
std::thread::id g_guestId;

void HostEntry(CpuContext* cpu)
{
    CHECK(std::this_thread::get_id() != g_guestId);
    CHECK(TryGetCpuContext() == cpu);
    CHECK(cpu != &g_cpu);
    CHECK(cpu->gpr[1] == g_parkSp);
    OsHostCall::NotifyGuestRamDmaWrite(kOutput, 16);
    OsHostCall::NotifyGuestRamDmaWrite(kOutput + 16, 16);
    g_callEntered.store(true);
    while (!g_releaseCall.load()) std::this_thread::yield();
    cpu->gpr[3] = kExitValue;
}

bool g_cancelledCall = false;

void HostCaller(CpuContext* cpu)
{
    g_parkSp = cpu->gpr[1];
    CHECK(!OsHostCall::Run(cpu, kEntry, HostEntry, 512));
    CHECK(cpu->gpr[1] == g_parkSp);
    Memory::Write32(kWorker + 0x304, g_parkSp);
    Memory::Write32(kWorker + 0x308, g_parkSp - 4096);
    int result = 0;
    auto entry = [&result](CpuContext* worker) {
        HostEntry(worker);
        result = 42;
    };
    auto cancel = [&result] {
        CHECK(result == 42 && std::this_thread::get_id() == g_guestId);
        CHECK(!g_cancelledCall);
        g_cancelledCall = true;
    };
    CHECK(OsHostCall::Run(cpu, kEntry, entry, 512, cancel));
    CHECK(result == 42);
    CHECK(cpu->gpr[1] == g_parkSp);
    CHECK(cpu->gpr[3] == kExitValue);
    CHECK(g_dmaBytes == 32);
    g_stage = 1;
}

void TestHostCallStackBoundary()
{
    Fixture fixture;
    constexpr uint32_t sp = 0x80007ff8;
    g_cpu.gpr[1] = sp;
    Memory::Write32(kMain + kThreadStackBaseOffset, sp + 8);
    Memory::Write32(kMain + kThreadStackEndOffset, sp - 0xa00);
    for (uint32_t reserve : {0x200u, 0xffffffffu}) {
        CHECK(!OsHostCall::Run(&g_cpu, kEntry, [](CpuContext*) { std::abort(); }, reserve));
        CHECK(g_cpu.gpr[1] == sp && Memory::Read32(kMain + kThreadSuspendOffset) == 0);
    }
}

void TestHostCallUnwind()
{
    Fixture fixture;
    struct Interrupted {};
    g_releaseCall.store(false);
    Register(kCallback, [](CpuContext*) {
        g_releaseCall.store(true);
        throw Interrupted{};
    });
    Memory::Write32(kSwitchThreadCallbackPtrAddr, kCallback);
    Memory::Write32(kMain + kThreadStackBaseOffset, g_cpu.gpr[1]);
    Memory::Write32(kMain + kThreadStackEndOffset, g_cpu.gpr[1] - 4096);
    int result = 0;
    int cancelled = 0;
    try {
        OsHostCall::Run(&g_cpu, kEntry, [&](CpuContext*) {
            while (!g_releaseCall.load()) std::this_thread::yield();
            result = 42;
        }, 0, [&] {
            CHECK(result == 42);
            ++cancelled;
        });
        CHECK(false);
    } catch (const Interrupted&) {
        CHECK(cancelled == 1);
    }
}

void TestHostCall(bool cancel, bool shutdown = false)
{
    Fixture fixture;
    g_guestId = std::this_thread::get_id();
    g_callEntered.store(false);
    g_cancelledCall = false;
    g_releaseCall.store(false);
    g_dmaBytes = 0;
    Register(kEntry, HostCaller);
    Create(kWorker, kEntry, 0, 3);
    Enqueue(kMain);
    Switch(kWorker, &g_cpu);
    while (!g_callEntered.load()) std::this_thread::yield();
    CHECK(g_stage == 0 && g_dmaBytes == 0);
    CHECK(Memory::Read32(kWorker + kThreadSuspendOffset) == 1);
    OsHostCall::OnPresent();
    CHECK(OsHostCall::WaitForPendingCompletion());
    if (shutdown) {
        std::thread release([] {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            g_releaseCall.store(true);
        });
        OsHostCall::Shutdown();
        release.join();
        CHECK(g_cancelledCall);
    } else {
        g_releaseCall.store(true);
    }
    if (cancel) {
        g_cpu.gpr[3] = kWorker;
        OSCancelThread_HLE(&g_cpu);
        CHECK(g_stage == 0);
    } else {
        while (!g_stage) {
            OsHostCall::ResumeCompleted(&g_cpu);
            std::this_thread::yield();
        }
    }
    CHECK(Manager::IsTerminated(kWorker));
    CHECK(g_dmaBytes == 32);
    CHECK(g_cancelledCall == cancel);
    CHECK(!OsHostCall::WaitForPendingCompletion());
    CHECK(g_cpu.gpr[1] == 0x80100000);
    g_parkSp = 0;
}

void ScratchWorker(CpuContext* cpu)
{
    CHECK(cpu == &GetPersistentCpuContext());
    CHECK(TryGetCpuContext() == cpu);
    CHECK(cpu->gpr[3] == 73);
    CHECK(cpu->hid0 == 0x8000 && cpu->hid1 == 0x100 && cpu->hid2 == 0xb00f0000);
    CHECK(OS_HLE_InterruptsEnabled());
    CHECK((Memory::Read16(kWorker + 0x1a2) & 2) != 0);
    cpu->gpr[29] = 0xabcdef29;
    cpu->fpscr = 4;
    MkwApplyHostNiMode(cpu->fpscr);
    {
        CpuContext scratch = *cpu;
        scratch.gpr[29] = 0xcafe0029;
        scratch.hid0 = 0xc000;
        scratch.hid1 = 0x200;
        scratch.hid2 = 0xa00f0000;
        scratch.fpscr = 0;
        CpuContextScope scope(&scratch);
        OS__DisableInterrupts();
        Switch(kMain, &scratch);
        CHECK(TryGetCpuContext() == &scratch);
        CHECK(scratch.gpr[29] == 0xcafe0029);
        CHECK(scratch.hid2 == 0 && cpu->hid2 == 0);
        CHECK(cpu->gpr[29] == 0xabcdef29);
        CHECK(!OS_HLE_InterruptsEnabled());
        CHECK(!g_mkwHostNiActive);
        scratch.gpr[31] = 0xfeed0031;
        CHECK(TryGetCpuContext()->gpr[31] == 0xfeed0031);
    }
    CHECK(TryGetCpuContext() == cpu);
    CHECK(g_mkwHostNiActive);
    cpu->gpr[3] = kExitValue;
}

void TestNestedScratch()
{
    Fixture fixture;
    Register(kEntry, ScratchWorker);
    Create(kWorker, kEntry, 73, 3);
    g_cpu.hid0 = 0x8000;
    g_cpu.hid1 = 0x100;
    g_cpu.hid2 = 0xb00f0000;
    {
        CpuContext outer = g_cpu;
        outer.gpr[29] = 0xaaaa0029;
        outer.fpscr = 4;
        CpuContextScope outerScope(&outer);
        {
            CpuContext inner = outer;
            inner.gpr[29] = 0xbbbb0029;
            inner.fpscr = 0;
            CpuContextScope innerScope(&inner);
            OS__DisableInterrupts();
            Switch(kWorker, &inner);
            CHECK(TryGetCpuContext() == &inner);
            CHECK(inner.gpr[29] == 0xbbbb0029);
            CHECK(inner.hid0 == 0xc000 && g_cpu.hid1 == 0x200);
            CHECK(inner.hid2 == 0xa00f0000 && g_cpu.hid2 == 0xa00f0000);
            CHECK(g_cpu.gpr[29] == 0x29292929);
            CHECK(g_cpu.gpr[31] == 0x31313131);
            CHECK(!OS_HLE_InterruptsEnabled());
            CHECK((Memory::Read16(kMain + 0x1a2) & 2) == 0);
            CHECK(!g_mkwHostNiActive);
        }
        CHECK(TryGetCpuContext() == &outer);
        CHECK(outer.gpr[29] == 0xaaaa0029);
        CHECK(g_mkwHostNiActive);
    }
    CHECK(TryGetCpuContext() == &g_cpu);
    CHECK(!g_mkwHostNiActive);
    OS__RestoreInterrupts(1);
    g_cpu.hid2 = 0;
    Enqueue(kMain);
    Switch(kWorker, &g_cpu);
    CHECK(TryGetCpuContext() == &g_cpu);
    CHECK(g_cpu.gpr[29] == 0x29292929);
    CHECK(OS_HLE_InterruptsEnabled());
    CHECK(!g_mkwHostNiActive);
    CHECK(Manager::IsTerminated(kWorker));
    CHECK(g_liveStacks.empty());
}

void SwitchCallback(CpuContext* cpu)
{
    CHECK(cpu != &GetPersistentCpuContext());
    CHECK(TryGetCpuContext() == cpu);
    CHECK(cpu->gpr[3] == kWorker || cpu->gpr[3] == kOther);
    CHECK(cpu->gpr[4] == kOther || cpu->gpr[4] == kMain);
    cpu->gpr[3] = 0xcccc0003;
    cpu->gpr[4] = 0xcccc0004;
    cpu->gpr[29] = 0xcccc0029;
    cpu->gpr[31] = 0xcccc0031;
    cpu->fpscr = 4;
    MkwApplyHostNiMode(4);
}

void ReturningWorker(CpuContext* cpu)
{
    CHECK(TryGetCpuContext() == &GetPersistentCpuContext());
    CHECK(cpu->gpr[3] == 41);
    CHECK(OS_HLE_InterruptsEnabled());
    cpu->gpr[29] = 0x11110029;
    g_stage = 1;
    cpu->gpr[3] = kExitValue;
}

void FollowingWorker(CpuContext* cpu)
{
    CHECK(g_stage == 1);
    CHECK(Manager::IsTerminated(kWorker));
    CHECK(Memory::Read32(kWorker + kThreadExitValueOffset) == kExitValue);
    CHECK(Memory::Read32(kMutex + kMutexOwnerOffset) == 0);
    CHECK(Memory::Read32(kMutex + kMutexCountOffset) == 0);
    CHECK(Memory::Read16(kJoiner + kThreadStateOffset) == kThreadStateReady);
    CHECK(Memory::Read16(kMutexWaiter + kThreadStateOffset) == kThreadStateReady);
    CHECK(Memory::Read16(kMain + kThreadStateOffset) == kThreadStateWaiting);
    CHECK(!OS_HLE_InterruptsEnabled());
    CHECK(!g_mkwHostNiActive);
    CHECK(cpu->gpr[29] != 0xcccc0029);
    g_stage = 2;
    Enqueue(kMain);
    cpu->gpr[3] = 0x55;
}

void TestExitSchedulingAndCleanup()
{
    Fixture fixture;
    Register(kEntry, ReturningWorker);
    Register(kOtherEntry, FollowingWorker);
    Register(kCallback, SwitchCallback);
    Memory::Write32(kSwitchThreadCallbackPtrAddr, kCallback);
    Create(kWorker, kEntry, 41, 3);
    Create(kOther, kOtherEntry, 0, 5, 0x1032);
    SeedThread(kJoiner, 8);
    SeedThread(kMutexWaiter, 8);
    WaitOn(kJoiner, kWorker + kThreadJoinQueueOffset);
    WaitOn(kMutexWaiter, kMutex);
    Memory::Write32(kMutex + kMutexOwnerOffset, kWorker);
    Memory::Write32(kMutex + kMutexCountOffset, 2);
    Memory::Write32(kWorker + kThreadMutexQueueOffset, kMutex);
    Memory::Write32(kWorker + kThreadMutexTailOffset, kMutex);
    Memory::Write16(kOther + kThreadAttrOffset, 1);
    Memory::Write32(kThreadListHeadAddr, kMain);
    Memory::Write32(kThreadListTailAddr, kOther);
    Memory::Write32(kMain + kThreadListNextOffset, kWorker);
    Memory::Write32(kWorker + kThreadListPrevOffset, kMain);
    Memory::Write32(kWorker + kThreadListNextOffset, kOther);
    Memory::Write32(kOther + kThreadListPrevOffset, kWorker);
    Memory::Write16(kMain + kThreadStateOffset, kThreadStateWaiting);
    Enqueue(kOther);
    Switch(kWorker, &g_cpu);
    CHECK(g_stage == 2);
    CHECK(g_unlockCalls == 2);
    CHECK(Memory::Read16(kOther + kThreadStateOffset) == 0);
    CHECK(Memory::Read32(kThreadListTailAddr) == kWorker);
    CHECK(Memory::Read32(kWorker + kThreadListNextOffset) == 0);
    CHECK(g_cpu.gpr[29] == 0x29292929);
    CHECK(g_cpu.gpr[31] == 0x31313131);
    CHECK(TryGetCpuContext() == &g_cpu);
    CHECK(OS_HLE_InterruptsEnabled());
    CHECK(!g_mkwHostNiActive);
    CHECK(g_liveStacks.empty());
    g_cpu.gpr[3] = kWorker;
    g_cpu.gpr[4] = kOutput;
    OSJoinThread_HLE(&g_cpu);
    CHECK(g_cpu.gpr[3] == 1);
    CHECK(Memory::Read32(kOutput) == kExitValue);
    CHECK(Memory::Read16(kWorker + kThreadStateOffset) == 0);
}

void FirstMutexWaiter(CpuContext* cpu)
{
    CHECK(Memory::Read32(kSchedulerIdleFlagAddr) == 0);
    CHECK(Memory::Read32(kMutex + kMutexOwnerOffset) == 0);
    CHECK(Memory::Read32(kSecondMutex + kMutexOwnerOffset) == kWorker);
    CHECK(Memory::Read32(kWorker + kThreadMutexQueueOffset) == kSecondMutex);
    CHECK(Memory::Read32(kWorker + kThreadJoinQueueOffset) == kJoiner);
    CHECK(Memory::Read16(kJoiner + kThreadStateOffset) == kThreadStateWaiting);
    CHECK(Memory::Read16(kMutexWaiter + kThreadStateOffset) == kThreadStateWaiting);
    CHECK(Manager::IsTerminated(kWorker));
    CHECK(g_stage == 1);
    ++g_stage;
    if (cpu->gpr[3] == 0) Enqueue(kMain);
    cpu->gpr[3] = kExitValue;
}

void SeedCleanupWaiters(bool cancelOther)
{
    Register(kEntry, ReturningWorker);
    Register(kOtherEntry, FirstMutexWaiter);
    Create(kWorker, kEntry, 41, 3);
    Create(kOther, kOtherEntry, cancelOther ? 1 : 0, 1);
    SeedThread(kJoiner, 2);
    SeedThread(kMutexWaiter, 4);
    WaitOn(kOther, kMutex);
    WaitOn(kMutexWaiter, kSecondMutex);
    WaitOn(kJoiner, kWorker + kThreadJoinQueueOffset);
    for (uint32_t thread : {kOther, kJoiner, kMutexWaiter}) {
        Memory::Write32(thread + kThreadSuspendOffset, 0);
    }
    Memory::Write32(kMutex + kMutexOwnerOffset, kWorker);
    Memory::Write32(kMutex + kMutexCountOffset, 1);
    Memory::Write32(kMutex + kMutexThreadNextOffset, kSecondMutex);
    Memory::Write32(kSecondMutex + kMutexOwnerOffset, kWorker);
    Memory::Write32(kSecondMutex + kMutexCountOffset, 1);
    Memory::Write32(kSecondMutex + kMutexThreadPrevOffset, kMutex);
    Memory::Write32(kWorker + kThreadMutexQueueOffset, kMutex);
    Memory::Write32(kWorker + kThreadMutexTailOffset, kSecondMutex);
}

void TestExitPreemptsAtFirstWakeup()
{
    Fixture fixture;
    SeedCleanupWaiters(false);
    Memory::Write16(kMain + kThreadStateOffset, kThreadStateWaiting);
    Switch(kWorker, &g_cpu);
    CHECK(g_stage == 2);
    CHECK(g_unlockCalls == 2);
    CHECK(Memory::Read32(kWorker + kThreadExitValueOffset) == kExitValue);
    CHECK(Memory::Read32(kSecondMutex + kMutexOwnerOffset) == kWorker);
    CHECK(Memory::Read16(kJoiner + kThreadStateOffset) == kThreadStateWaiting);
    CHECK(Memory::Read16(kMutexWaiter + kThreadStateOffset) == kThreadStateWaiting);
    CHECK(g_liveStacks.empty());
}

void TestCancelOtherPreemptsDuringCleanup()
{
    Fixture fixture;
    SeedCleanupWaiters(true);
    Memory::Write32(kJoiner + kThreadSuspendOffset, 1);
    Memory::Write32(kMutexWaiter + kThreadSuspendOffset, 1);
    Memory::Write32(kWorker + kThreadSuspendOffset, 1);
    Memory::Write32(kWorker + kThreadExitValueOffset, 0x5678);
    g_stage = 1;
    g_cpu.gpr[3] = kWorker;
    OSCancelThread_HLE(&g_cpu);
    CHECK(g_stage == 2);
    CHECK(g_unlockCalls == 2);
    CHECK(Memory::Read32(kSecondMutex + kMutexOwnerOffset) == 0);
    CHECK(Memory::Read32(kWorker + kThreadMutexQueueOffset) == 0);
    CHECK(Memory::Read32(kWorker + kThreadJoinQueueOffset) == 0);
    CHECK(Memory::Read32(kWorker + kThreadExitValueOffset) == 0x5678);
    CHECK(Memory::Read16(kJoiner + kThreadStateOffset) == kThreadStateReady);
    CHECK(Memory::Read16(kMutexWaiter + kThreadStateOffset) == kThreadStateReady);
    CHECK(Manager::GetCurrentGuestThread() == kMain);
    CHECK(OS_HLE_InterruptsEnabled());
    CHECK(g_liveStacks.empty());
}

void TestCancelMutexWaiter()
{
    Fixture fixture;
    SeedThread(kWorker, 8);
    SeedThread(kMutexWaiter, 2);
    WaitOn(kMutexWaiter, kMutex);
    WaitOn(kWorker, kSecondMutex);
    Memory::Write32(kMutexWaiter + kThreadSuspendOffset, 0);
    Memory::Write32(kWorker + kThreadSuspendOffset, 0);
    Memory::Write32(kMutexWaiter + kThreadMutexOffset, kMutex);
    Memory::Write32(kWorker + kThreadMutexOffset, kSecondMutex);
    Memory::Write32(kMutex + kMutexOwnerOffset, kWorker);
    Memory::Write32(kSecondMutex + kMutexOwnerOffset, kMain);
    Memory::Write32(kWorker + kThreadMutexQueueOffset, kMutex);
    Memory::Write32(kMain + kThreadMutexQueueOffset, kSecondMutex);
    Memory::Write32(kWorker + kThreadPriorityOffset, 2);
    Memory::Write32(kMain + kThreadPriorityOffset, 2);

    g_cpu.gpr[3] = kMutexWaiter;
    OSCancelThread_HLE(&g_cpu);
    CHECK(Memory::Read32(kMutex) == 0);
    CHECK(Memory::Read32(kSecondMutex) == kWorker);
    CHECK(Memory::Read32(kWorker + kThreadPriorityOffset) == 8);
    CHECK(Memory::Read32(kMain + kThreadPriorityOffset) == 8);
}

void TestCancelSleepingThread()
{
    Fixture fixture;
    SeedThread(kWorker, 3);
    Memory::Write32(kWorker + kThreadSuspendOffset, 1);
    g_sleepTimer = g_outstandingPark = kWorker;
    g_cpu.gpr[3] = kWorker;
    OSCancelThread_HLE(&g_cpu);
    CHECK(g_sleepTimer == 0 && g_outstandingPark == 0);
    CHECK(Memory::Read16(kWorker + kThreadStateOffset) == kThreadStateMoribund);
}

void TestJoinRechecksActiveList()
{
    Fixture fixture;
    SeedThread(kWorker, 3);
    Memory::Write32(kThreadListHeadAddr, kMain);
    Memory::Write32(kThreadListTailAddr, kWorker);
    Memory::Write32(kMain + kThreadListNextOffset, kWorker);
    Memory::Write32(kWorker + kThreadListPrevOffset, kMain);
    g_onSleep = [](CpuContext* cpu) {
        CHECK(cpu->gpr[3] == kWorker + kThreadJoinQueueOffset);
        CHECK(!OS_HLE_InterruptsEnabled());
        // storage was released and reused while the joiner slept
        Memory::Write32(kThreadListTailAddr, kMain);
        Memory::Write32(kMain + kThreadListNextOffset, 0);
        Memory::Write32(kWorker + kThreadListPrevOffset, 0);
        Memory::Write16(kWorker + kThreadStateOffset, kThreadStateMoribund);
        Memory::Write32(kWorker + kThreadExitValueOffset, kExitValue);
    };
    g_cpu.gpr[3] = kWorker;
    g_cpu.gpr[4] = kOutput;
    OSJoinThread_HLE(&g_cpu);
    g_onSleep = nullptr;
    CHECK(!g_cpu.gpr[3] && !Memory::Read32(kOutput));
    CHECK(Memory::Read32(kThreadListHeadAddr) == kMain && Memory::Read32(kThreadListTailAddr) == kMain);
    CHECK(OS_HLE_InterruptsEnabled());
}

void TestWakeAllWaiters()
{
    Fixture fixture;
    constexpr uint32_t first = 0x80110000;
    constexpr uint32_t stride = 0x400;
    constexpr uint32_t last = first + 256 * stride;
    for (uint32_t thread = first; thread <= last; thread += stride) {
        Memory::Write16(thread + kThreadStateOffset, kThreadStateWaiting);
        Memory::Write32(thread + kThreadSuspendOffset, 1);
        Memory::Write32(thread + kThreadQueueOffset, kMutex);
        Memory::Write32(thread + kThreadPrevOffset, thread == first ? 0 : thread - stride);
        Memory::Write32(thread + kThreadNextOffset, thread == last ? 0 : thread + stride);
    }
    Memory::Write32(kMutex, first);
    Memory::Write32(kMutex + 4, last);
    g_cpu.gpr[3] = kMutex;
    OSWakeupThread_HLE(&g_cpu);
    CHECK(!Memory::Read32(kMutex) && !Memory::Read32(kMutex + 4));
    CHECK(Memory::Read16(last + kThreadStateOffset) == kThreadStateReady);
    CHECK(!Memory::Read32(kSchedulerPendingFlagAddr));

    WaitOn(kWorker, kMutex);
    Memory::Write32(kWorker + kThreadNextOffset, kWorker);
    g_cpu.gpr[3] = kMutex;
    OSWakeupThread_HLE(&g_cpu);
    CHECK(!Memory::Read32(kMutex) && !Memory::Read32(kMutex + 4));
}

void TestMutexPollWakesRetraceWaiter()
{
    Fixture fixture;
    Register(kEntry, ReturningWorker);
    Create(kWorker, kEntry, 41, 3);
    WaitOn(kWorker, kSecondMutex);
    Memory::Write32(kWorker + kThreadSuspendOffset, 0);
    auto poll = [] {
        for (int i = 0; i < 4096 && !g_stage; ++i) {
            g_cpu.gpr[3] = kMutex;
            OSLockMutex_HLE(&g_cpu);
            g_cpu.gpr[3] = kMutex;
            OSUnlockMutex_HLE(&g_cpu);
        }
    };
    OS__DisableInterrupts();
    poll();
    CHECK(!g_stage && !OS_HLE_InterruptsEnabled());
    OS__RestoreInterrupts(1);
    Memory::Write32(kSchedulerIdleFlagAddr, 1);
    poll();
    Memory::Write32(kSchedulerIdleFlagAddr, 0);
    g_advancingRetrace = true;
    poll();
    g_advancingRetrace = false;
    CHECK(!g_stage && Memory::Read32(kSecondMutex) == kWorker);
    poll();
    CHECK(g_stage == 1 && Manager::GetCurrentGuestThread() == kMain);
    CHECK(g_cpu.gpr[29] == 0x29292929 && OS_HLE_InterruptsEnabled());
}

void TestEmptyWakeupHonorsPendingSwitch(int32_t enabledCount)
{
    Fixture fixture;
    Register(kEntry, ReturningWorker);
    Create(kWorker, kEntry, 41, 3);
    WaitOn(kWorker, kMutex);
    Memory::Write32(kWorker + kThreadSuspendOffset, 0);
    OS_HLE_WakeupThreadNoReschedule(&g_cpu, kMutex);
    CHECK(g_stage == 0 && Memory::Read32(kMutex) == 0);
    Memory::Write32(kSchedulerIdleFlagAddr, 1);
    g_cpu.gpr[3] = kMutex;
    OSWakeupThread_HLE(&g_cpu);
    CHECK(g_stage == 0 && Memory::Read32(kSchedulerReschedCounterAddr) == 1);
    Memory::Write32(kSchedulerIdleFlagAddr, static_cast<uint32_t>(enabledCount));
    g_advancingRetrace = true;
    g_cpu.gpr[3] = kMutex;
    OSWakeupThread_HLE(&g_cpu);
    CHECK(g_stage == 0 && Memory::Read32(kSchedulerReschedCounterAddr) == 1);
    g_advancingRetrace = false;
    g_cpu.gpr[3] = kMutex;
    OSWakeupThread_HLE(&g_cpu);
    CHECK(g_stage == 1);
    CHECK(Manager::GetCurrentGuestThread() == kMain);
    CHECK(OS_HLE_InterruptsEnabled());
}

void TestIdleSwitchCallback()
{
    Fixture fixture;
    Register(kCallback, [](CpuContext* cpu) {
        CHECK(cpu->gpr[3] == Memory::Read32(kOSRunningContextAddr));
        if (g_stage == 0) {
            CHECK(cpu->gpr[3] == kMain && cpu->gpr[4] == 0);
            Enqueue(kMain);
        } else {
            CHECK(cpu->gpr[3] == 0 && cpu->gpr[4] == kMain);
        }
        ++g_stage;
    });
    Memory::Write32(kSwitchThreadCallbackPtrAddr, kCallback);
    Memory::Write16(kMain + kThreadStateOffset, kThreadStateWaiting);
    const auto level = OS__DisableInterrupts();
    SelectThread_HLE(&g_cpu);
    OS__RestoreInterrupts(level);
    CHECK(g_stage == 2);
    CHECK(Memory::Read32(kOSRunningContextAddr) == kMain);
}

void ExplicitExit(CpuContext* cpu)
{
    cpu->gpr[3] = kExitValue;
    OSExitThread_HLE(cpu);
    CHECK(false);
}

void TestRepeatedExplicitExits()
{
    Fixture fixture;
    Register(kEntry, ExplicitExit);
    const size_t before = g_destroyed;
    for (int i = 0; i < 32; ++i) {
        Create(kWorker, kEntry, 0, 3);
        Enqueue(kMain);
        Switch(kWorker, &g_cpu);
        CHECK(g_liveStacks.empty());
        CHECK(g_destroyed == before + i + 1);
        CHECK(Manager::IsTerminated(kWorker));
        CHECK(Manager::GetFiber(kWorker)->fiber == nullptr);
        CHECK(Memory::Read32(kWorker + kThreadExitValueOffset) == kExitValue);
    }
}

void TestInactiveReplacementAndCancel()
{
    Fixture fixture;
    Register(kEntry, ExplicitExit);
    const size_t before = g_destroyed;
    Create(kWorker, kEntry, 0, 3);
    const auto originalGeneration = Manager::GetThreadGeneration(kWorker);
    CHECK(Manager::CreateGuestFiber(kWorker, kEntry, 0, 0x80101000));
    const auto replacedGeneration = Manager::GetThreadGeneration(kWorker);
    CHECK(replacedGeneration != originalGeneration);
    CHECK(g_destroyed == before + 1);
    CHECK(g_liveStacks.size() == 1);
    Memory::Write32(kSchedulerIdleFlagAddr, 3);
    g_cpu.gpr[3] = kWorker;
    OSCancelThread_HLE(&g_cpu);
    CHECK(g_destroyed == before + 2);
    CHECK(g_liveStacks.empty());
    CHECK(Manager::IsTerminated(kWorker));
    CHECK(Manager::GetThreadGeneration(kWorker) != replacedGeneration);
    CHECK(Memory::Read32(kSchedulerIdleFlagAddr) == 3);
    CHECK(Manager::GetCurrentGuestThread() == kMain);
}

void ExitInsideCallback(CpuContext* cpu)
{
    CpuContext scratch = *cpu;
    scratch.gpr[29] = 0xdead0029;
    scratch.gpr[3] = kExitValue;
    CpuContextScope scope(&scratch);
    OSExitThread_HLE(&scratch);
    CHECK(false);
}

void AfterCallbackOwnerExit(CpuContext* cpu)
{
    CHECK(g_liveStacks.size() == 1);
    CHECK(TryGetCpuContext() == cpu);
    CHECK(cpu == &GetPersistentCpuContext());
    CHECK(cpu->gpr[29] != 0xdead0029);
    TryGetCpuContext()->gpr[31] = 0x56780031;
    CHECK(cpu->gpr[31] == 0x56780031);
    g_stage = 1;
    Enqueue(kMain);
    cpu->gpr[3] = kExitValue;
}

void RecordNandCallback(CpuContext* cpu)
{
    CHECK(cpu->gpr[3] == 23 && cpu->gpr[4] == 42);
    CHECK(!NandProcessPendingCallbacks(cpu, 1));
    ++g_stage;
}

void TestNandSubmissionAndCompletion()
{
    Fixture fixture;
    Register(kCallback, [](CpuContext* cpu) {
        CHECK(cpu->gpr[4] == kObject);
        constexpr int32_t results[] = {-12, 17, -8};
        CHECK(g_stage < 3 && static_cast<int32_t>(cpu->gpr[3]) == results[g_stage]);
        ++g_stage;
    });
    for (int32_t result : {-12, 17, -8}) {
        CHECK(NandQueueCommandCallback(kCallback, result, kObject) == 0);
        CHECK(NandProcessPendingCallbacks(&g_cpu, 8));
        CHECK(!NandProcessPendingCallbacks(&g_cpu, 8));
    }
    CHECK(g_stage == 3);
    CHECK(NandQueueCommandCallback(0, -8, kObject) == -8);
    CHECK(NandQueueCommandCallback(kCallback, 0, 0) == -8);
    CHECK(!NandProcessPendingCallbacks(&g_cpu, 8));
}

void TestNandCommandReuse()
{
    Fixture fixture;
    Register(kCallback, [](CpuContext*) { CHECK(false); });
    Register(kCallback + 4, [](CpuContext* cpu) {
        CHECK(cpu->gpr[3] == 0 && cpu->gpr[4] == (g_stage == 0 ? kObject : kOutput));
        ++g_stage;
    });
    NandQueueCommandCallback(kCallback, 0, kObject);
    CHECK(Memory::Read32(kObject + 4) == kCallback);
    NandQueueCommandCallback(kCallback + 4, 17, kObject + 0x40000000u);
    NandQueueCommandCallback(kCallback + 4, 0, kObject);
    NandQueueCommandCallback(kCallback, 0, kOutput);
    Memory::Write32(kOutput + 4, 0);
    CHECK(NandProcessPendingCallbacks(&g_cpu, 8));
    CHECK(g_stage == 1);
    NandQueueIosCallback(kCallback + 4, 0, kOutput);
    CHECK(Memory::Read32(kOutput + 4) == 0);
    CHECK(NandProcessPendingCallbacks(&g_cpu, 8));
    CHECK(g_stage == 2);
    NandQueueCommandCallback(kCallback, -1, 0xfffffffcu);
    NandQueueCommandCallback(kCallback, -1, 0x80000000u + static_cast<uint32_t>(g_memory.size()) - 4);
    CHECK(!NandProcessPendingCallbacks(&g_cpu, 8));
}

void TestSupersededNandClose()
{
    Fixture fixture;
    Register(kCallback, [](CpuContext* cpu) {
        CHECK(cpu->gpr[3] == (g_stage == 0 ? 11u : 22u) && cpu->gpr[4] == kObject);
        ++g_stage;
    });
    constexpr uint32_t openFlag = kOutput + 0x8a;
    Memory::Write32(kOutput, 7);
    Memory::Write8(openFlag, 1);
    auto close = std::make_shared<NandCommit::Pending>();
    NandQueueCommitCallback(kCallback, kObject, close, kOutput, 2, 7);
    NandQueueIosCallback(kCallback, 11, kObject);
    NandQueueCommandCallback(kCallback, 22, kObject);
    CHECK(NandProcessPendingCallbacks(&g_cpu, 8));
    CHECK(g_stage == 2 && Memory::Read8(openFlag) == 1);
    close->done.store(true);
    CHECK(NandProcessPendingCallbacks(&g_cpu, 8));
    CHECK(g_stage == 2 && Memory::Read8(openFlag) == 2);

    for (uint32_t fd : {8u, 9u}) {
        Memory::Write32(kOutput, 8);
        Memory::Write8(openFlag, 1);
        close = std::make_shared<NandCommit::Pending>();
        NandQueueCommitCallback(kCallback, kObject, close, kOutput, 2, 8);
        Memory::Write32(kObject + 4, 0);
        Memory::Write32(kOutput, fd);
        close->done.store(true);
        CHECK(NandProcessPendingCallbacks(&g_cpu, 8));
        CHECK(g_stage == 2 && Memory::Read8(openFlag) == (fd == 8 ? 2 : 1));
    }
}

void TestYieldCompletesNandWrite()
{
    Fixture fixture;
    Register(kCallback, RecordNandCallback);
    NandQueueIosCallback(kCallback, 23, 42);
    OS__DisableInterrupts();
    OSYieldThread_HLE(&g_cpu);
    CHECK(!OS_HLE_InterruptsEnabled() && g_stage == 0);
    OS__RestoreInterrupts(1);
    OSYieldThread_HLE(&g_cpu);
    CHECK(OS_HLE_InterruptsEnabled() && g_stage == 1);
    CHECK(!NandProcessPendingCallbacks(&g_cpu, 1));
    CHECK(Manager::GetCurrentGuestThread() == kMain);
    CHECK(Memory::Read32(kSchedulerPendingFlagAddr) == 0);
    CHECK(g_cpu.gpr[31] == 0x31313131);
}

void DrainNandAndExit(CpuContext* cpu)
{
    NandProcessPendingCallbacks(cpu, 1);
    CHECK(false);
}

void DrainAfterOwnerExit(CpuContext* cpu)
{
    CHECK(NandProcessPendingCallbacks(cpu, 1));
    CHECK(g_stage == 1);
    CHECK(!NandProcessPendingCallbacks(cpu, 1));
    Enqueue(kMain);
}

void TestNandCallbackOwnerExit()
{
    Fixture fixture;
    Register(kEntry, DrainNandAndExit);
    Register(kOtherEntry, DrainAfterOwnerExit);
    Register(kCallback, ExitInsideCallback);
    Register(kCallback + 4, RecordNandCallback);
    NandQueueIosCallback(kCallback, 0, 0);
    NandQueueIosCallback(kCallback + 4, 23, 42);
    Create(kWorker, kEntry, 0, 3);
    Create(kOther, kOtherEntry, 0, 5);
    Memory::Write16(kMain + kThreadStateOffset, kThreadStateWaiting);
    Enqueue(kOther);
    Switch(kWorker, &g_cpu);
    CHECK(g_stage == 1 && g_liveStacks.empty());
}

void YieldNandCallback(CpuContext* cpu)
{
    CHECK(!NandProcessPendingCallbacks(cpu, 1));
    Switch(kMain, cpu);
    CHECK(!NandProcessPendingCallbacks(cpu, 1));
    CHECK(g_stage == 1);
    ++g_stage;
}

void DrainYieldingNand(CpuContext* cpu)
{
    CHECK(NandProcessPendingCallbacks(cpu, 1));
    CHECK(g_stage == 2);
    Enqueue(kMain);
}

void TestYieldingNandCallback()
{
    Fixture fixture;
    Register(kEntry, DrainYieldingNand);
    Register(kCallback, YieldNandCallback);
    Register(kCallback + 4, RecordNandCallback);
    NandQueueIosCallback(kCallback, 0, 0);
    NandQueueIosCallback(kCallback + 4, 23, 42);
    Create(kWorker, kEntry, 0, 3);
    Switch(kWorker, &g_cpu);
    CHECK(g_stage == 0);
    CHECK(NandProcessPendingCallbacks(&g_cpu, 1));
    CHECK(g_stage == 1);
    Switch(kWorker, &g_cpu);
    CHECK(g_stage == 2 && g_liveStacks.empty());
}

void TestCallbackOwnerExit()
{
    Fixture fixture;
    Register(kEntry, ExitInsideCallback);
    Register(kOtherEntry, AfterCallbackOwnerExit);
    Create(kWorker, kEntry, 0, 3);
    Create(kOther, kOtherEntry, 0, 5);
    Memory::Write16(kMain + kThreadStateOffset, kThreadStateWaiting);
    Enqueue(kOther);
    Switch(kWorker, &g_cpu);
    CHECK(g_stage == 1);
    CHECK(TryGetCpuContext() == &g_cpu);
    CHECK(g_cpu.gpr[29] == 0x29292929);
    CHECK(g_cpu.gpr[31] == 0x31313131);
    CHECK(g_liveStacks.empty());
}

void Replacement(CpuContext* cpu)
{
    CHECK(cpu->gpr[3] == 91);
    CHECK(TryGetCpuContext() == &GetPersistentCpuContext());
    g_stage = 2;
    cpu->gpr[3] = kExitValue;
}

void ReusingWorker(CpuContext* cpu)
{
    CHECK(Manager::CreateGuestFiber(kWorker, kOtherEntry, 91, 0x80101000));
    CHECK(!g_liveStacks.empty());
    CHECK(!Manager::IsTerminated(kWorker));
    CHECK(Manager::GetFiber(kWorker)->cpuContext.gpr[3] == 91);
    g_stage = 1;
    cpu->gpr[29] = 0xdead0029;
    if (!g_reuseReturns) {
        Switch(kMain, cpu);
        CHECK(false);
    }
}

void TestActiveReuse(bool returnFromEntry)
{
    Fixture fixture;
    g_reuseReturns = returnFromEntry;
    Register(kEntry, ReusingWorker);
    Register(kOtherEntry, Replacement);
    Create(kWorker, kEntry, 0, 3);
    const size_t before = g_destroyed;
    Switch(kWorker, &g_cpu);
    CHECK(g_stage == 1);
    CHECK(g_destroyed == before + 1);
    CHECK(!Manager::IsTerminated(kWorker));
    CHECK(Manager::GetFiber(kWorker)->cpuContext.gpr[3] == 91);
    CHECK(Manager::GetFiber(kWorker)->cpuContext.gpr[29] == 0);
    CHECK(g_cpu.gpr[29] == 0x29292929);
    SetIdentity(kMain);
    Enqueue(kMain);
    Switch(kWorker, &g_cpu);
    CHECK(g_stage == 2);
    CHECK(g_destroyed == before + 2);
    CHECK(g_liveStacks.empty());
}

void DeferredEntry(CpuContext* cpu)
{
    CHECK(cpu->hid2 == 0xb00f0000);
    cpu->hid2 = 0xa00f0000;
    CHECK(cpu == &GetPersistentCpuContext());
    CHECK(TryGetCpuContext() == cpu);
    CHECK(cpu->gpr[3] == kObject);
    CHECK(OS_HLE_InterruptsEnabled());
    g_stage = 1;
    cpu->gpr[3] = kExitValue;
}

void TestDirectSchedulerYield()
{
    Fixture fixture;
    Register(GUEST_ADDRESS(EGG::Thread::Run), DeferredEntry);
    Create(kWorker, GUEST_ADDRESS(EGG::Thread::Run), kObject, 3);
    OS__DisableInterrupts();
    Switch(kWorker, &g_cpu);
    CHECK(g_stage == 0);
    CHECK(TryGetCpuContext() == &g_cpu);
    CHECK(g_cpu.gpr[29] == 0x29292929);
    CHECK(!OS_HLE_InterruptsEnabled());
    CHECK((Memory::Read16(kWorker + 0x1a2) & 2) != 0);
    Memory::Write32(kObject, kVtable);
    Memory::Write32(kVtable + 0xc, kEntry);
    SetIdentity(kMain);
    Enqueue(kMain);
    g_cpu.hid2 = 0xb00f0000;
    Switch(kWorker, &g_cpu);
    CHECK(g_cpu.hid2 == 0xa00f0000);
    CHECK(g_stage == 1);
    CHECK(!OS_HLE_InterruptsEnabled());
    CHECK(TryGetCpuContext() == &g_cpu);
    CHECK(g_liveStacks.empty());
}

// a game that switches its own contexts: each side saves one, then loads the other's
void SaveContext(GuestJumpFrame& frame, CpuContext* cpu, uint32_t context, uint32_t resumeAt)
{
    cpu->gpr[3] = context;
    cpu->lr = resumeAt;
    Memory::Write32(context + 0x198, resumeAt);
    Memory::Write32(context + 0x4, cpu->gpr[1]);
    frame.MarkContext(cpu);
}

void LoadContext(GuestJumpFrame& frame, CpuContext* cpu, uint32_t context)
{
    try {
        cpu->lr = cpu->srr0 = Memory::Read32(context + 0x198);
        cpu->gpr[1] = Memory::Read32(context + 0x4);
        ResumeGuestContext(cpu, context);
        CHECK(false);
    } catch (const GuestJump& jump) {
        frame.Land(jump, cpu);
    }
    CHECK(frame.TakeLanding(cpu, kOtherEntry));
}

void ContextSwitchEntry(CpuContext* cpu)
{
    for (;;) {
        ++g_stage;
        const uint32_t stack = cpu->gpr[1];
        cpu->fpr[14].d = -1.0;
        GuestJumpFrame frame;
        SaveContext(frame, cpu, kSecondMutex, kCallback);
        LoadContext(frame, cpu, kMutex);
        CHECK(cpu->gpr[1] == stack && cpu->lr == kCallback && cpu->fpr[14].d == -1.0);
    }
}

void TestGameContextSwitch()
{
    Fixture fixture;
    Register(kOtherEntry, ContextSwitchEntry);
    const uint32_t stack = g_cpu.gpr[1];
    g_cpu.srr0 = kOtherEntry;
    // nothing saved yet, so the caller keeps its stack
    ResumeGuestContext(&g_cpu, kSecondMutex);
    Memory::Write32(kSecondMutex + 0x198, kOtherEntry);
    Memory::Write32(kSecondMutex + 0x4, stack - 0x1000);
    g_cpu.fpr[14].d = 2.0;
    for (int round = 1; round <= 3; ++round) {
        GuestJumpFrame frame;
        SaveContext(frame, &g_cpu, kMutex, kEntry);
        LoadContext(frame, &g_cpu, kSecondMutex);
        CHECK(g_stage == round);
        CHECK(g_cpu.gpr[1] == stack && g_cpu.lr == kEntry && g_cpu.fpr[14].d == 2.0);
        CHECK(TryGetCpuContext() == &g_cpu);
    }
}

void SaveJump(GuestJumpFrame& frame, CpuContext* cpu, uint32_t buffer, uint32_t pc)
{
    cpu->gpr[3] = buffer;
    cpu->lr = pc;
    frame.Mark(cpu);
    Memory::Write32(buffer, pc);
    Memory::Write32(buffer + 8, cpu->gpr[1]);
    cpu->gpr[3] = 0;
}

void LoadJump(CpuContext* cpu, uint32_t buffer, GuestJumpFrame* frame)
{
    cpu->lr = Memory::Read32(buffer);
    cpu->gpr[1] = Memory::Read32(buffer + 8);
    cpu->gpr[3] = 1;
    ResumeGuestJump(cpu, buffer, frame);
}

constexpr uint32_t kCoroutineSp = 0x800fdff8;

void CoroutineEntry(CpuContext* cpu)
{
    GuestJumpFrame unrelated;
    CHECK(!unrelated.TakeLanding(cpu, kOtherEntry));
    GuestJumpFrame frame;
    if (!frame.TakeLanding(cpu, kEntry)) {
        CHECK(g_stage == 0);
        SaveJump(frame, cpu, kOutput, kEntry + 4);
        Memory::Write32(kOutput + 8, kCoroutineSp);
        SaveJump(frame, cpu, kObject, kEntry + 8);
        Memory::Write32(kObject + 8, kCoroutineSp);
        ++g_stage;
        return;
    }

    CHECK(!frame.TakeLanding(cpu, kEntry));
    CHECK(cpu->gpr[1] == kCoroutineSp && cpu->gpr[3] == 1);
    if (cpu->lr == kEntry + 4) {
        CHECK(g_stage == 1);
        ++g_stage;
        SaveJump(frame, cpu, kOutput, kEntry + 12);
        LoadJump(cpu, kMutex, &frame);
        CHECK(frame.TakeLanding(cpu, kEntry));
        CHECK(g_stage == 2 && cpu->lr == kEntry + 12 && cpu->gpr[1] == kCoroutineSp);
    } else {
        CHECK(g_stage == 3 && cpu->lr == kEntry + 8);
    }
    ++g_stage;
    LoadJump(cpu, kMutex, &frame);
    CHECK(false);
}

void TestSetjmpCoroutine()
{
    Fixture fixture;
    Register(kEntry, CoroutineEntry);
    Register(kOtherEntry, [](CpuContext* cpu) {
        CHECK(g_stage == 4 && cpu->lr == kOtherEntry && cpu->gpr[1] == kCoroutineSp);
        ++g_stage;
        LoadJump(cpu, kMutex, nullptr);
        CHECK(false);
    });
    const uint32_t stack = g_cpu.gpr[1];
    InvokeIndirectCpu(kEntry, &g_cpu);
    CHECK(g_stage == 1);

    GuestJumpFrame scheduler;
    CHECK(!scheduler.TakeLanding(&g_cpu, kCallback));
    SaveJump(scheduler, &g_cpu, kMutex, kCallback + 4);
    auto resume = [&](uint32_t buffer, int stage) {
        LoadJump(&g_cpu, buffer, &scheduler);
        CHECK(scheduler.TakeLanding(&g_cpu, kCallback));
        CHECK(g_stage == stage && g_cpu.lr == kCallback + 4 && g_cpu.gpr[1] == stack);
    };
    resume(kOutput, 2);
    resume(kOutput, 3); // resume the live frame
    Memory::Write32(kOutput, kOtherEntry);
    resume(kObject, 4); // the second landing reuses the retired stack's guest sp
    resume(kOutput, 5); // a replaced pc enters an ordinary function
}

void DisabledSchedulerEntry(CpuContext* cpu)
{
    Memory::Write32(kSchedulerIdleFlagAddr, 1);
    cpu->gpr[3] = kExitValue;
}

void DisabledSchedulerExplicitEntry(CpuContext* cpu)
{
    DisabledSchedulerEntry(cpu);
    OSExitThread_HLE(cpu);
}

void TestDisabledSchedulerFallback(bool explicitExit)
{
    Fixture fixture;
    Register(kEntry, explicitExit ? DisabledSchedulerExplicitEntry : DisabledSchedulerEntry);
    Create(kWorker, kEntry, 0, 3);
    Switch(kWorker, &g_cpu);
    CHECK(g_unlockCalls == 1);
    CHECK(Manager::IsTerminated(kWorker));
    CHECK(Memory::Read32(kWorker + kThreadExitValueOffset) == kExitValue);
    CHECK(Memory::Read32(kOSRunningContextAddr) == 0);
    CHECK(Memory::Read32(kOSCurrentContextAddr) == 0);
    CHECK(TryGetCpuContext() == &g_cpu);
    CHECK(OS_HLE_InterruptsEnabled());
    CHECK(g_liveStacks.empty());
}

void TestNullAmbientAndSameFiber()
{
    Fixture fixture;
    Register(kEntry, ExplicitExit);
    Create(kWorker, kEntry, 0, 3, 0x1032);
    g_currentCpuContext = nullptr;
    MkwApplyHostNiMode(4);
    const uint32_t control = MkwGetHostFpControl();
    Manager::SwitchToThread(kMain, &g_cpu);
    CHECK(g_currentCpuContext == nullptr);
    CHECK(MkwGetHostFpControl() == control);
    Enqueue(kMain);
    Switch(kWorker, &g_cpu);
    CHECK(g_currentCpuContext == nullptr);
    CHECK(MkwGetHostFpControl() == control);
    CHECK(g_mkwHostNiActive);
    CHECK(OS_HLE_InterruptsEnabled());
    CHECK(g_liveStacks.empty());
}
} // namespace

namespace HostContext {
using Handle = void*;
using Entry = void (*)(void*);
bool InitializeScheduler(Handle* scheduler) { return FiberTestBackend::InitializeScheduler(scheduler); }
void ShutdownScheduler(Handle scheduler) { FiberTestBackend::ShutdownScheduler(scheduler); }
Handle Create(size_t size, Entry entry, void* argument)
{
    Handle handle = FiberTestBackend::Create(size, entry, argument);
    if (handle) {
        CHECK(g_liveStacks.insert(handle).second);
        ++g_created;
    }
    return handle;
}
bool IsCurrent(Handle handle) { return FiberTestBackend::IsCurrent(handle); }
void Destroy(Handle handle)
{
    CHECK(!IsCurrent(handle));
    CHECK(g_liveStacks.erase(handle) == 1);
    ++g_destroyed;
    FiberTestBackend::Destroy(handle);
}
void Switch(Handle target) { FiberTestBackend::Switch(target); }
} // namespace HostContext

CpuContext& GetPersistentCpuContext() { return g_cpu; }
const TranslatedFunctionInfo* TranslatedFunctionRegistry::FindByAddressPtr(uint32_t address)
{
    const auto it = g_entries.find(address);
    return it == g_entries.end() ? nullptr : &it->second;
}
void ReportMissingCpuTarget(uint32_t, CpuContext*) { std::abort(); }
void InvokeIndirectCpu(uint32_t address, CpuContext* cpu)
{
    const auto* info = TranslatedFunctionRegistry::FindByAddressPtr(address);
    CHECK(info != nullptr);
    if (TryGetCpuContext() == cpu) {
        info->entry(cpu);
    } else {
        CpuContextScope scope(cpu);
        info->entry(cpu);
    }
}
[[noreturn]] void InvokeIndirectJump(uint32_t, CpuContext*) { std::abort(); }
void ShowRuntimeFatalPopup(std::string_view, std::string_view) noexcept { std::abort(); }

Memory::AccessViolation::AccessViolation(uint32_t address, size_t length, std::string_view reason)
    : std::runtime_error(std::string(reason)), address_(address), length_(length), reason_(reason) {}
bool Memory::Contains(uint32_t address, size_t length)
{
    address &= ~0x40000000u;
    return address >= 0x80000000 && address - 0x80000000 < g_memory.size() &&
           length <= g_memory.size() - (address - 0x80000000);
}
uint8_t* Memory::GetPointer(uint32_t address, size_t length)
{
    if (!Contains(address, length)) throw AccessViolation(address, length, "test memory bounds");
    return g_memory.data() + ((address & ~0x40000000u) - 0x80000000);
}
uint8_t* Memory::GetPointer(uint32_t address) { return GetPointer(address, 1); }
uint8_t MemoryInline::Read8Slow(uint32_t address) { return *Memory::GetPointer(address, 1); }
uint16_t MemoryInline::Read16Slow(uint32_t address)
{
    const uint8_t* p = Memory::GetPointer(address, 2);
    return static_cast<uint16_t>((p[0] << 8) | p[1]);
}
uint32_t MemoryInline::Read32Slow(uint32_t address)
{
    const uint8_t* p = Memory::GetPointer(address, 4);
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
}
void MemoryInline::Write8Slow(uint32_t address, uint8_t value) { *Memory::GetPointer(address, 1) = value; }
void MemoryInline::Write16Slow(uint32_t address, uint16_t value)
{
    uint8_t* p = Memory::GetPointer(address, 2);
    p[0] = static_cast<uint8_t>(value >> 8);
    p[1] = static_cast<uint8_t>(value);
}
void MemoryInline::Write32Slow(uint32_t address, uint32_t value)
{
    uint8_t* p = Memory::GetPointer(address, 4);
    p[0] = static_cast<uint8_t>(value >> 24);
    p[1] = static_cast<uint8_t>(value >> 16);
    p[2] = static_cast<uint8_t>(value >> 8);
    p[3] = static_cast<uint8_t>(value);
}

namespace OsHleInternal {
std::atomic<bool> g_interrupts_enabled{true};
bool ProcessSleepTimers(CpuContext* cpu)
{
    if (g_parkSp && Memory::Read32(kOSRunningContextAddr) == kWorker &&
        Memory::Read32(kWorker + kThreadSuspendOffset)) {
        CHECK(GetPersistentCpuContext().gpr[1] <= g_parkSp - 512);
        CHECK(TryGetCpuContext()->gpr[1] <= g_parkSp - 512);
    }
    OsHostCall::ResumeCompleted(cpu);
    return false;
}
bool ProcessAlarmQueue(CpuContext*, int) { return false; }
void CancelSleepTimer(uint32_t thread) { if (g_sleepTimer == thread) g_sleepTimer = 0; }
void ClearOutstandingPark(uint32_t thread) { if (g_outstandingPark == thread) g_outstandingPark = 0; }
} // namespace OsHleInternal

extern "C" void GxNotifyGuestCacheOp(uint32_t, uint32_t, bool) {}
extern "C" void GxNotifyGuestRamDmaWrite(uint32_t address, uint32_t size)
{
    CHECK(std::this_thread::get_id() == g_guestId);
    CHECK(address == kOutput);
    g_dmaBytes += size;
}

bool OS_HLE_InterruptsEnabled() noexcept { return g_interrupts_enabled.load(); }
void OS_HLE_RestoreInterruptMirror(bool enabled) noexcept { g_interrupts_enabled.store(enabled); }
extern "C" int32_t OS__RestoreInterrupts(int32_t level)
{
    const bool previous = g_interrupts_enabled.exchange(level != 0);
    const uint32_t current = Memory::Read32(kOSCurrentContextAddr);
    if (current != 0) {
        const uint16_t flags = Memory::Read16(current + 0x1a2);
        Memory::Write16(current + 0x1a2, static_cast<uint16_t>(level ? flags | 2 : flags & ~2));
    }
    return previous ? 1 : 0;
}
extern "C" int32_t OS__DisableInterrupts() { return OS__RestoreInterrupts(0); }
extern "C" int32_t OS__EnableInterrupts() { return OS__RestoreInterrupts(1); }
extern "C" void OS__SetCurrentContext(uint32_t context)
{
    Memory::Write32(kOSCurrentContextAddr, context);
}
extern "C" void OS__ClearContext(uint32_t context)
{
    Memory::Write16(context + 0x1a0, 0);
    Memory::Write16(context + 0x1a2, 0);
}
extern "C" [[noreturn]] void OS__LoadContext_HLE(CpuContext*) { std::abort(); }
extern "C" void OSSleepThread_HLE(CpuContext* cpu)
{
    CHECK(g_onSleep != nullptr);
    g_onSleep(cpu);
}

namespace GuestFunctions {
Entry BaseTranslation(uint32_t address)
{
    CHECK(address == GUEST_ADDRESS(OSSaveContext));
    return +[](CpuContext* cpu) { cpu->gpr[3] = 0; };
}
} // namespace GuestFunctions
extern "C" void OS_HLE_ProcessAlarmsDeferred(int limit)
{
    CHECK(OS_HLE_InterruptsEnabled());
    NandProcessPendingCallbacks(TryGetCpuContext(), limit);
}

void VI_HLE_ForceRetrace(CpuContext*) {}
void VI_HLE_PollRetrace(CpuContext*) {}
void VI_HLE_ProcessRetracesDeferred(int)
{
    CHECK(OS_HLE_InterruptsEnabled() && !g_advancingRetrace);
    CHECK(!Memory::Read32(kSchedulerIdleFlagAddr));
    CHECK(!Memory::Read32(kMutex + kMutexOwnerOffset));
    OS_HLE_WakeupThreadNoReschedule(&g_cpu, kSecondMutex);
}
void OS_HLE_RescheduleAfterWait()
{
    g_cpu.gpr[3] = 0;
    SelectThread_HLE(&g_cpu);
}
void VI_HLE_WaitForNextRetracePoll() { std::abort(); }
bool VI_HLE_IsAdvancingRetrace() { return g_advancingRetrace; }
void Audio_HLE_Poll(CpuContext*) {}
void Audio_HLE_PollDeferred() { CHECK(OS_HLE_InterruptsEnabled()); }

int main()
{
    const auto previousMainGeneration = Manager::GetThreadGeneration(kMain);
    TestNestedScratch();
    CHECK(Manager::GetThreadGeneration(kMain) != previousMainGeneration);
    TestExitSchedulingAndCleanup();
    TestExitPreemptsAtFirstWakeup();
    TestCancelOtherPreemptsDuringCleanup();
    TestCancelMutexWaiter();
    TestCancelSleepingThread();
    TestJoinRechecksActiveList();
    TestWakeAllWaiters();
    TestEmptyWakeupHonorsPendingSwitch(0);
    TestEmptyWakeupHonorsPendingSwitch(-1);
    TestMutexPollWakesRetraceWaiter();
    TestIdleSwitchCallback();
    TestRepeatedExplicitExits();
    TestInactiveReplacementAndCancel();
    TestCallbackOwnerExit();
    TestNandSubmissionAndCompletion();
    TestNandCommandReuse();
    TestSupersededNandClose();
    TestYieldCompletesNandWrite();
    TestNandCallbackOwnerExit();
    TestYieldingNandCallback();
    TestActiveReuse(false);
    TestActiveReuse(true);
    TestDirectSchedulerYield();
    TestGameContextSwitch();
    TestSetjmpCoroutine();
    TestDisabledSchedulerFallback(false);
    TestDisabledSchedulerFallback(true);
    TestNullAmbientAndSameFiber();
    TestHostCallStackBoundary();
    TestHostCallUnwind();
    TestHostCall(true);
    TestHostCall(false);
    TestHostCall(true, true);
    OsHostCall::Shutdown();
}
