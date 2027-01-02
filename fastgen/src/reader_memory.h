// guest memory, resolved ranges and words that are read or written at once. part of reader.h
#pragma once
#include "reader_values.h"
#include "target.h"
#include "ops.h"
#include <span>

// a guest address. without a base disp is all of it
struct Addr {
    int base = -1;
    i64 disp = 0;
};
// somewhere the c++ already has a pointer to, so there is nothing left to check
struct Place {
    bool host = false;
    Addr at; // a host register when host is set
};

struct MemoryReader : Values {
    using Values::Values;
    static constexpr i64 kRangeLimit = 1 << 20, kStackLimit = 1 << 16; // longer ones never resolve

    // ---- addresses
    Addr fit(Addr a) {
        if (a.base < 0)
            return {-1, i64(u32(a.disp))};
        if (a.disp == int16_t(a.disp))
            return a;
        return {alu(A_ADD, V(T_U32, a.base), K(T_I32, a.disp), T_U32).v, 0};
    }
    Addr plus(Addr a, i64 more) { return fit({a.base, a.disp + more}); }
    Addr address(Node *n) {
        while (n->k == N_CAST && n->ty == T_U32)
            n = n->a;
        if (n->k == N_BIN && (n->op == '+' || n->op == '-'))
            if (auto step = n->b->k == N_NUM || n->b->k == N_UN ? constant(n->b) : std::nullopt)
                return plus(address(n->a), n->op == '+' ? step->imm : -step->imm);
        const Val v = cast(integer(ev(n)), T_U32);
        return v.k ? Addr{-1, v.imm} : Addr{v.v, 0};
    }
    Addr address(Val v) {
        v = cast(integer(v), T_U32);
        return v.k ? Addr{-1, v.imm} : Addr{v.v, 0};
    }
    Val number(Addr a) {
        return a.base < 0 ? K(T_U32, a.disp) : alu(A_ADD, V(T_U32, a.base), K(T_I32, a.disp), T_U32);
    }

    // ---- single accesses
    Val load(Addr a, int sz, Ty t) {
        Op &o = op(O_LDG);
        o.a = a.base;
        o.imm = a.disp;
        o.sz = u8(sz);
        return to(o, t);
    }
    Op &store(Addr a, int sz, Val x, bool check) {
        const bool immediate = x.k && !isF(x.t) && sz < 8;
        const int from = immediate ? -1 : reg(x);
        Op &o = op(O_STG);
        o.a = a.base;
        o.imm = a.disp;
        o.sz = u8(sz);
        o.b = from;
        if (immediate) {
            o.fl = F_IMMB;
            o.lab = int(u32(x.imm));
        }
        // a fixed address only needs a check when it is a device register
        if (check && (a.base >= 0 || checkedMemory() || (u32(a.disp) & 0xfe000000u) == 0xcc000000u))
            o.fl |= F_CHK;
        return o;
    }
    Val load(Place from, int sz, Ty t) {
        if (!from.host)
            return load(from.at, sz, t);
        Op &o = op(O_LDP);
        o.a = from.at.base;
        o.imm = from.at.disp;
        o.sz = u8(sz);
        return to(o, t);
    }
    void store(Place to, int sz, Val x) {
        if (!to.host) {
            store(to.at, sz, x, checkedMemory());
            return;
        }
        Op &o = store(Addr{}, sz, x, false);
        o.c = to.at.base;
        o.args = int(to.at.disp);
        o.fl |= F_HOST | F_PURE;
    }

