// link with the second fixture from fastgen_object_tests and the runtime unwind handler.
#include "guest_abi/cpu_context.h"
#include <cstdio>

static int initializations;
extern "C" void fg_test_init() { ++initializations; }
extern "C" void fg_test_guard(CpuContext *);
extern "C" void fg_test_throw(CpuContext *cpu) {
    for (auto &value : cpu->fpr)
        value.raw = 0;
    throw 123;
}

int main() {
    if (initializations != 1) {
        std::fprintf(stderr, "initializer ran %d times\n", initializations);
        return 1;
    }
    CpuContext cpu{};
    constexpr uint64_t seed = 0x7ff8000000000000ull;
    for (unsigned i = 0; i < 32; ++i)
        cpu.fpr[i].raw = seed + i;
    try {
        fg_test_guard(&cpu);
    } catch (int value) {
        for (unsigned i = 0; i < 32; ++i) {
            if (cpu.fpr[i].raw != ((i == 14 || i == 31) ? seed + i : 0)) {
                std::fprintf(stderr, "incorrect guest f%u after exception\n", i);
                return 1;
            }
        }
        return value == 123 ? 0 : 1;
    }
    std::fprintf(stderr, "missing exception\n");
    return 1;
}
