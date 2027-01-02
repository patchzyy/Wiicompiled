// x86-64 encoding for both cpu levels: three operand vex on v3, two operand sse on v2
#pragma once
#include "object.h"
#include "reader.h"
#include "target.h"
#include <algorithm>

enum { RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8, R9, R10, R11, R12, R13, R14, R15 };

// opcodes above 0xff carry the 0f escape byte
struct Asm {
    enum Prefix { P_NONE, P_66, P_F3, P_F2 };
    enum Map { M_0F = 1, M_0F38, M_0F3A };
    struct Mem {
        int base = -1, idx = -1;
        i64 disp = 0;
        bool rip = false;
        u32 sym = 0;
    };

    Obj &O;
    Bytes &X;
    explicit Asm(Obj &object) : O(object), X(object.text) {}

    static Mem at(int base, i64 disp = 0, int idx = -1) { return {base, idx, disp, false, 0}; }
    static Mem rip(u32 symbol, i64 disp = 0) { return {-1, -1, disp, true, symbol}; }
    static Mem constant(int offset) { return rip(SYM_CONST, offset); }

    u32 here() const { return u32(X.size()); }
    void b(u8 x) { X.push_back(x); }
    void d16(u32 x) {
        b(u8(x));
        b(u8(x >> 8));
    }
    void d32(u32 x) { append_value(X, x); }
    void d64(u64 x) { append_value(X, x); }
    // tail = immediate bytes between the field and the end of the instruction
    void rel(u32 symbol, i64 add, int tail = 0) {
        O.rt.push_back({here(), symbol, REL32});
        d32(u32(add - tail));
    }

    void rex(int w, int reg, int idx, int base, bool force = false) {
        auto high = [](int r) { return r >= 0 ? r >> 3 & 1 : 0; };
        const u8 value = u8(0x40 | w << 3 | high(reg) << 2 | high(idx) << 1 | high(base));
        if (value != 0x40 || force)
            b(value);
    }
    void modrr(int reg, int rm) { b(u8(0xc0 | (reg & 7) << 3 | (rm & 7))); }
    void modrm(int reg, const Mem &m, int tail = 0) {
        reg &= 7;
        if (m.rip) {
            b(u8(reg << 3 | 5));
            rel(m.sym, m.disp, tail);
            return;
        }
        if (m.disp != int32_t(m.disp))
            throw Bail{"displacement"};
        const bool sib = m.idx >= 0 || (m.base & 7) == RSP;
        const int mod = m.disp == 0 && (m.base & 7) != RBP ? 0 : m.disp == int8_t(m.disp) ? 1 : 2;
        b(u8(mod << 6 | reg << 3 | (sib ? 4 : m.base & 7)));
        if (sib)
            b(u8((m.idx >= 0 ? m.idx & 7 : 4) << 3 | (m.base & 7)));
        if (mod == 1)
            b(u8(m.disp));
        else if (mod == 2)
            d32(u32(m.disp));
    }
    void opcode(int op) {
        if (op > 0xff)
            b(0x0f);
        b(u8(op));
    }

