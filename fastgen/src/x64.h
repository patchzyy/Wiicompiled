// turns the ops of one function into x86-64 code for windows and linux, v2 and v3
#pragma once
#include "x64_frame.h"
#include "x64_plan.h"

// inside the code rbx = ctx + 128 and r15 = the flat guest base. rax, rcx, rdx and xmm0-2 are scratch
struct Back : Asm, Plan {
    Back(Func &function, Obj &object) : Asm(object), Plan(function) {}

    int frameSize = 0;

    // where the code of every op went, see places.h. only kept for an audit, the code is the same without it
    enum class Path : u8 {
        Normal,
        Checked, // the copy of a shared check's region
        Run,     // one store of a run that shares its value
        Split    // one store of a fill that reaches a second page
    };
    struct Trace {
        int op; // -1 = something else starts here
        Path path;
        bool leaves; // what follows may not run
        int slow;    // label of its slow path, -1 = none or several
    };
    static bool silent(const Op &o) { return o.code == O_NOP || o.code == O_WIT; } // never has code, so no kind either
    bool audit = false;
    std::vector<Trace> traces; // each with three marks: begin, behind the last jump to a slow path, end

    std::vector<bool> tails; // calls that were left as a jump

    void run() {
        allocate();
        plan();
        tails.assign(F.ops.size(), false);
        layout();
        siteBase = i64(O.data.size());
        for (int i = 0; i < F.sites; i++)
            append_value(O.data, u64(1));
        const std::string name = std::string(F.name) + (F.jump ? "_jb" : "");
        if (F.jump)
            jumpEntries(std::string(F.name), name);
        if (!F.stateFree)
            entries(name);
        align();
        define(name + "_fast");
        begin(F.nlab);
        stubs.clear();
        colds.clear();
        open.clear();
        traces.clear();
        const size_t firstReloc = O.rt.size();
        frame.enter(*this);
        for (size_t i = 0; i < F.ops.size(); i++)
            i = step(i);
        for (size_t i = 0; i < colds.size(); i++)
            coldRegion(Cold(colds[i]));
        for (size_t i = 0; i < stubs.size(); i++)
            slowPath(Stub(stubs[i]));
        if (!open.empty())
            throw Bail{"open fpr guard"};
        finish(firstReloc);
        frame.describe(*this);
    }

private:
    struct Start { // of the code of one op
        size_t jump, stub;
        u32 at;
    };
    Start start() const { return {jumps.size(), stubs.size(), here()}; }

    static constexpr int flatBase = R15;
    static constexpr i64 flatValue = 1ll << 44;
    static constexpr u32 mmio = 0xcc000000u, mmioSize = 0x02000000u;
    static constexpr int toMmio = int(0u - mmio);

    // ---- entry points
    void define(const std::string &symbol) { O.defs.push_back({O.sym(symbol), here()}); }
    void leaSymbol(int d, const std::string &symbol) { lea(d, rip(O.sym(symbol)), 1); }

    // the c++ side calls these. they pin the context and the guest base
    void entries(const std::string &name) {
        align();
        if (g_windows && !F.jump) {
            define(name);
            leaSymbol(RDX, name + "_sysv");
            jump("fg_enter");
            align();
        }
        define(g_windows || F.jump ? name + "_sysv" : name);
        const u32 start = here();
        Frame::push(*this, RBX);
        Frame::push(*this, R15);
        ali(A_SUB, RSP, 8, 1);
        const u8 prologue = u8(here() - start);
        lea(RBX, at(RDI, 128), 1);
        movi64(flatBase, flatValue);
        call(name + "_fast");
        const u32 epilogue = here();
        ali(A_ADD, RSP, 8, 1);
        Frame::pop(*this, R15);
        Frame::pop(*this, RBX);
        O.epilogues.push_back({epilogue, here()});
        b(0xc3);
        O.unwind(start, here(), {{prologue, 2}, {3, u16(R15 << 4)}, {1, u16(RBX << 4)}}, prologue);
    }
    // functions that call setjmp run inside the runtime's landing loop
    void jumpEntries(const std::string &name, const std::string &body) {
        align();
        if (g_windows) {
            define(name);
            leaSymbol(RDX, name + "_sysv");
            jump("fg_enter");
            align();
        }
        define(name + "_fast");
        lea(RDI, at(RBX, -128), 1);
        define(g_windows ? name + "_sysv" : name);
        leaSymbol(RSI, body + "_sysv");
        jump("fgc_jumprun");
    }

    // ---- frame: outgoing arguments, local arrays, spill slots
    Frame frame;
    i64 arrays = 0, slotArea = 0, siteBase = 0;

    static constexpr int sysvInts[] = {RDI, RSI, RDX, RCX, R8, R9};
    static constexpr int winInts[] = {RCX, RDX, R8, R9};
    static constexpr int freeInts[] = {RDI, RSI, R8, R9, R10, R11, RDX, RCX}; // state-free functions
    static constexpr int shadow = 32;

    struct Place {
        int reg;    // -1 = on the stack
        int offset; // from the outgoing area
    };
    template <class G> int placeArguments(const Op &o, G g) const {
        const bool win = o.code == O_WCALL && g_windows;
        int ints = 0, floats = 0, stack = win ? shadow : 0;
        for (int i = 0; i < o.nargs; i++) {
            const int v = F.args[o.args + i];
            const bool fp = v >= 0 && F.vr[v].fp;
            if (fp && o.code == O_CALLS)
                throw Bail{"float argument of a state-free call"};
            Place place{-1, 0};
            if (win) {
                if (i < 4)
                    place.reg = fp ? i : winInts[i];
            } else if (fp) {
                if (floats < 8)
                    place.reg = floats++;
            } else if (o.code == O_CALLS) {
                if (ints < int(std::size(freeInts)))
                    place.reg = freeInts[ints++];
            } else if (ints < int(std::size(sysvInts)))
                place.reg = sysvInts[ints++];
            if (place.reg < 0) {
                place.offset = stack;
                stack += 8;
            }
            g(v, fp, place);
        }
        return stack;
    }

    // slow paths call helpers too, they need an aligned stack
    bool mayCall(size_t i) const {
        const Op &o = F.ops[i];
        switch (o.code) {
        case O_CALLG:
        case O_CALLS:
            return !tailCall(i);
        case O_HCALL:
        case O_WCALL:
        case O_WIDEN:
        case O_FMAS:
        case O_PBIN:
        case O_PFMA:
        case O_FORCES:
        case O_F25:
        case O_CVS:
        case O_NARROW:
        case O_LDPAIR:
        case O_STPAIR:
            return true;
        case O_FBIN:
            return !(o.fl & F_PURE);
        case O_STSCP:
            return o.fl & F_CHK;
        case O_STG:
            return o.fl & F_HOST ? !(o.fl & F_PURE) : bool(o.fl & F_CHK);
        }
        return false;
    }
    void layout() {
        int outgoing = 0;
        bool aligned = F.arrBytes > 0;
        for (size_t i = 0; i < F.ops.size(); i++) {
            const Op &o = F.ops[i];
            if (hasInputs(o) && isCall(o))
                outgoing = std::max(outgoing, placeArguments(o, [](int, bool, Place) {}));
            aligned |= mayCall(i);
        }
        arrays = (outgoing + 15) & ~15;
        const i64 area = arrays + ((i64(F.arrBytes) + 15) & ~15);
        slotArea = area;
        i64 size = area + i64(slots) * 8;
        frame = Frame{};
        for (int r : kept)
            if (used >> r & 1)
                frame.saved |= 1u << r;
        if (aligned && (8 + frame.pushes() * 8 + size) & 15)
            size += 8;
        if (size > 1 << 30)
            throw Bail{"frame size"};
        frame.size = frameSize = int(size);
    }

