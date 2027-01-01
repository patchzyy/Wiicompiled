#include "memory.h"
#include "netplay_clock.h"
#include "hle_stubs.h"
#include "ppc_runtime.h"
#include "runtime_log.h"
#include "os_internal.h"

#include <cstdint>
#include <iostream>

// The host time base is one 64-bit value, so a single read is already the consistent pair the
// SDK's mftbu/mftb/mftbu retry loop produces, without its three clock reads.
namespace OsHleInternal {
uint64_t TimeToSystemTime(uint64_t ticks)
{
    return ticks + ::Memory::Read64(0x800030D8u);
}

uint64_t ReadSystemTime()
{
    // inspecting an alarm queue shouldn't advance the clock.
    if (Netplay::Clock::Enabled()) return TimeToSystemTime(Netplay::Clock::Peek());
    return TimeToSystemTime(PPC_ReadTimeBase());
}
} // namespace OsHleInternal

// OSGetTime -> returns 64-bit time base (hi in r3, lo in r4).
extern "C" void OS__GetTime_HLE(CpuContext* ctx)
{
    if (!ctx) {
        return;
    }

    const uint64_t timeBase = PPC_ReadTimeBase();
    ctx->gpr[3] = static_cast<uint32_t>(timeBase >> 32);
    ctx->gpr[4] = static_cast<uint32_t>(timeBase);
}

PPC_NATIVE_OVERRIDE_VOID(OSGetTime, OS__GetTime_HLE, (CpuContext* ctx), (ctx));


extern "C" void OS____GetSystemTime(CpuContext* ctx)
{
    const int32_t level = OS__DisableInterrupts();
    uint64_t now = 0;
    try {
        now = TimeToSystemTime(PPC_ReadTimeBase());
    } catch (const ::Memory::AccessViolation& e) {
        LogMemoryError(RT_TAG_OS, "OS____GetSystemTime", e);
        now = PPC_ReadTimeBase();
    }
    OS__RestoreInterrupts(level);
    ctx->gpr[3] = static_cast<uint32_t>(now >> 32);
    ctx->gpr[4] = static_cast<uint32_t>(now);
}

PPC_NATIVE_OVERRIDE_VOID(__OSGetSystemTime, OS____GetSystemTime, (CpuContext* ctx), (ctx));
