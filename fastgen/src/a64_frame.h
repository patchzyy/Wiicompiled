// stack frame of arm64: prologue with page probes and the epilogue
#pragma once
#include "a64_asm.h"

struct ArmStack {
    static constexpr int pageSize = 4096, firstGpr = 19, firstFpr = 32 + 8;

    u64 saved = 0;       // rows of the allocator
    bool linked = false; // has a frame record, always the case with saved registers
    int size = 0;        // bytes below the record and the saved registers
    u32 begin = 0, prologue = 0;

    // registers are saved two at a time
    u8 pairs(int first, int count) const {
        u8 mask = 0;
        for (int i = 0; i < count; i++)
            if (saved >> (first + i * 2) & 3)
                mask |= u8(1 << i);
        return mask;
    }
    u8 gprs() const { return pairs(firstGpr, 5); }
    u8 fprs() const { return pairs(firstFpr, 4); }
    int record() const { return linked ? 16 + 16 * (std::popcount(gprs()) + std::popcount(fprs())) : 0; }
    // distance from the stack pointer of the body to the one of the caller
    int top() const { return size + record(); }
    bool together() const { return top() <= 512; } // one step for all of it

    void registers(Arm &a, bool load, int at) const {
        for (int i = 0; i < 5; i++)
            if (gprs() >> i & 1)
                a.pair(load, false, firstGpr + i * 2 + 1, firstGpr + i * 2, Arm::SP, at -= 16);
        for (int i = 0; i < 4; i++)
            if (fprs() >> i & 1)
                a.pair(load, true, 8 + i * 2 + 1, 8 + i * 2, Arm::SP, at -= 16);
    }
    // the guard page only grows one page at a time
    static void lower(Arm &a, int bytes) {
        constexpr int unrolled = 8;
        const int pages = bytes / pageSize;
        auto page = [&] {
            a.addi(Arm::SP, Arm::SP, -pageSize, 1);
            a.str(Arm::ZR, Arm::SP, 0, 8);
        };
        if (pages <= unrolled)
            for (int i = 0; i < pages; i++)
                page();
        else {
            a.movi(16, u32(pages));
            const u32 loop = a.here();
            page();
            a.arith12(0x71000000, 16, 16, 1, 1);
            a.op(0x54000000 | ((loop - a.here()) / 4 & 0x7ffff) << 5 | Arm::NE);
        }
        a.addi(Arm::SP, Arm::SP, -(bytes % pageSize), 1);
    }

    void enter(Arm &a) {
        begin = a.here();
        if (linked) {
            const int step = together() ? top() : record();
            a.addi(Arm::SP, Arm::SP, -step, 1);
            a.pair(false, false, 29, 30, Arm::SP, step - 16);
            a.addi(29, Arm::SP, step - 16, 1);
            registers(a, false, step - 16);
        }
        if (!linked || !together())
            lower(a, size);
        prologue = a.here() - begin;
    }
    // everything except the ret or the tail jump
    void leave(Arm &a) const {
        if (!linked) {
            a.addi(Arm::SP, Arm::SP, size, 1);
            return;
        }
        const int step = together() ? top() : record();
        if (!together())
            a.addi(Arm::SP, Arm::SP, size, 1);
        registers(a, true, step - 16);
        a.pair(true, false, 29, 30, Arm::SP, step - 16);
        a.addi(Arm::SP, Arm::SP, step, 1);
    }
    // after Arm::finish
    void describe(Arm &a) const {
        ArmFrame frame{begin, a.here(), prologue, linked, gprs(), fprs(), u32(top()), a.guards};
        for (GuardRegion &guard : frame.guards) {
            guard.begin -= begin;
            guard.end -= begin;
        }
        a.O.frames.push_back(std::move(frame));
    }
};
