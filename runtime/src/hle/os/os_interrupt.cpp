// interrupt masking/dispatch.

#include <atomic>
#include <bit>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <mutex>

#include "abi_bridge.h"
#include "guest_interrupt_context.h"
#include "guest_interrupt_scope.h"
#include "memory.h"
#include "hle_stubs.h"
#include "ppc_runtime.h"
#include "runtime_log.h"
#include "os_internal.h"
#include "os_interrupt.h"

namespace OsHleInternal {
// Keep the game thread's frequent stores off the AX worker's ARAM generation cache line.
alignas(64) std::atomic<bool> g_interrupts_enabled{true};
} // namespace OsHleInternal

bool OS_HLE_InterruptMasked(uint32_t mask)
{
    return ((Memory::Read32(kGlobalInterruptMaskAddr) | Memory::Read32(kLocalInterruptMaskAddr)) & mask) != 0;
}

GuestOSInterruptContext::GuestOSInterruptContext(CpuContext* cpu)
    : cpu_(cpu), stack_(cpu->gpr[1]), interrupted_(Memory::Read32(kOSCurrentContextAddr))
{
    // the context spans the start of an osthread up to its state field
    constexpr uint32_t frameSize = 8u + kThreadStateOffset;
    if (stack_ < frameSize) return;
    const uint32_t frame = (stack_ - frameSize) & ~7u;
    if (!Memory::Contains(frame, stack_ - frame)) return;

    const uint32_t thread = Memory::Read32(kOSRunningContextAddr);
    uint32_t end = 0, base = 0;
    if (thread && Memory::TryRead32(thread + kThreadStackEndOffset, end) &&
        Memory::TryRead32(thread + kThreadStackBaseOffset, base) &&
        end <= stack_ && stack_ <= base && frame <= end) {
        return;
    }

    Memory::Write32(frame, stack_);
    temporary_ = frame + 8;
    cpu_->gpr[1] = frame;
    OS__ClearContext(temporary_);
    OS__SetCurrentContext(temporary_);
}

GuestOSInterruptContext::~GuestOSInterruptContext()
{
    if (temporary_) {
        OS__ClearContext(temporary_);
        OS__SetCurrentContext(interrupted_);
        cpu_->gpr[1] = stack_;
    }
}

bool OS_HLE_DispatchInterrupt(uint32_t mask)
{
    const uint32_t interrupt = static_cast<uint32_t>(std::countl_zero(mask));
    const uint32_t handler = Memory::Read32(kInterruptHandlerTableAddr + interrupt * 4u);
    if (!handler) return false;

    GuestInterruptScope scope;
    GuestInterruptCallbackContext guest;
    GuestOSInterruptContext context(guest.get());
    guest.get()->gpr[3] = interrupt;
    guest.get()->gpr[4] = context.interrupted();
    InvokeIndirectCpu(handler, guest.get());
    return true;
}

namespace {
constexpr uint32_t kExceptionTableAddr = 0x80003000u;
constexpr uint32_t kExternalInterruptException = 4;
std::once_flag interrupt_init_log_once;
std::once_flag exception_init_log_once;
thread_local bool pendingDecrementer = false;

void ServiceDecrementer()
{
    pendingDecrementer = false;
    GuestInterruptCallbackContext interrupt;
    OS_HLE_ProcessAlarms(32);
}

void DeliverPendingInterrupts()
{
    if (g_dspInterruptPending && !OS_HLE_InterruptMasked(kInterruptMaskDspDsp)) {
        g_dspInterruptPending = false;
        Audio_HLE_PollDeferred();
    }
    if (pendingDecrementer) {
        ServiceDecrementer();
    }
}

// The guest's MSR[EE] mirror is only read and written on the game thread: guest threads are
// fibers on it, and interrupt-like delivery (alarms, retraces, audio) is polled from it. No other
// thread synchronises through it, so a plain load and store replace the locked exchange.
inline bool SwapInterruptsEnabled(bool enabled)
{
    const bool previous = g_interrupts_enabled.load(std::memory_order_relaxed);
    g_interrupts_enabled.store(enabled, std::memory_order_relaxed);
    // translated mfmsr reads the register file directly
    if (CpuContext* cpu = TryGetCpuContext()) {
        cpu->msr = enabled ? cpu->msr | 0x8000u : cpu->msr & ~0x8000u;
    }
    return previous;
}

inline void UpdateCurrentContextInterruptFlag(bool enabled)
{
    // Both OSDisableInterrupts and OSRestoreInterrupts land here. A failed lookup means no
    // context exists yet (normal during early boot), so we just skip the write in that case.
    uint32_t currentContext = 0;
    if (!MemoryInline::TryReadGuestScalar(kOSCurrentContextAddr, currentContext) ||
        currentContext == 0) {
        return;
    }
    const uint32_t modeFlagsAddr = currentContext + 0x1A2u;
    uint16_t modeFlags = 0;
    if (!MemoryInline::TryReadGuestScalar(modeFlagsAddr, modeFlags)) {
        return;
    }
    const uint16_t updated = enabled ? static_cast<uint16_t>(modeFlags | 0x0002u)
                                     : static_cast<uint16_t>(modeFlags & static_cast<uint16_t>(~0x0002u));
    if (updated == modeFlags) {
        return;
    }
    MemoryInline::TryWriteGuestScalar(modeFlagsAddr, updated);
}
} // namespace

