// arm64 encoding
#pragma once
#include "object.h"
#include "target.h"
#include <bit>

// opcodes are for 32 bit registers, w = 1 selects the 64 bit form
struct Arm {
    enum { LR = 30, ZR = 31, SP = 31 };
    enum Cond { EQ, NE, HS, LO, MI, PL, VS, VC, HI, LS, GE, LT, GT, LE, AL };
    enum Extend { UXTW = 2, LSL = 3 };

    Obj &O;
    Bytes &X;
    explicit Arm(Obj &object) : O(object), X(object.text) {}

    u32 here() const { return object_offset(X.size()); }
    void op(u32 instruction) { append_value(X, instruction); }
    void op3(u32 code, int d, int n, int m) { op(code | u32(m) << 16 | u32(n) << 5 | u32(d)); }
    void op2(u32 code, int d, int n) { op(code | u32(n) << 5 | u32(d)); }
    static u32 wide(int w) { return u32(w) << 31; }
    static Cond inverse(Cond c) { return Cond(c ^ 1); }

    // ---- constants
    void movi(int d, u32 v) {
        if (v >> 16 == 0xffff)
            op(0x12800000 | (~v & 0xffff) << 5 | u32(d)); // movn
        else if (v && !(v & 0xffff))
            op(0x52a00000 | v >> 16 << 5 | u32(d));
        else if (v >> 16 && logical(v, 0) >= 0)
            op(0x32000000 | u32(logical(v, 0)) << 10 | 31 << 5 | u32(d));
        else {
            op(0x52800000 | (v & 0xffff) << 5 | u32(d));
            if (v >> 16)
                op(0x72a00000 | v >> 16 << 5 | u32(d));
        }
    }
    void movi64(int d, u64 v) {
        if (v <= 0xffffffffu) {
            movi(d, u32(v));
            return;
        }
        const bool ones = v >> 48 == 0xffff;
        const u64 rest = ones ? 0xffff : 0;
        bool first = true;
        for (u32 part = 0; part < 4; part++) {
            const u64 half = v >> (part * 16) & 0xffff;
            if (half == rest && !(part == 3 && first))
                continue;
            const u32 code = !first ? 0xf2800000 : ones ? 0x92800000 : 0xd2800000;
            op(code | part << 21 | u32((first && ones ? ~half : half) & 0xffff) << 5 | u32(d));
            first = false;
        }
    }
    // n, immr and imms of a repeating run of ones, -1 when v is something else
    static int logical(u64 v, int w) {
        if (!w)
            v = u32(v) | v << 32;
        if (!v || v == ~0ull)
            return -1;
        int size = 64;
        while (size > 2) {
            const int half = size / 2;
            const u64 mask = (1ull << half) - 1;
            if ((v & mask) != (v >> half & mask))
                break;
            size = half;
        }
        const u64 mask = ~0ull >> (64 - size);
        const u64 element = v & mask;
        const int ones = std::popcount(element);
        const u64 run = (1ull << ones) - 1;
        for (int rotate = 0; rotate < size; rotate++) {
            const u64 turned = rotate ? ((run >> rotate) | (run << (size - rotate))) & mask : run;
            if (turned == element)
                return (size == 64) << 12 | rotate << 6 | ((~(size * 2 - 1) & 0x3f) | (ones - 1));
        }
        return -1;
    }