    // ---- where values live
    Mem slot(int v) const { return at(RSP, slotArea + i64(-2 - loc[v]) * 8); }
    Mem context(i64 offset) const { return at(RBX, offset - 128); }
    Mem local(i64 offset) const { return at(RSP, arrays + offset); }
    bool wide(int v) const { return F.vr[v].sz == 8; }
    void placed(int v) const {
        if (loc[v] == -1)
            throw Bail{"value without a place"};
    }
    // register holding v, s is loaded when it was spilled
    int rg(int v, int s) {
        placed(v);
        if (loc[v] >= 0)
            return loc[v];
        rm(0x8b, s, slot(v), wide(v));
        return s;
    }
    int xg(int v, int s) {
        placed(v);
        if (loc[v] >= 0)
            return loc[v];
        loadx(s, slot(v), F.vr[v].sz);
        return s;
    }
    // copy of v in exactly this register
    void rget(int d, int v) { mov(d, rg(v, d), wide(v)); }
    void xget(int d, int v) { movx(d, xg(v, d)); }
    int dr(int v, int s) const { return loc[v] >= 0 ? loc[v] : s; }
    void wb(int v, int r) {
        placed(v);
        if (loc[v] >= 0)
            mov(loc[v], r, wide(v));
        else
            rm(0x89, r, slot(v), wide(v));
    }
    void wbx(int v, int r) {
        placed(v);
        if (loc[v] >= 0)
            movx(loc[v], r);
        else
            storex(slot(v), r, F.vr[v].sz);
    }
    // result register of an op that still needs its inputs on the slow path
    int apart(const Op &o) const {
        const int d = loc[o.d];
        return d >= 0 && d != loc[o.a] && (o.b < 0 || d != loc[o.b]) ? d : 0;
    }
    // raw bits of a float value
    void bits(int r, int v, int sz) {
        if (sp(v))
            rm(0x8b, r, slot(v), sz == 8);
        else
            from_xmm(r, loc[v], sz);
    }
    void fromBits(int v, int r, int sz) {
        if (loc[v] >= 0)
            to_xmm(loc[v], r, sz);
        else
            rm(0x89, r, slot(v), sz == 8);
    }

    // ---- guest memory
    // windows has aliases on both sides of the guest space, elsewhere the sum has to wrap first
    Mem guest(int base, i64 disp, int s) {
        if (base < 0) {
            movi_keep(s, u32(disp));
            return at(flatBase, 0, s);
        }
        constexpr i64 alias = 0xfff0;
        const int r = rg(base, s);
        if (!disp || (g_windows && disp >= -alias && disp <= alias))
            return at(flatBase, disp, r);
        lea(s, at(r, int32_t(u32(disp))));
        return at(flatBase, 0, s);
    }
    Mem guest(const Op &o, int s) { return guest(o.a, o.imm, s); }
    void guestAddress(int d, const Op &o, i64 more = 0) {
        add(d, o.a < 0 ? -1 : rg(o.a, d), int32_t(u32(o.imm + more)));
    }
    Mem memory(const Op &o, int s) { return o.fl & F_HOST ? at(rg(o.a, s), o.imm) : guest(o, s); }

    const Region *current = nullptr; // its check has already passed
    bool trusted(const Op &o) const {
        bool host;
        int key;
        return current && guarded(o, host, key) && host == current->host && key == current->key;
    }
    // the bytes from before up to last, both from a guest base. none may be a register, and a pair of floats
    // that crosses the end of the guest space is left to the runtime like in the c++
    void spanCheck(int base, i64 last, int before, bool wraps, int fail) {
        add(RAX, base < 0 ? -1 : rg(base, RAX), int32_t(u32(last + toMmio)));
        ali(7, RAX, mmioSize + before);
        jcc(C_B, fail);
        if (!wraps)
            return;
        ali(A_SUB, RAX, toMmio);
        ali(7, RAX, before);
        jcc(C_B, fail);
    }
    // all displacements from one base, pairs included
    void regionCheck(const Region &r, int fail) {
        if (r.host) {
            const int h = rg(r.key, RAX);
            rr(0x85, h, h, 1);
            jcc(C_E, fail);
            return;
        }
        constexpr i64 reach = maxDisp + 7;
        spanCheck(r.key, reach, int(reach - minDisp), r.pairs, fail);
    }
    void pairCheck(const Op &o, int fail) {
        if (!trusted(o))
            spanCheck(o.a, o.imm + 7, 7, true, fail);
    }
    // for several pairs in a row: everything a displacement can reach from a and imm
    void pairWindow(const Op &o, int fail) {
        spanCheck(o.a, o.imm + maxDisp, int(maxDisp - minDisp), true, fail);
    }

