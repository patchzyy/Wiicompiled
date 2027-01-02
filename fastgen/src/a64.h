// turns the ops of one function into arm64 code for macos and linux
#pragma once
#include "a64_frame.h"
#include "plan.h"
#include <functional>

inline constexpr int armOrder[] = {0,       1,       2,       3,       4,       5,       6,       7,       8,
                                   12,      13,      14,      15,      23,      24,      25,      26,      27,
                                   28,      32 + 4,  32 + 5,  32 + 6,  32 + 7,  32 + 16, 32 + 17, 32 + 18, 32 + 19,
                                   32 + 20, 32 + 21, 32 + 22, 32 + 23, 32 + 24, 32 + 25, 32 + 26, 32 + 27, 32 + 28,
                                   32 + 29, 32 + 30, 32 + 31, 32 + 8,  32 + 9,  32 + 10, 32 + 11, 32 + 12, 32 + 13,
                                   32 + 14, 32 + 15};
inline u64 armClobbered(const Op &) {
    return 0xf1ffull | 0xffff00f0ull << 32;
}
inline constexpr Machine armMachine{armOrder, 0x1f800000ull | 0xff00ull << 32, armClobbered};

// x19 = ctx, x20 = the flat guest base, x21 and x22 = the page tables for reads and writes.
// x9-x11, x16, x17 and v0-v3 are scratch. the slow paths fgs_* take an address in x9 and a value in x10 or v0-v2,
// return in x9 or v0 and keep everything that is not scratch
struct ArmBack : Arm, Plan {
    ArmBack(Func &function, Obj &object) : Arm(object), Plan(function, armMachine) {}

    void run() {
        pointers();
        allocate();
        plan();
        findKinds();
        layout();
        siteBase = object_offset(O.data.size());
        for (int i = 0; i < F.sites; i++)
            append_value(O.data, u64(1));
        const size_t text = O.text.size(), relocs = O.rt.size(), defs = O.defs.size();
        try {
            write();
        } catch (const TooFar &) {
            O.text.resize(text);
            O.rt.resize(relocs);
            O.defs.resize(defs);
            far = true;
            write();
        }
        frame.describe(*this);
    }

private:
    enum { A = 9, B = 10, C = 11, T = 17, CTX = 19, FLAT = 20, READS = 21, WRITES = 22 };

    void write() {
        const std::string name = std::string(F.name) + (F.jump ? "_jb" : "");
        if (F.jump)
            jumpEntries(std::string(F.name), name);
        align();
        if (!F.stateFree) { // right in front of the body
            op(0xd4200000);
            op(0xd4200000);
            define(F.jump ? name + "_sysv" : name);
            op(0x10000040 | A); // adr x9, body
            jump("fg_enter");
        }
        define(name + "_fast");
        begin(F.nlab);
        cold.clear();
        open.clear();
        frame.enter(*this);
        for (size_t i = 0; i < F.ops.size(); i++)
            i = step(i);
        for (const Cold &part : cold) {
            const u32 from = here();
            bind(part.label);
            part.code();
            jmp(part.back);
            protect(part.open, from);
        }
        if (!open.empty())
            throw Bail{"open fpr guard"};
        finish();
    }

    // ---- entry points
    void define(const std::string &symbol) { O.defs.push_back({O.sym(symbol), here()}); }
    // functions that call setjmp run inside the runtime's landing loop
    void jumpEntries(const std::string &name, const std::string &body) {
        align();
        define(name + "_fast");
        mov(0, CTX, 1);
        define(name);
        address(1, body + "_sysv");
        jump("fgc_jumprun");
    }

    // ---- before allocation
    // a resolved range is never missing here, its pages are tested by every access. the low half of a pointer is the
    // guest address, so those are ordinary accesses
    void pointers() {
        for (Op &o : F.ops) {
            if (o.code != O_STG || !(o.fl & F_HOST))
                continue;
            if (o.c >= 0) {
                o.a = o.c;
                o.imm = o.args;
                o.c = -1;
            }
            o.fl = u8((o.fl & ~(F_HOST | F_PURE)) | F_CHK);
        }
    }

    // ---- what is known about singles and pairs. the processor flushes subnormal inputs as well, so these go to the
    // exact helper when they come from outside
    enum Kind : u8 { Loaded, Computed }; // computed ones are never subnormal
    std::vector<u8> kinds;
    void findKinds() {
        kinds.assign(F.vr.size(), Computed);
        for (bool changed = true; changed;) {
            changed = false;
            for (const Op &o : F.ops) {
                if (o.d < 0 || !F.vr[o.d].fp)
                    continue;
                const u8 kind = kindOf(o);
                if (kind < kinds[o.d]) {
                    kinds[o.d] = kind;
                    changed = true;
                }
            }
        }
    }
    u8 kindOf(const Op &o) const {
        switch (o.code) {
        case O_FBIN:
        case O_FMAS:
        case O_FORCES:
        case O_SD2SS:
        case O_FZERO:
        case O_PBIN:
        case O_PFMA:
            return Computed;
        case O_FMOV:
        case O_FNEG:
        case O_FABS:
        case O_PNEG:
        case O_PABS:
        case O_GETPS0:
        case O_BC0:
        case O_BC1:
            return kinds[o.a];
        case O_PACK:
        case O_MERGE:
            return std::min(kinds[o.a], kinds[o.b]);
        }
        return Loaded;
    }

    // ---- frame: outgoing arguments, local arrays, spill slots
    ArmStack frame;
    i64 arrays = 0, slotArea = 0;
    u32 siteBase = 0;