    // ---- integer
    void mov(int d, int s, int w = 0) {
        if (d != s)
            op3(0x2a0003e0 | wide(w), d, 0, s);
    }
    void zeroExtend(int d, int s) { op3(0x2a0003e0, d, 0, s); } // also when both are the same
    void movSp(int d, int s) { op2(0x91000000, d, s); }
    enum Arith : u32 { ADD = 0x0b000000, ADDS = 0x2b000000, SUB = 0x4b000000, SUBS = 0x6b000000 };
    void arith(Arith code, int d, int n, int m, int w = 0, int shift = 0) {
        op3(code | wide(w) | u32(shift) << 10, d, n, m);
    }
    void addExtended(int d, int n, int m) { op3(0x8b204000, d, n, m); } // x[d] = x[n] + w[m]
    static bool fits12(u64 v) { return v < 4096 || (!(v & 4095) && v < 1 << 24); }
    void arith12(u32 code, int d, int n, u64 v, int w) {
        const bool high = v >= 4096;
        op(code | wide(w) | u32(high) << 22 | u32(high ? v >> 12 : v) << 10 | u32(n) << 5 | u32(d));
    }
    // d = n + v, both may be the stack pointer. tmp is only used for v that take two steps
    void addi(int d, int n, i64 v, int w = 0, int tmp = 16) {
        if (!w)
            v = int32_t(u32(v));
        const u64 size = v < 0 ? 0 - u64(v) : u64(v);
        const u32 code = v < 0 ? 0x51000000 : 0x11000000;
        if (fits12(size)) {
            if (size || d != n)
                arith12(code, d, n, size, w);
        } else if (size < 1 << 24) {
            arith12(code, d, n, size & ~u64(4095), w);
            arith12(code, d, d, size & 4095, w);
        } else {
            movi64(tmp, w ? u64(v) : u32(v));
            op3(0x0b200000 | wide(w) | (w ? 0x6000 : 0x4000), d, n, tmp); // the extended form knows sp
        }
    }
    void cmpi(int n, i64 v, int w = 0, int tmp = 16) {
        if (!w)
            v = int32_t(u32(v));
        if (v >= 0 && fits12(u64(v)))
            arith12(0x71000000, ZR, n, u64(v), w);
        else if (v < 0 && fits12(0 - u64(v)))
            arith12(0x31000000, ZR, n, 0 - u64(v), w);
        else {
            movi64(tmp, w ? u64(v) : u32(v));
            arith(SUBS, ZR, n, tmp, w);
        }
    }
    void cmp(int n, int m, int w = 0) { arith(SUBS, ZR, n, m, w); }
    enum Logic : u32 { AND = 0x0a000000, ORR = 0x2a000000, EOR = 0x4a000000, ANDS = 0x6a000000, BIC = 0x0a200000, ORN = 0x2a200000 };
    void logic(Logic code, int d, int n, int m, int w = 0, int shift = 0) {
        op3(code | wide(w) | u32(shift) << 10, d, n, m);
    }
    // not for bic and orn
    void logici(Logic code, int d, int n, u64 v, int w = 0, int tmp = 16) {
        if (!w)
            v = u32(v);
        const int bits = logical(v, w);
        if (bits >= 0)
            op2((code & 0x60000000) | 0x12000000 | wide(w) | u32(bits) << 10, d, n);
        else {
            movi64(tmp, v);
            logic(code, d, n, tmp, w);
        }
    }
    void tsti(int n, u64 v, int w = 0) { logici(ANDS, ZR, n, v, w); }
    void bitfield(u32 code, int d, int n, int rotate, int last, int w) {
        op2(code | wide(w) | u32(w) << 22 | u32(rotate) << 16 | u32(last) << 10, d, n);
    }
    void lsl(int d, int n, int count, int w = 0) {
        const int size = w ? 64 : 32;
        bitfield(0x53000000, d, n, (size - count) % size, size - 1 - count, w);
    }
    void lsr(int d, int n, int count, int w = 0) { bitfield(0x53000000, d, n, count, w ? 63 : 31, w); }
    void asr(int d, int n, int count, int w = 0) { bitfield(0x13000000, d, n, count, w ? 63 : 31, w); }
    void ror(int d, int n, int count, int w = 0) { op3(0x13800000 | wide(w) | u32(w) << 22 | u32(count) << 10, d, n, n); }
    void ubfx(int d, int n, int low, int size, int w = 0) { bitfield(0x53000000, d, n, low, low + size - 1, w); }
    void sbfx(int d, int n, int low, int size, int w = 0) { bitfield(0x13000000, d, n, low, low + size - 1, w); }
    void bfi(int d, int n, int low, int size, int w = 0) {
        bitfield(0x33000000, d, n, ((w ? 64 : 32) - low) % (w ? 64 : 32), size - 1, w);
    }
    enum Two : u32 { LSLV = 0x1ac02000, LSRV = 0x1ac02400, ASRV = 0x1ac02800, RORV = 0x1ac02c00, MUL = 0x1b007c00 };
    void two(Two code, int d, int n, int m, int w = 0) { op3(code | wide(w), d, n, m); }
    void neg(int d, int s, int w = 0) { arith(SUB, d, ZR, s, w); }
    void mvn(int d, int s, int w = 0) { logic(ORN, d, ZR, s, w); }
    void clz(int d, int s) { op2(0x5ac01000, d, s); }
    void rev(int d, int s, int w = 0) { op2(w ? 0xdac00c00 : 0x5ac00800, d, s); }
    void rev16(int d, int s) { op2(0x5ac00400, d, s); }
    void csel(Cond c, int d, int yes, int no, int w = 0) { op3(0x1a800000 | wide(w) | c << 12, d, yes, no); }
    void csinc(Cond c, int d, int yes, int no) { op3(0x1a800400 | c << 12, d, yes, no); } // no + 1
    void cset(Cond c, int d) { csinc(inverse(c), d, ZR, ZR); }
    // compares n with v when c holds, otherwise the flags are nzcv
    void ccmpi(Cond c, int n, int v, int nzcv, int w = 0) {
        op(0x7a400800 | wide(w) | u32(v) << 16 | c << 12 | u32(n) << 5 | u32(nzcv));
    }

