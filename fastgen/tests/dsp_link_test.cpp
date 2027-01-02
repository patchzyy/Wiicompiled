// link with the native object emitted by fastgen_object_tests.
#include "dsp/execute.h"
#include <cstdio>

using namespace WiiDsp;

extern "C" {
void (*dsp_whole_0[1024])(Core &);
void (*dsp_moves[384])(Core &, WriteBack *);
void (*dsp_mains[224])(Core &, const WriteBack *);
}

namespace {
void check(bool condition, const char *message) {
    if (!condition)
        throw message;
}

void test() {
    Core c;
    c.imageId = 5;
    c.iram.fill(0);
    dsp_whole_0[0] = [](Core &core) { ++core.pc; };
    check(RunCompiled(c, 0) == 0 && c.pc == 0, "zero budget");
    check(RunCompiled(c, 3) == 3 && c.pc == 3, "budget");
    check(RunCompiled(c, 100) == 61 && c.pc == 64, "block boundary");
    c.iram[66] = 1;
    check(RunCompiled(c, 5) == 2 && c.pc == 66, "live instruction change");
    check(RunCompiled(c, 5) == 0 && c.pc == 66, "unknown instruction");
    c.pc = 4096;
    check(RunCompiled(c, 3) == 0, "pc out of range");
    c.pc = 0;
    c.imageId = 6;
    check(RunCompiled(c, 3) == 0 && c.pc == 0, "unrecognized image");
    c.imageId = 5;
    c.irq = true;
    check(RunCompiled(c, 3) == 1, "irq");
    c.irq = false;
    c.control = 4;
    check(RunCompiled(c, 3) == 1, "halt");
    c.control = 0;
    c.exceptions = 1;
    check(RunCompiled(c, 3) == 1, "exception");
    c.exceptions = 0;
    dsp_whole_0[0] = [](Core &core) { core.pc += 2; };
    check(RunCompiled(c, 5) == 1 && c.pc == 5, "two-word instruction");

    c.pc = 0;
    c.iram[0] = 0x3000;
    c.iram[1] = 0xffff;
    dsp_moves[0] = [](Core &core, WriteBack *p) {
        ++core.pc;
        *p = {};
        p->Add(1, 0x1234);
    };
    dsp_moves[383] = [](Core &core, WriteBack *p) {
        ++core.pc;
        *p = {};
        p->Add(2, 0x5678);
    };
    dsp_mains[0] = dsp_mains[223] = [](Core &core, const WriteBack *p) {
        check(p->count == 1 && p->regs[0] == core.pc, "parallel operation order");
        core.r[p->regs[0]] = p->values[0];
    };
    check(RunCompiled(c, 2) == 2 && c.pc == 2 && c.r[1] == 0x1234 && c.r[2] == 0x5678,
          "image collision and parallel operations");

    dsp_whole_0[0] = [](Core &) { throw 123; };
    try {
        RunCompiled(c, 1);
    } catch (int value) {
        check(value == 123, "wrong exception");
        return;
    }
    throw "missing exception through generated frames";
}
} // namespace

int main() {
    try {
        test();
    } catch (const char *message) {
        std::fprintf(stderr, "%s\n", message);
        return 1;
    }
}