    // ---- integer
    void rr(int op, int reg, int rm, int w = 0, bool byteReg = false) {
        rex(w, reg, -1, rm, byteReg);
        opcode(op);
        modrr(reg, rm);
    }
    void rm(int op, int reg, const Mem &m, int w = 0, bool byteReg = false, int tail = 0) {
        rex(w, reg, m.idx, m.base, byteReg);
        opcode(op);
        modrm(reg, m, tail);
    }
    void mov(int d, int s, int w = 0) {
        if (d != s)
            rr(0x8b, d, s, w);
    }
    // leaves the flags alone
    void movi_keep(int d, u32 v) {
        rex(0, 0, -1, d);
        b(u8(0xb8 | (d & 7)));
        d32(v);
    }
    void movi(int d, u32 v) {
        if (v)
            movi_keep(d, v);
        else
            rr(0x33, d, d);
    }
    void movi64(int d, u64 v) {
        if (v <= 0xffffffffu) {
            movi(d, u32(v));
            return;
        }
        rex(1, 0, -1, d);
        b(u8(0xb8 | (d & 7)));
        d64(v);
    }
    void ali(int sub, int r, i64 v, int w = 0) {
        rex(w, 0, -1, r);
        if (v == int8_t(v)) {
            b(0x83);
            modrr(sub, r);
            b(u8(v));
        } else if (r == RAX) {
            b(u8(sub << 3 | 5));
            d32(u32(v));
        } else {
            b(0x81);
            modrr(sub, r);
            d32(u32(v));
        }
    }
    void alim(int sub, const Mem &m, i64 v, int w = 0) {
        const bool tiny = v == int8_t(v);
        rex(w, 0, m.idx, m.base);
        b(tiny ? 0x83 : 0x81);
        modrm(sub, m, tiny ? 1 : 4);
        if (tiny)
            b(u8(v));
        else
            d32(u32(v));
    }
    void lea(int d, const Mem &m, int w = 0) { rm(0x8d, d, m, w); }
    // d = base + disp, base < 0 is a constant
    void add(int d, int base, i64 disp, int w = 0) {
        if (base < 0)
            movi_keep(d, u32(disp));
        else if (disp)
            lea(d, at(base, disp), w);
        else
            mov(d, base, w);
    }
    void sh(int sub, int r, int count, int w = 0) {
        rex(w, 0, -1, r);
        b(count == 1 ? 0xd1 : 0xc1);
        modrr(sub, r);
        if (count != 1)
            b(u8(count));
    }
    void shcl(int sub, int r, int w = 0) {
        rex(w, 0, -1, r);
        b(0xd3);
        modrr(sub, r);
    }
    void bswap(int r, int w = 0) {
        rex(w, 0, -1, r);
        b(0x0f);
        b(u8(0xc8 | (r & 7)));
    }
    void rol16(int r) {
        b(0x66);
        sh(S_ROL, r, 8);
    }
    void setcc(int cc, int r) {
        rex(0, 0, -1, r, r >= 4);
        b(0x0f);
        b(u8(0x90 | cc));
        modrr(0, r);
    }
    void cmov(int cc, int d, int s, int w = 0) { rr(0x140 | cc, d, s, w); }
    void call(const std::string &symbol) {
        b(0xe8);
        rel(O.sym(symbol), 0);
    }
    void jump(const std::string &symbol) {
        b(0xe9);
        rel(O.sym(symbol), 0);
    }

    // ---- big endian memory, sz 2 leaves the upper bits alone
    void movbe(int r, const Mem &m, int sz, bool store) {
        if (!g_v3)
            throw Bail{"movbe below v3"};
        if (sz == 2)
            b(0x66);
        rex(sz == 8, r, m.idx, m.base);
        b(0x0f);
        b(0x38);
        b(store ? 0xf1 : 0xf0);
        modrm(r, m);
    }
    void load_be(int d, const Mem &m, int sz) {
        if (sz == 1)
            rm(0x1b6, d, m);
        else if (sz == 2) {
            rm(0x1b7, d, m);
            rol16(d);
        } else if (g_v3)
            movbe(d, m, sz, false);
        else {
            rm(0x8b, d, m, sz == 8);
            bswap(d, sz == 8);
        }
    }
    void store_raw(const Mem &m, int r, int sz) {
        if (sz == 2)
            b(0x66);
        rm(sz == 1 ? 0x88 : 0x89, r, m, sz == 8, sz == 1 && r >= 4);
    }
    // tmp may be r when r is free to change
    void store_be(const Mem &m, int r, int sz, int tmp) {
        if (sz > 1 && !g_v3) {
            mov(tmp, r, sz == 8);
            r = tmp;
            if (sz == 2)
                rol16(r);
            else
                bswap(r, sz == 8);
        } else if (sz > 1) {
            movbe(r, m, sz, true);
            return;
        }
        store_raw(m, r, sz);
    }
    // v is already in memory order
    void store_imm(const Mem &m, u32 v, int sz) {
        if (sz == 2)
            b(0x66);
        rex(sz == 8, 0, m.idx, m.base);
        b(sz == 1 ? 0xc6 : 0xc7);
        modrm(0, m, sz == 1 ? 1 : sz == 2 ? 2 : 4);
        if (sz == 1)
            b(u8(v));
        else if (sz == 2)
            d16(v);
        else
            d32(v);
    }