    struct Place {
        int reg;    // -1 = on the stack
        int offset; // from the outgoing area
        int size;
    };
    template <class G> int placeArguments(const Op &o, G g) const {
        int ints = 0, floats = 0, stack = 0;
        for (int i = 0; i < o.nargs; i++) {
            const int v = F.args[o.args + i];
            const bool fp = v >= 0 && F.vr[v].fp;
            if (fp && o.code == O_CALLS)
                throw Bail{"float argument of a state-free call"};
            Place place{-1, 0, 8};
            int &next = fp ? floats : ints;
            if (next < 8)
                place.reg = next++;
            else {
                if (g_macos && o.code != O_CALLS && v >= 0) // there they are only as wide as their type
                    place.size = F.vr[v].sz;
                stack = (stack + place.size - 1) & -place.size;
                place.offset = stack;
                stack += place.size;
            }
            g(v, fp, place);
        }
        return stack;
    }
    // slow paths are calls too
    bool mayCall(size_t i) const {
        const Op &o = F.ops[i];
        switch (o.code) {
        case O_CALLG:
        case O_CALLS:
            return !tailCall(i);
        case O_HCALL:
        case O_WCALL:
        case O_LDG:
        case O_LDP:
        case O_LDW:
        case O_STW:
        case O_LDPAIR:
        case O_STPAIR:
        case O_STSCP:
        case O_FMAS:
        case O_PBIN:
        case O_PFMA:
        case O_F25:
        case O_CVS:
        case O_NARROW:
            return true;
        case O_WIDEN:
            return kinds[o.a] != Computed;
        case O_FBIN:
            return !(o.fl & F_PURE);
        case O_STG:
            return o.fl & F_CHK;
        }
        return false;
    }
    void layout() {
        int outgoing = 0;
        frame = ArmStack{};
        frame.saved = used & machine.kept;
        frame.linked = frame.saved != 0;
        for (size_t i = 0; i < F.ops.size(); i++) {
            const Op &o = F.ops[i];
            if (hasInputs(o) && isCall(o))
                outgoing = std::max(outgoing, placeArguments(o, [](int, bool, Place) {}));
            frame.linked |= mayCall(i);
        }
        arrays = (outgoing + 15) & ~15;
        slotArea = arrays + ((i64(F.arrBytes) + 15) & ~15);
        const i64 size = (slotArea + i64(slots) * 8 + 15) & ~15;
        if (size > 1 << 30)
            throw Bail{"frame size"};
        frame.size = int(size);
    }

    // ---- where values live
    i64 slot(int v) const { return slotArea + i64(-2 - loc[v]) * 8; }
    i64 local(i64 offset) const { return arrays + offset; }
    bool big(int v) const { return F.vr[v].sz == 8; }
    void placed(int v) const {
        if (loc[v] == -1)
            throw Bail{"value without a place"};
    }
    // register holding v, s is loaded when it was spilled
    int rg(int v, int s) {
        placed(v);
        if (loc[v] >= 0)
            return loc[v];
        ldr(s, SP, slot(v), big(v) ? 8 : 4);
        return s;
    }
    int xg(int v, int s) {
        placed(v);
        if (loc[v] >= 0)
            return loc[v];
        ldrf(s, SP, slot(v), F.vr[v].sz);
        return s;
    }
    // copy of v in exactly this register
    void rget(int d, int v) { mov(d, rg(v, d), big(v)); }
    void xget(int d, int v) { fmov(d, xg(v, d)); }
    int dr(int v, int s) const { return loc[v] >= 0 ? loc[v] : s; }
    void wb(int v, int r) {
        placed(v);
        if (loc[v] >= 0)
            mov(loc[v], r, big(v));
        else
            str(r, SP, slot(v), big(v) ? 8 : 4);
    }
    void wbx(int v, int r) {
        placed(v);
        if (loc[v] >= 0)
            fmov(loc[v], r);
        else
            strf(r, SP, slot(v), F.vr[v].sz);
    }
    // result register of an op that still needs its inputs on the slow path
    int apart(const Op &o) const {
        const int d = loc[o.d];
        for (int v : {o.a, o.b, o.c})
            if (v >= 0 && loc[v] == d)
                return 0;
        return d >= 0 ? d : 0;
    }
    // raw bits of a float value
    void bits(int r, int v, int sz) {
        if (sp(v))
            ldr(r, SP, slot(v), sz);
        else
            fromFloat(r, loc[v], sz);
    }
    void fromBits(int v, int r, int sz) {
        if (loc[v] >= 0)
            toFloat(loc[v], r, sz);
        else
            str(r, SP, slot(v), sz);
    }

    // ---- code out of line
    struct Cold {
        int label, back;
        std::function<void()> code;
        std::vector<GuardRegion> open;
    };
    std::vector<Cold> cold;
    std::vector<GuardRegion> open; // fpr guards around the current op, innermost last

    // the code goes on at back
    template <class G> int slow(int back, G code) {
        const int fail = label();
        cold.push_back({fail, back, std::move(code), open});
        return fail;
    }
    void protect(const std::vector<GuardRegion> &around, u32 from) {
        if (from == here())
            return;
        for (auto it = around.rbegin(); it != around.rend(); ++it)
            guards.push_back({from, here(), it->mask, it->offset});
    }

    // ---- guest memory
    // register with the guest address, s when it has to be computed
    int where(const Op &o, int s = A) {
        if (o.a < 0) {
            movi(s, u32(o.imm));
            return s;
        }
        const int r = rg(o.a, s);
        if (!u32(o.imm))
            return r;
        addi(s, r, o.imm);
        return s;
    }
    // x10 + 1 = the host address, fail when the page is left to the runtime. reads up to 8 bytes may run into the
    // next page, the tables only have pages where that works
    void translate(const Op &o, int at, bool writes, int sz, int fail) {
        constexpr u32 page = 1 << 20;
        const int table = writes ? WRITES : READS;
        const u32 fixed = u32(o.imm);
        if (o.a < 0)
            ldr(B, table, i64(fixed / page) * 8, 8);
        else {
            lsr(B, at, 20);
            accessIndexed(true, false, B, table, B, 8, LSL, true);
        }
        const bool inside = o.a < 0 && fixed % page + sz <= page;
        if (sz == 1 || inside || (!writes && sz <= 8))
            cbz(B, fail, 1);
        else {
            if (sz <= 4)
                tsti(at, u32(sz - 1));
            else {
                addi(T, at, sz - 1);
                logic(EOR, T, T, at);
                tsti(T, page);
            }
            ccmpi(EQ, B, 0, 4, 1);
            jcc(EQ, fail);
        }
        addExtended(B, B, at);
    }
    void swap(int d, int s, int sz) {
        if (sz == 2)
            rev16(d, s);
        else if (sz > 2)
            rev(d, s, sz == 8);
        else
            mov(d, s);
    }
    void swapFloat(int d, int s, int sz) { vop(sz == 8 ? REV64 : REV32, d, s); }
    static const char *sized(const char *const (&names)[4], int sz) {
        if (sz != 1 && sz != 2 && sz != 4 && sz != 8)
            throw Bail{"access width"};
        return names[scale(sz)];
    }
    static const char *reader(int sz) {
        static constexpr const char *names[] = {"fgs_r8", "fgs_r16", "fgs_r32", "fgs_r64"};
        return sized(names, sz);
    }
    static const char *writer(int sz) {
        static constexpr const char *names[] = {"fgs_m8", "fgs_m16", "fgs_m32", "fgs_m64"};
        return sized(names, sz);
    }

