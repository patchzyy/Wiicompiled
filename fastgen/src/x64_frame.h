// stack frame: prologue with page probes, epilogue and their unwind codes
#pragma once
#include "x64_asm.h"
#include <bit>
#include <iterator>

struct Frame {
    static constexpr int pageSize = 4096;
    static constexpr int pushOrder[] = {RBP, R12, R13, R14};

    u32 saved = 0; // kept registers this function changes
    int size = 0;  // bytes below them
    u32 begin = 0;
    u8 prologue = 0;
    std::vector<std::pair<u8, u16>> codes;

    int pushes() const { return std::popcount(saved); }
    // distance from rsp to the return address
    int top() const { return size + pushes() * 8; }
    bool empty() const { return !size && !saved; }

    static void push(Asm &a, int r) {
        a.rex(0, 0, -1, r);
        a.b(u8(0x50 | (r & 7)));
    }
    static void pop(Asm &a, int r) {
        a.rex(0, 0, -1, r);
        a.b(u8(0x58 | (r & 7)));
    }

    // the guard page only grows one page at a time. rax is the only register without an argument
    void probe(Asm &a) const {
        constexpr int unrolled = 8;
        const int pages = (size + 8) / pageSize;
        if (pages <= unrolled) {
            for (int i = 1; i <= pages; i++)
                a.rm(0x85, RSP, Asm::at(RSP, -i64(i) * pageSize));
            return;
        }
        a.rr(0xc7, 0, RAX, 1); // mov rax, -pageSize
        a.d32(u32(-pageSize));
        const u32 loop = a.here();
        a.rm(0x85, RSP, Asm::at(RSP, 0, RAX));
        a.ali(A_SUB, RAX, pageSize, 1);
        a.ali(7, RAX, -i64(pages) * pageSize, 1);
        a.b(0x70 | C_GE);
        a.b(u8(loop - (a.here() + 1)));
    }

    void enter(Asm &a) {
        begin = a.here();
        codes.clear();
        auto code = [&](u16 operation) { codes.push_back({u8(a.here() - begin), operation}); };
        for (int r : pushOrder)
            if (saved >> r & 1) {
                push(a, r);
                code(u16(r << 4));
            }
        if (size) {
            probe(a);
            a.ali(A_SUB, RSP, size, 1);
            const u32 units = u32(size) / 8;
            // large sizes follow their code, so they come first in this order
            auto value = [&](u32 v) { codes.push_back({u8(v), u16(v >> 8 & 0xff)}); };
            if (size <= 128)
                code(u16(2 | (units - 1) << 4));
            else if (units <= 0xffff) {
                value(units);
                code(1);
            } else {
                value(u32(size) >> 16);
                value(u32(size) & 0xffff);
                code(0x11);
            }
        }
        prologue = u8(a.here() - begin);
    }

    // everything except the ret or the tail jump
    void leave(Asm &a) const {
        const u32 first = a.here();
        if (size)
            a.ali(A_ADD, RSP, size, 1);
        for (int i = int(std::size(pushOrder)) - 1; i >= 0; i--)
            if (saved >> pushOrder[i] & 1)
                pop(a, pushOrder[i]);
        if (!empty())
            a.epilogues.push_back({first, a.here()});
    }

    // after Asm::finish
    void describe(Asm &a) const {
        const std::vector<std::pair<u8, u16>> reversed(codes.rbegin(), codes.rend());
        std::vector<GuardRegion> guards = a.guards;
        for (GuardRegion &guard : guards) {
            guard.begin -= begin;
            guard.end -= begin;
        }
        a.O.epilogues.insert(a.O.epilogues.end(), a.epilogues.begin(), a.epilogues.end());
        a.O.unwind(begin, a.here(), reversed, prologue, guards);
    }
};