    // the last part of a name says what is accessed
    struct Width {
        sv name;
        int sz;
        Ty value;
    };
    const Width &width(sv name, bool write) {
        static constexpr Width reads[] = {{"8", 1, T_U8},   {"16", 2, T_U16},        {"32", 4, T_U32},
                                          {"64", 8, T_U64}, {"Float32", 4, T_F64}, {"Float64", 8, T_F64}};
        static constexpr Width writes[] = {{"8", 1, T_U8},   {"16", 2, T_U16},        {"32", 4, T_U32},
                                           {"64", 8, T_U64}, {"Float32", 4, T_F64}, {"Float64", 8, T_F64},
                                           {"Float32Native", 4, T_F32}};
        for (const Width &w : write ? std::span<const Width>(writes) : std::span<const Width>(reads))
            if (w.name == name)
                return w;
        bail("memory access" + quote(name));
    }
    // a single keeps its bits apart from what widening always does to them
    Val loaded(Val x, const Width &w) {
        return w.name == "Float32" ? op1(O_WIDEN, V(T_F32, x.v), T_F64, 4) : x;
    }
    static Ty held(const Width &w) { return w.name == "Float32" ? T_F32 : w.value; }
    Val stored(Node *n, const Width &w) {
        const Val x = cast(ev(n), w.value);
        return w.name == "Float32" ? singleBits(x) : x;
    }
    Val singleBits(Val x) { return op1(O_CVS, x, T_U32, 4); }

    Val memory(Node *n) {
        sv name = n->s.substr(sv("MemoryInline::").size());
        auto take = [&](sv start) {
            const bool found = name.starts_with(start);
            if (found)
                name.remove_prefix(start.size());
            return found;
        };
        if (name == "FlatReadWitness") {
            arguments(n, 1);
            const Val x = ev(n->args[0]);
            if (!x.k)
                op(O_WIT).a = x.v;
            return {};
        }
        if (take("ReadResolved")) {
            arguments(n, 3);
            return readResolved(n, width(name, false));
        }
        if (take("WriteResolved")) {
            arguments(n, 4);
            writeResolved(n, width(name, true));
            return {};
        }
        const bool read = take("FlatRead"), write = !read && take("FlatWrite");
        if (!read && !write)
            bail("helper" + quote(n->s));
        const bool ram = write && take("Ram"), afterRead = write && take("AfterRead");
        const bool checked = write && !ram && (!afterRead || checkedMemory());
        i64 more = 0;
        const bool near = name.ends_with('D');
        arguments(n, read ? 1 : 2, near);
        if (near) {
            name.remove_suffix(1);
            more = n->targs[0];
        }
        const Width &w = width(name, write);
        const Addr at = plus(address(n->args[0]), more);
        if (read)
            return loaded(load(at, w.sz, held(w)), w);
        store(at, w.sz, stored(n->args[1], w), checked);
        return {};
    }
    void arguments(const Node *n, size_t count, size_t targs = 0) {
        if (n->args.size() != count || n->targs.size() != targs)
            bail("arguments of" + quote(n->s));
    }