    void load(const Op &o) {
        const bool fp = F.vr[o.d].fp, same = raw[o.d];
        const int sz = o.sz, at = where(o), d = dr(o.d, fp ? 0 : A), back = label();
        const char *helper = reader(sz);
        const int fail = slow(back, [=, this] {
            mov(A, at);
            call(helper);
            if (same)
                swap(A, A, sz);
            if (fp)
                toFloat(d, A, sz);
            else
                mov(d, A, sz == 8);
        });
        translate(o, at, false, sz, fail);
        access(true, fp, d, B, -1, sz);
        if (!same && fp)
            swapFloat(d, d, sz);
        else if (!same)
            swap(d, d, sz);
        bind(back);
        if (fp)
            wbx(o.d, d);
        else
            wb(o.d, d);
    }
    void store(const Op &o) {
        const int sz = o.sz, at = where(o);
        const bool fp = !(o.fl & F_IMMB) && F.vr[o.b].fp, same = !(o.fl & F_IMMB) && raw[o.b];
        const char *helper = writer(sz);
        int v;
        if (o.fl & F_IMMB) {
            if (sz == 8)
                throw Bail{"wide immediate"};
            const u32 value = pattern(u32(o.lab), sz);
            v = value ? int(C) : int(ZR);
            if (value)
                movi(C, sz == 1 ? u8(value) : sz == 2 ? u16(value) : value);
        } else if (fp) {
            v = xg(o.b, 0);
            if (!same) {
                swapFloat(0, v, sz);
                v = 0;
            }
        } else {
            v = rg(o.b, C);
            if (!same && sz > 1) {
                swap(C, v, sz);
                v = C;
            }
        }
        if (!(o.fl & F_CHK)) {
            accessIndexed(false, fp, v, FLAT, at, sz, UXTW);
            return;
        }
        const int back = label();
        const int fail = slow(back, [=, this] {
            mov(A, at);
            if (o.fl & F_IMMB)
                movi(B, u32(o.lab));
            else if (fp)
                bits(B, o.b, sz);
            else
                rget(B, o.b);
            if (same)
                swap(B, B, sz);
            call(helper);
        });
        translate(o, at, true, sz, fail);
        access(false, fp, v, B, -1, sz);
        bind(back);
    }
    void twoWords(const Op &o) {
        const int first = F.args[o.args], second = F.args[o.args + 1];
        const int at = where(o), back = label();
        if (o.code == O_LDW) {
            const int fail = slow(back, [=, this] {
                mov(A, at);
                call("fgs_r64");
            });
            translate(o, at, false, 8, fail);
            ldr(A, B, -1, 8);
            rev(A, A, 1);
            bind(back);
            const int d = dr(first, B);
            lsr(d, A, 32, 1);
            wb(first, d);
            wb(second, A);
            return;
        }
        const int high = rg(first, B);
        logic(ORR, C, rg(second, C), high, 1, 32);
        rev(C, C, 1);
        const int fail = slow(back, [=, this] {
            mov(A, at);
            rev(B, C, 1);
            call("fgs_m64");
        });
        translate(o, at, true, 8, fail);
        str(C, B, -1, 8);
        bind(back);
    }
    // 4 or 8 saved registers
    void savedWords(const Op &o) {
        const bool loads = o.code == O_LDW, direct = o.fl & F_CTX;
        const int at = where(o), back = label(), vectors = o.sz / 16;
        auto each = [&](auto g) {
            for (int i = 0; i < o.nargs; i++) {
                const int v = F.args[o.args + i];
                if (!isWord(v))
                    throw Bail{"saved register"};
                g(v, i / 4, i % 4);
            }
        };
        auto swapAll = [this, vectors] {
            for (int i = 0; i < vectors; i++)
                vop(REV32, i, i, true);
        };
        auto memory = [&](bool load, int base, i64 disp) {
            for (int i = 0; i < vectors; i++)
                access(load, true, i, base, disp + i * 16, 16);
        };
        if (loads) {
            const int fail = slow(back, [=, this] {
                mov(A, at);
                call(vectors == 2 ? "fgs_l8" : "fgs_l4");
            });
            translate(o, at, false, o.sz, fail);
            memory(true, B, -1);
            swapAll();
            bind(back);
            if (direct)
                memory(false, CTX, o.lab);
            each([&](int v, int vector, int lane) {
                const int d = dr(v, A);
                laneToInt(d, vector, lane);
                wb(v, d);
            });
            return;
        }
        if (direct)
            memory(true, CTX, o.lab);
        each([&](int v, int vector, int lane) { intToLane(vector, lane, rg(v, B)); });
        swapAll();
        const int fail = slow(back, [=, this] {
            swapAll();
            mov(A, at);
            call(vectors == 2 ? "fgs_s8" : "fgs_s4");
        });
        translate(o, at, true, o.sz, fail);
        memory(false, B, -1);
        bind(back);
    }
    void loadPair(const Op &o) {
        const int at = where(o), d = dr(o.d, 0), back = label();
        const int fail = slow(back, [=, this] {
            mov(A, at);
            call("fgs_psql");
            fmov(d, 0);
        });
        translate(o, at, false, 8, fail);
        ldrf(d, B, -1, 8);
        swapFloat(d, d, 8);
        bind(back);
        wbx(o.d, d);
    }
    // v0 = the pair in guest order
    void writePair(const Op &o, const char *helper) {
        const int at = where(o), back = label();
        const int fail = slow(back, [=, this] {
            mov(A, at);
            xget(0, o.b);
            call(helper);
        });
        translate(o, at, true, 8, fail);
        strf(0, B, -1, 8);
        bind(back);
    }
    void storePair(const Op &o) {
        const int v = xg(o.b, 1);
        vop(VABS, 0, v);
        minNormal32(3);
        vop(CMHI32, 0, 3, 0);
        shiftRight32(0, 0, 1);
        vop(BICV, 0, v, 0); // subnormals keep only their sign
        swapFloat(0, 0, 8);
        writePair(o, "fgs_psqst");
    }
    // double to the bits of a single, without rounding. only right from the exponent of the smallest normal single
    void singleBits(int d, int s, int tmp) {
        lsr(tmp, s, 62, 1);
        ubfx(d, s, 29, 30, 1);
        logic(ORR, d, d, tmp, 0, 30);
    }
    // stores the same single twice, as one access
    void storeScalarPair(const Op &o) {
        bits(A, o.b, 8);
        singleBits(B, A, C);
        lsr(C, A, 32, 1);
        logici(AND, C, C, 0x80000000);
        ubfx(A, A, 52, 11, 1);
        cmpi(A, 896);
        csel(LS, B, C, B);
        rev(B, B);
        logic(ORR, B, B, B, 1, 32);
        toFloat(0, B, 8);
        writePair(o, "fgs_psqscp");
    }