    // ---- vex only instructions
    void vex(int pp, int map, int w, int reg, int v, int idx, int base, int l) {
        if (!g_v3)
            throw Bail{"vex below v3"};
        auto low = [](int r) { return r < 0 || !(r >> 3 & 1); };
        const int rest = (~v & 15) << 3 | l << 2 | pp;
        if (low(idx) && low(base) && map == M_0F && !w) {
            b(0xc5);
            b(u8(low(reg) << 7 | rest));
        } else {
            b(0xc4);
            b(u8(low(reg) << 7 | low(idx) << 6 | low(base) << 5 | map));
            b(u8(w << 7 | rest));
        }
    }
    void v3(int pp, int op, int d, int v, int s, int map = M_0F, int w = 0, int l = 0) {
        vex(pp, map, w, d, v, -1, s, l);
        b(u8(op));
        modrr(d, s);
    }
    void v3m(int pp, int op, int d, int v, const Mem &m, int map = M_0F, int w = 0, int tail = 0, int l = 0) {
        vex(pp, map, w, d, v, m.idx, m.base, l);
        b(u8(op));
        modrm(d, m, tail);
    }

    // ---- floating point on both levels
    void legacy(int pp, int w, int reg, int idx, int base, int map, int op) {
        static constexpr u8 prefix[] = {0, 0x66, 0xf3, 0xf2};
        if (pp)
            b(prefix[pp]);
        rex(w, reg, idx, base);
        b(0x0f);
        if (map != M_0F)
            b(map == M_0F38 ? 0x38 : 0x3a);
        b(u8(op));
    }
    // two operands, no merge with the old destination: moves, compares, packed conversions
    void f2(int pp, int op, int reg, int rm, int w = 0, int map = M_0F) {
        if (g_v3) {
            v3(pp, op, reg, 0, rm, map, w);
            return;
        }
        legacy(pp, w, reg, -1, rm, map, op);
        modrr(reg, rm);
    }
    void f2m(int pp, int op, int reg, const Mem &m, int w = 0, int tail = 0, int map = M_0F) {
        if (g_v3) {
            v3m(pp, op, reg, 0, m, map, w, tail);
            return;
        }
        legacy(pp, w, reg, m.idx, m.base, map, op);
        modrm(reg, m, tail);
    }
    void movx(int d, int s) {
        if (d == s)
            return;
        if (g_v3 && s >= 8 && d < 8)
            f2(P_NONE, 0x29, s, d); // the store form keeps the short vex prefix
        else
            f2(P_NONE, 0x28, d, s);
    }
    // d = a op s. v2 needs a scratch register, xmm2 if free, when d is also the second operand
    void f3(int pp, int op, int d, int a, int s, int map = M_0F) {
        if (g_v3) {
            v3(pp, op, d, a, s, map);
            return;
        }
        if (d == s && d != a) {
            int copy = 2;
            while (copy == a || copy == d)
                --copy;
            movx(copy, s);
            s = copy;
        }
        movx(d, a);
        legacy(pp, 0, d, -1, s, map, op);
        modrr(d, s);
    }
    void f3m(int pp, int op, int d, int a, const Mem &m, int tail = 0, int map = M_0F) {
        if (g_v3) {
            v3m(pp, op, d, a, m, map, 0, tail);
            return;
        }
        movx(d, a);
        legacy(pp, 0, d, m.idx, m.base, map, op);
        modrm(d, m, tail);
    }
    void zerox(int d) { f3(P_NONE, 0x57, d, d, d); }
    // scalar float <-> double. a fresh destination must not wait for its old upper half
    void cvt(bool widen, int d, int s) {
        const int pp = widen ? P_F3 : P_F2;
        if (g_v3) {
            v3(pp, 0x5a, d, s, s);
            return;
        }
        if (d != s)
            zerox(d);
        f2(pp, 0x5a, d, s);
    }
    void loadx(int d, const Mem &m, int sz) { f2m(sz == 8 ? P_F2 : P_F3, 0x10, d, m); }
    void storex(const Mem &m, int s, int sz) { f2m(sz == 8 ? P_F2 : P_F3, 0x11, s, m); }
    void to_xmm(int d, int r, int sz) { f2(P_66, 0x6e, d, r, sz == 8); }
    void from_xmm(int r, int s, int sz) { f2(P_66, 0x7e, s, r, sz == 8); }