    // ---- ranges
    Var *rangeOf(const Node *n) {
        Var *v = n->k == N_VAR ? &vars[n->v] : nullptr;
        if (!v || !v->range)
            return nullptr;
        if (v->range == R_OPEN)
            bail("range is used before it is resolved:" + quote(v->name));
        if ((v->range == R_STACK || v->range == R_READ) && !v->length)
            bail("range is used before its length is known:" + quote(v->name));
        return v;
    }
    // a stack range that wraps is still one piece where the address space has an alias behind it
    static bool always(const Var &range) {
        return range.range == R_PAIRS || range.fits || (range.range == R_STACK && g_windows);
    }
    bool sure(const Var &range) const { return always(range) || (range.validAt == epoch && !range.missing); }
    bool lost(const Var &range) const { return !always(range) && range.validAt == epoch && range.missing; }
    void learn(int index, bool missing) {
        vars[index].validAt = epoch;
        vars[index].missing = missing;
    }
    // is there no pointer
    Test absent(const Var &range) {
        if (range.range == R_HOST)
            return nonzero(V(T_PTR, range.vreg), false);
        Test t = on(O_BR, range.vreg, 4, C_A); // the last byte is behind the end
        t.op.fl = F_IMMB;
        t.op.imm = -range.length;
        return t;
    }
    // neither side may change a variable, so what was known before still is afterwards
    template <class Fast, class Slow> void eitherWay(const Var &range, Fast fast, Slow slow) {
        const int before = epoch, none = lab(), end = lab();
        jump(absent(range), true, none, F_COLDBR);
        fast();
        const int first = int(F.ops.size());
        label(none);
        slow();
        jmp(end);
        coldRange.push_back({first, int(F.ops.size())});
        label(end);
        epoch = before;
    }
    // like move, but a value that was just computed goes there directly
    void into(int d, Val x) {
        Op &last = F.ops.back();
        if (!x.k && last.d == x.v && !F.vr[x.v].var && last.code != O_MOV)
            last.d = d;
        else
            move(d, x);
    }
    i64 offset(const Node *n) {
        auto k = constant(n);
        if (!k || k->imm < 0 || k->imm >= kRangeLimit)
            bail("offset in a range");
        return k->imm;
    }
    Place within(const Var &range, i64 off) {
        Place at{range.range == R_HOST, {range.vreg, range.disp + off}};
        if (!at.host)
            at.at = fit(at.at);
        return at;
    }
    // range, range + n or range - n, where the c++ just uses the pointer
    Place place(Node *n) {
        i64 off = 0;
        if (n->k == N_BIN && (n->op == '+' || n->op == '-')) {
            off = n->op == '+' ? offset(n->b) : -offset(n->b);
            n = n->a;
        }
        const Var *range = rangeOf(n);
        if (!range)
            bail("expected a range");
        return within(*range, off);
    }
    // without a pointer the runtime decides what is at the address
    Val readChecked(Val at, const Width &w) {
        if (w.name == "Float32") {
            // widening as a host float would quiet a signalling nan
            const Val bits = support("Memory::Read32", "", {at}, T_U32);
            return loaded(op1(O_MOVD, bits, T_F32, 4), w);
        }
        return support("Memory::Read" + std::string(w.name), "", {at}, w.value);
    }
    void writeChecked(Addr at, const Width &w, Val x) { store(at, w.sz, x, false).fl |= F_HOST; }
    Val readResolved(Node *n, const Width &w) {
        if (n->args[0]->k == N_NUM && n->args[0]->ty == T_PTR)
            return readChecked(number(address(n->args[2])), w);
        const Var *range = rangeOf(n->args[0]);
        if (!range)
            bail("expected a range");
        // the address is only for a range without a pointer, it does not have to be the same place
        const i64 off = offset(n->args[1]);
        const Addr other = address(n->args[2]);
        if (lost(*range))
            return readChecked(number(other), w);
        const Place from = within(*range, off);
        if (sure(*range))
            return loaded(load(from, w.sz, held(w)), w);
        const int d = nv(w.value, true);
        eitherWay(*range, [&] { into(d, loaded(load(from, w.sz, held(w)), w)); },
                  [&] { into(d, readChecked(number(other), w)); });
        return V(w.value, d);
    }
    void writeResolved(Node *n, const Width &w) {
        const bool none = n->args[0]->k == N_NUM && n->args[0]->ty == T_PTR;
        const Var *range = none ? nullptr : rangeOf(n->args[0]);
        if (!none && !range)
            bail("expected a range");
        const i64 off = offset(n->args[1]);
        const Addr other = address(n->args[2]);
        Val x = stored(n->args[3], w);
        if (none || (range->range != R_HOST && lost(*range))) {
            writeChecked(other, w, x);
            return;
        }
        if (range->range == R_HOST) { // the store itself looks at the pointer
            const bool known = sure(*range);
            Op &o = store(other, w.sz, x, false);
            o.c = range->vreg;
            o.args = int(off);
            o.fl |= F_HOST | (known ? F_PURE : 0);
            return;
        }
        const Place to = within(*range, off);
        if (sure(*range)) {
            store(to, w.sz, x);
            return;
        }
        if (!x.k || isF(x.t) || w.sz == 8)
            x = V(x.t, reg(x));
        eitherWay(*range, [&] { store(to, w.sz, x); }, [&] { writeChecked(other, w, x); });
    }
    // where an access of a range goes, for helpers that take an address
    Addr resolvedAddress(Node *pointer, Node *distance, Node *without) {
        const Addr other = address(without);
        if (pointer->k == N_NUM && pointer->ty == T_PTR)
            return other;
        const Var *range = rangeOf(pointer);
        if (!range)
            bail("expected a range");
        const i64 off = offset(distance);
        if (lost(*range))
            return other;
        // the address space starts at a multiple of 4 gib, so the low half of a pointer is the guest address
        auto inside = [&] {
            return range->range == R_HOST ? plus({cast(V(T_U64, range->vreg), T_U32).v, 0}, off) : within(*range, off).at;
        };
        if (sure(*range))
            return inside();
        const int d = nv(T_U32, true);
        eitherWay(*range, [&] { into(d, number(inside())); }, [&] { into(d, number(other)); });
        return {d, 0};
    }