    // ---- calls
    void arguments(const Op &o) {
        struct Late {
            int reg, v;
            bool fp;
        };
        std::vector<std::pair<int, int>> ints, floats;
        std::vector<Late> late;
        // the stack first, every source is still in place
        placeArguments(o, [&](int v, bool fp, Place p) {
            if (p.reg >= 0) {
                if (v < 0 || sp(v))
                    late.push_back({p.reg, v, fp});
                else
                    (fp ? floats : ints).push_back({p.reg, loc[v]});
                return;
            }
            if (fp)
                strf(xg(v, 0), SP, p.offset, F.vr[v].sz);
            else
                str(argument(v, A), SP, p.offset, p.size);
        });
        int tmp = 31; // at most eight of these are in use
        while (std::any_of(floats.begin(), floats.end(), [&](auto &m) { return m.second == tmp; }))
            tmp--;
        parallelMove(ints, A, [&](int d, int s) { mov(d, s, 1); });
        parallelMove(floats, tmp, [&](int d, int s) { fmov(d, s); });
        for (const Late &l : late) {
            if (l.fp)
                xget(l.reg, l.v);
            else
                mov(l.reg, argument(l.v, l.reg), 1);
        }
    }
    // negative arguments are the context and the address of a call site slot
    int argument(int v, int s) {
        if (v >= 0)
            return rg(v, s);
        if (v == -2)
            return CTX;
        if (v > -10)
            throw Bail{"argument"};
        address(s, SYM_DATA, siteBase + u32(-10 - v) * 8);
        return s;
    }
    const std::string &symbol(const Op &o) const { return F.syms.at(size_t(o.imm)); }

    bool tailCall(size_t i) const {
        const Op &o = F.ops[i];
        const size_t next = following(i);
        if (o.d >= 0 || next >= F.ops.size())
            return false;
        const Op &ret = F.ops[next];
        if (ret.code != O_RET || ret.a >= 0 || ret.b >= 0 || ret.c >= 0)
            return false;
        return o.code == O_CALLG || placeArguments(o, [](int, bool, Place) {}) == 0;
    }
    // incoming arguments are one parallel move
    size_t parameters(size_t i) {
        std::vector<std::pair<int, int>> moves, stack;
        for (; i < F.ops.size() && (F.ops[i].code == O_PARAM || F.ops[i].code == O_NOP); i++) {
            const Op &o = F.ops[i];
            if (o.code == O_NOP)
                continue;
            placed(o.d);
            const int n = F.stateFree ? int(o.imm) : 1; // the other one is a jump frame
            if (n >= 8)
                stack.push_back({o.d, n - 8});
            else if (sp(o.d))
                wb(o.d, n);
            else
                moves.push_back({loc[o.d], n});
        }
        parallelMove(moves, A, [&](int d, int s) { mov(d, s, 1); });
        for (auto [v, n] : stack) {
            const int d = dr(v, A);
            ldr(d, SP, frame.top() + i64(n) * 8, big(v) ? 8 : 4);
            wb(v, d);
        }
        return i - 1;
    }
    void hostCall(const Op &o) {
        arguments(o);
        call(symbol(o));
        if (o.d < 0)
            return;
        if (F.vr[o.d].fp)
            wbx(o.d, 0);
        else {
            if (!big(o.d)) // the rest of the register can hold anything
                zeroExtend(0, 0);
            wb(o.d, 0);
        }
    }

    // emits op i, returns the last op it covered
    size_t step(size_t i) {
        const Op &o = F.ops[i];
        if (o.code == O_PARAM)
            return parameters(i);
        if (o.code == O_JMP && jumpsToNext(i))
            return i;
        if ((o.code == O_CALLG || o.code == O_CALLS) && open.empty() && tailCall(i)) {
            if (o.code == O_CALLS)
                arguments(o);
            frame.leave(*this);
            jump(symbol(o) + "_fast");
            return following(i);
        }
        emit(o);
        return i;
    }

