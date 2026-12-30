#pragma once

#include "arithmetic.h"
#include "branch.h"
#include "multiply.h"
#include "parallel.h"
#include "transfer.h"

namespace WiiDsp {

// constant instruction words fold the decoder and operand selection out of native blocks.
[[clang::always_inline]] inline void Execute(Core& c, u16 op) {
    ++c.pc;
    auto pending = op >= 0x3000 ? Parallel(c, op) : WriteBack{};
    if (op && !Transfer(c, op) && !Branch(c, op) && !Arithmetic(c, op) && !Multiply(c, op)) {
        c.host->Fault("unknown dsp opcode");
        c.control |= 4;
        return;
    }
    pending.Apply(c);
    if (c.r[15] && c.r[14] && c.pc - 1 == c.r[14]) {
        if (--c.r[15]) {
            c.pc = c.r[12];
        } else {
            c.Pop(0);
            c.Pop(2);
            c.Pop(3);
        }
    }
}

template <u16 Op>
inline void ExecuteFixed(Core& c) { Execute(c, Op); }

inline void EnterException(Core& c) {
    if (!c.exceptions || (!(c.r[19] & 0x0200) && !(c.exceptions & 0x80))) return;
    const unsigned vector = std::bit_width(c.exceptions) - 1;
    c.Push(0, c.pc);
    c.Push(1, c.r[19]);
    c.r[19] &= ~(vector == 7 ? 0x0800 : 0x0200);
    c.exceptions &= ~(1u << vector);
    c.pc = 2 * vector;
}

inline unsigned Dispatch(Core& c, unsigned budget, bool& native) {
    // a masked request must be taken as soon as the program enables it.
    if (c.control & 2) {
        c.ExternalInterrupt();
        if (c.control & 2) budget = 1;
    }
    EnterException(c);
    const auto pc = c.pc;
    const auto version = c.codeVersion;
    const auto count = RunCompiled(c, budget);
    native = count != 0;
    if (c.reportProgram && pc < c.iram.size()) {
        c.host->Program(c.imageId, native);
        c.reportProgram = false;
    }
    if (!native) Execute(c, c.Instruction(c.pc));
    if (version != c.codeVersion) {
        c.imageId = c.ImageId();
        c.reportProgram = true;
    }
    return native ? count : 1;
}

inline bool Step(Core& c) {
    bool native = false;
    if (!(c.control & 4)) Dispatch(c, 1, native);
    return native;
}

inline unsigned Run(Core& c, unsigned budget) {
    unsigned total = 0;
    while (total < budget && !c.irq && !(c.control & 4)) {
        bool native;
        total += Dispatch(c, budget - total, native);
    }
    return total;
}

}
