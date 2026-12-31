#include "hle_stubs.h"
#include "isa/big_endian.h"
#include "memory_slow_test_support.h"

#include <array>
#include <cstdlib>
#include <filesystem>
#include <random>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace {
constexpr uint32_t kBase = 0x80000000;
constexpr uint32_t kQueue = kBase + 0x4000;
constexpr uint32_t kBuffer = kBase + 0x4100;
constexpr uint32_t kAlarm = kBase + 0x4200;
constexpr uint32_t kHandler = kBase + 0x5000;
constexpr uint32_t kContext = kBase + 0x6000;
std::array<uint8_t, 0x10000> guest{};
uint64_t ticks = 0;
std::vector<uint32_t> fired;
std::vector<uint32_t> resumed;
uint32_t lastWake = 0;
void (*onSleep)(CpuContext*) = nullptr;
uint32_t dmaAddress = 0;
uint32_t dmaBytes = 0;
uint32_t cacheOp = 0, cacheOpSize = 0;
bool cacheOpInvalidates = false;
const bool missingSymbols = std::getenv("MKW_TEST_MISSING_OS_SYMBOLS") != nullptr;
bool completed = false;
bool failGxCallback = false;
bool hasDefaultPower = true;
bool hasInsertAlarm = true;

void Require(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

uint32_t TestSymbol(std::string_view name)
{
    if (missingSymbols) return kMissingGuestSymbols + 0x10000;
    if (name == "OS::sAlarmQueue") return kBase + 0x3100;
    if (name == "OS::sReschedule") return kBase + 0x3108;
    if (name == "OS::sRunQueueHint") return kBase + 0x310c;
    if (name == "OS::sRunQueueBits") return kBase + 0x3118;
    if (name == "OS::sExceptionTable") return kBase + 0x311c;
    if (name == "OSDefaultExceptionHandler") return kHandler + 48;
    if (name == "ExternalInterruptHandler") return kHandler + 52;
    if (name == "OS::sIdleThread") return kBase + 0x6400;
    if (name == "OSSaveContext") return kHandler + 8;
    if (name == "STM::sPowerCallback") return kBase + 0x3110;
    if (name == "STM::sHandlerActive") return kBase + 0x3114;
    if (name == "__OSDefaultPowerCallback" && hasDefaultPower) return kHandler + 4;
    if (name == "TestAlarm") return kHandler;
    if (name == "InsertAlarm" && hasInsertAlarm) return kHandler + 12;
    if (name == "TestPeriodicHandler") return kHandler + 20;
    if (name == "LCEnable") return kHandler + 24;
    if (name == "__LCEnable") return kHandler + 28;
    if (name == "LCDisable") return kHandler + 32;
    if (name == "PPCMfhid2") return kHandler + 36;
    if (name == "__OSPSInit") return kHandler + 40;
    if (name == "__init_hardware") return kHandler + 44;
    if (name == "PPCMfhid0") return kHandler + 56;
    if (name == "PPCMthid0") return kHandler + 60;
    if (name == "PPCDisableSpeculation") return kHandler + 64;
    if (name == "DCEnable") return kHandler + 68;
    if (name == "ICEnable") return kHandler + 72;
    if (name == "__OSCacheInit") return kHandler + 76;
    if (name == "TestContextEntry") return kHandler + 80;
    return kMissingGuestSymbols;
}
} // namespace

// give the os a small guest image independent of any game's map
#undef GUEST_ADDRESS_OF
#define GUEST_ADDRESS_OF(name) TestSymbol(name)
#include "../src/hle/os/os_alarm.cpp"
#include "../src/hle/os/os_cache.cpp"
#include "../src/hle/os/os_context.cpp"
#include "../src/hle/os/os_host_call.cpp"
#include "../src/hle/os/os_init.cpp"
#include "../src/hle/os/program_state.h"
#include "../src/hle/os/os_interrupt.cpp"
#include "../src/hle/os/os_message.cpp"
#include "../src/hle/os/os_sleep.cpp"
#include "../src/hle/os/os_time.cpp"

Memory::AccessViolation::AccessViolation(uint32_t address, size_t length, std::string_view reason)
    : std::runtime_error(std::string(reason)), address_(address), length_(length), reason_(reason) {}
bool Memory::Contains(uint32_t address, size_t length)
{
    address &= ~0x40000000u;
    return address >= kBase && uint64_t(address - kBase) + length <= guest.size();
}
uint8_t* Memory::GetPointer(uint32_t address, size_t length)
{
    Require(IsGuestSymbolKnown(address), "accessed a missing guest symbol");
    if (!Contains(address, length)) throw AccessViolation(address, length, "test memory bounds");
    return guest.data() + ((address & ~0x40000000u) - kBase);
}
uint32_t resetCode = 0;
uint32_t ProgramResetCode() { return resetCode; }
uint8_t MemoryInline::Read8Slow(uint32_t address) { return *Memory::GetPointer(address, 1); }
uint16_t MemoryInline::Read16Slow(uint32_t address) { return BigEndian::Read16(Memory::GetPointer(address, 2)); }
uint32_t MemoryInline::Read32Slow(uint32_t address) { return BigEndian::Read32(Memory::GetPointer(address, 4)); }
uint64_t MemoryInline::Read64Slow(uint32_t address)
{
    return (uint64_t(Read32Slow(address)) << 32) | Read32Slow(address + 4);
}
void MemoryInline::Write16Slow(uint32_t address, uint16_t value) { BigEndian::Write16(Memory::GetPointer(address, 2), value); }
void MemoryInline::Write32Slow(uint32_t address, uint32_t value) { BigEndian::Write32(Memory::GetPointer(address, 4), value); }
void MemoryInline::OpenHeldPages(uint32_t, size_t, bool) {}
void MemoryInline::Write64Slow(uint32_t address, uint64_t value) { BigEndian::Write64(Memory::GetPointer(address, 8), value); }