    // ---- compares
    // immediates are sign extended from 32 bits
    static i64 immediate(const Op &o) {
        const i64 value = int32_t(u32(o.imm));
        if (o.sz == 8 && value != o.imm)
            throw Bail{"wide immediate"};
        return value;
    }
    static Cond condition(int code, bool test) {
        switch (code) {
        case C_E: return EQ;
        case C_NE: return NE;
        case C_L: return LT;
        case C_GE: return GE;
        case C_LE: return LE;
        case C_G: return GT;
        // a test leaves the carry clear, for x86 that is never below and here always lower
        case C_B: return test ? HS : LO;
        case C_AE: return test ? LO : HS;
        case C_BE: return test ? EQ : LS;
        case C_A: return test ? NE : HI;
        }
        throw Bail{"condition"};
    }
    static Cond floatCondition(int code) {
        switch (code) {
        case C_A: return GT;
        case C_AE: return GE;
        case C_B: return LT; // these two are also true when unordered
        case C_BE: return LE;
        case C_FEQ: return EQ;
        case C_FNE: return NE;
        case C_P: return VS;
        case C_P ^ 1: return VC;
        }
        throw Bail{"float condition"};
    }
    static bool tests(const Op &o) {
        return o.code == O_BT || o.code == O_SETT || (o.code == O_SEL && o.fl & F_NEG);
    }
    Cond compare(const Op &o) {
        const int w = o.sz == 8;
        if (o.code == O_BRF || o.code == O_SETF) {
            const int a = xg(o.a, 0);
            fcmp(w, a, xg(o.b, 1));
            return floatCondition(o.sub);
        }
        const int a = rg(o.a, A);
        if (!tests(o)) {
            if (o.fl & F_IMMB)
                cmpi(a, immediate(o), w);
            else
                cmp(a, rg(o.b, B), w);
            return condition(o.sub, false);
        }
        if ((o.fl & F_IMMB || o.b < 0) && o.imm != -1)
            tsti(a, u64(immediate(o)), w);
        else
            logic(ANDS, ZR, a, o.b < 0 ? a : rg(o.b, B), w);
        return condition(o.sub, true);
    }
    void branch(const Op &o) {
        const bool zero = tests(o) ? o.b < 0 && o.imm == -1 : o.fl & F_IMMB && !o.imm;
        if (zero && o.sub == C_E)
            cbz(rg(o.a, A), o.lab, o.sz == 8);
        else if (zero && o.sub == C_NE)
            cbnz(rg(o.a, A), o.lab, o.sz == 8);
        else
            jcc(compare(o), o.lab);
    }

    // ---- results that need the exact helper
    void nanCheck(int r, bool dbl, int fail) {
        fcmp(dbl, r, r);
        jcc(VS, fail);
    }
    void pairNanCheck(int r, int fail) {
        vop(VCMEQ, 3, r, r);
        allLanes(3, fail);
    }
    void allLanes(int r, int fail) {
        fromFloat(B, r, 8);
        cmpi(B, -1, 1);
        jcc(NE, fail);
    }
    // singles that came from outside may be subnormal. without the sign those start with 8 to 31 zeros
    void subnormalCheck(std::initializer_list<std::pair<int, int>> operands, int fail) {
        int waiting = -1;
        auto check = [&](int r, bool two) {
            vop(ADD32, 3, r, r);
            vop(CLZ32, 3, 3);
            fromFloat(B, 3, two ? 8 : 4);
            tsti(B, two ? 0x0000001800000018 : 0x18, two);
            jcc(NE, fail);
        };
        for (auto [v, r] : operands) {
            if (kinds[v] != Loaded || r == waiting)
                continue;
            if (waiting < 0) {
                waiting = r;
                continue;
            }
            vop(ZIP1, 3, waiting, r);
            check(3, true);
            waiting = -1;
        }
        if (waiting >= 0)
            check(waiting, false);
    }
    void helper(const Op &o, const char *name) {
        xget(0, o.a);
        if (o.b >= 0)
            xget(1, o.b);
        if (o.c >= 0)
            xget(2, o.c);
        call(name);
        wbx(o.d, 0);
    }
    void binary(const Op &o) {
        static constexpr Float codes[] = {FADD, FSUB, FMUL, FDIV};
        static constexpr const char *names[3][4] = {{"fgs_adds", "fgs_subs", "fgs_muls", "fgs_divs"},
                                                    {"fgs_addd", "fgs_subd", "fgs_muld", "fgs_divd"},
                                                    {"fgs_addr", "fgs_subr", "fgs_mulr", "fgs_divr"}};
        const bool rounded = o.fl & F_MIN, dbl = o.sz == 8 || rounded;
        const int a = xg(o.a, 0), c = xg(o.b, 1);
        if (o.fl & F_PURE) {
            const int d = dr(o.d, 0);
            fop(codes[o.sub], dbl, d, a, c);
            wbx(o.d, d);
            return;
        }
        // a tiny operand counts as zero, a large one could have made a result of it
        const bool product = dbl && o.sub == 2;
        const int d = apart(o), back = label(), fine = label();
        const char *name = names[rounded ? 2 : dbl][o.sub];
        const int fail = slow(back, [=, this] {
            if (product) {
                const int inexact = label();
                fcmp(!rounded, d, d);
                jcc(VS, inexact);
                for (int v : {o.a, o.b}) {
                    bits(A, v, 8);
                    arith(ADDS, ZR, A, A, 1);
                    jcc(EQ, fine);
                }
                bind(inexact);
            }
            helper(o, name);
        });
        if (!dbl)
            subnormalCheck({{o.a, a}, {o.b, c}}, fail);
        fop(codes[o.sub], dbl, rounded ? 0 : d, a, c);
        if (rounded)
            narrow(d, 0);
        if (product) {
            fcmpZero(!rounded, d);
            jcc(EQ, fail);
            jcc(VS, fail);
        } else
            nanCheck(d, !rounded && dbl, fail);
        bind(fine);
        wbx(o.d, d);
        bind(back);
    }
    void fusedSingle(const Op &o) {
        static constexpr const char *names[] = {"fgs_fmas", "fgs_fmss", "fgs_fnmas", "fgs_fnmss"};
        const bool subtract = o.fl & F_SUBT, negate = o.fl & F_NEG;
        const int a = xg(o.a, 0), c = xg(o.b, 1), b = xg(o.c, 2), back = label();
        int d = apart(o);
        const char *name = names[int(subtract) | int(negate) << 1];
        const int fail = slow(back, [=, this] { helper(o, name); });
        subnormalCheck({{o.a, a}, {o.b, c}, {o.c, b}}, fail);
        if (subtract)
            fnmsub(false, d, a, c, b);
        else
            fmadd(false, d, a, c, b);
        nanCheck(d, false, fail);
        if (negate) {
            const int s = d;
            d = dr(o.d, 0);
            fneg(false, d, s);
        }
        wbx(o.d, d);
        bind(back);
    }
    void binaryPair(const Op &o) {
        static constexpr Vector codes[] = {VADD, VSUB, VMUL, VDIV};
        static constexpr const char *names[] = {"fgs_padd", "fgs_psub", "fgs_pmul", "fgs_pdiv"};
        const int a = xg(o.a, 0), c = xg(o.b, 1), d = apart(o), back = label();
        const int fail = slow(back, [=, this] { helper(o, names[o.sub]); });
        vop(codes[o.sub], d, a, c);
        pairNanCheck(d, fail);
        wbx(o.d, d);
        bind(back);
    }
    void fusedPair(const Op &o) {
        const bool subtract = o.fl & F_SUBT;
        const int a = xg(o.a, 1), c = xg(o.b, 2), back = label();
        const int fail = slow(back, [=, this] { helper(o, subtract ? "fgs_pmsub" : "fgs_pmadd"); });
        if (subtract)
            vop(VNEG, 0, xg(o.c, 0));
        else
            xget(0, o.c);
        vop(VMLA, 0, a, c);
        // a flushed input can hide behind the smallest normal number
        vop(VABS, 1, 0);
        minNormal32(2);
        vop(VCMEQ, 1, 1, 2);
        vop(VCMEQ, 3, 0, 0);
        vop(BICV, 3, 3, 1);
        allLanes(3, fail);
        wbx(o.d, 0);
        bind(back);
    }
    // keeps the bits of a nan and the value of a subnormal
    void widenExact(const Op &o) {
        const int a = xg(o.a, 0), d = dr(o.d, 0);
        if (kinds[o.a] == Computed) {
            widen(d, a);
            wbx(o.d, d);
            return;
        }
        const int back = label();
        const int fail = slow(back, [=, this] { helper(o, "fgs_widen"); });
        fromFloat(A, a, 4);
        addi(B, A, 0x800000);
        logici(AND, B, B, 0x7f000000);
        logici(AND, C, A, 0xffffff);
        cmp(B, C);
        jcc(LO, fail);
        widen(d, a);
        wbx(o.d, d);
        bind(back);
    }