extern "C" void PPCMtdec_HLE()
{
    // the sdk sets the decrementer while editing the alarm queue with interrupts off
    if (OS_HLE_InterruptsEnabled()) {
        ServiceDecrementer();
    } else {
        pendingDecrementer = true;
        OS_HLE_RequestInterruptService();
    }
}
PPC_NATIVE_OVERRIDE_VOID(PPCMtdec, PPCMtdec_HLE, (), ());

// Minimal, host-side replacements for early OS interrupt/exception helpers.
extern "C" int32_t OS__DisableInterrupts()
{
    const bool previous = SwapInterruptsEnabled(false);
    UpdateCurrentContextInterruptFlag(false);
    return previous ? 1 : 0;
}

extern "C" int32_t OS__RestoreInterrupts(int32_t level)
{
    const bool prev = SwapInterruptsEnabled(level != 0);
    UpdateCurrentContextInterruptFlag(level != 0);
    // a caller that did not expect an interrupt has not published its stack pointer
    if (level && GuestCallbacks::InterruptServiceDue()) DeliverPendingInterrupts();
    if (level && !prev) ++GuestCallbacks::interruptEnables;
    return prev ? 1 : 0;
}

extern "C" void PPC_ReturnFromInterrupt()
{
    CpuContext* cpu = TryGetCpuContext();
    if (cpu != nullptr && ((cpu->srr1 ^ cpu->msr) & 0x8000u) != 0) {
        OS__RestoreInterrupts((cpu->srr1 & 0x8000u) != 0);
    }
}

void GuestCallbacks::ServiceEnabledInterrupts()
{
    if (completionPump) completionPump();
    if (interruptEnables < kInterruptEnablesPerService || !OS_HLE_InterruptsEnabled()) return;
    interruptEnables = 0;
    DeliverPendingInterrupts();
    ServiceDeferredTiming();
}

extern "C" int32_t OS__EnableInterrupts()
{
    return OS__RestoreInterrupts(1);
}

bool OS_HLE_InterruptsEnabled() noexcept
{
    return g_interrupts_enabled.load(std::memory_order_acquire);
}

void OS_HLE_RestoreInterruptMirror(bool enabled) noexcept
{
    // An idle host frame must not update another guest thread's context flags.
    g_interrupts_enabled.store(enabled, std::memory_order_release);
}