    // a loop can use a range in front of the statement that resolves it, which still runs first.
    // so the rest of the block tells what it will be
    Var rangeAhead(sv name) const {
        Var found;
        found.range = R_OPEN;
        for (size_t i = p, depth = 1; depth && i + 3 < T.size(); i++) {
            if (T[i].k == K_P)
                depth += (T[i].p == '{') - (T[i].p == '}');
            if (T[i].k != K_ID || T[i].s != name || T[i + 1].k != K_P || T[i + 1].p != '=')
                continue;
            u8 kind = R_OPEN;
            i64 length = 0;
            const bool stack = T[i + 2].s == "MemoryInline::ResolveStackRangeHost";
            if (stack || T[i + 2].s == "MemoryInline::ResolveRangeHost") {
                while (i + 1 < T.size() && !(T[i + 1].k == K_P && T[i + 1].p == ';'))
                    i++;
                // (address, length); or (address, start, length, needsRead, needsWrite);
                kind = stack ? R_STACK : T[i - 1].s == "true" ? R_HOST : R_READ;
                const Tok &last = T[stack ? i - 1 : i - 5];
                if (kind != R_HOST && last.k == K_NUM)
                    length = i64(last.v);
            }
            if (found.range != R_OPEN && (kind != found.range || length != found.length))
                bail("range changes its use:" + quote(name));
            found.range = kind;
            found.length = length;
        }
        return found;
    }
    int declareRange(sv name) {
        const int index = decl(name, T_PTR);
        const Var ahead = rangeAhead(name);
        vars[index].range = ahead.range;
        vars[index].length = ahead.length;
        const bool guest = ahead.range == R_STACK || ahead.range == R_READ; // or a pointer
        F.vr[vars[index].vreg].sz = guest ? 4 : 8;
        Op &o = op(O_MOVI);
        o.d = vars[index].vreg;
        o.sz = guest ? 4 : 8;
        o.imm = guest ? 0xffffffff : 0; // no pointer yet
        return index;
    }
    i64 literal(const Node *n, const char *what) {
        auto k = constant(n);
        if (!k)
            bail(std::string(what) + " is not a fixed number");
        return k->imm;
    }
    // range = Resolve...
    void resolve(int index, Node *n) {
        const bool stack = isCall(n, "MemoryInline::ResolveStackRangeHost");
        if (!stack && !isCall(n, "MemoryInline::ResolveRangeHost"))
            bail("expected a resolved range");
        arguments(n, stack ? 2 : 5);
        const i64 length = literal(n->args[stack ? 1 : 2], "range length");
        if (length <= 0 || length > (stack ? kStackLimit : kRangeLimit))
            bail("range length");
        const u8 kind = stack ? R_STACK : literal(n->args[4], "range use") ? R_HOST : R_READ;
        const bool changed = vars[index].range != R_OPEN && vars[index].range != kind;
        if (changed || (kind != R_HOST && vars[index].length && vars[index].length != length))
            bail("range changes its use:" + quote(vars[index].name));
        const i64 first = stack ? 0 : literal(n->args[1], "range start");
        const Addr at = plus(address(n->args[0]), first);
        Var &v = vars[index];
        v.range = kind;
        v.validAt = -1;
        if (kind == R_HOST) {
            Op &o = op(O_RANGE);
            o.a = at.base;
            o.imm = at.disp;
            o.lab = int(length);
            o.sz = 8;
            o.d = v.vreg;
            return;
        }
        v.length = length;
        v.fits = length == 1 || (at.base < 0 && at.disp + length <= i64(1) << 32);
        F.vr[v.vreg].sz = 4;
        Op &o = op(at.base < 0 ? O_MOVI : at.disp ? O_ALU : O_MOV);
        o.a = at.base;
        o.imm = at.disp;
        o.d = v.vreg;
        if (o.code == O_ALU) {
            o.sub = A_ADD;
            o.fl = F_IMMB;
        }
    }
    // the same as an address that can be tested, for paired stores of the stack
    int declarePairs(sv name, Addr at) {
        const int index = decl(name, T_U32);
        Var &v = vars[index];
        v.range = R_PAIRS;
        v.vreg = at.base;
        v.disp = at.disp;
        return index;
    }