    // ---- memory. fp = d, q and the like
    static int scale(int sz) { return std::countr_zero(u32(sz)); }
    static u32 accessCode(int sz, bool fp, bool load) {
        if (sz == 16)
            return 0x04000000 | (load ? 3u : 2u) << 22;
        return u32(scale(sz)) << 30 | u32(fp) << 26 | u32(load) << 22;
    }
    void access(bool load, bool fp, int r, int base, i64 disp, int sz, int tmp = 16) {
        const u32 code = accessCode(sz, fp, load);
        if (disp >= 0 && !(disp & (sz - 1)) && disp >> scale(sz) < 4096)
            op2(0x39000000 | code | u32(disp >> scale(sz)) << 10, r, base);
        else if (disp >= -256 && disp < 256)
            op2(0x38000000 | code | (u32(disp) & 511) << 12, r, base);
        else {
            movi64(tmp, u64(disp));
            accessIndexed(load, fp, r, base, tmp, sz, LSL);
        }
    }
    void accessIndexed(bool load, bool fp, int r, int base, int index, int sz, Extend extend, bool scaled = false) {
        op3(0x38200800 | accessCode(sz, fp, load) | u32(extend) << 13 | u32(scaled) << 12, r, base, index);
    }
    void ldr(int r, int base, i64 disp, int sz = 4, int tmp = 16) { access(true, false, r, base, disp, sz, tmp); }
    void str(int r, int base, i64 disp, int sz = 4, int tmp = 16) { access(false, false, r, base, disp, sz, tmp); }
    void ldrf(int r, int base, i64 disp, int sz, int tmp = 16) { access(true, true, r, base, disp, sz, tmp); }
    void strf(int r, int base, i64 disp, int sz, int tmp = 16) { access(false, true, r, base, disp, sz, tmp); }
    enum PairMode : u32 { POST = 1, OFFSET, PRE };
    // x registers or d registers, disp is a multiple of 8 within 504
    void pair(bool load, bool fp, int first, int second, int base, int disp, PairMode mode = OFFSET) {
        op((fp ? 0x6c000000 : 0xa8000000) | mode << 23 | u32(load) << 22 | (u32(disp / 8) & 127) << 15 | u32(second) << 10 |
           u32(base) << 5 | u32(first));
    }
    void pairq(bool load, int first, int second, int base, int disp) {
        op(0xad000000 | u32(load) << 22 | (u32(disp / 16) & 127) << 15 | u32(second) << 10 | u32(base) << 5 | u32(first));
    }

    // ---- symbols
    void call(const std::string &symbol) { branch(0x94000000, symbol); }
    void jump(const std::string &symbol) { branch(0x14000000, symbol); }
    void branch(u32 code, const std::string &symbol) {
        O.rt.push_back({here(), O.sym(symbol), BRANCH26});
        op(code);
    }
    void address(int d, u32 symbol, u32 addend = 0) {
        O.rt.push_back({here(), symbol, PAGE21, addend});
        op(0x90000000 | u32(d));
        O.rt.push_back({here(), symbol, PAGEOFF12, addend});
        op2(0x91000000, d, d);
    }
    void address(int d, const std::string &symbol) { address(d, O.sym(symbol)); }
    void adr(int d) { op(0x10000000 | u32(d)); } // link sets the place, within 1 MiB
    void ret() { op(0xd65f03c0); }
    void blr(int r) { op2(0xd63f0000, 0, r); }
    void br(int r) { op2(0xd61f0000, 0, r); }

    // ---- floating point, one value. dbl selects d registers
    static u32 type(bool dbl) { return u32(dbl) << 22; }
    enum Float : u32 { FMUL = 0x1e200800, FDIV = 0x1e201800, FADD = 0x1e202800, FSUB = 0x1e203800 };
    void fop(Float code, bool dbl, int d, int n, int m) { op3(code | type(dbl), d, n, m); }
    void fmadd(bool dbl, int d, int n, int m, int a) { op3(0x1f000000 | type(dbl) | u32(a) << 10, d, n, m); }
    void fnmsub(bool dbl, int d, int n, int m, int a) { op3(0x1f208000 | type(dbl) | u32(a) << 10, d, n, m); } // n * m - a
    void fmov(int d, int s) {
        if (d != s)
            op2(0x1e604000, d, s);
    }
    void fabs(bool dbl, int d, int s) { op2(0x1e20c000 | type(dbl), d, s); }
    void fneg(bool dbl, int d, int s) { op2(0x1e214000 | type(dbl), d, s); }
    void widen(int d, int s) { op2(0x1e22c000, d, s); }
    void narrow(int d, int s) { op2(0x1e624000, d, s); }
    void fcmp(bool dbl, int n, int m) { op3(0x1e202000 | type(dbl), 0, n, m); }
    void fcmpZero(bool dbl, int n) { op3(0x1e202008 | type(dbl), 0, n, 0); }
    void toFloat(int d, int s, int sz) { op2(sz == 8 ? 0x9e670000 : 0x1e270000, d, s); }
    void fromFloat(int d, int s, int sz) { op2(sz == 8 ? 0x9e660000 : 0x1e260000, d, s); }