extern "C" uint32_t OS____InterruptInit(uint32_t r3, uint32_t r4, uint32_t r5, uint32_t r6, uint32_t r7, uint32_t r8)
{
    (void)r3;
    (void)r4;
    (void)r5;
    (void)r6;
    (void)r7;
    (void)r8;

    std::call_once(interrupt_init_log_once, [&]() {
        RT_LOG(RT_TAG_OS) << "OS____InterruptInit called: r3=" << r3 << " r4=" << r4 << " r5=" << r5
                  << " r6=" << r6 << " r7=" << r7 << " r8=" << r8 << std::endl;
        RT_LOG(RT_TAG_OS) << "OSInterruptInit: skipped hardware MMIO setup; marking interrupts initialized" << std::endl;
    });

    try {
        // Initialize interrupt vector table pointer and clear the table (0x20 entries).
        ::Memory::TryWrite32(kInterruptHandlerTablePtrAddr, kInterruptHandlerTableAddr);
        if (auto* table = ::Memory::GetPointer(kInterruptHandlerTableAddr, kInterruptHandlerTableBytes)) {
            std::memset(table, 0, kInterruptHandlerTableBytes);
        } else {
            for (size_t offset = 0; offset < kInterruptHandlerTableBytes; offset += 4) {
                ::Memory::Write32(kInterruptHandlerTableAddr + static_cast<uint32_t>(offset), 0);
            }
        }

        // mask all device interrupts, from mem 0 through pi acr (0..27)
        ::Memory::Write32(kGlobalInterruptMaskAddr, 0xfffffff0u);
        ::Memory::Write32(kLocalInterruptMaskAddr, 0);
        const uint32_t externalHandler = GUEST_ADDRESS(ExternalInterruptHandler);
        if (IsGuestSymbolKnown(externalHandler)) {
            ::Memory::Write32(kExceptionTableAddr + 4 * kExternalInterruptException, externalHandler);
        }
    } catch (const ::Memory::AccessViolation& e) {
        LogMemoryError(RT_TAG_OS, "OS____InterruptInit", e);
    }

    return 0;
}

extern "C" uint32_t OS__ExceptionInit(uint32_t r3, uint32_t r4, uint32_t r5, uint32_t r6, uint32_t r7, uint32_t r8, uint32_t r20)
{
    (void)r3;
    (void)r4;
    (void)r5;
    (void)r6;
    (void)r7;
    (void)r8;
    (void)r20;

    std::call_once(exception_init_log_once, [&]() {
        RT_LOG(RT_TAG_OS) << "OS__ExceptionInit called: r3=" << r3 << " r4=" << r4 << " r5=" << r5
                  << " r6=" << r6 << " r7=" << r7 << " r8=" << r8 << " r20=" << r20 << std::endl;
        RT_LOG(RT_TAG_OS) << "OSExceptionInit: skipped exception vector setup" << std::endl;
    });

    // The vectors are skipped, but the handler table is still set up so
    // __OSGetExceptionHandler and __OSSetExceptionHandler use OSExceptionTable.
    constexpr uint32_t kExceptionCount = 15;
    try {
        const uint32_t defaultHandler = GUEST_ADDRESS(OSDefaultExceptionHandler);
        if (IsGuestSymbolKnown(defaultHandler)) {
            for (uint32_t i = 0; i < kExceptionCount; ++i) {
                ::Memory::Write32(kExceptionTableAddr + i * 4, defaultHandler);
            }
        }
        ::Memory::TryWrite32(GUEST_ADDRESS(OS::sExceptionTable), kExceptionTableAddr);
    } catch (const ::Memory::AccessViolation& e) {
        LogMemoryError(RT_TAG_OS, "OS__ExceptionInit", e);
    }
    return 0;
}

extern "C" uint32_t __OSSetInterruptHandler_hle(uint32_t interrupt, uint32_t handler)
{
    constexpr uint32_t kMaxInterrupts = 32;

    if (interrupt >= kMaxInterrupts) {
        return 0;
    }

    const uint32_t entryAddr = kInterruptHandlerTableAddr + interrupt * 4u;
    uint32_t previous = 0;
    try {
        previous = ::Memory::Read32(entryAddr);
        ::Memory::Write32(entryAddr, handler);
    } catch (const ::Memory::AccessViolation& e) {
        LogMemoryError(RT_TAG_OS, "__OSSetInterruptHandler_HLE", e);
    }

    return previous;
}

static uint32_t UpdateGlobalInterruptMask(uint32_t mask, bool masked)
{
    const int32_t level = OS__DisableInterrupts();
    uint32_t previous = 0;
    try {
        previous = ::Memory::Read32(kGlobalInterruptMaskAddr);
        ::Memory::Write32(kGlobalInterruptMaskAddr, masked ? previous | mask : previous & ~mask);
    } catch (const ::Memory::AccessViolation& e) {
        LogMemoryError(RT_TAG_OS, "UpdateGlobalInterruptMask", e);
    }

    OS__RestoreInterrupts(level);
    return previous;
}

extern "C" uint32_t OS____MaskInterrupts_HLE(uint32_t mask)
{
    return UpdateGlobalInterruptMask(mask, true);
}