extern "C" uint64_t PPC_ReadTimeBase() { return ticks; }
extern "C" void GxNotifyGuestCacheOp(uint32_t address, uint32_t size, bool invalidate)
{
    cacheOp = address;
    cacheOpSize = size;
    cacheOpInvalidates = invalidate;
}
extern "C" void GxNotifyGuestRamDmaWrite(uint32_t address, uint32_t size)
{
    dmaAddress = address;
    dmaBytes = size;
}
extern "C" void OSWakeupThread_HLE(CpuContext* cpu) { lastWake = cpu->gpr[3]; }
void OsHleInternal::InsertThreadIntoQueueByPriority(uint32_t queue, uint32_t thread, int32_t)
{
    Require(thread == kContext && !Memory::Read64(queue), "unexpected message waiter");
    Memory::Write32(queue, thread);
    Memory::Write32(queue + 4, thread);
}
extern "C" void SelectThread_HLE(CpuContext* cpu)
{
    Require(onSleep && !OS_HLE_InterruptsEnabled(), "unexpected or unmasked message wait");
    const uint32_t queue = Memory::Read32(kContext + kThreadQueueOffset);
    Require(Memory::Read16(kContext + kThreadStateOffset) == kThreadStateWaiting &&
            Memory::Read32(queue) == kContext, "message wait did not park the current thread");
    auto resume = onSleep;
    onSleep = nullptr;
    cpu->gpr[3] = queue;
    resume(cpu);
    Memory::Write64(queue, 0);
    Memory::Write32(kContext + kThreadQueueOffset, 0);
    Memory::Write16(kContext + kThreadStateOffset, kThreadStateRunning);
    Memory::Write32(kSchedulerReschedCounterAddr, 0);
}
extern "C" void OSSuspendThread_HLE(CpuContext* cpu)
{
    Require(onSleep && !OS_HLE_InterruptsEnabled(), "unexpected or unmasked tick sleep");
    auto resume = onSleep;
    onSleep = nullptr;
    resume(cpu);
}
extern "C" void OSResumeThread_HLE(CpuContext* cpu) { resumed.push_back(cpu->gpr[3]); }
bool Fiber::GuestFiberManager::IsInitialized() { return true; }
bool Fiber::GuestFiberManager::RegisterMainThreadAsFiber(uint32_t, CpuContext*) { std::abort(); }
void Fiber::GuestFiberManager::SuspendGuestThread(uint32_t thread) { Require(thread == kContext, "wrong waiter"); }
uint32_t Fiber::GuestFiberManager::GetCurrentGuestThread() { return kContext; }
bool Fiber::GuestFiberManager::HasFiber(uint32_t) { return true; }
bool Fiber::GuestFiberManager::IsTerminated(uint32_t) { return false; }
void Fiber::GuestFiberManager::ResumeGuestThread(uint32_t) { std::abort(); }
void ResumeGuestContext(CpuContext*, uint32_t) {}
bool VI_HLE_IsAdvancingRetrace() { return false; }
void VI_HLE_NoteGuestWait() {}
void VI_HLE_PollRetrace(CpuContext*) {}
void VI_HLE_WaitForNextRetracePoll() {}
static uint32_t deferredAudioPolls;
void Audio_HLE_PollDeferred() { ++deferredAudioPolls; }
static unsigned deferredServices;
void ServiceDeferredTiming() { ++deferredServices; }
bool GxInterrupts::Process(CpuContext*)
{
    if (failGxCallback) throw Memory::AccessViolation(kHandler, 4, "test callback failure");
    return false;
}
bool Network_HLE_ProcessCompletions(CpuContext*)
{
    completed = true;
    return missingSymbols;
}
bool Bluetooth_HLE_ProcessCompletions(CpuContext*) { return false; }
bool NandProcessPendingCallbacks(CpuContext*, int) { return false; }
extern "C" void DumpHostStackTraceForRuntimeHelper() {}
void MarkFatalErrorReported() {}
void SetRuntimeExitCode(int) {}
void ShowRuntimeFatalPopup(std::string_view, std::string_view) noexcept { std::abort(); }
void SystemBridge::DumpCpuState(const CpuContext*) {}
std::string SystemBridge::NullDereferenceNote() { return {}; }
void RuntimeCrash::WriteCrashArtifacts(std::string_view, std::string_view, const uint32_t*) noexcept {}
void RuntimeCrash::FatalMissingGuestTarget(uint32_t, CpuContext*) noexcept { std::abort(); }