    // ---- several words in one go
    void words(u8 code, Place at, int sz, const std::vector<int> &values) {
        const int first = int(F.args.size());
        F.args.insert(F.args.end(), values.begin(), values.end());
        Op &o = op(code);
        o.a = at.at.base;
        o.imm = at.at.disp;
        o.sz = u8(sz);
        o.args = first;
        o.nargs = int(values.size());
        if (at.host)
            o.fl = F_HOST;
    }
    static Node *isPairWrite(Node *n) {
        return isCall(n, "MemoryInline::WriteResolvedPair32") || isCall(n, "MemoryInline::WriteResolvedPair16") ? n
                                                                                                                 : nullptr;
    }
    // the value of both halves in one store
    void writePair(Node *n, Place at) {
        if (n->s.ends_with("16")) {
            store(at, 4, cast(integer(ev(n->args[2])), T_U32));
            return;
        }
        Node *high = n->args[2], *low = nullptr;
        if (high->k == N_BIN && high->op == '|') {
            low = high->b;
            high = high->a;
            const bool shifted = high->k == N_BIN && high->op == P2('<', '<') && high->b->k == N_NUM && high->b->v == 32 &&
                                 high->a->k == N_CAST && high->a->ty == T_U64;
            high = shifted ? high->a->a : nullptr;
        }
        if (!low || !high) {
            store(at, 8, cast(integer(ev(n->args[2])), T_U64));
            return;
        }
        const Val first = ev(high), second = ev(low);
        if (is64(first.t) || is64(second.t) || isSigned(second.t))
            bail("halves of a stored pair");
        const int a = reg(cast(first, T_U32)), b = reg(cast(second, T_U32));
        words(O_STW, at, 8, {a, b});
    }
    // const auto name = ReadResolvedPair..(range, offset). the words are there when name.valid is
    void declarePair(sv name, Node *n) {
        arguments(n, 2);
        const Var *range = rangeOf(n->args[0]);
        if (!range)
            bail("expected a range");
        const i64 off = offset(n->args[1]);
        const bool known = sure(*range);
        const int source = int(n->args[0]->v), index = decl(name, T_VOID);
        Var &v = vars[index];
        v.shape = "pair";
        v.source = source;
        v.constant = off;
        v.arrn = n->s.ends_with("16") ? 2 : 4;
        if (known)
            readPair(index);
        else if (!isId("if") || !isP('(', 1) || !isId(name, 2) || !isP('.', 3) || !isId("valid", 4) || !isP(')', 5))
            bail("a pair that is read has to be tested right away");
    }
    void readPair(int index) {
        const Var &v = vars[index];
        const Place at = within(vars[v.source], v.constant);
        std::vector<int> halves;
        if (v.arrn == 4) {
            halves = {nv(T_U32, true), nv(T_U32, true)};
            words(O_LDW, at, 8, halves);
        } else {
            const Val both = load(at, 4, T_U32);
            halves = {shift(P2('>', '>'), both, K(T_I32, 16)).v, alu(A_AND, both, K(T_U32, 0xffff), T_U32).v};
            for (int half : halves)
                F.vr[half].var = true;
        }
        vars[index].words = std::move(halves);
    }
    static int blockWords(const Node *n) { return n->targs.empty() ? 4 : int(n->targs[0]); }
    // const auto name = ReadStackGprs(range + offset)
    void declareWords(sv name, Node *n) {
        arguments(n, 1, n->targs.size());
        const int count = blockWords(n);
        if (n->targs.size() > 1 || (count != 4 && count != 8))
            bail("number of saved registers");
        const Place at = place(n->args[0]);
        std::vector<int> values;
        for (int i = 0; i < count; i++)
            values.push_back(nv(T_U32, true));
        words(O_LDW, at, count * 4, values);
        Var &v = vars[decl(name, T_VOID)];
        v.shape = "words";
        v.words = std::move(values);
    }
    void writeWords(Node *n) {
        arguments(n, 2, n->targs.size());
        const Node *list = n->args[1];
        if (list->k == N_LIST && list->args.size() == 1 && list->args[0]->k == N_LIST)
            list = list->args[0];
        const int count = blockWords(n);
        if (list->k != N_LIST || n->targs.size() > 1 || (count != 4 && count != 8) || int(list->args.size()) != count)
            bail("number of saved registers");
        const Place at = place(n->args[0]);
        std::vector<int> values;
        for (Node *value : list->args)
            values.push_back(reg(cast(integer(ev(value)), T_U32)));
        words(O_STW, at, count * 4, values);
    }