    // ---- integers
    void alu(const Op &o) {
        const int w = o.sz == 8, d = dr(o.d, A), a = rg(o.a, A);
        if (o.fl & F_IMMB) {
            const i64 imm = immediate(o);
            switch (o.sub) {
            case A_ADD:
            case A_SUB:
                if (a == d || imm)
                    addi(d, a, o.sub == A_ADD ? imm : -imm, w);
                else
                    mov(d, a, w);
                break;
            default:
                logicImmediate(o.sub, d, a, imm, w);
            }
        } else {
            const int c = rg(o.b, B);
            switch (o.sub) {
            case A_ADD: arith(ADD, d, a, c, w); break;
            case A_SUB: arith(SUB, d, a, c, w); break;
            case A_AND: logic(AND, d, a, c, w); break;
            case A_OR: logic(ORR, d, a, c, w); break;
            case A_XOR: logic(EOR, d, a, c, w); break;
            default: throw Bail{"alu"};
            }
        }
        wb(o.d, d);
    }
    void logicImmediate(int sub, int d, int a, i64 imm, int w) {
        if (sub != A_AND && sub != A_OR && sub != A_XOR)
            throw Bail{"alu"};
        if (!imm) { // has no encoding
            mov(d, sub == A_AND ? ZR : a, w);
            return;
        }
        logici(sub == A_AND ? AND : sub == A_OR ? ORR : EOR, d, a, u64(imm), w);
    }
    void multiply(const Op &o) {
        const int w = o.sz == 8, d = dr(o.d, A), a = rg(o.a, A);
        int c = B;
        if (o.fl & F_IMMB)
            movi64(B, w ? u64(immediate(o)) : u32(immediate(o)));
        else
            c = rg(o.b, B);
        two(MUL, d, a, c, w);
        wb(o.d, d);
    }
    void shift(const Op &o) {
        const int w = o.sz == 8, d = dr(o.d, A), a = rg(o.a, A), mask = w ? 63 : 31, count = int(o.imm) & mask;
        switch (o.sub) {
        case S_ROL: ror(d, a, (mask + 1 - count) & mask, w); break;
        case S_SHL: lsl(d, a, count, w); break;
        case S_SHR: lsr(d, a, count, w); break;
        case S_SAR: asr(d, a, count, w); break;
        default: throw Bail{"shift"};
        }
        wb(o.d, d);
    }
    void shiftVariable(const Op &o) {
        // six bit counts shift the zero extended word as 64 bits
        const int w = o.sz == 8 || o.fl & F_CHK, d = dr(o.d, A), a = rg(o.a, A), count = rg(o.b, B);
        switch (o.sub) {
        case S_ROL:
            neg(B, count);
            two(RORV, d, a, B, w);
            break;
        case S_SHL: two(LSLV, d, a, count, w); break;
        case S_SHR: two(LSRV, d, a, count, w); break;
        case S_SAR: two(ASRV, d, a, count, w); break;
        default: throw Bail{"shift"};
        }
        if (w && o.sz != 8)
            zeroExtend(d, d);
        wb(o.d, d);
    }
    // places x9 in the condition field at the shift, every other field comes from the old value
    void mergeField(const Op &o) {
        const int d = dr(o.d, B);
        rget(d, o.a);
        bfi(d, A, o.lab, 4);
        wb(o.d, d);
    }
    void addSummary(int field, int v) {
        logic(Logic(ORR | 1 << 22), A, field, rg(v, B), 0, 31); // shifted right
    }

