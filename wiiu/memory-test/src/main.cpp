// Guest memory system test for the Wii U backend; see ../CMakeLists.txt.
#include "guest_abi/memory_access.h"
#include "memory.h"

#include <coreinit/thread.h>
#include <coreinit/time.h>
#include <whb/log.h>
#include <whb/log_cafe.h>
#include <whb/log_udp.h>
#include <whb/proc.h>

#include <cstdint>
#include <exception>

#define LOG(...) WHBLogPrintf("[wiicompiled-wiiu] mem-test: " __VA_ARGS__)

extern uint32_t g_testFifoWrites;

namespace {
int g_failures = 0;

void Check(bool ok, const char* what) {
    if (!ok) ++g_failures;
    LOG("%s %s", ok ? "ok  " : "FAIL", what);
}

void RunTests() {
    Memory::Init(Memory::Config::WiiDefaults());
    Check(GuestFlat::IsActive(), "backend active");
    Check(GuestFlat::RequiresCheckedAccess(), "checked access (no flat view)");

    // MEM1: cached, uncached and physical views alias the same bytes.
    Memory::Write32(0x80001234u, 0xDEADBEEFu);
    Check(Memory::Read32(0xC0001234u) == 0xDEADBEEFu, "MEM1 cached -> uncached mirror");
    Check(Memory::Read32(0x00001234u) == 0xDEADBEEFu, "MEM1 cached -> physical mirror");
    Check(Memory::Read8(0x80001234u) == 0xDE && Memory::Read16(0x80001236u) == 0xBEEF,
          "big-endian byte order within a word");

    // MEM2 (NDEV-sized, 128 MiB), including its last word.
    Memory::Write32(0xD0000010u, 0x12345678u);
    Check(Memory::Read32(0x90000010u) == 0x12345678u, "MEM2 uncached -> cached mirror");
    Check(Memory::Read32(0x10000010u) == 0x12345678u, "MEM2 uncached -> physical mirror");
    Memory::Write32(0x97FFFFFCu, 0xCAFEF00Du);
    Check(Memory::Read32(0xD7FFFFFCu) == 0xCAFEF00Du, "MEM2 last word");

    // 64-bit and float accesses.
    Memory::Write64(0x80100000u, 0x0123456789ABCDEFull);
    Check(Memory::Read64(0x80100000u) == 0x0123456789ABCDEFull, "64-bit round trip");
    Check(Memory::Read32(0x80100000u) == 0x01234567u, "64-bit store is big-endian");
    Memory::WriteFloat32(0x80100010u, 1.5);
    Check(Memory::Read32(0x80100010u) == 0x3FC00000u, "float32 store bits");

    // Kamek overlay above MEM1 and the locked cache.
    Memory::Write32(0x81800010u, 0xAABBCCDDu);
    Check(Memory::Read32(0x81800010u) == 0xAABBCCDDu, "Kamek overlay");
    Memory::Write32(0xE0000100u, 0x11223344u);
    Check(Memory::Read32(0xE0000100u) == 0x11223344u, "locked cache");

    // The helpers translated code calls.
    MemoryInline::FlatWriteRam32(0x80200000u, 0x55667788u);
    Check(MemoryInline::FlatRead32(0xC0200000u) == 0x55667788u, "FlatWriteRam32 / FlatRead32");
    MemoryInline::FlatWrite16(0x80200004u, 0x99AAu);
    Check(MemoryInline::FlatRead16(0x80200004u) == 0x99AAu, "FlatWrite16 / FlatRead16");
    MemoryInline::FlatZero32(0x80200000u);
    Check(MemoryInline::FlatRead32(0x80200000u) == 0u, "FlatZero32 (dcbz)");

    // A GX FIFO store must reach the HLE hook rather than RAM.
    const uint32_t fifoBefore = g_testFifoWrites;
    MemoryInline::FlatWrite32(0xCC008000u, 0x61000000u);
    Check(g_testFifoWrites == fifoBefore + 1, "GX FIFO store reaches the HLE hook");

    // Unmapped reads are reported, not silently answered.
    bool threw = false;
    try {
        (void)Memory::Read32(0x50000000u);
    } catch (const std::exception&) {
        threw = true;
    }
    Check(threw, "unmapped read throws");

    // Throughput of the checked path on this host.
    OSTime t0 = OSGetSystemTime();
    uint32_t sum = 0;
    for (uint32_t a = 0x80000000u; a < 0x80000000u + 0x01000000u; a += 4)
        sum += MemoryInline::FlatRead32(a);
    OSTime t1 = OSGetSystemTime();
    LOG("4M FlatRead32 in %d ms (sum %08x)", (int)OSTicksToMilliseconds(t1 - t0), sum);
    for (uint32_t a = 0x80000000u; a < 0x80000000u + 0x01000000u; a += 4)
        MemoryInline::FlatWriteRam32(a, a);
    OSTime t2 = OSGetSystemTime();
    LOG("4M FlatWriteRam32 in %d ms", (int)OSTicksToMilliseconds(t2 - t1));
}
} // namespace

int main(int, char**) {
    WHBProcInit();
    WHBLogCafeInit();
    WHBLogUdpInit();
    try {
        RunTests();
    } catch (const std::exception& e) {
        ++g_failures;
        LOG("FAIL exception: %s", e.what());
    }
    LOG("done: %d failure(s)", g_failures);

    while (WHBProcIsRunning()) {
        OSSleepTicks(OSMillisecondsToTicks(100));
    }
    WHBLogUdpDeinit();
    WHBLogCafeDeinit();
    WHBProcShutdown();
    return 0;
}
