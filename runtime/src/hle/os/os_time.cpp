#include "memory.h"
#include "hle_stubs.h"
#include "ppc_runtime.h"
#include "runtime_log.h"
#include "os_internal.h"

#include <cstdint>
#include <iostream>

// The host time base is one 64-bit value, so a single read is already the consistent pair the
// SDK's mftbu/mftb/mftbu retry loop produces, without its three clock reads.
namespace OsHleInternal {
uint64_t ReadSystemTime()
{
    const uint64_t timeBase = PPC_ReadTimeBase();
    const uint32_t baseHi = ::Memory::Read32(0x800030D8u);
    const uint32_t baseLo = ::Memory::Read32(0x800030DCu);
    const uint64_t base = (static_cast<uint64_t>(baseHi) << 32) | baseLo;
    return base + timeBase;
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

PPC_NATIVE_OVERRIDE_VOID(801AAD5C, OS__GetTime_HLE, (CpuContext* ctx), (ctx));


// ----------------------------------------------------------------------------
// OSGetSystemTime HLE - map system time structure to a 64-bit return
extern "C" uint32_t OS____GetSystemTime_801aad7c(uint32_t /*r3_hi*/, uint32_t /*r4_lo*/, uint32_t /*r5*/, int32_t /*r6*/, uint32_t /*r7*/, uint32_t /*r8*/) {
    // Save/disable interrupts (mirrors the original implementation).
    int saved_level = OS__DisableInterrupts_801a65ac();

    uint64_t now = 0;
    try {
        now = ReadSystemTime();
    } catch (const ::Memory::AccessViolation& e) {
        LogMemoryError(RT_TAG_OS, "OS____GetSystemTime_801aad7c", e);
        now = PPC_ReadTimeBase();
    }
    const uint32_t hi = static_cast<uint32_t>(now >> 32);
    const uint32_t lo = static_cast<uint32_t>(now & 0xFFFFFFFFu);
    OS__RestoreInterrupts_801a65d4(saved_level);

    if (CpuContext* ctx = CurrentCpuContext()) {
        ctx->gpr[3] = hi;
        ctx->gpr[4] = lo;
    }
    return hi;
}

PPC_NATIVE_OVERRIDE(801AAD7C, OS____GetSystemTime_801aad7c, uint32_t, (uint32_t r3_low, uint32_t r4_high, uint32_t r5_unused, int32_t r6_unused, uint32_t r7_unused, uint32_t r8_unused), (r3_low, r4_high, r5_unused, r6_unused, r7_unused, r8_unused));