    // ---- 16 or 32 bytes at once, in xmm0 and xmm1 or in ymm0
    struct Word {
        int reg; // -1 = in memory
        Mem mem;
    };
    static bool ymm(int sz) { return g_v3 && sz == 32; }
    static Mem after(Mem m, i64 bytes) {
        m.disp += bytes;
        return m;
    }
    void vectorMemory(int op, const Mem &m, int sz) {
        if (ymm(sz)) {
            v3m(P_NONE, op, 0, 0, m, M_0F, 0, 0, 1);
            return;
        }
        for (int i = 0; i < sz / 16; i++)
            f2m(P_NONE, op, i, after(m, i * 16));
    }
    void loadVector(const Mem &m, int sz) { vectorMemory(0x10, m, sz); }
    void storeVector(const Mem &m, int sz) { vectorMemory(0x11, m, sz); }
    // two halves go out upper one first, like clang splits the store
    void storeGuestVector(const Mem &m, int sz) {
        if (sz == 16 || ymm(sz)) {
            storeVector(m, sz);
            return;
        }
        f2m(P_NONE, 0x11, 1, after(m, 16));
        f2m(P_NONE, 0x11, 0, m);
    }
    // byte order of every word
    void swapVector(int sz) {
        if (ymm(sz)) {
            v3m(P_66, 0x00, 0, 0, constant(C_SWAP32), M_0F38, 0, 0, 1);
            return;
        }
        for (int i = 0; i < sz / 16; i++)
            f3m(P_66, 0x00, i, i, constant(C_SWAP32), 0, M_0F38);
    }
    // word(i) says where every word is, they are read and written one by one in rising order
    template <class G> void joinVector(int sz, G word) {
        for (int i = 0; i < sz / 4; i++) {
            const int x = i / 4, lane = i % 4;
            const Word from = word(i);
            if (!lane) {
                if (from.reg >= 0)
                    to_xmm(x, from.reg, 4);
                else
                    f2m(P_66, 0x6e, x, from.mem);
                continue;
            }
            if (from.reg >= 0)
                f3(P_66, 0x22, x, x, from.reg, M_0F3A);
            else
                f3m(P_66, 0x22, x, x, from.mem, 1, M_0F3A);
            b(u8(lane));
        }
        if (ymm(sz)) {
            v3(P_66, 0x38, 0, 0, 1, M_0F3A, 0, 1);
            b(1);
        }
    }
    template <class G> void splitVector(int sz, G word) {
        if (ymm(sz)) {
            v3(P_66, 0x39, 0, 0, 1, M_0F3A, 0, 1);
            b(1);
        }
        for (int i = 0; i < sz / 4; i++) {
            const int x = i / 4, lane = i % 4;
            const Word to = word(i);
            if (!lane) {
                if (to.reg >= 0)
                    from_xmm(to.reg, x, 4);
                else
                    f2m(P_66, 0x7e, x, to.mem);
                continue;
            }
            if (to.reg >= 0)
                f2(P_66, 0x16, x, to.reg, 0, M_0F3A);
            else
                f2m(P_66, 0x16, x, to.mem, 0, 1, M_0F3A);
            b(u8(lane));
        }
    }
    // c++ code with old sse instructions is slow while the upper halves are in use
    void endVector(int sz) {
        if (ymm(sz)) {
            b(0xc5);
            b(0xf8);
            b(0x77);
        }
    }

