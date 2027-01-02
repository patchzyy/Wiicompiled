#include "probe.h"
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace {
void check(bool ok) {
    if (!ok)
        std::abort();
}

void save(const char* file, const void* data, size_t bytes) {
    auto* f = std::fopen(file, "wb");
    check(f && std::fwrite(data, 1, bytes, f) == bytes && std::fclose(f) == 0);
}

struct Point {
    uint32_t pc, gpr[32], cr, lr, xer, fpscr;
};
static_assert(sizeof(Point) == 37 * 4);
std::vector<Point> points;
CpuContext* tracing = nullptr;

void capture(const CpuContext* cpu, uint32_t pc) {
    Point p{pc, {}, cpu->cr, cpu->lr, cpu->xer, cpu->fpscr};
    std::copy_n(cpu->gpr, 32, p.gpr);
    points.push_back(p);
}
}

#define BLOCK(symbol, pc) extern "C" void symbol(CpuContext*);
#if defined(PROBE_BEAN)
#include "stock.inc"
#include "trace.inc"
#elif defined(PROBE_WII)
#include "wii.inc"
#else
extern "C" void func_80004000(CpuContext*);
#endif
#undef BLOCK

static void run(CpuContext* entry) {
#if defined(PROBE_BEAN)
    CpuContext cpu{};
    CpuContextScope scope(&cpu);
    cpu.msr = 0x2032;
    cpu.pc = 0x80004000;
    capture(&cpu, cpu.pc);
#define BLOCK(symbol, pc) symbol(&cpu); if (pc) capture(&cpu, pc);
#include "stock.inc"
#undef BLOCK
    save("stock.bin", points.data(), sizeof(Point) * points.size());
    points.clear();
    cpu = CpuContext{};
    cpu.msr = 0x2032;
    cpu.pc = 0x80004000;
    capture(&cpu, cpu.pc);
    tracing = &cpu;
#define BLOCK(symbol, pc) symbol(&cpu);
#include "trace.inc"
#undef BLOCK
    tracing = nullptr;
    save("trace.bin", points.data(), sizeof(Point) * points.size());
#elif defined(PROBE_WII)
    using Function = void (*)(CpuContext*);
    static constexpr Function functions[] = {
#define BLOCK(symbol, pc) symbol,
#include "wii.inc"
#undef BLOCK
    };
    static_assert(std::size(functions) == 68);
    auto* f = std::fopen("cases.bin", "rb");
    check(f != nullptr);
    std::array<uint32_t, 5> row{};
    while (std::fread(row.data(), sizeof(row), 1, f)) {
        auto [op, a, b, cr, xer] = row;
        check(op < std::size(functions));
        CpuContext cpu{};
        CpuContextScope scope(&cpu);
        cpu.gpr[21] = a;
        cpu.gpr[16] = b;
        cpu.cr = cr;
        cpu.xer = xer;
        functions[op](&cpu);
        capture(&cpu, op);
    }
    check(std::feof(f) && std::fclose(f) == 0);
    save("wii.bin", points.data(), sizeof(Point) * points.size());
#else
    const char* which = std::getenv("WC_PROBE");
    check(which != nullptr);
    Memory::Write32(0x81610000, std::strtoul(which, nullptr, 10));
    func_80004000(entry);
    constexpr size_t bytes = 36 + 2048 * 4;
    save("assertions.bin", Memory::GetPointer(0x81600000, bytes), bytes);
#endif
}

void AccuracyProbe(bool trace, uint32_t pc, CpuContext* cpu) {
    check(cpu != nullptr);
    if (trace) {
        check(cpu == tracing && !points.empty() && points.back().pc == pc);
        capture(cpu, pc + 4);
        return;
    }
    static bool started = false;
    check(!started && pc == 0);
    started = true;
    run(cpu);
}

extern "C" __attribute__((sysv_abi)) void PROBE_ENTRY(uint32_t pc, CpuContext* cpu) {
    ReportMissingCpuTarget<false>(pc, cpu);
}

extern "C" __attribute__((sysv_abi)) void PROBE_TRACE(uint32_t pc, CpuContext* cpu) {
    ReportMissingCpuTarget<true>(pc, cpu);
}