    void load(const Op &o, const Mem &m) {
        if (F.vr[o.d].fp) {
            if (raw[o.d]) {
                const int d = dr(o.d, 0);
                loadx(d, m, o.sz);
                wbx(o.d, d);
            } else {
                load_be(RAX, m, o.sz);
                fromBits(o.d, RAX, o.sz);
            }
            return;
        }
        const int d = dr(o.d, RAX);
        if (!raw[o.d])
            load_be(d, m, o.sz);
        else if (o.sz == 2)
            rm(0x1b7, d, m);
        else
            rm(0x8b, d, m, o.sz == 8);
        wb(o.d, d);
    }
    void store(const Op &o) {
        int back = -1;
        Mem m;
        if (o.fl & F_HOST) {
            if (o.c < 0) {
                slowWrite(o, writer(o));
                return;
            }
            const int h = rg(o.c, RCX);
            if (!(o.fl & F_PURE) && !trusted(o)) {
                const int fail = slow(Stub::Write, writer(o), o, back);
                rr(0x85, h, h, 1);
                jcc(C_E, fail);
            }
            m = at(h, o.args);
        } else {
            if (o.fl & F_CHK && !trusted(o)) {
                if (o.a < 0) {
                    slowWrite(o, writer(o));
                    return;
                }
                const int fail = slow(Stub::Write, writer(o), o, back);
                guestAddress(RAX, o, toMmio);
                ali(7, RAX, mmioSize);
                jcc(C_B, fail);
            }
            m = guest(o, RCX);
        }
        if (o.fl & F_IMMB)
            store_imm(m, pattern(u32(o.lab), o.sz), o.sz);
        else if (F.vr[o.b].fp) {
            if (raw[o.b])
                storex(m, xg(o.b, 0), o.sz);
            else {
                bits(RDX, o.b, o.sz);
                store_be(m, RDX, o.sz, RDX);
            }
        } else if (raw[o.b])
            store_raw(m, rg(o.b, RDX), o.sz);
        else
            store_be(m, rg(o.b, RDX), o.sz, RDX);
        if (back >= 0)
            bind(back);
    }
    // a plain store only leaves device registers to the runtime, a range without a pointer everything
    static const char *writer(const Op &o) {
        const bool range = o.fl & F_HOST;
        switch (o.sz) {
        case 1: return range ? "fgs_m8" : "fgs_w8";
        case 2: return range ? "fgs_m16" : "fgs_w16";
        case 4: return range ? "fgs_m32" : "fgs_w32";
        case 8: return range ? "fgs_m64" : "fgs_w64";
        }
        throw Bail{"store width"};
    }
    void slowWrite(const Op &o, const char *symbol) {
        if (o.fl & F_IMMB)
            movi(RCX, u32(o.lab));
        else {
            if (F.vr[o.b].fp)
                bits(RCX, o.b, o.sz);
            else
                rget(RCX, o.b);
            if (raw[o.b] && o.sz == 2)
                rol16(RCX);
            else if (raw[o.b])
                bswap(RCX, o.sz == 8);
        }
        guestAddress(RAX, o);
        call(symbol);
    }
    // ---- runs of one value
    Mem target(const Fill &f) {
        const Op &o = F.ops[f.members.back()];
        return o.fl & F_HOST ? at(rg(o.c, RCX), f.offset) : guest(o.a, f.offset, RCX);
    }
    // the register of a run in memory order, repeated over edx
    void spread(const Fill &f) {
        if (F.vr[f.value].fp)
            bits(RDX, f.value, 4);
        else {
            const int v = rg(f.value, RDX);
            if (f.sz == 4)
                mov(RDX, v);
            else
                rr(f.sz == 1 ? 0x1b6 : 0x1b7, RDX, v, 0, f.sz == 1 && v >= 4);
        }
        if (f.sz != 4) {
            rr(0x69, RDX, RDX);
            d32(f.sz == 1 ? 0x01010101 : 0x00010001);
        }
        if (f.sz != 1)
            bswap(RDX);
    }
    void storePart(const Fill &f, const Mem &m, int sz) {
        if (f.value < 0)
            store_imm(m, f.pattern, sz);
        else
            store_raw(m, RDX, sz);
    }
    // every store of a run on its own, a register is already spread
    void singles(const Fill &f, Start from, Path path) {
        Mem m = target(f);
        for (int i : f.members) {
            storePart(f, m, F.ops[i].sz);
            m.disp += F.ops[i].sz;
            trace(size_t(i), from, path);
            from = start();
        }
    }
    // all of it at once, only inside one page
    void wideStores(const Fill &f) {
        Mem m = target(f);
        int left = f.bytes;
        auto next = [&](int n) {
            const Mem here = m;
            m.disp += n;
            left -= n;
            return here;
        };
        if (f.way == Fill::Vector) {
            if (f.value < 0 && !f.pattern)
                zerox(0);
            else {
                if (f.value < 0)
                    movi(RDX, f.pattern);
                to_xmm(0, RDX, 4);
                f2(P_66, 0x70, 0, 0);
                b(0);
            }
            while (left >= 16)
                f2m(P_NONE, 0x11, 0, next(16));
            if (left >= 8)
                f2m(P_66, 0xd6, 0, next(8));
        } else if (left >= 8 && f.value < 0 && (!f.pattern || f.pattern == ~0u))
            store_imm(next(8), f.pattern, 8);
        for (int n : {4, 2, 1})
            while (left >= n)
                storePart(f, next(n), n);
    }
    void fill(size_t i) {
        const Fill &f = fills[action[i]];
        const Op &o = F.ops[i];
        const Start from = start();
        if (f.value >= 0)
            spread(f);
        if (f.way == Fill::Run) {
            singles(f, from, Path::Run);
            return;
        }
        int back = -1;
        if (f.checked) {
            const int fail = slow(Stub::Split, nullptr, o, back);
            stubs.back().fill = action[i];
            add(RAX, rg(o.fl & F_HOST ? o.c : o.a, RAX), int32_t(u32(f.offset)));
            ali(A_AND, RAX, guestPage - 1);
            ali(7, RAX, guestPage - f.bytes);
            jcc(C_A, fail);
        }
        wideStores(f);
        if (back >= 0)
            bind(back);
        trace(i, from);
    }
    void twoWords(const Op &o) {
        const int first = F.args[o.args], second = F.args[o.args + 1];
        const Mem m = memory(o, RCX);
        if (o.code == O_LDW) {
            load_be(RAX, m, 8);
            wb(second, RAX);
            sh(S_SHR, RAX, 32, 1);
            wb(first, RAX);
            return;
        }
        mov(RAX, rg(first, RAX));
        sh(S_SHL, RAX, 32, 1);
        rr(0x0b, RAX, rg(second, RDX), 1);
        store_be(m, RAX, 8, RAX);
    }
    Word word(const Op &o, int i) const {
        const int v = F.args[o.args + i];
        placed(v);
        if (!isWord(v))
            throw Bail{"saved register"};
        return sp(v) ? Word{-1, slot(v)} : Word{loc[v], {}};
    }
    // 4 or 8 saved registers
    void savedWords(const Op &o) {
        const bool load = o.code == O_LDW, direct = o.fl & F_CTX;
        auto place = [&](int i) { return word(o, i); };
        if (!load) {
            if (direct)
                loadVector(context(o.lab), o.sz);
            else
                joinVector(o.sz, place);
            swapVector(o.sz);
        }
        int back;
        const int fail = slow(load ? Stub::LoadWords : Stub::StoreWords, nullptr, o, back);
        if (o.fl & F_HOST)
            lea(RAX, at(rg(o.a, RAX), o.imm));
        else
            guestAddress(RAX, o);
        ali(A_AND, RAX, guestPage - 1);
        ali(7, RAX, guestPage - o.sz);
        jcc(C_A, fail);
        const Mem m = memory(o, RCX);
        if (load)
            loadVector(m, o.sz);
        else
            storeGuestVector(m, o.sz);
        bind(back);
        if (load) {
            swapVector(o.sz);
            if (direct)
                storeVector(context(o.lab), o.sz);
            else
                splitVector(o.sz, place);
        }
        endVector(o.sz);
    }

    // ---- code out of line
    struct Stub {
        enum Kind { Float, FloatToInt, Force25, NullHost, LoadPair, StorePair, LoadWords, StoreWords, Write, ZeroSingle, Split } kind;
        int label, back;
        const char *symbol;
        Op op;
        int resume;
        std::vector<GuardRegion> open;
        int fill = -1;
    };
    struct Cold {
        int label, back, region;
        std::vector<GuardRegion> open;
    };
    std::vector<Stub> stubs;
    std::vector<Cold> colds;
    std::vector<GuardRegion> open; // fpr guards around the current op, innermost last