    // ---- conditions about ranges
    static bool isValid(const Node *n) { return n->k == N_FIELD && n->s == "valid" && n->a->k == N_VAR; }
    // the range that decides a condition, when that is all it asks
    int testedRange(Node *n) const {
        if (isValid(n) && vars[n->a->v].shape == "pair")
            return vars[n->a->v].source;
        const Node *tested = isPairWrite(n) ? n->args.at(0) : n;
        return tested->k == N_VAR && vars[tested->v].range ? int(tested->v) : -1;
    }
    std::optional<Val> constant(const Node *n) override {
        if (n->k == N_VAR && vars[n->v].range) {
            const Var &range = *rangeOf(n);
            return sure(range) || lost(range) ? std::optional(K(T_BOOL, sure(range))) : std::nullopt;
        }
        if (isValid(n) && vars[n->a->v].shape == "pair")
            return vars[n->a->v].words.empty() ? std::nullopt : std::optional(K(T_BOOL, 1));
        return Values::constant(n);
    }
    void branch(Node *n, bool want, int target, u8 flags = 0) override {
        n = peeled(n, want);
        Node *write = isPairWrite(n);
        const bool valid = isValid(n) && vars[n->a->v].shape == "pair";
        const int index = testedRange(n);
        if (index < 0) {
            if (write || valid)
                bail("expected a range");
            Values::branch(n, want, target, flags);
            return;
        }
        if (!valid)
            rangeOf(write ? n->args[0] : n);
        if (write)
            arguments(n, 3);
        const int skip = want ? lab() : -1;
        const bool known = sure(vars[index]);
        if (!known) {
            const int none = want ? skip : target;
            if (lost(vars[index]))
                jmp(none);
            else
                jump(absent(vars[index]), true, none, want ? 0 : flags);
            learn(index, false);
        }
        if (write)
            writePair(n, within(vars[index], offset(n->args[1])));
        else if (valid && vars[n->a->v].words.empty()) {
            if (want)
                bail("a pair that was not read");
            readPair(int(n->a->v));
        }
        if (want)
            jmp(target);
        if (want && !known) {
            label(skip);
            learn(index, true);
        }
    }
};
