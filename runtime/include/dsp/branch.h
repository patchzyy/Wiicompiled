#pragma once

#include "registers.h"

namespace WiiDsp {

inline unsigned InstructionSize(u16 op) {
    switch (op & 0xffe0) {
    case 0x0060: // bloop
    case 0x0080: // lri
    case 0x00c0: // lr
    case 0x00e0: // sr
        return 2;
    }
    if ((op & 0xff00) == 0x1100 || (op & 0xff00) == 0x1600) // bloopi, si
        return 2;
    if ((op & 0xfff0) == 0x0290 || (op & 0xfff0) == 0x02b0) // jcc, callcc
        return 2;
    switch (op & 0xfeff) {
    case 0x0200: // addi
    case 0x0220: // xori
    case 0x0240: // andi
    case 0x0260: // ori
    case 0x0280: // cmpi
    case 0x02a0: // andf
    case 0x02c0: // andcf
        return 2;
    default:
        return 1;
    }
}

namespace BranchOps {

inline void SkipInstruction(Core& c) {
    c.pc = static_cast<u16>(c.pc + InstructionSize(c.Instruction(c.pc)));
}

inline void BeginLoop(Core& c, u16 count, bool block) {
    const u16 end = block ? c.Fetch() : c.pc;
    if (count == 0) {
        c.pc = end;
        // a block ends at its last word, which can be an operand.
        if (block) ++c.pc;
        else SkipInstruction(c);
        return;
    }
    c.Push(0, c.pc);
    c.Push(2, end);
    c.Push(3, count);
}

} // namespace BranchOps

[[clang::always_inline]] inline bool Branch(Core& c, u16 op) {
    if (op == 0x0021) {
        c.control |= 0x0004;
        --c.pc;
        return true;
    }
    if ((op & 0xffc0) == 0x0040) {
        BranchOps::BeginLoop(c, c.Read(op & 0x1f), (op & 0x20) != 0);
        return true;
    }
    if ((op & 0xfe00) == 0x1000) {
        BranchOps::BeginLoop(c, op & 0xff, (op & 0x100) != 0);
        return true;
    }

    const unsigned cc = op & 0xf;
    if ((op & 0xff00) == 0x1700) {
        if (c.Condition(cc)) {
            const u16 target = c.Read((op >> 5) & 7);
            if (op & 0x10)
                c.Push(0, c.pc);
            c.pc = target;
        }
        return true;
    }

    const unsigned kind = op & 0xfff0;
    switch (kind) {
    case 0x0270:
        if (!c.Condition(cc))
            BranchOps::SkipInstruction(c);
        return true;
    case 0x0290:
    case 0x02b0: {
        // both paths consume the address word.
        const u16 target = c.Fetch();
        if (c.Condition(cc)) {
            if (kind == 0x02b0)
                c.Push(0, c.pc);
            c.pc = target;
        }
        return true;
    }
    case 0x02d0:
    case 0x02f0:
        if (c.Condition(cc)) {
            if (kind == 0x02f0)
                c.r[19] = c.Pop(1);
            c.pc = c.Pop(0);
        }
        return true;
    default:
        return false;
    }
}

} // namespace WiiDsp