namespace {
void TestInterruptMaskGroups()
{
    uint32_t pending = 0xffffffffu;
    for (uint32_t remaining : {0x07ffffffu, 0x00ffffffu, 0x007fffffu, 0x000fffffu,
                               0x0001ffffu, 0x00007fffu, 0x0000000fu}) {
        pending = SetInterruptMask_HLE(pending, 0);
        Require(pending == remaining, "interrupt mask skipped or merged device groups");
    }
    Require(SetInterruptMask_HLE(0x03004010u, 0xffffffffu) == 0x4010u &&
            SetInterruptMask_HLE(0x4010u, 0xffffffffu) == 0, "sparse device mask lost pending bits");
    Require(SetInterruptMask_HLE(pending, 0) == pending, "reserved interrupt bits were consumed");
}

void TestDeferredSchedulerNesting()
{
    for (uint32_t count : {0xffffffffu, 0xfffffffeu}) {
        Memory::Write32(kSchedulerIdleFlagAddr, count);
        OS_HLE_BeginDeferredGuestCallbacks();
        OS_HLE_BeginDeferredGuestCallbacks();
        Require(Memory::Read32(kSchedulerIdleFlagAddr) == count + 2u, "scheduler nesting did not wrap");
        OS_HLE_EndDeferredGuestCallbacks();
        OS_HLE_EndDeferredGuestCallbacks();
        Require(Memory::Read32(kSchedulerIdleFlagAddr) == count, "nested callbacks lost scheduler count");

        failGxCallback = true;
        try {
            OS_HLE_ProcessAlarmsDeferred(1);
            throw std::runtime_error("callback failure swallowed");
        } catch (const Memory::AccessViolation&) {
            failGxCallback = false;
        }
        Require(Memory::Read32(kSchedulerIdleFlagAddr) == count, "callback failure changed scheduler count");
    }
    Memory::Write32(kSchedulerIdleFlagAddr, 0);
}

void TestPeriodicAlarmRange(CpuContext& cpu)
{
    constexpr uint32_t alarm = kAlarm + 0x140;
    CpuContext call = cpu;
    call.gpr[3] = alarm;
    call.gpr[5] = 0x80000000u;
    call.gpr[6] = 0;
    call.gpr[7] = 0;
    call.gpr[8] = 4;
    call.gpr[9] = kHandler;
    ticks = 1;
    hasInsertAlarm = false;
    OS__SetPeriodicAlarm(&call);
    hasInsertAlarm = true;
    Require(Memory::Read64(alarm + kAlarmFireTimeOffset) == 8,
            "periodic alarm used unsigned division after elapsed ticks wrapped");
    Memory::Write64(kAlarmQueueAddr, 0);
    Memory::Write32(alarm, 0);
}

void TestOneShotAlarm(CpuContext& cpu)
{
    constexpr uint32_t first = kAlarm + 0xc0;
    constexpr uint32_t later = kAlarm + 0x100;
    constexpr uint32_t unmappedHandler = 0x90001000;
    ticks = 10;
    CpuContext call = cpu;
    call.gpr[3] = later;
    call.gpr[4] = 42;
    call.gpr[5] = 1;
    call.gpr[6] = kHandler;
    call.gpr[7] = unmappedHandler;
    OSSetAlarm_HLE(&call);
    Require(Memory::Read32(later) == unmappedHandler &&
            Memory::Read64(later + kAlarmFireTimeOffset) == ticks + 0x100000000ull + kHandler,
            "alarm mistook the delay low word for a handler");

    call.gpr[3] = first;
    call.gpr[5] = 0;
    call.gpr[6] = 1;
    call.gpr[7] = kHandler;
    OSSetAlarm_HLE(&call);
    const int32_t level = OS__DisableInterrupts();
    ++ticks;
    OS_HLE_ProcessAlarms(1);
    Require(fired.empty() && Memory::Read32(kAlarmQueueAddr) == first, "masked alarm ran during polling");
    OS__RestoreInterrupts(level);
    OS_HLE_ProcessAlarmsDeferred(1);
    Require(fired == std::vector<uint32_t>{first} && !Memory::Read32(first) &&
            Memory::Read32(first + kAlarmNextOffset) == later && !Memory::Read32(later + kAlarmPrevOffset) &&
            Memory::Read32(kAlarmQueueAddr) == later, "expired alarm changed the wrong queue links");
    Memory::Write64(kAlarmQueueAddr, 0);
    Memory::Write32(later, 0);
    fired.clear();
}

void TestIncompleteScheduler(CpuContext& cpu)
{
    Memory::Write32(kOSRunningContextAddr, kContext);
    Memory::Write32(kOSCurrentContextAddr, kContext);
    Memory::Write16(kContext + kThreadStateOffset, kThreadStateRunning);
    Memory::Write32(kContext + kThreadStackBaseOffset, cpu.gpr[1]);
    Memory::Write32(kContext + kThreadStackEndOffset, cpu.gpr[1] - 0x1000);
    Require(!OsHostCall::Run(&cpu, kHandler, [](CpuContext*) { std::abort(); }, 0x100),
            "worker parked a thread without scheduler globals");
}

void TestMissingSymbols()
{
    OS__ExceptionInit(0, 0, 0, 0, 0, 0, 0);
    OS____InterruptInit(0, 0, 0, 0, 0, 0);
    Require(!Memory::Read32(0x80003000) && !Memory::Read32(0x80003010), "unmapped exception handler installed");
    Require(__OSInitSTM_HLE() && !OSSetPowerCallback_HLE(kHandler), "stm required missing globals");
    OS_HLE_BeginDeferredGuestCallbacks();
    OS_HLE_ProcessAlarmsDeferred(1);
    OS_HLE_EndDeferredGuestCallbacks();
    Require(completed, "missing alarm queue blocked independent completions");
}

void TestInterruptMasks(CpuContext& cpu)
{
    OS__ExceptionInit(0, 0, 0, 0, 0, 0, 0);
    Require(Memory::Read32(GUEST_ADDRESS(OS::sExceptionTable)) == 0x80003000 &&
            Memory::Read32(0x80003010) == kHandler + 48, "default exception handler missing");
    OS____InterruptInit(0, 0, 0, 0, 0, 0);
    Require(OS_HLE_InterruptsEnabled() && Memory::Read32(0x80003010) == kHandler + 52 &&
            Memory::Read32(0x80003014) == kHandler + 48, "interrupt init changed caller state or wrong slot");
    cpu.msr = 0x9032;
    OS__DisableInterrupts();
    Require(cpu.msr == 0x1032, "disable failed to clear only msr ee");
    OS____InterruptInit(0, 0, 0, 0, 0, 0);
    Require(!OS_HLE_InterruptsEnabled(), "interrupt init enabled interrupts");
    Require(__OSUnmaskInterrupts_hle(0x10) == 0xfffffff0 && Memory::Read32(0x800000c4) == 0xffffffe0,
            "first unmask missed the initial device mask");
    Require(OS_HLE_InterruptMasked(kInterruptMaskDspAi), "ai interrupt started unmasked");
    __OSUnmaskInterrupts_hle(kInterruptMaskDspAi);
    Require(!OS_HLE_InterruptMasked(kInterruptMaskDspAi) && OS_HLE_InterruptMasked(kInterruptMaskDspDsp),
            "unmasking ai affected dsp");
    Memory::Write32(kLocalInterruptMaskAddr, kInterruptMaskDspAi);
    Require(OS_HLE_InterruptMasked(kInterruptMaskDspAi), "ai ignored the local mask");
    OS__EnableInterrupts();
    Memory::Write32(0x800000c4, 0x12);
    Memory::Write32(0x800000c8, 0x40);
    cpu.gpr[3] = 0x60;
    cpu.gpr[4] = 0xffffffff;
    AbiRawCpuThunk<&OS____MaskInterrupts_HLE>::Invoke(&cpu);
    Require(cpu.gpr[3] == 0x12 && Memory::Read32(0x800000c4) == 0x72, "mask must return the old global mask");
    Require(OS__DisableInterrupts() == 1, "mask lost the interrupt level");
    Require(__OSUnmaskInterrupts_hle(0x50) == 0x72, "unmask must observe mask");
    Require(Memory::Read32(0x800000c4) == 0x22 && Memory::Read32(0x800000c8) == 0x40, "local mask changed");
    cpu.gpr[3] = 0;
    AbiRawCpuThunk<&OS____MaskInterrupts_HLE>::Invoke(&cpu);
    Require(cpu.gpr[3] == 0x22, "partial unmask left stale bits");
    Require(OS__EnableInterrupts() == 0, "mask enabled interrupts in a critical section");
    Require(cpu.msr == 0x9032, "enable failed to restore msr ee");
}

void TestCache(CpuContext& cpu)
{
    cpu.gpr[3] = 0x10000800;
    InvokeIndirectCpu(GUEST_ADDRESS(PPCMthid0), &cpu);
    InvokeIndirectCpu(GUEST_ADDRESS(PPCDisableSpeculation), &cpu);
    InvokeIndirectCpu(GUEST_ADDRESS(DCEnable), &cpu);
    InvokeIndirectCpu(GUEST_ADDRESS(PPCMfhid0), &cpu);
    Require(cpu.gpr[3] == 0x10004200, "hid0 write, flush or data cache enable failed");
    InvokeIndirectCpu(GUEST_ADDRESS(ICEnable), &cpu);
    InvokeIndirectCpu(GUEST_ADDRESS(PPCMfhid0), &cpu);
    Require(cpu.gpr[3] == 0x1000c200, "instruction cache enable lost hid0 bits");
    cpu.hid0 = 0x200;
    InvokeIndirectCpu(GUEST_ADDRESS(__OSCacheInit), &cpu);
    Require(cpu.hid0 == 0xc200, "cache init failed to enable both caches");

    for (const auto init : {GUEST_ADDRESS(__OSPSInit), GUEST_ADDRESS(__init_hardware)}) {
        cpu.hid0 = 0x200;
        cpu.hid2 = 0x40000000;
        std::memset(cpu.gqr, 0xff, sizeof(cpu.gqr));
        InvokeIndirectCpu(init, &cpu);
        Require(cpu.hid0 == (init == GUEST_ADDRESS(__init_hardware) ? 0xc200u : 0x200u),
                "hardware startup did not initialize cache state correctly");
        Require(cpu.hid2 == 0xe0000000, "paired singles setup lost hid2 bits or enabled locked cache");
        for (auto value : cpu.gqr) Require(value == 0, "paired singles setup kept stale quantization");
    }
    for (const auto enable : {GUEST_ADDRESS(LCEnable), GUEST_ADDRESS(__LCEnable)}) {
        cpu.hid2 = 0xa0000000;
        InvokeIndirectCpu(enable, &cpu);
        InvokeIndirectCpu(GUEST_ADDRESS(PPCMfhid2), &cpu);
        Require(cpu.gpr[3] == 0xb00f0000, "lc enable lost hid2 bits");
        InvokeIndirectCpu(GUEST_ADDRESS(LCDisable), &cpu);
        Require(cpu.hid2 == 0xa00f0000, "lc disable cleared unrelated bits");
    }
    cpu.hid2 = 0x10000000;
    InvokeIndirectCpu(GUEST_ADDRESS(LCDisable), &cpu);
    InvokeIndirectCpu(GUEST_ADDRESS(PPCMfhid2), &cpu);
    Require(!cpu.hid2 && !cpu.gpr[3], "reading hid2 re-enabled the locked cache");

    constexpr uint32_t source = kBase + 0x9000;
    constexpr uint32_t dest = kBase + 0xb000;
    for (uint32_t length : {0u, 1u, 32u, 33u, 4096u, 4097u}) {
        const auto bytes = ((length + 31) / 32) * 32;
        std::memset(Memory::GetPointer(source, 0x1100), 0x5a, 0x1100);
        std::memset(Memory::GetPointer(dest, 0x1100), 0xcc, 0x1100);
        dmaAddress = dmaBytes = 0;
        cpu.gpr[3] = dest;
        cpu.gpr[4] = source;
        cpu.gpr[5] = length;
        AbiRawCpuThunk<&LCStoreData_HLE>::Invoke(&cpu);
        Require(cpu.gpr[3] == (length + 4095) / 4096, "wrong dma transaction count");
        Require(dmaBytes == bytes && dmaAddress == (bytes ? dest : 0), "wrong dma notification");
        Require(!bytes || Memory::Read8(dest + bytes - 1) == 0x5a, "partial cache line dropped");
        Require(Memory::Read8(dest + bytes) == 0xcc, "dma exceeded final cache line");
    }
    AbiRawCpuThunk<&LCQueueLength_HLE>::Invoke(&cpu);
    Require(cpu.gpr[3] == 0, "synchronous dma left a stale queue length");

    std::vector<DmaWrite> deferred;
    t_deferredDmaWrites = &deferred;
    dmaBytes = 0;
    cacheOpSize = 0;
    DCFlushRange_HLE(dest + 31, 2);
    t_deferredDmaWrites = nullptr;
    Require(!dmaBytes && !cacheOpSize && deferred.size() == 1 && deferred[0].addr == dest && deferred[0].size == 64,
            "worker flush bypassed deferred dma notifications");
    DCInvalidateRange_HLE(dest + 31, 2);
    Require(cacheOp == dest && cacheOpSize == 64 && cacheOpInvalidates, "invalidate missed the normalized range");
    DCStoreRange_HLE(dest, 32);
    Require(cacheOpSize == 32 && !cacheOpInvalidates && !dmaBytes, "a store was reported as something else");

    cpu.gpr[3] = kBase;
    cpu.gpr[4] = 0x8000;
    guest[0xF8] = 0x0E;
    DCZeroRange_HLE(&cpu);
    Require(guest[0xF8] == 0x0E, "zeroing the cache over the system's data reached memory");
}

void TestPowerCallback(CpuContext& cpu)
{
    const auto callback = GUEST_ADDRESS(STM::sPowerCallback);
    Memory::Write32(callback, kHandler);
    cpu.gpr[3] = 0;
    AbiRawCpuThunk<&__OSInitSTM_HLE>::Invoke(&cpu);
    Require(cpu.gpr[3] == 1, "stm initialization result lost");
    Require(Memory::Read32(callback) == kHandler + 4 && Memory::Read32(GUEST_ADDRESS(STM::sHandlerActive)) == 1,
            "stm did not register the default callback");
    cpu.gpr[3] = kHandler;
    AbiRawCpuThunk<&OSSetPowerCallback_HLE>::Invoke(&cpu);
    Require(cpu.gpr[3] == 0, "initial callback should be null");
    cpu.gpr[3] = 0;
    AbiRawCpuThunk<&OSSetPowerCallback_HLE>::Invoke(&cpu);
    Require(cpu.gpr[3] == kHandler, "lost previous power callback");
    Require(Memory::Read32(callback) == kHandler + 4, "clearing callback lost the default");
    hasDefaultPower = false;
    __OSInitSTM_HLE();
    Require(Memory::Read32(callback) == 0, "unmapped default installed on init");
    OSSetPowerCallback_HLE(kHandler);
    Require(OSSetPowerCallback_HLE(0) == kHandler && Memory::Read32(callback) == 0, "unmapped default installed");
    hasDefaultPower = true;
}

void TestMessages(CpuContext& cpu)
{
    auto call = [&](auto fn, uint32_t argument, uint32_t flags = 0) {
        cpu.gpr[3] = kQueue;
        cpu.gpr[4] = argument;
        cpu.gpr[5] = flags;
        fn(&cpu);
        return cpu.gpr[3];
    };
    for (uint32_t capacity : {0u, 0xffffffffu}) {
        call(OS__InitMessageQueue_HLE, kBuffer, capacity);
        Require(!call(OS__SendMessage_HLE, 1) && !call(OS__JamMessage_HLE, 2), "invalid capacity accepted");
        Require(lastWake == 0 && Memory::Read32(kQueue + kMsgQueueUsedOffset) == 0, "failed send woke receivers");
    }
    call(OS__InitMessageQueue_HLE, kBuffer, 2);
    Require(call(OS__SendMessage_HLE, 7) && call(OS__JamMessage_HLE, 9), "send or jam failed");
    Require(lastWake == kQueue + kMsgQueueRecvOffset && !call(OS__SendMessage_HLE, 1), "full queue accepted send");
    Require(!call(OS__ReceiveMessage_HLE, 0x1000), "invalid output accepted");
    Require(call(OS__ReceiveMessage_HLE, kBuffer + 8) && Memory::Read32(kBuffer + 8) == 9, "jammed message lost");
    Require(lastWake == kQueue + kMsgQueueSendOffset, "receive failed to wake senders");
    Memory::Write32(kQueue + kMsgQueueArrayOffset, 0);
    Require(call(OS__ReceiveMessage_HLE, 0) && !call(OS__ReceiveMessage_HLE, 0), "discard read the message");

    call(OS__InitMessageQueue_HLE, kBuffer, 1);
    onSleep = [](CpuContext* other) {
        Require(other->gpr[3] == kQueue + kMsgQueueRecvOffset, "receiver slept on the send queue");
        other->gpr[3] = kQueue;
        other->gpr[4] = 42;
        other->gpr[5] = 0;
        Require(OS__SendMessage_HLE(other) && !OS_HLE_InterruptsEnabled(), "nested send lost interrupt state");
    };
    Require(call(OS__ReceiveMessage_HLE, kBuffer + 8, 3) && Memory::Read32(kBuffer + 8) == 42,
            "blocking receive lost its output pointer");
    Require(call(OS__SendMessage_HLE, 7), "failed to fill queue");
    for (auto send : {OS__SendMessage_HLE, OS__JamMessage_HLE}) {
        onSleep = [](CpuContext* other) {
            Require(other->gpr[3] == kQueue + kMsgQueueSendOffset, "sender slept on the receive queue");
            other->gpr[3] = kQueue;
            other->gpr[4] = 0;
            other->gpr[5] = 0;
            Require(OS__ReceiveMessage_HLE(other), "nested receive failed");
        };
        Require(call(send, 11, 1) && !onSleep && Memory::Read32(kBuffer) == 11, "blocking send lost its message");
    }
    Require(OS_HLE_InterruptsEnabled(), "queue operation lost interrupt level");
}

void TestSleepNesting(CpuContext& cpu)
{
    onSleep = [](CpuContext* other) { Require(other->gpr[3] == kQueue, "wrong sleep queue"); };
    Memory::Write32(kSchedulerIdleFlagAddr, 1);
    cpu.gpr[3] = kQueue;
    OSSleepThread_HLE(&cpu);
    Require(onSleep && !Memory::Read64(kQueue), "disabled scheduler parked a thread");
    Memory::Write32(kSchedulerIdleFlagAddr, 0xffffffffu);
    cpu.gpr[3] = kQueue;
    OSSleepThread_HLE(&cpu);
    Require(!onSleep && OS_HLE_InterruptsEnabled(), "negative scheduler nesting prevented sleep");
    onSleep = [](CpuContext* other) {
        Require(other->gpr[3] == kContext && SleepTimerIsPending(kContext), "tick sleep missed its timer");
        CancelSleepTimer(kContext);
        ClearOutstandingPark(kContext);
    };
    cpu.gpr[3] = 0;
    cpu.gpr[4] = 1;
    OS__SleepTicks_HLE(&cpu);
    Require(!onSleep && OS_HLE_InterruptsEnabled(), "negative scheduler nesting prevented tick sleep");
    Memory::Write32(kSchedulerIdleFlagAddr, 0);
}

void TestSleepTimers(CpuContext& cpu)
{
    using namespace std::chrono;
    constexpr uint32_t late = kBase + 0xc400, first = kBase + 0xc800, second = kBase + 0xcc00;
    for (uint32_t thread : {late, first, second}) {
        Memory::Write16(thread + kThreadStateOffset, kThreadStateReady);
        Memory::Write32(thread + kThreadSuspendOffset, 1);
    }
    const auto now = steady_clock::now();
    gSleepTimers = {{late, now}, {first, now - seconds(1)}, {second, now - seconds(1)}};
    Require(ProcessSleepTimers(&cpu) && resumed == std::vector<uint32_t>{first, second, late},
            "overdue sleepers lost deadline or fifo order");
    ScheduleSleepTimer(first, 0);
    ScheduleSleepTimer(first, TimeBaseContract::kTicksPerSecond * 60);
    Require(!ProcessSleepTimers(&cpu) && SleepTimerIsPending(first), "replaced sleep timer fired");
    CancelSleepTimer(first);
}

void TestSystemTime(CpuContext& cpu)
{
    ticks = 0x12345678ffffffffull;
    Memory::Write64(0x800030d8, 2);
    AbiRawCpuThunk<&OS__GetTime_HLE>::Invoke(&cpu);
    Require(cpu.gpr[3] == 0x12345678 && cpu.gpr[4] == 0xffffffff, "time base included the system offset");
    OS__DisableInterrupts();
    CpuContext caller = cpu;
    AbiRawCpuThunk<&OS____GetSystemTime>::Invoke(&caller);
    Require(caller.gpr[3] == 0x12345679 && caller.gpr[4] == 1, "system time lost low word carry");
    Require(cpu.gpr[3] == 0x12345678 && cpu.gpr[4] == 0xffffffff, "system time changed ambient registers");
    Require(OS__EnableInterrupts() == 0, "system time lost caller interrupt state");
    Memory::Write64(0x800030d8, 0);
}

struct ContextEntered {};
void ContextEntry(CpuContext*) { throw ContextEntered{}; }
REGISTER_TRANSLATED_FUNCTION(TestContextEntry, ContextEntry);

void TestLoadContext()
{
    constexpr uint32_t saved = kBase + 0x9400;
    Memory::Write32(saved + 0x198, GUEST_ADDRESS(TestContextEntry));
    for (uint32_t ee : {0u, 0x8000u}) {
        CpuContext cpu{};
        CpuContextScope scope(&cpu);
        cpu.gpr[3] = saved;
        cpu.msr = 0x40040001u | (ee ^ 0x8000u);
        Memory::Write32(saved + 0x19c, 0x00300032u | ee);
        Memory::Write16(saved + 0x1a2, 3);
        Memory::Write32(saved + 0x8c, 0xa000007f);
        try {
            OS__LoadContext_HLE(&cpu);
        } catch (const ContextEntered&) {
            Require(cpu.msr == (0x40000032u | ee) && OS_HLE_InterruptsEnabled() == (ee != 0),
                    "context load did not restore machine state");
            Require(cpu.xer == 0xa000007f, "context load rejected SO without the translation relying on it");
            Require(Memory::Read16(saved + 0x1a2) == 1, "context load retained the exception flag");
        }
    }
}

void TestInterruptContext(CpuContext& cpu)
{
    OS__SetCurrentContext(kContext);
    const uint32_t stack = cpu.gpr[1];
    try {
        GuestOSInterruptContext first(&cpu);
        const auto outer = Memory::Read32(kOSCurrentContextAddr);
        Require(first.interrupted() == kContext && outer != kContext, "temporary context missing");
        {
            GuestOSInterruptContext second(&cpu);
            Require(second.interrupted() == outer && Memory::Read32(kOSCurrentContextAddr) < outer,
                    "nested interrupt overwrote its caller");
        }
        Require(Memory::Read32(kOSCurrentContextAddr) == outer, "lost enclosing context");
        Memory::Write32(kOSExceptionContextAddr, outer);
        throw Memory::AccessViolation(kHandler, 4, "test interrupted callback");
    } catch (const Memory::AccessViolation&) {
        Require(!Memory::Read32(kOSExceptionContextAddr), "temporary fpu context escaped");
    }
    Require(cpu.gpr[1] == stack && Memory::Read32(kOSCurrentContextAddr) == kContext &&
            Memory::Read32(kOSPhysicalContextAddr) == kContext - kBase, "interrupt restoration failed");
    for (uint32_t room : {0u, 0x100u, 8u + kThreadStateOffset}) {
        cpu.gpr[1] = Memory::Read32(kContext + kThreadStackEndOffset) + room;
        GuestOSInterruptContext shortStack(&cpu);
        Require(Memory::Read32(kOSCurrentContextAddr) == kContext, "interrupt crossed guest stack guard");
    }
    cpu.gpr[1] = stack;
}

void AlarmHandler(CpuContext* cpu)
{
    Require(!OS_HLE_InterruptsEnabled() && !(cpu->msr & 0x8000), "alarm callback entered with interrupts enabled");
    Require(Memory::Read32(kSchedulerIdleFlagAddr) > 0, "alarm callback allowed scheduling");
    Require(cpu->gpr[4] == kContext, "wrong interrupted context");
    const uint32_t current = Memory::Read32(kOSCurrentContextAddr);
    Require(current != cpu->gpr[4] && current == cpu->gpr[1] + 8 && Memory::Read32(cpu->gpr[1]) == kBase + 0x8000,
            "alarm callback did not get a private stack context");
    Require(Memory::Read32(kOSPhysicalContextAddr) == current - kBase && OS__GetCurrentThread_hle() == kContext,
            "callback context changed the current thread or physical mapping");
    fired.push_back(cpu->gpr[3]);
    cpu->gpr[6] = 0xabcdef;
}
REGISTER_TRANSLATED_FUNCTION(TestAlarm, AlarmHandler);

constexpr uint64_t kPeriod = 0x300000007ull;
int insertions = 0;
bool periodicFired = false;

void InsertPeriodic(CpuContext* cpu)
{
    Require(!OS_HLE_InterruptsEnabled(), "periodic insertion allowed interrupts");
    Require(cpu->gpr[3] == kAlarm && !cpu->gpr[5] && !cpu->gpr[6] && cpu->gpr[7] == kHandler + 20,
            "wrong periodic insertion arguments");
    Require(Memory::Read64(kAlarm + kAlarmPeriodOffset) == kPeriod &&
            Memory::Read64(kAlarm + 0x20) == 0x10000000dull, "wrong periodic start or interval");
    Require(!Memory::Read32(kAlarmQueueAddr) && !Memory::Read32(kAlarm), "reinserted a linked alarm");
    Memory::Write64(kAlarm + kAlarmFireTimeOffset, 0x10000000dull + insertions++ * kPeriod);
    Memory::Write32(kAlarm, cpu->gpr[7]);
    Memory::Write32(kAlarmQueueAddr, kAlarm);
    Memory::Write32(kAlarmQueueAddr + 4, kAlarm);
    PPCMtdec_HLE();
}
REGISTER_TRANSLATED_FUNCTION(InsertAlarm, InsertPeriodic);

void PeriodicHandler(CpuContext* cpu)
{
    Require(cpu->gpr[3] == kAlarm && insertions == 2 && Memory::Read32(kAlarmQueueAddr) == kAlarm,
            "periodic callback ran before rearming");
    if (!hasInsertAlarm) {
        Require(Memory::Read64(kAlarm + kAlarmFireTimeOffset) == 0x10000000dull + 7 * kPeriod,
                "late periodic callback lost phase or repeated an elapsed deadline");
    }
    periodicFired = true;
    // cancel the only alarm from its callback
    Memory::Write32(kAlarm, 0);
    Memory::Write64(kAlarmQueueAddr, 0);
}
REGISTER_TRANSLATED_FUNCTION(TestPeriodicHandler, PeriodicHandler);

void TestPeriodicAlarm(CpuContext& cpu)
{
    auto set = [&](uint32_t alarm) {
        cpu.gpr[3] = alarm;
        cpu.gpr[5] = 0;
        cpu.gpr[6] = 0xfffffffe;
        cpu.gpr[7] = 3;
        cpu.gpr[8] = 7;
        cpu.gpr[9] = kHandler + 20;
        OS__SetPeriodicAlarm(&cpu);
    };
    ticks = 0xfffffffe;
    Memory::Write64(0x800030d8, 15);
    set(kAlarm);
    Require(periodicFired && OS_HLE_InterruptsEnabled(), "periodic alarm missed interrupt restore");
    ticks += kPeriod;
    Require(!ProcessAlarmQueue(&cpu, 1), "callback cancellation lost");
    hasInsertAlarm = false;
    periodicFired = false;
    ticks += kPeriod + 11;
    set(kAlarm);
    Require(!periodicFired && Memory::Read64(kAlarm + kAlarmFireTimeOffset) == 0x10000000dull + 3 * kPeriod,
            "missing private helper prevented periodic scheduling");
    ticks = 0xfffffffeull + 6 * kPeriod;
    Require(ProcessAlarmQueue(&cpu, 1) && periodicFired && !Memory::Read32(kAlarmQueueAddr),
            "missing private helper prevented periodic callback cancellation");
    hasInsertAlarm = true;
    try {
        set(kBase + 0x10000);
        throw std::runtime_error("invalid alarm accepted");
    } catch (const Memory::AccessViolation&) {
        Require(OS_HLE_InterruptsEnabled(), "failed alarm registration disabled interrupts");
    }
    Memory::Write64(0x800030d8, 0);
}

void TestAlarms(CpuContext& cpu)
{
    Memory::Write32(kOSCurrentContextAddr, kContext);
    // a hint without a mapped run queue must not enter the native scheduler
    Memory::Write32(kSchedulerReschedCounterAddr, 1);
    auto set = [&](uint32_t alarm, uint64_t delay) {
        cpu.gpr[3] = alarm;
        cpu.gpr[5] = static_cast<uint32_t>(delay >> 32);
        cpu.gpr[6] = static_cast<uint32_t>(delay);
        cpu.gpr[7] = kHandler;
        OSSetAlarm_HLE(&cpu);
    };
    ticks = 5;
    set(kAlarm, 0);
    set(kAlarm + 0x40, uint64_t(-10));
    Memory::Write64(kAlarm + 0x40 + kAlarmPeriodOffset, uint64_t(-1));
    OS_HLE_ProcessAlarmsDeferred(2);
    Require(fired == std::vector<uint32_t>{kAlarm + 0x40, kAlarm}, "past deadline blocked alarm queue");
    Require(OS_HLE_InterruptsEnabled() && Memory::Read32(kSchedulerIdleFlagAddr) == 0, "callback leaked state");
    Require(Memory::Read32(kOSCurrentContextAddr) == kContext && cpu.gpr[1] == kBase + 0x8000,
            "alarm callback leaked its temporary context");
    ticks = 0xfffffffe;
    set(kAlarm, 3);
    set(kAlarm + 0x40, 3);
    ticks += 2;
    Require(!ProcessAlarmQueue(&cpu, 2), "alarm fired early at low word rollover");
    ++ticks;
    Require(ProcessAlarmQueue(&cpu, 2) && fired.size() == 4 && fired[2] == kAlarm && fired[3] == kAlarm + 0x40,
            "equal deadlines lost fifo order across rollover");
    set(kAlarm, 0);
    // a thread that only takes and releases locks still lets interrupts in.
    GuestCallbacks::interruptEnables = 0;
    for (uint32_t i = 0; i < GuestCallbacks::kInterruptEnablesPerService; ++i) {
        Require(!GuestCallbacks::InterruptServiceDue(), "interrupts serviced too often");
        OS__EnableInterrupts();
        OS__RestoreInterrupts(OS__DisableInterrupts());
    }
    Require(GuestCallbacks::InterruptServiceDue(), "busy thread never services interrupts");
    OS__DisableInterrupts();
    GuestCallbacks::ServiceEnabledInterrupts();
    Require(deferredServices == 0, "interrupts serviced while masked");
    OS__EnableInterrupts();
    GuestCallbacks::ServiceEnabledInterrupts();
    Require(deferredServices == 1 && !GuestCallbacks::InterruptServiceDue(), "due interrupts were not serviced once");
    const int32_t outer = OS__DisableInterrupts();
    const int32_t inner = OS__DisableInterrupts();
    PPCMtdec_HLE();
    Require(GuestCallbacks::InterruptServiceDue(), "pending interrupt would run on an unpublished stack");
    OS__RestoreInterrupts(inner);
    Require(fired.size() == 4 && Memory::Read32(kAlarmQueueAddr) == kAlarm, "masked decrementer delivered alarm");
    OS__RestoreInterrupts(outer);
    Require(fired.size() == 5 && cpu.gpr[6] == 0, "decrementer lost alarm or interrupted registers on restore");

    // the dsp can finish while its interrupt is masked, and is delivered once a call publishes the stack.
    const uint32_t pollsBefore = deferredAudioPolls;
    OS____MaskInterrupts_HLE(kInterruptMaskDspDsp);
    g_dspInterruptPending = true;
    OS_HLE_RequestInterruptService();
    GuestCallbacks::ServiceEnabledInterrupts();
    Require(g_dspInterruptPending && deferredAudioPolls == pollsBefore, "masked dsp interrupt was delivered");
    OS__RestoreInterrupts(OS__DisableInterrupts());
    __OSUnmaskInterrupts_hle(kInterruptMaskDspDsp);
    Require(g_dspInterruptPending && GuestCallbacks::InterruptServiceDue(), "unmasking lost the dsp interrupt");
    OS__RestoreInterrupts(OS__DisableInterrupts());
    Require(!g_dspInterruptPending && deferredAudioPolls == pollsBefore + 1, "dsp interrupt was not delivered once");
    GuestCallbacks::ServiceEnabledInterrupts();
    set(kAlarm, 0);
    OS__DisableInterrupts();
    PPCMtdec_HLE();
    OS__EnableInterrupts();
    Require(fired.size() == 6 && cpu.gpr[6] == 0, "enabling interrupts lost pending decrementer");

    // some code turns them back on with rfi
    OS__DisableInterrupts();
    cpu.srr1 = cpu.msr;
    PPC_ReturnFromInterrupt();
    Require(!OS_HLE_InterruptsEnabled(), "rfi turned on interrupts nobody asked for");
    cpu.srr1 |= 0x8000u;
    PPC_ReturnFromInterrupt();
    Require(OS_HLE_InterruptsEnabled() && (cpu.msr & 0x8000u) != 0, "rfi left interrupts off");

    ticks = 5;
    Memory::Write64(0x800030d8, uint64_t(-10));
    set(kAlarm, 7);
    Require(!ProcessAlarmQueue(&cpu, 1), "negative system time fired a future alarm");
    ticks += 7;
    Require(ProcessAlarmQueue(&cpu, 1) && fired.size() == 7, "alarm missed zero crossing");

    constexpr uint32_t middle = kAlarm + 0x40, last = kAlarm + 0x80;
    set(last, 3);
    set(kAlarm, 1);
    set(middle, 2);
    Require(Memory::Read32(kAlarmQueueAddr) == kAlarm && Memory::Read32(kAlarmQueueAddr + 4) == last &&
            Memory::Read32(kAlarm + kAlarmNextOffset) == middle && Memory::Read32(middle + kAlarmPrevOffset) == kAlarm &&
            Memory::Read32(middle + kAlarmNextOffset) == last && Memory::Read32(last + kAlarmPrevOffset) == middle,
            "middle alarm insertion broke queue links");
    ticks += 3;
    Require(ProcessAlarmQueue(&cpu, 3) && fired.size() == 10 && !Memory::Read64(kAlarmQueueAddr),
            "drained alarm queue retained a head or tail");

    Memory::Write32(kSchedulerIdleFlagAddr, 2);
    failGxCallback = true;
    try {
        OS_HLE_ProcessAlarmsDeferred(1);
        throw std::runtime_error("callback failure swallowed");
    } catch (const Memory::AccessViolation&) {
        failGxCallback = false;
    }
    Require(Memory::Read32(kSchedulerIdleFlagAddr) == 2, "callback failure leaked scheduler nesting");
}

void TestProgramState()
{
    constexpr uint32_t arenaHi = kBase + 0xF520, region = kBase + 0xA000;
    Require(OSGetResetCode_HLE() == 0, "a normal start reported a reset code");
    resetCode = ProgramState::kResetCode;
    Require(OSGetResetCode_HLE() == 0xC0000000u, "a started program lost its reset code");

    Require(ProgramState::IsStateFile("program-state-123.bin") && !ProgramState::IsStateFile("Config.toml") &&
            !ProgramState::IsStateFile("program-state-../other.bin"), "unexpected state file name accepted");

    std::fill_n(Memory::GetPointer(region, 301), 300, 'x');
    *Memory::GetPointer(region + 300, 1) = 0;
    const auto args = ProgramState::ReadArguments([](uint32_t i) {
        return i == 0 ? region : i < 65 ? region + 300 : 0u;
    });
    Require(args.size() == 65 && args[0] == std::string(300, 'x') && args.back().empty(), "truncated exec arguments");

    const auto lookup = [](const std::string& path) -> std::optional<uint32_t> {
        if (path == "/second.dol") return 0x44000000u;
        if (path == "mod.dol") return 0x80000008u;
        return std::nullopt;
    };
    std::vector<std::string> arguments{"", "two words\n"};
    Require(!ProgramState::PrepareExecArguments("/missing.dol", arguments, lookup) && arguments.size() == 2,
            "a failed open would still launch a program");
    Require(ProgramState::PrepareExecArguments("/second.dol", arguments, lookup) &&
            arguments == std::vector<std::string>{"1140850688", "", "two words\n"},
            "exec did not prepend the decimal word offset to the caller's arguments");
    std::vector<std::string> first;
    Require(ProgramState::PrepareExecArguments("mod.dol", first, lookup) && first == std::vector<std::string>{"-2147483640"},
            "exec lost signed decimal formatting for a high synthetic extent");
    first.clear();
    Require(ProgramState::PrepareExecArguments("", first, lookup) && first == std::vector<std::string>{"0"},
            "main program required a file lookup");

    const auto path = std::filesystem::temp_directory_path() /
                      ("program-state-" + std::to_string(std::random_device{}()) + ".bin");
    const ProgramState saved{arguments, region, {1, 0, 0x0a, 0xff}, 0x80000002u};
    Require(saved.Save(path), "could not save the program state");
    const auto state = ProgramState::Load(path);
    Require(state && state->arguments == saved.arguments && state->regionStart == region &&
            state->region == saved.region && state->resetCode == saved.resetCode,
            "the program state changed in its file");
    std::filesystem::resize_file(path, std::filesystem::file_size(path) - 1);
    Require(!ProgramState::Load(path), "a cut off program state was accepted");
    const ProgramState restart{{"0"}, 0, {}, 0x80000002u};
    Require(restart.Save(path), "could not save a restart without a region");
    std::filesystem::resize_file(path, std::filesystem::file_size(path) - 1);
    Require(!ProgramState::Load(path), "an unterminated argument was accepted");
    std::filesystem::remove(path);
    Require(!ProgramState::Load(path), "a missing program state was accepted");

    Require(state->Place(arenaHi), "the program state did not fit");
    // walk it like the sdk's startup code
    const uint32_t info = Memory::Read32(kBase + 0xF4);
    const uint32_t list = info + Memory::Read32(info + 8);
    Require(list % 32 == 0 && list < info && info < arenaHi && Memory::Read32(info + 0xC) == 0, "bad boot info layout");
    Require(Memory::Read32(list) == 3, "wrong argument count");
    Require(Memory::Read32(list + 16) == 0, "missing argv terminator");
    for (uint32_t i = 0; i < 3; ++i) {
        const uint32_t text = info + Memory::Read32(list + 4 + i * 4);
        Require(text > list && text < info &&
                reinterpret_cast<const char*>(Memory::GetPointer(text, 1)) == saved.arguments[i], "wrong argument");
    }
    const uint32_t params = Memory::Read32(kBase + 0x30F0);
    Require(params > list && params + 0x1C <= arenaHi && Memory::Read32(params) == 1 &&
            Memory::Read32(params + 4) == saved.resetCode, "bad exec parameters");
    Require(Memory::Read32(params + 0x0C) == region && Memory::Read32(params + 0x10) == region + 4 &&
            Memory::Read32(region) == 0x01000AFFu, "the save region was not restored");
    Require(!ProgramState{{}, arenaHi - 0x80, {1}}.Place(arenaHi), "a region over the exec parameters was accepted");
    Require(!ProgramState{{}, params | 0x40000000u, {1}}.Place(arenaHi), "an uncached alias overwrote exec parameters");
    Require(restart.Place(arenaHi), "could not place a restart without a region");
    const uint32_t restartInfo = Memory::Read32(kBase + 0xF4);
    const uint32_t restartList = restartInfo + Memory::Read32(restartInfo + 8);
    Require(Memory::Read32(restartList) == 1 && Memory::Read32(restartList + 8) == 0 &&
            Memory::Read16(restartInfo + Memory::Read32(restartList + 4)) == 0x3000 &&
            Memory::Read32(Memory::Read32(kBase + 0x30F0) + 4) == restart.resetCode, "bad main dol restart");
}
} // namespace

int main()
{
    try {
        CpuContext& cpu = GetPersistentCpuContext();
        cpu.gpr[1] = kBase + 0x8000;
        CpuContextScope scope(&cpu);
        TestIncompleteScheduler(cpu);
        if (missingSymbols) {
            TestMissingSymbols();
            return 0;
        }
        TestInterruptMaskGroups();
        TestProgramState();
        TestDeferredSchedulerNesting();
        TestPeriodicAlarmRange(cpu);
        TestOneShotAlarm(cpu);
        TestInterruptMasks(cpu);
        TestCache(cpu);
        TestPowerCallback(cpu);
        TestMessages(cpu);
        TestSleepNesting(cpu);
        TestSleepTimers(cpu);
        TestSystemTime(cpu);
        TestLoadContext();
        TestInterruptContext(cpu);
        TestPeriodicAlarm(cpu);
        TestAlarms(cpu);
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