    // ---- labels. jumps start in their long form, finish() shortens what fits
    struct Jump {
        u32 pos;
        int label;
        u8 cc;
        bool fits;
        u32 size() const { return cc == ALWAYS ? 5 : 6; }
    };
    static constexpr u8 ALWAYS = 0xff;
    std::vector<Jump> jumps;
    std::vector<u32> labels;
    // other offsets of this function that move with the code
    std::vector<std::pair<u32, u32>> epilogues;
    std::vector<GuardRegion> guards;
    std::vector<u32> marks; // for the audit

    int label() {
        labels.push_back(0);
        return int(labels.size()) - 1;
    }
    void bind(int l) { labels[l] = here(); }
    void jcc(int cc, int l) {
        jumps.push_back({here(), l, u8(cc), false});
        b(0x0f);
        b(u8(0x80 | cc));
        d32(0);
    }
    void jmp(int l) {
        jumps.push_back({here(), l, ALWAYS, false});
        b(0xe9);
        d32(0);
    }
    void begin(int count) {
        jumps.clear();
        epilogues.clear();
        guards.clear();
        marks.clear();
        labels.assign(count, 0);
    }
    void align() { align_bytes(X, 16, 0xcc); }

    void finish(size_t firstReloc) {
        std::vector<std::pair<u32, u32>> cuts; // end of the removed bytes, bytes removed up to there
        u32 removed = 0;
        for (Jump &j : jumps) {
            const i64 distance = i64(labels[j.label]) - (j.pos + j.size());
            j.fits = distance >= -125 && distance <= 127;
            if (j.fits) {
                removed += j.size() - 2;
                cuts.push_back({j.pos + j.size(), removed});
            }
        }
        auto move = [&](u32 &pos) {
            auto it = std::upper_bound(cuts.begin(), cuts.end(), pos,
                                       [](u32 p, const std::pair<u32, u32> &cut) { return p < cut.first; });
            if (it != cuts.begin())
                pos -= std::prev(it)->second;
        };
        if (!cuts.empty()) {
            u32 to = cuts[0].first - cuts[0].second, from = cuts[0].first;
            for (size_t i = 0; i < cuts.size(); ++i) {
                const bool last = i + 1 == cuts.size();
                const u32 end = last ? here() : cuts[i + 1].first - (cuts[i + 1].second - cuts[i].second);
                std::memmove(&X[to], X.data() + from, end - from);
                to += end - from;
                if (!last)
                    from = cuts[i + 1].first;
            }
            X.resize(to);
            for (size_t i = firstReloc; i < O.rt.size(); ++i)
                move(O.rt[i].off);
            for (u32 &pos : labels)
                move(pos);
            for (u32 &pos : marks)
                move(pos);
            for (Jump &j : jumps)
                move(j.pos);
            for (auto &[first, last] : epilogues) {
                move(first);
                move(last);
            }
            for (GuardRegion &guard : guards) {
                move(guard.begin);
                move(guard.end);
            }
        }
        for (const Jump &j : jumps) {
            const u32 target = labels[j.label];
            if (j.fits) {
                X[j.pos] = j.cc == ALWAYS ? 0xeb : u8(0x70 | j.cc);
                X[j.pos + 1] = u8(target - (j.pos + 2));
            } else {
                const u32 distance = target - (j.pos + j.size());
                std::memcpy(&X[j.pos + j.size() - 4], &distance, 4);
            }
        }
    }
};
