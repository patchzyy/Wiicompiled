// PpcFixedNonvolatileFprGuard (statically lowered guarded calls) must leave CpuContext exactly as
// the dynamic PpcNonvolatileFprGuard that InvokeDirectCpu applies with the same mask: the masked
// nonvolatile FPRs come back, every other register keeps what the callee wrote.
#include "guest_abi/dispatch.h"

#include <cstdint>
#include <cstdio>
#include <cstring>

namespace {

int g_failures = 0;

uint64_t Pattern(uint32_t seed, unsigned i) {
    uint64_t x = (static_cast<uint64_t>(seed) << 32) ^ (0x9E3779B97F4A7C15ull * (i + 1));
    x ^= x >> 29;
    return x * 0xBF58476D1CE4E5B9ull;
}

void Fill(CpuContext& ctx, uint32_t seed) {
    for (unsigned i = 0; i < 32; ++i) {
        ctx.fpr[i].raw = Pattern(seed, i);
    }
}

// The callee: overwrites every FPR, as a body that saves, uses and restores f14..f31 might
// leave them if its own restore did not reproduce the caller's bits.
void Callee(CpuContext& ctx) { Fill(ctx, 0xC0FFEEu); }

void CheckDynamic(uint32_t mask, bool preserveGprs) {
    CpuContext cpu{};
    Fill(cpu, mask);
    for (unsigned i = 0; i < 32; ++i) cpu.gpr[i] = i;
    {
        PpcNonvolatileFprGuard fprGuard(&cpu, mask);
        PpcNonvolatileGprGuard gprGuard(&cpu, preserveGprs);
        Callee(cpu);
        for (unsigned i = 0; i < 32; ++i) cpu.gpr[i] = ~i;
        cpu.cr = 0x87654321u;
        cpu.gqr[0] = 0x12345678u;
    }
    for (unsigned i = 0; i < 32; ++i) {
        const bool restored = i >= 14 && (mask & (1u << i)) != 0;
        if (cpu.fpr[i].raw != Pattern(restored ? mask : 0xC0FFEEu, i) ||
            cpu.gpr[i] != (preserveGprs && i >= 14 ? i : ~i)) {
            std::fprintf(stderr, "FAIL dynamic mask %08x, register %u\n", mask, i);
            ++g_failures;
            return;
        }
    }
    if (cpu.cr != 0x87654321u || cpu.gqr[0] != 0x12345678u) ++g_failures;
}

template <uint32_t Mask>
void Check(const char* name) {
    CpuContext dynamicCtx{};
    CpuContext fixedCtx{};
    Fill(dynamicCtx, Mask);
    Fill(fixedCtx, Mask);
    {
        PpcNonvolatileFprGuard guard(&dynamicCtx, Mask);
        Callee(dynamicCtx);
    }
    {
        PpcFixedNonvolatileFprGuard<Mask> guard(&fixedCtx);
        Callee(fixedCtx);
    }
    CpuContext expected{};
    Fill(expected, 0xC0FFEEu);
    const uint32_t effective = Mask & kPpcAllNonvolatileFprMask;
    for (unsigned i = 0; i < 32; ++i) {
        const bool restored = (effective & (1u << i)) != 0;
        const uint64_t want = restored ? Pattern(Mask, i) : expected.fpr[i].raw;
        if (fixedCtx.fpr[i].raw != want || dynamicCtx.fpr[i].raw != want) {
            std::fprintf(stderr, "FAIL %s: f%u fixed=%016llx dynamic=%016llx want=%016llx\n", name, i,
                         static_cast<unsigned long long>(fixedCtx.fpr[i].raw),
                         static_cast<unsigned long long>(dynamicCtx.fpr[i].raw),
                         static_cast<unsigned long long>(want));
            ++g_failures;
        }
    }
    if (std::memcmp(&fixedCtx, &dynamicCtx, sizeof(CpuContext)) != 0) {
        std::fprintf(stderr, "FAIL %s: contexts differ outside the FPRs\n", name);
        ++g_failures;
    }
}

} // namespace

int main() {
    CheckDynamic(0, false);
    CheckDynamic(0x00003fffu, true);
    CheckDynamic(0xaaaaaaaa, false);
    for (unsigned first = 14; first < 32; ++first) {
        uint32_t mask = 0;
        for (unsigned last = first; last < 32; ++last) {
            mask |= 1u << last;
            CheckDynamic(mask, true);
        }
    }
    Check<0x80000000u>("f31");
    Check<0xC0000000u>("f30-f31");
    Check<0xFF800000u>("f23-f31");
    Check<0xFFFFC000u>("f14-f31");
    Check<0x00004000u>("f14");
    Check<0x00FF0000u>("f16-f23");
    Check<0xA0014000u>("non-contiguous");
    Check<0xFFFFFFFFu>("volatile bits ignored");
    if (g_failures != 0) {
        std::fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    std::puts("fpr guard tests passed");
    return 0;
}