    int slow(Stub::Kind kind, const char *symbol, const Op &o, int &back) {
        const int fail = label();
        back = label();
        stubs.push_back({kind, fail, back, symbol, o, -1, open});
        return fail;
    }
    void protect(const std::vector<GuardRegion> &around, u32 begin) {
        if (begin == here())
            return;
        for (auto it = around.rbegin(); it != around.rend(); ++it)
            guards.push_back({begin, here(), it->mask, it->offset});
    }
    void coldRegion(const Cold &cold) {
        const Region r = regions[cold.region];
        const u32 begin = here();
        bind(cold.label);
        traceBreak();
        open = cold.open;
        for (int i = r.first; i <= r.last; i++) {
            const Start from = start();
            if (r.range && i == r.first)
                nullHost(F.ops[i]);
            else
                emit(F.ops[i]);
            trace(size_t(i), from, Path::Checked);
        }
        jmp(cold.back);
        open.clear();
        protect(cold.open, begin);
    }
    void trace(size_t i, const Start &from, Path path = Path::Normal) {
        if (!audit || silent(F.ops[i]))
            return;
        u32 past = from.at;
        int slow = -1;
        for (size_t k = from.jump; k < jumps.size(); k++) {
            const int to = jumps[k].label;
            bool slowPath = !colds.empty() && colds.back().label == to;
            for (size_t s = from.stub; s < stubs.size(); s++)
                slowPath |= stubs[s].label == to;
            if (!slowPath)
                continue;
            slow = past == from.at || slow == to ? to : -1;
            past = jumps[k].pos + jumps[k].size();
        }
        const Op &o = F.ops[i];
        traces.push_back({int(i), path, isBranch(o) || isCall(o) || o.code == O_RET || mayCall(i), slow});
        marks.insert(marks.end(), {from.at, past, here()});
    }
    void traceBreak() {
        if (!audit)
            return;
        traces.push_back({-1, Path::Normal, true, -1});
        marks.insert(marks.end(), 3, here());
    }
    void nullHost(const Op &o) {
        rr(0x33, RAX, RAX);
        wb(o.d, RAX);
    }
    void slowPath(const Stub &s) {
        const Op &o = s.op;
        const u32 begin = here();
        bind(s.label);
        switch (s.kind) {
        case Stub::Force25: // zero keeps its bits, only subnormals and nan need the helper
            mov(RCX, RAX, 1);
            rr(0x03, RCX, RCX, 1);
            jcc(C_E, s.resume);
            [[fallthrough]];
        case Stub::Float:
        case Stub::FloatToInt:
            xget(0, o.a);
            if (o.b >= 0)
                xget(1, o.b);
            if (o.c >= 0)
                xget(2, o.c);
            call(s.symbol);
            if (s.kind == Stub::FloatToInt)
                wb(o.d, RAX);
            else
                wbx(o.d, 0);
            break;
        case Stub::NullHost:
            nullHost(o);
            break;
        case Stub::LoadPair:
            guestAddress(RAX, o);
            call(s.symbol);
            wbx(o.d, 0);
            break;
        case Stub::StorePair:
            guestAddress(RAX, o);
            xget(0, o.b);
            call(s.symbol);
            break;
        case Stub::LoadWords: // a fault on the second page may look at the first one
        case Stub::StoreWords: {
            const Mem m = memory(o, RCX);
            auto place = [&](int i) { return Word{-1, after(m, i * 4)}; };
            if (s.kind == Stub::LoadWords)
                joinVector(o.sz, place);
            else
                splitVector(o.sz, place);
            break;
        }
        case Stub::Write:
            slowWrite(o, s.symbol);
            break;
        case Stub::ZeroSingle:
            ali(A_AND, RCX, int32_t(0x80000000));
            rr(0x33, RAX, RAX);
            break;
        case Stub::Split:
            traceBreak();
            singles(fills[s.fill], start(), Path::Split);
            traceBreak();
            break;
        }
        jmp(s.back);
        protect(s.open, begin);
    }