    // ---- two singles in one d register. q = the same on four
    enum Vector : u32 {
        VADD = 0x0e20d400, VSUB = 0x0ea0d400, VMUL = 0x2e20dc00, VDIV = 0x2e20fc00, VMLA = 0x0e20cc00, VCMEQ = 0x0e20e400,
        ADD32 = 0x0ea08400, CMHI32 = 0x2ea03400, BICV = 0x0e601c00, ZIP1 = 0x0e803800, ZIP2 = 0x0e807800
    };
    void vop(Vector code, int d, int n, int m) { op3(code, d, n, m); }
    enum VectorOne : u32 { VABS = 0x0ea0f800, VNEG = 0x2ea0f800, CLZ32 = 0x2ea04800, REV32 = 0x2e200800, REV64 = 0x0e200800, REV16 = 0x0e201800 };
    void vop(VectorOne code, int d, int n, bool q = false) { op2(code | u32(q) << 30, d, n); }
    void shiftRight32(int d, int n, int count) { op2(0x2f000400 | u32(64 - count) << 16, d, n); }
    void ext4(int d, int n, int m) { op3(0x2e002000, d, n, m); } // the upper word of n, then the lower word of m
    void dupLane(int d, int n, int lane) { op2(0x0e040400 | u32(lane) << 19, d, n); }
    void getLane(int d, int n, int lane) { op2(0x5e040400 | u32(lane) << 19, d, n); }
    void setLane(int d, int lane, int n, int from) { op2(0x6e040400 | u32(lane) << 19 | u32(from) << 13, d, n); }
    void laneToInt(int d, int n, int lane) { op2(0x0e043c00 | u32(lane) << 19, d, n); }
    void intToLane(int d, int lane, int n) { op2(0x4e041c00 | u32(lane) << 19, d, n); }
    void fzero(int d) { op(0x2f00e400 | u32(d)); }
    void minNormal32(int d) { op(0x0f044400 | u32(d)); } // 0x00800000 in both lanes

    // ---- labels. conditional jumps reach 1 MiB, a longer function is written again with far set
    struct TooFar {};
    struct Jump {
        u32 pos;
        int label;
    };
    bool far = false;
    std::vector<Jump> jumps;
    std::vector<u32> labels;
    std::vector<GuardRegion> guards; // from the start of the text until the frame is described

    int label() {
        labels.push_back(0);
        return int(labels.size()) - 1;
    }
    void bind(int l) { labels[l] = here(); }
    void jmp(int l) {
        jumps.push_back({here(), l});
        op(0x14000000);
    }
    void conditional(u32 code, u32 inverted, int l) {
        if (far) {
            op(inverted | 2 << 5); // over the jump
            jmp(l);
            return;
        }
        jumps.push_back({here(), l});
        op(code);
    }
    void jcc(Cond c, int l) {
        if (c == AL)
            jmp(l);
        else
            conditional(0x54000000 | c, 0x54000000 | inverse(c), l);
    }
    void cbz(int r, int l, int w = 0) {
        conditional(0x34000000 | wide(w) | u32(r), 0x35000000 | wide(w) | u32(r), l);
    }
    void cbnz(int r, int l, int w = 0) {
        conditional(0x35000000 | wide(w) | u32(r), 0x34000000 | wide(w) | u32(r), l);
    }
    void begin(int count) {
        jumps.clear();
        guards.clear();
        labels.assign(count, 0);
    }
    void align() {
        while (X.size() % 16)
            op(0xd4200000); // brk
    }
    void finish() {
        for (const Jump &j : jumps)
            link(j.pos, labels[j.label]);
    }
    // points a b, bl, conditional jump or adr at a place in the text
    void link(u32 pos, u32 target) {
        const i64 distance = (i64(target) - pos) / 4;
        u32 code = object_value<u32>(X, pos);
        if ((code & 0x7c000000) == 0x14000000) {
            if (distance < -(1 << 25) || distance >= 1 << 25)
                throw Bail{"jump distance"};
            code |= u32(distance) & 0x3ffffff;
        } else {
            if (distance < -(1 << 18) || distance >= 1 << 18)
                throw TooFar{};
            code |= (u32(distance) & 0x7ffff) << 5;
        }
        std::memcpy(&X[pos], &code, 4);
    }
};