    void emit(const Op &o) {
        const int w = o.sz == 8;
        switch (o.code) {
        case O_NOP:
        case O_WIT:
            return;
        case O_LABEL:
            bind(o.lab);
            return;
        case O_JMP:
            jmp(o.lab);
            return;
        case O_RET:
            if (o.a >= 0)
                rget(A, o.a);
            if (o.b >= 0)
                rget(B, o.b);
            if (o.c >= 0)
                rget(C, o.c);
            frame.leave(*this);
            ret();
            return;
        case O_BR:
            if (o.sub == 99) // the pairs behind it have their own checks
                return;
            [[fallthrough]];
        case O_BT:
            branch(o);
            return;
        case O_BRF:
            jcc(compare(o), o.lab);
            return;
        case O_BSLOT:
            address(A, SYM_DATA, siteBase + u32(o.args) * 8);
            ldr(A, A, 0);
            cmpi(A, int32_t(u32(o.imm)));
            jcc(condition(o.sub, false), o.lab);
            return;
        case O_SET:
        case O_SETT:
        case O_SETF: {
            const Cond c = compare(o);
            const int d = dr(o.d, A);
            cset(c, d);
            wb(o.d, d);
            return;
        }
        case O_SEL: {
            const Cond c = compare(o);
            const int d = dr(o.d, A), x = rg(o.c, A), y = rg(o.e, B);
            csel(c, d, x, y, o.args == 8);
            wb(o.d, d);
            return;
        }
        case O_MOV:
            wb(o.d, rg(o.a, dr(o.d, A)));
            return;
        case O_MOVI: {
            const int d = dr(o.d, A);
            movi64(d, w ? u64(o.imm) : u32(o.imm));
            wb(o.d, d);
            return;
        }
        case O_ALU:
            alu(o);
            return;
        case O_IMUL:
            multiply(o);
            return;
        case O_SH:
            shift(o);
            return;
        case O_SHV:
            shiftVariable(o);
            return;
        case O_NOT:
        case O_NEG: {
            const int a = rg(o.a, A), d = dr(o.d, A);
            if (o.code == O_NOT)
                mvn(d, a, w);
            else
                neg(d, a, w);
            wb(o.d, d);
            return;
        }
        case O_EXT: {
            const int a = rg(o.a, A), d = dr(o.d, A);
            switch (o.sub) {
            case E_ZX8: ubfx(d, a, 0, 8); break;
            case E_ZX16: ubfx(d, a, 0, 16); break;
            case E_SX8: sbfx(d, a, 0, 8); break;
            case E_SX16: sbfx(d, a, 0, 16); break;
            case E_MOV32: zeroExtend(d, a); break;
            case E_SX32: sbfx(d, a, 0, 32, 1); break;
            default: throw Bail{"extension"};
            }
            wb(o.d, d);
            return;
        }
        case O_CLZ: {
            const int a = rg(o.a, A), d = dr(o.d, A);
            clz(d, a);
            wb(o.d, d);
            return;
        }
        case O_CRI: {
            if (!(o.fl & F_IMMB))
                rget(A, o.b);
            else
                movi(A, u32(o.imm));
            if (o.c >= 0)
                addSummary(A, o.c);
            mergeField(o);
            return;
        }
        case O_CRT: {
            const int a = rg(o.b, A);
            if (o.fl & F_IMMB)
                cmpi(a, int32_t(o.imm));
            else
                cmp(a, rg(o.c, B));
            movi(A, 4);
            movi(B, 8);
            csel(o.sub ? LT : LO, A, B, A);
            movi(B, 2);
            csel(EQ, A, B, A);
            if (o.e >= 0)
                addSummary(A, o.e);
            mergeField(o);
            return;
        }
        case O_CRF: {
            const int a = xg(o.b, 0);
            fcmp(w, a, xg(o.c, 1));
            movi(A, 8);
            movi(B, 4);
            csel(GT, A, B, A);
            movi(B, 2);
            csel(EQ, A, B, A);
            csinc(VC, A, A, ZR);
            mergeField(o);
            return;
        }
        case O_LDC:
            if (F.vr[o.d].fp) {
                const int d = dr(o.d, 0);
                ldrf(d, CTX, o.imm, o.sz);
                wbx(o.d, d);
            } else {
                const int d = dr(o.d, A);
                ldr(d, CTX, o.imm, w ? 8 : 4);
                wb(o.d, d);
            }
            return;
        case O_STC:
            if (F.vr[o.a].fp)
                strf(xg(o.a, 0), CTX, o.imm, o.sz);
            else
                str(rg(o.a, A), CTX, o.imm, w ? 8 : 4);
            return;
        case O_STCI:
            if (o.imm)
                movi(A, u32(o.imm));
            str(o.imm ? int(A) : int(ZR), CTX, o.lab);
            return;
        case O_LDG:
        case O_LDP:
            load(o);
            return;
        case O_STG:
            store(o);
            return;
        case O_LDW:
        case O_STW:
            if (o.sz == 8 && o.nargs == 2)
                twoWords(o);
            else if ((o.sz == 16 || o.sz == 32) && o.nargs == (o.fl & F_CTX ? 0 : o.sz / 4))
                savedWords(o);
            else
                throw Bail{"word access"};
            return;
        case O_RANGE: {
            const int d = dr(o.d, A);
            addExtended(d, FLAT, where(o));
            wb(o.d, d);
            return;
        }
        case O_STS:
            str(rg(o.a, A), SP, local(o.imm), o.sz);
            return;
        case O_LDS: {
            const int d = dr(o.d, A);
            ldr(d, SP, local(o.imm), w ? 8 : 4);
            wb(o.d, d);
            return;
        }
        case O_LEAS: {
            const int d = dr(o.d, A);
            addi(d, SP, local(o.imm), 1);
            wb(o.d, d);
            return;
        }
        case O_SYM: {
            const int d = dr(o.d, A);
            address(d, symbol(o));
            wb(o.d, d);
            return;
        }
        case O_FMOV:
            wbx(o.d, xg(o.a, dr(o.d, 0)));
            return;
        case O_FZERO: {
            const int d = dr(o.d, 0);
            fzero(d);
            wbx(o.d, d);
            return;
        }
        case O_MOVD:
            fromBits(o.d, rg(o.a, A), o.sz);
            return;
        case O_MOVR: {
            const int d = dr(o.d, A);
            bits(d, o.a, o.sz);
            wb(o.d, d);
            return;
        }
        case O_FNEG:
        case O_FABS: {
            const int a = xg(o.a, 0), d = dr(o.d, 0);
            if (o.code == O_FNEG)
                fneg(w, d, a);
            else
                fabs(w, d, a);
            wbx(o.d, d);
            return;
        }
        case O_PNEG:
        case O_PABS: {
            const int a = xg(o.a, 0), d = dr(o.d, 0);
            vop(o.code == O_PNEG ? VNEG : VABS, d, a);
            wbx(o.d, d);
            return;
        }
        case O_SS2SD:
        case O_SD2SS:
        case O_FORCES: { // rounds like the guest and flushes what is too small
            const int a = xg(o.a, 0), d = dr(o.d, 0);
            if (o.code == O_SS2SD)
                widen(d, a);
            else
                narrow(d, a);
            wbx(o.d, d);
            return;
        }
        case O_WIDEN:
            widenExact(o);
            return;
        case O_FBIN:
            binary(o);
            return;
        case O_FMAS:
            fusedSingle(o);
            return;
        case O_PBIN:
            binaryPair(o);
            return;
        case O_PFMA:
            fusedPair(o);
            return;
        case O_F25: {
            const int back = label(), fine = label();
            const int fail = slow(back, [=, this] { // zero keeps its bits, only subnormals and nan need the helper
                arith(ADDS, ZR, A, A, 1);
                jcc(EQ, fine);
                helper(o, "fgs_f25");
            });
            bits(A, o.a, 8);
            ubfx(B, A, 52, 11, 1);
            addi(B, B, -1);
            cmpi(B, 0x7fe);
            jcc(HS, fail);
            bind(fine);
            movi(B, 1 << 27);
            arith(ADD, A, A, B, 1);
            logici(AND, A, A, ~u64(0x0fffffff), 1);
            fromBits(o.d, A, 8);
            bind(back);
            return;
        }
        case O_CVS: {
            const int back = label(), d = dr(o.d, A);
            const int fail = slow(back, [=, this] {
                xget(0, o.a);
                call("fgs_cvs");
                wb(o.d, A);
            });
            bits(A, o.a, 8);
            ubfx(B, A, 52, 11, 1);
            addi(B, B, -874);
            cmpi(B, 22);
            jcc(LS, fail);
            singleBits(d, A, B);
            wb(o.d, d);
            bind(back);
            return;
        }
        case O_NARROW: {
            const int back = label();
            const int fail = slow(back, [=, this] { helper(o, "fgs_narrow"); });
            bits(A, o.a, 8);
            ubfx(A, A, 52, 11, 1);
            cmpi(A, 0x7ff);
            jcc(EQ, fail);
            addi(A, A, -874);
            cmpi(A, 22);
            jcc(LS, fail);
            const int d = dr(o.d, 0);
            narrow(d, xg(o.a, 0));
            wbx(o.d, d);
            bind(back);
            return;
        }
        case O_GETPS0: {
            const int a = xg(o.a, 0), d = dr(o.d, 0);
            getLane(d, a, 1);
            wbx(o.d, d);
            return;
        }
        case O_BC0:
        case O_BC1: {
            const int a = xg(o.a, 0), d = dr(o.d, 0);
            dupLane(d, a, o.code == O_BC0);
            wbx(o.d, d);
            return;
        }
        case O_PACK: {
            const int a = xg(o.a, 0), c = xg(o.b, 1), d = dr(o.d, 0);
            vop(ZIP1, d, c, a);
            wbx(o.d, d);
            return;
        }
        case O_PACKI: {
            const int high = rg(o.a, A);
            logic(ORR, A, rg(o.b, B), high, 1, 32);
            fromBits(o.d, A, 8);
            return;
        }
        case O_MERGE: { // a goes to lane 1 and b to lane 0, each from its own lane 0 or 1
            const bool lowA = o.sub >> 1, lowB = o.sub & 1;
            const int a = xg(o.a, 2), c = xg(o.b, 1);
            int d = dr(o.d, 0);
            if (lowA && lowB)
                vop(ZIP1, d, c, a);
            else if (lowA)
                ext4(d, c, a);
            else if (!lowB)
                vop(ZIP2, d, c, a);
            else {
                if (d == a)
                    d = 0;
                fmov(d, c);
                setLane(d, 1, a, 1);
            }
            wbx(o.d, d);
            return;
        }
        case O_LDPAIR:
            loadPair(o);
            return;
        case O_STPAIR:
            storePair(o);
            return;
        case O_STSCP:
            storeScalarPair(o);
            return;
        case O_HCALL:
        case O_WCALL:
            hostCall(o);
            return;
        case O_CALLS:
            arguments(o);
            call(symbol(o) + "_fast");
            if (o.d >= 0)
                wb(o.d, A);
            return;
        case O_RES:
            if (o.sub != 1 && o.sub != 2)
                throw Bail{"result index"};
            wb(o.d, o.sub == 1 ? B : C);
            return;
        case O_CALLG:
            call(symbol(o) + "_fast");
            return;
        case O_GUARD:
            copyFprs(o, true);
            open.push_back({here(), 0, u32(o.imm), u32(local(o.args))});
            return;
        case O_UNGUARD: {
            if (open.empty() || open.back().mask != u32(o.imm) || open.back().offset != u32(local(o.args)))
                throw Bail{"unpaired fpr guard"};
            const GuardRegion guard = open.back();
            open.pop_back();
            protect({guard}, guard.begin);
            copyFprs(o, false);
            return;
        }
        }
        throw Bail{"op " + std::to_string(o.code)};
    }
    void copyFprs(const Op &o, bool save) {
        i64 offset = o.args;
        for (u32 mask = u32(o.imm); mask; mask &= mask - 1, offset += 8) {
            const i64 fpr = 152 + 8 * std::countr_zero(mask);
            if (save) {
                ldrf(0, CTX, fpr, 8);
                strf(0, SP, local(offset), 8);
            } else {
                ldrf(0, SP, local(offset), 8);
                strf(0, CTX, fpr, 8);
            }
        }
    }
};