    // ---- calls
    template <class G> void parallelMove(std::vector<std::pair<int, int>> &moves, int tmp, G move) {
        while (!moves.empty()) {
            bool any = false;
            for (size_t i = 0; i < moves.size() && !any; i++) {
                const int d = moves[i].first;
                bool blocked = false;
                for (size_t j = 0; j < moves.size(); j++)
                    blocked |= j != i && moves[j].second == d;
                if (blocked)
                    continue;
                move(d, moves[i].second);
                moves.erase(moves.begin() + i);
                any = true;
            }
            if (any)
                continue;
            const int s = moves[0].second;
            move(tmp, s);
            for (auto &m : moves)
                if (m.second == s)
                    m.second = tmp;
        }
    }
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
                storex(at(RSP, p.offset), xg(v, 0), F.vr[v].sz);
            else
                rm(0x89, argument(v, RAX), at(RSP, p.offset), 1);
        });
        int tmp = 15;
        for (bool taken = true; taken && tmp > 8;) {
            taken = std::any_of(floats.begin(), floats.end(), [&](auto &m) { return m.second == tmp; });
            tmp -= taken;
        }
        parallelMove(ints, RAX, [&](int d, int s) { mov(d, s, 1); });
        parallelMove(floats, tmp, [&](int d, int s) { movx(d, s); });
        for (const Late &l : late) {
            if (l.fp)
                xget(l.reg, l.v);
            else
                argument(l.v, l.reg);
        }
    }
    // negative arguments are the context and the address of a call site slot
    int argument(int v, int s) {
        if (v >= 0)
            return rg(v, s);
        if (v == -2)
            lea(s, context(0), 1);
        else if (v <= -10)
            lea(s, rip(SYM_DATA, siteBase + i64(-10 - v) * 8), 1);
        else
            throw Bail{"argument"};
        return s;
    }
    const std::string &symbol(const Op &o) const { return F.syms.at(size_t(o.imm)); }

    size_t following(size_t i) const {
        do
            i++;
        while (i < F.ops.size() && F.ops[i].code == O_NOP);
        return i;
    }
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
            const int n = F.stateFree ? int(o.imm) : 1;
            const int r = !F.stateFree ? RSI : n < int(std::size(freeInts)) ? freeInts[n] : -1;
            if (r < 0)
                stack.push_back({o.d, n - int(std::size(freeInts))});
            else if (sp(o.d))
                wb(o.d, r);
            else
                moves.push_back({loc[o.d], r});
        }
        parallelMove(moves, RAX, [&](int d, int s) { mov(d, s, 1); });
        for (auto [v, n] : stack) {
            const int d = dr(v, RAX);
            rm(0x8b, d, at(RSP, frame.top() + 8 + i64(n) * 8), wide(v));
            wb(v, d);
        }
        return i - 1;
    }

    // ---- op stream
    // emits op i, returns the last op it covered
    size_t step(size_t i) {
        const Op &o = F.ops[i];
        if (zone[i] >= 0)
            return hotRegion(zone[i]);
        const Start from = start();
        if (o.code == O_PARAM) {
            const size_t last = parameters(i);
            for (size_t k = i; k <= last; k++)
                if (F.ops[k].code == O_PARAM)
                    trace(k, from);
            return last;
        }
        if (o.code == O_JMP && jumpsToNext(i)) {
            trace(i, from);
            return i;
        }
        if ((o.code == O_CALLG || o.code == O_CALLS) && open.empty() && tailCall(i)) {
            if (o.code == O_CALLS)
                arguments(o);
            frame.leave(*this);
            jump(symbol(o) + "_fast");
            tails[i] = true;
            trace(i, from); // but not the return, it has no code of its own here
            return following(i);
        }
        emitHot(i);
        return i;
    }
    void emitHot(size_t i) {
        if (action[i] == SKIP)
            return;
        if (action[i] >= 0) {
            fill(i);
            return;
        }
        const Start from = start();
        emit(F.ops[i]);
        trace(i, from);
    }
    size_t hotRegion(int index) {
        const Region r = regions[index];
        const int fail = label(), back = label();
        colds.push_back({fail, back, index, open});
        traceBreak();
        size_t i = size_t(r.first);
        if (r.range) {
            const Start from = start();
            resolve(F.ops[i], fail);
            trace(i++, from);
        } else
            regionCheck(r, fail);
        current = &regions[index];
        for (; i <= size_t(r.last); i++)
            emitHot(i);
        current = nullptr;
        bind(back);
        traceBreak();
        return size_t(r.last);
    }
    bool jumpsToNext(size_t i) const {
        for (size_t k = i + 1; k < F.ops.size(); k++) {
            const Op &o = F.ops[k];
            if (o.code == O_LABEL && o.lab == F.ops[i].lab)
                return true;
            if (o.code != O_LABEL && o.code != O_NOP)
                return false;
        }
        return false;
    }

    // ---- compares
    // immediates are sign extended from 32 bits
    static i64 immediate(const Op &o) {
        const i64 value = int32_t(u32(o.imm));
        if (o.sz == 8 && value != o.imm)
            throw Bail{"wide immediate"};
        return value;
    }
    void compare(const Op &o) {
        const int w = o.sz == 8;
        if (o.code == O_BRF || o.code == O_SETF) {
            const int a = xg(o.a, 0), c = xg(o.b, 1);
            f2(w ? P_66 : P_NONE, 0x2e, a, c);
            return;
        }
        const bool test = o.code == O_BT || o.code == O_SETT || (o.code == O_SEL && o.fl & F_NEG);
        if (!test) {
            if (o.fl & F_IMMB) {
                const i64 imm = immediate(o);
                if (sp(o.a))
                    alim(7, slot(o.a), imm, w);
                else if (!imm)
                    rr(0x85, loc[o.a], loc[o.a], w);
                else
                    ali(7, loc[o.a], imm, w);
                return;
            }
            const int a = rg(o.a, RAX);
            if (sp(o.b))
                rm(0x3b, a, slot(o.b), w);
            else
                rr(0x3b, a, loc[o.b], w);
            return;
        }
        if ((o.fl & F_IMMB || o.b < 0) && o.imm != -1) {
            if (sp(o.a)) {
                rm(0xf7, 0, slot(o.a), w);
            } else if (!w && u32(o.imm) < 256) {
                const int r = loc[o.a];
                rex(0, 0, -1, r, r >= 4);
                b(0xf6);
                modrr(0, r);
                b(u8(o.imm));
                return;
            } else
                rr(0xf7, 0, loc[o.a], w);
            d32(u32(immediate(o)));
            return;
        }
        if (o.b < 0) {
            if (sp(o.a))
                alim(7, slot(o.a), 0, w);
            else
                rr(0x85, loc[o.a], loc[o.a], w);
            return;
        }
        const int a = rg(o.a, RAX);
        if (sp(o.b))
            rm(0x85, a, slot(o.b), w);
        else
            rr(0x85, a, loc[o.b], w);
    }

    // ---- results that need the exact helper
    void minCheck(int r, bool dbl, int fail) {
        f3m(dbl ? P_66 : P_NONE, 0x54, 1, r, constant(dbl ? C_ABS64 : C_ABS32));
        f2m(dbl ? P_66 : P_NONE, 0x2e, 1, constant(dbl ? C_MIN64 : C_MIN32));
        jcc(C_E, fail); // also set when unordered
    }
    void nanCheck(int r, bool dbl, int fail) {
        f2(dbl ? P_66 : P_NONE, 0x2e, r, r);
        jcc(C_P, fail);
    }
    void pairResultCheck(int r, bool min, int fail) {
        enum { EQ = 0, UNORDERED = 3, EQ_OR_UNORDERED = 8 };
        if (!min) {
            f3(P_NONE, 0xc2, 1, r, r);
            b(UNORDERED);
        } else {
            f3m(P_NONE, 0x54, 1, r, constant(C_ABS32));
            f3m(P_NONE, 0xc2, 1, 1, constant(C_MIN32), 1);
            b(g_v3 ? EQ_OR_UNORDERED : EQ);
            if (!g_v3) {
                movx(2, r);
                f3(P_NONE, 0xc2, 2, 2, 2);
                b(UNORDERED);
                f3(P_NONE, 0x56, 1, 1, 2);
            }
        }
        f2(P_NONE, 0x50, RAX, 1);
        b(0xa8); // test al, 3
        b(3);
        jcc(C_NE, fail);
    }
    // x is an exact product plus the addend, rounded once to double. rounding it again gives the
    // fused result unless it is a midpoint, near the subnormals, infinite or nan
    void fusedCheck(int x, int fail) {
        const int fine = label();
        from_xmm(RAX, x, 8);
        mov(RCX, RAX, 1);
        rr(0x03, RCX, RCX, 1);
        jcc(C_E, fine);
        sh(S_SHR, RCX, 53, 1);
        ali(A_SUB, RCX, 898);
        ali(7, RCX, 2047 - 898);
        jcc(C_AE, fail);
        ali(A_AND, RAX, 0x1fffffff);
        ali(7, RAX, 0x10000000);
        jcc(C_E, fail);
        bind(fine);
    }
    void fusedSingle(const Op &o) {
        static constexpr const char *names[] = {"fgs_fmas", "fgs_fmss", "fgs_fnmas", "fgs_fnmss"};
        const bool subtract = o.fl & F_SUBT, negate = o.fl & F_NEG;
        int back;
        const int fail = slow(Stub::Float, names[int(subtract) | int(negate) << 1], o, back);
        if (g_v3) {
            const int a = xg(o.a, 1), c = xg(o.b, 2);
            xget(0, o.c);
            v3(P_66, subtract ? 0xbb : 0xb9, 0, a, c, M_0F38);
            minCheck(0, false, fail);
        } else {
            cvt(true, 1, xg(o.a, 1));
            cvt(true, 2, xg(o.b, 2));
            cvt(true, 0, xg(o.c, 0));
            f3(P_F2, 0x59, 1, 1, 2);
            f3(P_F2, subtract ? 0x5c : 0x58, 1, 1, 0);
            fusedCheck(1, fail);
            cvt(false, 0, 1);
        }
        int d = 0;
        if (negate) {
            d = dr(o.d, 0);
            f3m(P_NONE, 0x57, d, 0, constant(C_SIGN32));
        }
        wbx(o.d, d);
        bind(back);
    }
    void fusedPair(const Op &o) {
        const bool subtract = o.fl & F_SUBT;
        int back;
        const int fail = slow(Stub::Float, subtract ? "fgs_pmsub" : "fgs_pmadd", o, back);
        if (g_v3) {
            const int a = xg(o.a, 1), c = xg(o.b, 2);
            xget(0, o.c);
            v3(P_66, subtract ? 0xba : 0xb8, 0, a, c, M_0F38);
            pairResultCheck(0, true, fail);
        } else {
            f2(P_NONE, 0x5a, 1, xg(o.a, 1));
            f2(P_NONE, 0x5a, 2, xg(o.b, 2));
            f2(P_NONE, 0x5a, 0, xg(o.c, 0));
            f3(P_66, 0x59, 1, 1, 2);
            f3(P_66, subtract ? 0x5c : 0x58, 1, 1, 0);
            fusedCheck(1, fail);
            f2(P_66, 0x70, 0, 1); // the other lane
            b(0xee);
            fusedCheck(0, fail);
            f2(P_66, 0x5a, 0, 1);
        }
        wbx(o.d, 0);
        bind(back);
    }

    // host pointer of a guest range, fail when it touches registers or wraps
    void resolve(const Op &o, int fail) {
        const u32 last = u32(o.lab) - 1;
        guestAddress(RAX, o);
        add(RCX, RAX, int32_t(u32(toMmio) + last));
        ali(7, RCX, mmioSize + last);
        jcc(C_B, fail);
        ali(7, RAX, -i64(last) - 1);
        jcc(C_A, fail);
        const int d = dr(o.d, RAX);
        lea(d, at(flatBase, 0, RAX), 1);
        wb(o.d, d);
    }

    // moves x into the condition field at shift
    void addSummary(int d, int v, int shift) {
        rget(RCX, v);
        sh(S_SHR, RCX, 31);
        if (shift)
            sh(S_SHL, RCX, shift);
        rr(0x0b, d, RCX);
    }
    // the chosen field is in rax, every other field comes from the old value
    void mergeField(const Op &o) {
        rget(RCX, o.a);
        ali(A_AND, RCX, int32_t(~(0xfu << o.lab)));
        rr(0x0b, RAX, RCX);
    }

    void alu(const Op &o) {
        const int w = o.sz == 8;
        if (o.fl & F_IMMB) {
            const i64 imm = immediate(o);
            if (sp(o.d) && loc[o.d] == loc[o.a]) {
                alim(o.sub, slot(o.d), imm, w);
                return;
            }
            const int d = dr(o.d, RAX);
            if (o.sub == A_ADD) {
                const int a = rg(o.a, d);
                if (a == d)
                    ali(A_ADD, d, imm, w);
                else
                    lea(d, at(a, imm), w);
            } else if (o.sub == A_AND && !w && (imm == 0xff || imm == 0xffff)) {
                const int a = rg(o.a, RAX);
                rr(imm == 0xff ? 0x1b6 : 0x1b7, d, a, 0, a >= 4);
            } else {
                mov(d, rg(o.a, d), w);
                ali(o.sub, d, imm, w);
            }
            wb(o.d, d);
            return;
        }
        int a = o.a, c = o.b, d = dr(o.d, RAX);
        const int op = o.sub << 3 | 3;
        if (o.sub != A_SUB && (loc[c] == d || (sp(a) && !sp(c))))
            std::swap(a, c);
        if (loc[c] == d && loc[a] != d)
            d = RAX; // the second operand of a subtraction is still needed
        else if (o.sub == A_ADD && !sp(a) && !sp(c) && loc[a] != d) {
            lea(d, at(loc[a], 0, loc[c]), w);
            wb(o.d, d);
            return;
        }
        mov(d, rg(a, d), w);
        if (sp(c))
            rm(op, d, slot(c), w);
        else
            rr(op, d, loc[c], w);
        wb(o.d, d);
    }
    void multiply(const Op &o) {
        const int w = o.sz == 8, d = dr(o.d, RAX);
        if (o.fl & F_IMMB) {
            const i64 imm = immediate(o);
            const bool tiny = imm == int8_t(imm);
            const int op = tiny ? 0x6b : 0x69;
            if (sp(o.a))
                rm(op, d, slot(o.a), w);
            else
                rr(op, d, loc[o.a], w);
            if (tiny)
                b(u8(imm));
            else
                d32(u32(imm));
        } else {
            int a = o.a, c = o.b;
            if (loc[c] == d)
                std::swap(a, c);
            mov(d, rg(a, d), w);
            if (sp(c))
                rm(0x1af, d, slot(c), w);
            else
                rr(0x1af, d, loc[c], w);
        }
        wb(o.d, d);
    }
    void shift(const Op &o) {
        const int w = o.sz == 8, d = dr(o.d, RAX);
        if (o.sub == S_ROL && g_v3 && !w && loc[o.a] != loc[o.d]) {
            if (sp(o.a))
                v3m(P_F2, 0xf0, d, 0, slot(o.a), M_0F3A, 0, 1);
            else
                v3(P_F2, 0xf0, d, 0, loc[o.a], M_0F3A);
            b(u8(32 - o.imm));
        } else {
            mov(d, rg(o.a, d), w);
            sh(o.sub, d, int(o.imm), w);
        }
        wb(o.d, d);
    }
    void shiftVariable(const Op &o) {
        // six bit counts shift the zero extended word as 64 bits
        const int w = o.sz == 8 || o.fl & F_CHK;
        if (o.sub == S_ROL || !g_v3) {
            rget(RCX, o.b);
            mov(RAX, rg(o.a, RAX), o.sz == 8);
            shcl(o.sub, RAX, w);
            wb(o.d, RAX);
            return;
        }
        const int a = rg(o.a, RAX), count = rg(o.b, RCX), d = dr(o.d, RAX);
        v3(o.sub == S_SHL ? P_66 : o.sub == S_SHR ? P_F2 : P_F3, 0xf7, d, count, a, M_0F38, w);
        if (w && o.sz != 8)
            rr(0x8b, d, d);
        wb(o.d, d);
    }
    void select(const Op &o) {
        compare(o);
        const int w = o.args == 8, d = dr(o.d, RAX);
        const int x = rg(o.c, RCX), y = rg(o.e, RDX);
        if (d == x && d != y)
            cmov(o.sub ^ 1, d, y, w);
        else {
            mov(d, y, w);
            cmov(o.sub, d, x, w);
        }
        wb(o.d, d);
    }
    void binary(const Op &o) {
        static constexpr u8 opcodes[] = {0x58, 0x5c, 0x59, 0x5e};
        static constexpr const char *names[3][4] = {{"fgs_adds", "fgs_subs", "fgs_muls", "fgs_divs"},
                                                    {"fgs_addd", "fgs_subd", "fgs_muld", "fgs_divd"},
                                                    {"fgs_addr", "fgs_subr", "fgs_mulr", "fgs_divr"}};
        const bool dbl = o.sz == 8, rounded = o.fl & F_MIN;
        const int a = xg(o.a, 0), c = xg(o.b, 1), d = apart(o);
        const int op = opcodes[o.sub];
        if (o.fl & F_PURE) {
            f3(dbl ? P_F2 : P_F3, op, d, a, c);
            wbx(o.d, d);
            return;
        }
        int back;
        const int fail = slow(Stub::Float, names[rounded ? 2 : dbl][o.sub], o, back);
        if (rounded) {
            f3(P_F2, op, 0, a, c);
            cvt(false, d, 0);
            minCheck(d, false, fail);
        } else {
            f3(dbl ? P_F2 : P_F3, op, d, a, c);
            if (o.sub == 2 || (!dbl && o.sub == 3))
                minCheck(d, dbl, fail);
            else
                nanCheck(d, dbl, fail);
        }
        wbx(o.d, d);
        bind(back);
    }
    void binaryPair(const Op &o) {
        static constexpr u8 opcodes[] = {0x58, 0x5c, 0x59, 0x5e};
        static constexpr const char *names[] = {"fgs_padd", "fgs_psub", "fgs_pmul", "fgs_pdiv"};
        const int a = xg(o.a, 0), c = xg(o.b, 1), d = apart(o);
        int back;
        const int fail = slow(Stub::Float, names[o.sub], o, back);
        f3(P_NONE, opcodes[o.sub], d, a, c);
        pairResultCheck(d, o.sub >= 2, fail);
        wbx(o.d, d);
        bind(back);
    }
    void storePair(const Op &o) {
        int back;
        pairCheck(o, slow(Stub::StorePair, "fgs_psqst", o, back));
        const int v = xg(o.b, 1);
        f3m(P_NONE, 0x54, 0, v, constant(C_ABS32));
        f3m(P_NONE, 0xc2, 0, 0, constant(C_MIN32), 1);
        b(1);
        f3m(P_NONE, 0x54, 0, 0, constant(C_ABS32));
        f3(P_NONE, 0x55, 0, 0, v); // subnormals keep only their sign
        from_xmm(RAX, 0, 8);
        store_be(guest(o, RCX), RAX, 8, RAX);
        bind(back);
    }
    // stores the same single twice, as one access
    void storeScalarPair(const Op &o) {
        int back = -1;
        if (o.fl & F_CHK)
            pairCheck(o, slow(Stub::StorePair, "fgs_psqscp", o, back));
        int join;
        const int zero = slow(Stub::ZeroSingle, nullptr, o, join);
        bits(RAX, o.b, 8);
        mov(RDX, RAX, 1);
        mov(RCX, RAX, 1);
        sh(S_SHR, RDX, 52, 1);
        sh(S_SHR, RCX, 32, 1);
        sh(S_SHR, RAX, 29, 1);
        ali(A_AND, RDX, 0x7ff);
        ali(A_AND, RCX, int32_t(0xc0000000));
        ali(A_AND, RAX, 0x3fffffff);
        ali(7, RDX, 896);
        jcc(C_BE, zero);
        bind(join);
        rr(0x0b, RAX, RCX);
        mov(RDX, RAX, 1);
        sh(S_SHL, RDX, 32, 1);
        rr(0x0b, RAX, RDX, 1);
        store_be(guest(o, RCX), RAX, 8, RAX);
        if (back >= 0)
            bind(back);
    }

    void emit(const Op &o) {
        const int w = o.sz == 8;
        const int packed = w ? P_66 : P_NONE;
        int back;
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
                rget(RAX, o.a);
            if (o.b >= 0)
                rget(RDX, o.b);
            if (o.c >= 0)
                rget(RCX, o.c);
            frame.leave(*this);
            b(0xc3);
            return;
        case O_BR:
            if (o.sub == 99) {
                pairWindow(o, o.lab);
                return;
            }
            compare(o);
            jcc(o.sub, o.lab);
            return;
        case O_BT:
            compare(o);
            jcc(o.sub, o.lab);
            return;
        case O_BRF:
            compare(o);
            if (o.sub == C_FEQ) {
                const int unordered = label();
                jcc(C_P, unordered);
                jcc(C_E, o.lab);
                bind(unordered);
            } else if (o.sub == C_FNE) {
                jcc(C_P, o.lab);
                jcc(C_NE, o.lab);
            } else
                jcc(o.sub, o.lab);
            return;
        case O_BSLOT:
            alim(7, rip(SYM_DATA, siteBase + i64(o.args) * 8), int32_t(u32(o.imm)));
            jcc(o.sub, o.lab);
            return;
        case O_SET:
        case O_SETT: {
            compare(o);
            setcc(o.sub, RAX);
            const int d = dr(o.d, RAX);
            rr(0x1b6, d, RAX);
            wb(o.d, d);
            return;
        }
        case O_SETF:
            compare(o);
            if (o.sub == C_FEQ) {
                setcc(C_E, RAX);
                setcc(C_P ^ 1, RCX);
                rr(0x22, RAX, RCX);
            } else if (o.sub == C_FNE) {
                setcc(C_NE, RAX);
                setcc(C_P, RCX);
                rr(0x0a, RAX, RCX);
            } else
                setcc(o.sub, RAX);
            rr(0x1b6, RAX, RAX);
            wb(o.d, RAX);
            return;
        case O_SEL:
            select(o);
            return;
        case O_MOV: {
            const int d = dr(o.d, RAX);
            wb(o.d, rg(o.a, d));
            return;
        }
        case O_MOVI:
            if (sp(o.d) && !wide(o.d))
                store_imm(slot(o.d), u32(o.imm), 4);
            else {
                const int d = dr(o.d, RAX);
                movi64(d, w ? u64(o.imm) : u32(o.imm));
                wb(o.d, d);
            }
            return;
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
            const int d = dr(o.d, RAX);
            mov(d, rg(o.a, d), w);
            rr(0xf7, o.code == O_NOT ? 2 : 3, d, w);
            wb(o.d, d);
            return;
        }
        case O_EXT: {
            static constexpr int opcodes[] = {0x1b6, 0x1b7, 0x1be, 0x1bf, 0x8b, 0x63};
            const int a = rg(o.a, RAX), d = dr(o.d, RAX);
            rr(opcodes[o.sub], d, a, o.sub == E_SX32, (o.sub == E_ZX8 || o.sub == E_SX8) && a >= 4);
            wb(o.d, d);
            return;
        }
        case O_CLZ: {
            const int a = rg(o.a, RAX), d = dr(o.d, RAX);
            if (g_v3) {
                b(0xf3);
                rr(0x1bd, d, a);
            } else { // bsr leaves no usable result for zero
                movi_keep(RCX, 63);
                rr(0x1bd, d, a);
                cmov(C_E, d, RCX);
                ali(A_XOR, d, 31);
            }
            wb(o.d, d);
            return;
        }
        case O_CRI: {
            const int place = loc[o.d];
            const bool free = place >= 0 && (o.b < 0 || loc[o.b] != place) && (o.c < 0 || loc[o.c] != place);
            const int d = free ? place : RAX;
            rget(d, o.a);
            ali(A_AND, d, int32_t(~(0xfu << o.lab)));
            if (o.fl & F_IMMB) {
                if (o.imm)
                    ali(A_OR, d, int32_t(u32(o.imm) << o.lab));
            } else {
                rget(RCX, o.b);
                if (o.lab)
                    sh(S_SHL, RCX, o.lab);
                rr(0x0b, d, RCX);
            }
            if (o.c >= 0)
                addSummary(d, o.c, o.lab);
            wb(o.d, d);
            return;
        }
        case O_CRT: {
            const int a = rg(o.b, RAX);
            if (o.fl & F_IMMB) {
                if (o.imm)
                    ali(7, a, int32_t(o.imm));
                else
                    rr(0x85, a, a);
            } else if (sp(o.c))
                rm(0x3b, a, slot(o.c));
            else
                rr(0x3b, a, loc[o.c]);
            movi_keep(RAX, 4u << o.lab);
            movi_keep(RCX, 8u << o.lab);
            movi_keep(RDX, 2u << o.lab);
            cmov(o.sub ? C_L : C_B, RAX, RCX);
            cmov(C_E, RAX, RDX);
            mergeField(o);
            if (o.e >= 0)
                addSummary(RAX, o.e, o.lab);
            wb(o.d, RAX);
            return;
        }
        case O_CRF: {
            const int a = xg(o.b, 0), c = xg(o.c, 1);
            f2(packed, 0x2e, c, a);
            movi_keep(RAX, 8u << o.lab);
            movi_keep(RCX, 2u << o.lab);
            movi_keep(RDX, 4u << o.lab);
            cmov(C_E, RAX, RCX);
            cmov(C_B, RAX, RDX);
            movi_keep(RCX, 1u << o.lab);
            cmov(C_P, RAX, RCX);
            mergeField(o);
            wb(o.d, RAX);
            return;
        }
        case O_LDC:
            if (F.vr[o.d].fp) {
                const int d = dr(o.d, 0);
                loadx(d, context(o.imm), o.sz);
                wbx(o.d, d);
            } else {
                const int d = dr(o.d, RAX);
                rm(0x8b, d, context(o.imm), w);
                wb(o.d, d);
            }
            return;
        case O_STC:
            if (F.vr[o.a].fp)
                storex(context(o.imm), xg(o.a, 0), o.sz);
            else
                rm(0x89, rg(o.a, RAX), context(o.imm), w);
            return;
        case O_STCI:
            store_imm(context(o.lab), u32(o.imm), 4);
            return;
        case O_LDG:
            load(o, guest(o, RCX));
            return;
        case O_LDP:
            load(o, at(rg(o.a, RCX), o.imm));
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
        case O_RANGE:
            resolve(o, slow(Stub::NullHost, nullptr, o, back));
            bind(back);
            return;
        case O_STS:
            store_raw(local(o.imm), rg(o.a, RAX), o.sz);
            return;
        case O_LDS: {
            const int d = dr(o.d, RAX);
            rm(0x8b, d, local(o.imm), w);
            wb(o.d, d);
            return;
        }
        case O_LEAS: {
            const int d = dr(o.d, RAX);
            lea(d, local(o.imm), 1);
            wb(o.d, d);
            return;
        }
        case O_SYM: {
            const int d = dr(o.d, RAX);
            leaSymbol(d, symbol(o));
            wb(o.d, d);
            return;
        }
        case O_FMOV: {
            const int d = dr(o.d, 0);
            wbx(o.d, xg(o.a, d));
            return;
        }
        case O_FZERO: {
            const int d = dr(o.d, 0);
            zerox(d);
            wbx(o.d, d);
            return;
        }
        case O_MOVD: {
            const int d = dr(o.d, 0);
            if (sp(o.a))
                f2m(P_66, 0x6e, d, slot(o.a), w);
            else
                to_xmm(d, loc[o.a], o.sz);
            wbx(o.d, d);
            return;
        }
        case O_MOVR: {
            const int d = dr(o.d, RAX);
            bits(d, o.a, o.sz);
            wb(o.d, d);
            return;
        }
        case O_FNEG:
        case O_FABS:
        case O_PNEG:
        case O_PABS: {
            const bool negate = o.code == O_FNEG || o.code == O_PNEG;
            const bool dbl = w && (o.code == O_FNEG || o.code == O_FABS);
            const int a = xg(o.a, 0), d = dr(o.d, 0);
            f3m(dbl ? P_66 : P_NONE, negate ? 0x57 : 0x54, d, a,
                constant(negate ? (dbl ? C_SIGN64 : C_SIGN32) : (dbl ? C_ABS64 : C_ABS32)));
            wbx(o.d, d);
            return;
        }
        case O_SS2SD:
        case O_SD2SS: {
            const int a = xg(o.a, 0), d = dr(o.d, 0);
            cvt(o.code == O_SS2SD, d, a);
            wbx(o.d, d);
            return;
        }
        case O_WIDEN: {
            const int a = xg(o.a, 0), d = dr(o.d, 0);
            nanCheck(a, false, slow(Stub::Float, "fgs_widen", o, back));
            cvt(true, d, a);
            wbx(o.d, d);
            bind(back);
            return;
        }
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
        case O_FORCES: {
            const int fail = slow(Stub::Float, "fgs_forces", o, back);
            const int d = apart(o);
            cvt(false, d, xg(o.a, 1));
            from_xmm(RAX, d, 4);
            lea(RAX, at(RAX, -2, RAX));
            ali(7, RAX, 0x01000000);
            jcc(C_B, fail);
            wbx(o.d, d);
            bind(back);
            return;
        }
        case O_F25: {
            const int fail = slow(Stub::Force25, "fgs_f25", o, back);
            const int resume = label();
            stubs.back().resume = resume;
            bits(RAX, o.a, 8);
            lea(RCX, at(RAX, 0, RAX), 1);
            sh(S_SHR, RCX, 53, 1);
            ali(A_SUB, RCX, 1);
            ali(7, RCX, 0x7fe);
            jcc(C_AE, fail);
            bind(resume);
            ali(A_ADD, RAX, 1 << 27, 1);
            ali(A_AND, RAX, int32_t(0xf0000000), 1);
            fromBits(o.d, RAX, 8);
            bind(back);
            return;
        }
        case O_CVS: {
            const int fail = slow(Stub::FloatToInt, "fgs_cvs", o, back);
            bits(RAX, o.a, 8);
            mov(RCX, RAX, 1);
            sh(S_SHR, RCX, 52, 1);
            ali(A_AND, RCX, 0x7ff);
            ali(A_SUB, RCX, 874);
            ali(7, RCX, 22);
            jcc(C_BE, fail);
            mov(RCX, RAX, 1);
            sh(S_SHR, RCX, 32, 1);
            ali(A_AND, RCX, int32_t(0xc0000000));
            sh(S_SHR, RAX, 29, 1);
            ali(A_AND, RAX, 0x3fffffff);
            rr(0x0b, RAX, RCX);
            wb(o.d, RAX);
            bind(back);
            return;
        }
        case O_NARROW: {
            const int fail = slow(Stub::Float, "fgs_narrow", o, back);
            bits(RAX, o.a, 8);
            sh(S_SHR, RAX, 52, 1);
            ali(A_AND, RAX, 0x7ff);
            ali(7, RAX, 0x7ff);
            jcc(C_E, fail);
            ali(A_SUB, RAX, 874);
            ali(7, RAX, 22);
            jcc(C_BE, fail);
            const int d = dr(o.d, 0);
            cvt(false, d, xg(o.a, 0));
            wbx(o.d, d);
            bind(back);
            return;
        }
        case O_GETPS0: {
            const int a = xg(o.a, 0), d = dr(o.d, 0);
            f2(P_F3, 0x16, d, a);
            wbx(o.d, d);
            return;
        }
        case O_BC0:
        case O_BC1: {
            const int a = xg(o.a, 0), d = dr(o.d, 0);
            f3(P_NONE, 0xc6, d, a, a);
            b(o.code == O_BC0 ? 0x55 : 0);
            wbx(o.d, d);
            return;
        }
        case O_PACK: {
            const int a = xg(o.a, 0), c = xg(o.b, 1), d = dr(o.d, 0);
            f3(P_NONE, 0x14, d, c, a);
            wbx(o.d, d);
            return;
        }
        case O_PACKI:
            rget(RAX, o.a);
            sh(S_SHL, RAX, 32, 1);
            rr(0x0b, RAX, rg(o.b, RCX), 1);
            fromBits(o.d, RAX, 8);
            return;
        case O_MERGE: { // a goes to lane 1 and b to lane 0, each from its own lane 0 or 1
            const int lowA = o.sub >> 1, lowB = o.sub & 1;
            const int a = xg(o.a, 0), c = xg(o.b, 1), d = dr(o.d, 0);
            if (lowA && lowB)
                f3(P_NONE, 0x14, d, c, a);
            else if (lowB) {
                f3(P_66, 0x0c, d, c, a, M_0F3A);
                b(2);
            } else {
                f3(P_NONE, 0xc6, 0, c, a);
                b(u8((1 - lowB) | (1 - lowA) << 4));
                f3(P_NONE, 0xc6, d, 0, 0);
                b(8);
            }
            wbx(o.d, d);
            return;
        }
        case O_LDPAIR:
            pairCheck(o, slow(Stub::LoadPair, "fgs_psql", o, back));
            load_be(RAX, guest(o, RCX), 8);
            fromBits(o.d, RAX, 8);
            bind(back);
            return;
        case O_STPAIR:
            storePair(o);
            return;
        case O_STSCP:
            storeScalarPair(o);
            return;
        case O_HCALL:
        case O_WCALL:
        case O_CALLS:
            arguments(o);
            call(o.code == O_CALLS ? symbol(o) + "_fast" : symbol(o));
            if (o.d >= 0 && F.vr[o.d].fp)
                wbx(o.d, 0);
            else if (o.d >= 0)
                wb(o.d, RAX);
            return;
        case O_RES:
            if (o.sub != 1 && o.sub != 2)
                throw Bail{"result index"};
            wb(o.d, o.sub == 1 ? RDX : RCX);
            return;
        case O_CALLG:
            call(symbol(o) + "_fast");
            return;
        case O_GUARD:
            copyFprs(o, true);
            open.push_back({here(), 0, u32(o.imm), u32(arrays + o.args)});
            return;
        case O_UNGUARD: {
            if (open.empty() || open.back().mask != u32(o.imm) || open.back().offset != u32(arrays + o.args))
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
            const Mem fpr = context(152 + 8 * std::countr_zero(mask));
            loadx(0, save ? fpr : local(offset), 8);
            storex(save ? local(offset) : fpr, 0, 8);
        }
    }
};