extern "C" uint32_t __OSUnmaskInterrupts_hle(uint32_t mask)
{
    const uint32_t previous = UpdateGlobalInterruptMask(mask, false);
    if (g_dspInterruptPending) OS_HLE_RequestInterruptService();
    return previous;
}

extern "C" uint32_t SetInterruptMask_HLE(uint32_t pending, uint32_t)
{
    // the sdk updates one device group per call, starting at the highest pending bit
    constexpr uint32_t groups[] = {
        0xf8000000u, 0x07000000u, 0x00800000u, // mem, dsp, ai
        0x00700000u, 0x000e0000u, 0x00018000u, // exi 0, 1, 2
        0x00007ff0u, // pi
    };
    for (uint32_t group : groups) {
        if (pending & group) return pending & ~group;
    }
    return pending;
}

PPC_NATIVE_OVERRIDE(OSDisableInterrupts, OS__DisableInterrupts, int32_t, (), ());
PPC_NATIVE_OVERRIDE(OSEnableInterrupts, OS__EnableInterrupts, int32_t, (), ());
PPC_NATIVE_OVERRIDE(OSRestoreInterrupts, OS__RestoreInterrupts, int32_t, (int32_t level), (level));
PPC_NATIVE_OVERRIDE(__OSInterruptInit, OS____InterruptInit, uint32_t, (uint32_t r3, uint32_t r4, uint32_t r5, uint32_t r6, uint32_t r7, uint32_t r8), (r3, r4, r5, r6, r7, r8));
PPC_NATIVE_OVERRIDE(SetInterruptMask, SetInterruptMask_HLE, uint32_t, (uint32_t pending, uint32_t mask), (pending, mask));
PPC_NATIVE_OVERRIDE(OSExceptionInit, OS__ExceptionInit, uint32_t, (uint32_t r3, uint32_t r4, uint32_t r5, uint32_t r6, uint32_t r7, uint32_t r8, uint32_t r20), (r3, r4, r5, r6, r7, r8, r20));
REGISTER_NATIVE_FUNCTION(__OSSetInterruptHandler, __OSSetInterruptHandler_hle);
REGISTER_NATIVE_FUNCTION(__OSUnmaskInterrupts, __OSUnmaskInterrupts_hle);

// guest code that enters the exception handler itself. nothing on the host raises one.
extern "C" void OS____DispatchInterrupt_HLE() { DeliverPendingInterrupts(); }
PPC_NATIVE_OVERRIDE_VOID(__OSDispatchInterrupt, OS____DispatchInterrupt_HLE, (), ());

// the reset and power buttons, which only report through ios
extern "C" uint32_t OS____StateEventHandler_HLE(uint32_t, uint32_t) { return 0; }
PPC_NATIVE_OVERRIDE(__OSStateEventHandler, OS____StateEventHandler_HLE, uint32_t, (uint32_t result, uint32_t argument), (result, argument));

PPC_NATIVE_OVERRIDE(__OSMaskInterrupts, OS____MaskInterrupts_HLE, uint32_t, (uint32_t mask), (mask));

// ----------------------------------------------------------------------------
// OSSetPowerCallback: sets the power-button callback pointer in the SDA (r13);
// the real STM/IOS registration is stubbed.
// ----------------------------------------------------------------------------
extern "C" uint32_t OSSetPowerCallback_HLE(uint32_t newCallback)
{
    const uint32_t defaultPower = GUEST_ADDRESS(__OSDefaultPowerCallback);
    const uint32_t callbackPtr = GUEST_ADDRESS(STM::sPowerCallback);

    const int32_t oldLevel = OS__DisableInterrupts();
    uint32_t oldCallback = 0;
    if (::Memory::TryRead32(callbackPtr, oldCallback)) {
        if (newCallback == 0 && IsGuestSymbolKnown(defaultPower)) {
            newCallback = defaultPower;
        }
        ::Memory::TryWrite32(callbackPtr, newCallback);
        ::Memory::TryWrite32(GUEST_ADDRESS(STM::sHandlerActive), 1);
    }
    OS__RestoreInterrupts(oldLevel);
    return oldCallback == defaultPower ? 0 : oldCallback;
}

// Register the function
PPC_NATIVE_OVERRIDE(OSSetPowerCallback, OSSetPowerCallback_HLE, uint32_t, (uint32_t callback), (callback));
