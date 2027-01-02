// numbers: conversions, arithmetic, tests, branches and choices. part of reader.h
#pragma once
#include "reader_syntax.h"
#include <optional>

struct Val {
    Ty t = T_VOID;
    bool k = false; // known: imm has the number, or the bits of a float
    int v = -1;
    i64 imm = 0;
};

// what a branch, a flag or a select is made of. op.sub is the condition under which it is true
struct Test {
    Op op{};
    bool known = false, value = false;
};

struct Values : Syntax {
    using Syntax::Syntax;
    virtual Val call(Node *n) = 0;
    virtual Val raw(Node *n) = 0; // the .raw bits of a guest fpr

    // ---- emission
    std::vector<std::pair<int, int>> coldRange; // ops that rarely run
    int epoch = 0;                              // what is known about a variable is valid inside one straight run
    int userLabels = 0;

    int lab() { return F.nlab++; }
    int nv(Ty t, bool var = false) {
        F.vr.push_back({u8(isF(t)), widthOf(t), var});
        return int(F.vr.size()) - 1;
    }
    Op &op(u8 code) {
        Op o{};
        o.code = code;
        o.d = o.a = o.b = o.c = o.e = o.lab = -1;
        o.sz = 4;
        F.ops.push_back(o);
        return F.ops.back();
    }
    // the result of an op that has everything else
    Val to(Op &o, Ty t) {
        o.d = nv(t);
        return V(t, o.d);
    }
    void label(int l) {
        op(O_LABEL).lab = l;
        epoch++;
    }
    void jmp(int l) { op(O_JMP).lab = l; }

    // lowers code that can not run, so that nothing in it goes unread, and drops it again.
    // it has to stay when something can jump into it
    template <class Read> void unreachable(Read read) {
        const size_t ops = F.ops.size(), colds = coldRange.size();
        const int labels = userLabels, before = epoch, after = lab();
        jmp(after);
        epoch++;
        read();
        if (labels != userLabels) {
            label(after);
            return;
        }
        F.ops.resize(ops);
        coldRange.resize(colds);
        for (Var &v : vars) {
            if (v.constAt > before)
                v.constAt = -1;
            if (v.validAt > before)
                v.validAt = -1;
        }
        epoch = before;
    }
    Ty typeOf(Node *n) {
        Ty type = T_VOID;
        unreachable([&] { type = ev(n).t; });
        return type;
    }

    // a condition that is already decided without n
    void discard(Node *n) {
        unreachable([&] { branch(n, false, lab()); });
    }

    // ---- values
    static i64 norm(Ty t, i64 v) {
        switch (t) {
        case T_BOOL:
            return v != 0;
        case T_U8:
            return u8(v);
        case T_I8:
            return int8_t(v);
        case T_U16:
            return u16(v);
        case T_I16:
            return int16_t(v);
        case T_U32:
            return u32(v);
        case T_I32:
            return int32_t(v);
        default:
            return v;
        }
    }
    Val K(Ty t, i64 v) { return {t, true, -1, norm(t, v)}; }
    Val V(Ty t, int v) { return {t, false, v, 0}; }
    template <class T> static i64 bits(T number) {
        std::conditional_t<sizeof(T) == 8, u64, u32> raw;
        std::memcpy(&raw, &number, sizeof raw);
        return i64(raw);
    }
    template <class T> static T real(i64 raw) {
        T number;
        std::memcpy(&number, &raw, sizeof number);
        return number;
    }
    Val floating(Ty t, double number) { return {t, true, -1, t == T_F32 ? bits(float(number)) : bits(number)}; }

    int reg(const Val &x) {
        if (x.t == T_VOID || x.t == T_CTX)
            bail("this has no value");
        if (!x.k)
            return x.v;
        if (isF(x.t) && !x.imm) {
            const int d = nv(x.t);
            op(O_FZERO).d = d;
            return d;
        }
        const bool wide = widthOf(x.t) == 8;
        Op &o = op(O_MOVI);
        o.imm = wide ? x.imm : i64(u32(x.imm));
        o.sz = wide ? 8 : 4;
        const Val number = to(o, isF(x.t) ? (wide ? T_U64 : T_U32) : x.t);
        return isF(x.t) ? op1(O_MOVD, number, x.t, wide ? 8 : 4).v : number.v;
    }
    Val op1(u8 code, Val a, Ty t, int sz = 8, u8 sub = 0, u8 fl = 0) {
        const int x = reg(a);
        Op &o = op(code);
        o.a = x;
        o.sz = u8(sz);
        o.sub = sub;
        o.fl = fl;
        return to(o, t);
    }
    Val op2(u8 code, Val a, Val b, Ty t, int sz = 8, u8 sub = 0, u8 fl = 0) {
        const int x = reg(a), y = reg(b);
        Op &o = op(code);
        o.a = x;
        o.b = y;
        o.sz = u8(sz);
        o.sub = sub;
        o.fl = fl;
        return to(o, t);
    }
    Val op3(u8 code, Val a, Val b, Val c, Ty t, int sz, u8 fl = 0) {
        const int x = reg(a), y = reg(b), z = reg(c);
        Op &o = op(code);
        o.a = x;
        o.b = y;
        o.c = z;
        o.sz = u8(sz);
        o.fl = fl;
        return to(o, t);
    }

    // ---- variables
    int frozen = -1; // register an open scope still uses as an address
    Val rd(int index) {
        const Var &v = vars[index];
        if (v.arr >= 0 || v.site || v.range || v.ty == T_VOID)
            bail("this is not a number:" + quote(v.name));
        return v.constAt == epoch ? Val{v.ty, true, -1, v.constant} : V(v.ty, v.vreg);
    }
    // a temporary is only good for one write, tmpVar makes one that can be read again
    void wr(int index, Val x) {
        Var &v = vars[index];
        if (v.arr >= 0 || v.site || v.range || v.ty == T_VOID)
            bail("can not assign" + quote(v.name));
        if (v.vreg == frozen)
            bail("the address of paired stores changes:" + quote(v.name));
        x = cast(x, v.ty);
        const bool fp = isF(v.ty);
        v.constAt = x.k && !fp ? epoch : -1;
        v.constant = x.imm;
        if (x.k && (!fp || !x.imm)) {
            Op &o = op(fp ? O_FZERO : O_MOVI);
            o.d = v.vreg;
            o.sz = widthOf(v.ty);
            o.imm = o.sz == 8 ? x.imm : i64(u32(x.imm));
            return;
        }
        const int from = reg(x);
        // the value was just computed into a temporary: compute it into the variable instead
        Op &last = F.ops.back();
        if (last.d == from && !F.vr[from].var && last.code != O_MOV) {
            last.d = v.vreg;
            return;
        }
        Op &o = op(fp ? O_FMOV : O_MOV);
        o.d = v.vreg;
        o.a = from;
        o.sz = widthOf(v.ty);
    }
    int tmpVar(Val x) {
        Var v;
        v.ty = x.t;
        v.vreg = reg(x);
        F.vr[v.vreg].var = true;
        vars.push_back(std::move(v));
        return int(vars.size()) - 1;
    }

    // ---- conversions
    Val cast(Val x, Ty t) {
        if (x.t == T_VOID || x.t == T_CTX || t == T_VOID || t == T_CTX)
            bail("this has no value");
        if (x.t == t)
            return x;
        if (isF(t) || isF(x.t))
            return castFloat(x, t);
        if (x.k)
            return K(t, x.imm);
        const int from = bytes(x.t), size = bytes(t);
        if (t == T_BOOL) {
            Op &o = op(O_SETT);
            o.sub = C_NE;
            o.a = x.v;
            o.imm = -1;
            o.sz = from == 8 ? 8 : 4;
            return to(o, t);
        }
        // a register always holds the extended value
        const bool same = size == 8 ? from == 8 : size == 4 ? from != 8
                          : x.t == T_BOOL || (from < size && (!isSigned(x.t) || isSigned(t)));
        if (same)
            return V(t, x.v);
        const u8 kind = size == 8   ? (isSigned(x.t) ? E_SX32 : E_MOV32)
                        : size == 4 ? E_MOV32
                        : size == 2 ? (isSigned(t) ? E_SX16 : E_ZX16)
                                    : (isSigned(t) ? E_SX8 : E_ZX8);
        Op &o = op(O_EXT);
        o.sub = kind;
        o.a = x.v;
        o.sz = size == 8 ? 8 : 4;
        return to(o, t);
    }
    static int bytes(Ty t) {
        switch (t) {
        case T_BOOL:
        case T_U8:
        case T_I8:
            return 1;
        case T_U16:
        case T_I16:
            return 2;
        default:
            return is64(t) ? 8 : 4;
        }
    }
    Val castFloat(Val x, Ty t) {
        // a whole number that is written out. one in a register never becomes a float
        if (x.k && !isF(x.t) && !is64(x.t) && (t == T_F32 || t == T_F64))
            return floating(t, double(x.imm));
        // a second lane reads as the float a guest instruction would see
        if (x.t == T_EXT && (t == T_F32 || t == T_F64))
            return cast(support("FgPs1Value", "", {V(T_F64, reg(x))}, T_F32), t);
        if (x.t == T_F32 && t == T_EXT)
            return op1(O_WIDEN, x, T_EXT, 4);
        if (x.t == T_F32 && t == T_F64)
            return x.k ? floating(t, real<float>(x.imm)) : op1(O_SS2SD, x, t, 4);
        if (x.t == T_F64 && t == T_F32)
            return x.k ? floating(t, real<double>(x.imm)) : op1(O_SD2SS, x, t, 4);
        bail("conversion of a float");
    }
    static Ty promote(Ty t) { return t < T_U32 ? T_I32 : t; }
    Ty common(Ty a, Ty b) {
        if (isF(a) || isF(b)) {
            if (a == T_PAIR || b == T_PAIR)
                bail("these do not have a common type");
            return a == T_F64 || b == T_F64 ? T_F64 : T_F32;
        }
        if (a == T_VOID || b == T_VOID || a == T_CTX || b == T_CTX)
            bail("this has no value");
        a = promote(a);
        b = promote(b);
        for (Ty t : {T_PTR, T_U64, T_I64, T_U32})
            if (a == t || b == t)
                return t;
        return T_I32;
    }
    Val integer(Val x) {
        if (isF(x.t) || x.t == T_VOID || x.t == T_CTX || x.t == T_PTR)
            bail("expected a whole number");
        return x;
    }

    // ---- arithmetic
    static int conditionOf(u16 o, bool isSigned) {
        switch (o) {
        case '<':
            return isSigned ? C_L : C_B;
        case '>':
            return isSigned ? C_G : C_A;
        case P2('<', '='):
            return isSigned ? C_LE : C_BE;
        case P2('>', '='):
            return isSigned ? C_GE : C_AE;
        case P2('=', '='):
            return C_E;
        case P2('!', '='):
            return C_NE;
        }
        return -1;
    }
    static bool isCompare(const Node *n) { return n->k == N_BIN && conditionOf(n->op, true) >= 0; }
    static bool isLogic(const Node *n) {
        return n->k == N_BIN && (n->op == P2('&', '&') || n->op == P2('|', '|'));
    }
    static bool holds(int condition, i64 a, i64 b) {
        switch (condition) {
        case C_E:
            return a == b;
        case C_NE:
            return a != b;
        case C_L:
            return a < b;
        case C_G:
            return a > b;
        case C_LE:
            return a <= b;
        case C_GE:
            return a >= b;
        case C_B:
            return u64(a) < u64(b);
        case C_A:
            return u64(a) > u64(b);
        case C_BE:
            return u64(a) <= u64(b);
        default:
            return u64(a) >= u64(b);
        }
    }
    int shiftCount(Ty t, Val count) {
        if (count.imm < 0 || count.imm >= bytes(t) * 8)
            bail("shift by " + std::to_string(count.imm));
        return int(count.imm);
    }
    // both sides are known integers
    Val fold(u16 o, Val a, Val b) {
        if (o == P2('<', '<') || o == P2('>', '>')) {
            const Ty t = promote(a.t);
            const int n = shiftCount(t, b);
            return K(t, o == P2('<', '<') ? i64(u64(a.imm) << n) : isSigned(t) ? a.imm >> n : i64(u64(a.imm) >> n));
        }
        const Ty t = common(a.t, b.t);
        const i64 x = K(t, a.imm).imm, y = K(t, b.imm).imm;
        if (const int condition = conditionOf(o, isSigned(t)); condition >= 0)
            return K(T_BOOL, holds(condition, x, y));
        switch (o) {
        case '+':
            return K(t, i64(u64(x) + u64(y)));
        case '-':
            return K(t, i64(u64(x) - u64(y)));
        case '*':
            return K(t, i64(u64(x) * u64(y)));
        case '&':
            return K(t, x & y);
        case '|':
            return K(t, x | y);
        case '^':
            return K(t, x ^ y);
        }
        bail("operator" + quote(spell(o)));
    }
    Val alu(u8 kind, Val a, Val b, Ty t) {
        if (a.k && !b.k && kind != A_SUB)
            std::swap(a, b);
        if (b.k && !a.k) {
            const i64 all = is64(t) ? -1 : K(t, -1).imm;
            if (kind == A_AND ? b.imm == all : !b.imm)
                return V(t, a.v);
            if (kind == A_AND && !b.imm)
                return K(t, 0);
        }
        if (b.k && is64(t) && b.imm != int32_t(b.imm))
            b = V(t, reg(b));
        const int x = reg(a);
        Op &o = op(O_ALU);
        o.sub = kind;
        o.a = x;
        o.sz = is64(t) ? 8 : 4;
        second(o, b);
        return to(o, t);
    }
    // a register or an immediate that fits
    void second(Op &o, Val b) {
        o.b = b.k ? -1 : b.v;
        o.imm = b.k ? i64(int32_t(b.imm)) : 0;
        if (b.k)
            o.fl |= F_IMMB;
    }
    Val shift(u16 o, Val a, Val b) {
        const Ty t = promote(integer(a).t);
        integer(b);
        const u8 kind = o == P2('<', '<') ? S_SHL : isSigned(t) ? S_SAR : S_SHR;
        if (b.k && !shiftCount(t, b))
            return V(t, reg(a));
        const int x = reg(a);
        Op &q = op(b.k ? O_SH : O_SHV);
        q.sub = kind;
        q.a = x;
        q.b = b.k ? -1 : b.v;
        q.imm = b.k ? b.imm : 0;
        q.sz = is64(t) ? 8 : 4;
        return to(q, t);
    }
    Val multiply(Val a, Val b, Ty t) {
        if (a.k)
            std::swap(a, b);
        if (b.k && b.imm > 0 && !(b.imm & (b.imm - 1)))
            return shift(P2('<', '<'), a, K(T_I32, __builtin_ctzll(u64(b.imm))));
        if (b.k && is64(t) && b.imm != int32_t(b.imm))
            b = V(t, reg(b));
        Op &o = op(O_IMUL);
        o.a = a.v;
        o.sz = is64(t) ? 8 : 4;
        second(o, b);
        return to(o, t);
    }
    Val binary(u16 o, Val a, Val b) {
        if (isF(a.t) || isF(b.t)) { // the host's own arithmetic. of two nans the left one stays
            const size_t kind = sv("+-*/").find(char(o));
            if (o > 0xff || kind == sv::npos)
                bail("operator between floats");
            const Ty t = common(a.t, b.t);
            a = cast(a, t);
            return op2(O_FBIN, a, cast(b, t), t, widthOf(t), u8(kind), F_PURE);
        }
        if (a.k && b.k)
            return fold(o, a, b);
        if (o == P2('<', '<') || o == P2('>', '>'))
            return shift(o, a, b);
        const Ty t = common(a.t, b.t);
        if (t == T_PTR)
            bail("arithmetic with a pointer");
        a = cast(a, t);
        b = cast(b, t);
        switch (o) {
        case '+':
            return alu(A_ADD, a, b, t);
        case '-':
            return b.k ? alu(A_ADD, a, K(t, i64(-u64(b.imm))), t) : alu(A_SUB, a, b, t);
        case '&':
            return alu(A_AND, a, b, t);
        case '|':
            return alu(A_OR, a, b, t);
        case '^':
            return alu(A_XOR, a, b, t);
        case '*':
            return multiply(a, b, t);
        }
        bail("operator" + quote(spell(o)));
    }
    Val unaryOp(Node *n) {
        if (n->op == '!')
            return flag(test(n));
        if (n->op == '&')
            bail("address of a value");
        Val a = ev(n->a);
        if (isF(a.t)) {
            if (n->op != '-')
                bail("operator on a float");
            if (a.t == T_PAIR)
                return op1(O_PNEG, a, T_PAIR);
            a = a.t == T_EXT ? cast(a, T_F32) : a;
            return op1(O_FNEG, a, a.t, widthOf(a.t));
        }
        const Ty t = promote(integer(a).t);
        if (a.k)
            return K(t, n->op == '-' ? i64(-u64(a.imm)) : ~a.imm);
        return op1(n->op == '-' ? O_NEG : O_NOT, a, t, is64(t) ? 8 : 4);
    }

    // ---- expressions
    Val ev(Node *n) {
        switch (n->k) {
        case N_NUM:
            return K(n->ty, n->v);
        case N_FNUM:
            return floating(n->ty, real<double>(n->v));
        case N_VAR:
            return rd(int(n->v));
        case N_CTX:
            return {T_CTX};
        case N_CTXF:
            return readContext(n);
        case N_CAST:
            return cast(ev(n->a), n->ty);
        case N_CALL:
            return call(n);
        case N_UN:
            return unaryOp(n);
        case N_COND:
            return choose(n);
        case N_FIELD:
            return field(n);
        case N_IDX:
            return element(n);
        case N_BIN: {
            if (isCompare(n) || (isLogic(n) && !(simple(n->a) && simple(n->b))))
                return flag(test(n));
            if (isLogic(n)) {
                const Val a = truth(n->a), b = truth(n->b);
                if (a.k)
                    return bool(a.imm) == (n->op == P2('|', '|')) ? a : b;
                return alu(n->op == P2('&', '&') ? A_AND : A_OR, a, b, T_BOOL);
            }
            const Val a = ev(n->a), b = ev(n->b);
            return binary(n->op, a, b);
        }
        case N_STR:
        case N_LIST:
            break;
        }
        bail("this is not a number");
    }
    Val truth(Node *n) { return flag(test(n)); }
    Val field(Node *n) {
        if (n->s == "raw")
            return raw(n);
        const Var *v = n->a->k == N_VAR ? &vars[n->a->v] : nullptr;
        if (!v || v->shape != "pair" || (n->s != "first" && n->s != "second"))
            bail("member" + quote(n->s));
        return V(T_U32, v->words[n->s == "second"]);
    }
    Val element(Node *n) {
        if (n->b->k != N_NUM)
            bail("index that is not a number");
        const Node *from = n->a;
        if (from->k == N_FIELD && from->s == "words" && from->a->k == N_VAR) {
            const Var &v = vars[from->a->v];
            if (v.shape != "words" || u64(n->b->v) >= v.words.size())
                bail("words of this value");
            return V(T_U32, v.words[n->b->v]);
        }
        const auto [place, size, type] = arrayPlace(n);
        if (size != 4)
            bail("element of an array of small numbers");
        Op &o = op(O_LDS);
        o.imm = place;
        return to(o, type);
    }
    std::tuple<i64, int, Ty> arrayPlace(const Node *n) {
        if (n->k != N_IDX || n->a->k != N_VAR || n->b->k != N_NUM)
            bail("element of something else than an array");
        const Var &v = vars[n->a->v];
        if (v.arr < 0 || v.site || u64(n->b->v) >= u64(v.count))
            bail("element " + std::to_string(n->b->v) + " of" + quote(v.name));
        return {v.arr + n->b->v * v.arrn, v.arrn, v.ty};
    }
    Val readContext(const Node *n) {
        const auto [type, offset] = contextField(n);
        Op &o = op(O_LDC);
        o.imm = offset;
        o.sz = widthOf(type);
        return to(o, type);
    }
    void stctx(const Node *n, Val x) {
        const auto [type, offset] = contextField(n);
        x = cast(x, type);
        if (x.k && !isF(type)) {
            Op &o = op(O_STCI);
            o.imm = x.imm;
            o.lab = offset;
            return;
        }
        const int from = reg(x);
        Op &o = op(O_STC);
        o.imm = offset;
        o.a = from;
        o.sz = widthOf(type);
    }

    // ---- tests
    // can be computed without being asked for: it does not fail and nobody notices
    static bool simple(const Node *n) {
        switch (n->k) {
        case N_NUM:
        case N_VAR:
        case N_CTXF:
            return true;
        case N_CAST:
            return !isF(n->ty) && simple(n->a);
        case N_UN:
            return n->op != '&' && simple(n->a);
        case N_BIN:
            return n->op != '/' && n->op != '%' && simple(n->a) && simple(n->b);
        case N_CALL:
            for (sv name : {"PpcRotl32Inline", "PPC_CntlzwInline", "PPC_Slw", "PPC_Srw"})
                if (n->s == name)
                    return std::all_of(n->args.begin(), n->args.end(), [](const Node *a) { return simple(a); });
            return false;
        default:
            return false;
        }
    }
    // the value when it is known without running anything. what it does not depend on is read all the same
    virtual std::optional<Val> constant(const Node *n) {
        switch (n->k) {
        case N_NUM:
            return K(n->ty, n->v);
        case N_VAR: {
            const Var &v = vars[n->v];
            if (v.range || isF(v.ty) || v.constAt != epoch)
                return {};
            return K(v.ty, v.constant);
        }
        case N_CAST: {
            auto a = isF(n->ty) ? std::nullopt : constant(n->a);
            return a ? std::optional(K(n->ty, a->imm)) : std::nullopt;
        }
        case N_UN: {
            auto a = constant(n->a);
            if (!a || n->op == '&')
                return {};
            if (n->op == '!')
                return K(T_BOOL, !a->imm);
            return K(promote(a->t), n->op == '-' ? i64(-u64(a->imm)) : ~a->imm);
        }
        case N_BIN: {
            auto a = constant(n->a);
            if (!a)
                return {};
            if (isLogic(n) && bool(a->imm) == (n->op == P2('|', '|'))) {
                discard(n->b);
                return K(T_BOOL, a->imm);
            }
            auto b = constant(n->b);
            if (!b)
                return {};
            return isLogic(n) ? K(T_BOOL, b->imm) : fold(n->op, *a, *b);
        }
        case N_COND: {
            auto a = constant(n->a);
            auto x = a ? constant(a->imm ? n->b : n->c) : std::nullopt;
            if (!x)
                return {};
            const Ty other = typeOf(a->imm ? n->c : n->b), type = x->t == other ? other : common(x->t, other);
            return isF(type) ? std::nullopt : std::optional(K(type, x->imm));
        }
        default:
            return {};
        }
    }
    static void invert(Op &o) {
        if (o.code != O_BRF) {
            o.sub ^= 1;
            return;
        }
        // not greater includes unordered, and so on
        switch (o.sub) {
        case C_A:
            o.sub = C_BE;
            break;
        case C_BE:
            o.sub = C_A;
            break;
        case C_AE:
            o.sub = C_B;
            break;
        case C_B:
            o.sub = C_AE;
            break;
        default:
            o.sub ^= 1;
        }
    }
    static Test known(bool value) {
        Test t;
        t.known = true;
        t.value = value;
        return t;
    }
    static Test on(u8 code, int a, int sz, int condition) {
        Test t;
        t.op.code = code;
        t.op.d = t.op.b = t.op.c = t.op.e = t.op.lab = -1;
        t.op.a = a;
        t.op.sz = u8(sz);
        t.op.sub = u8(condition);
        return t;
    }
    // is it not zero
    Test nonzero(Val a, bool want = true) {
        if (isF(a.t))
            bail("a float as a condition");
        if (a.k)
            return known((a.imm != 0) == want);
        Test t = on(O_BT, reg(a), is64(a.t) ? 8 : 4, want ? C_NE : C_E);
        t.op.fl = F_IMMB;
        t.op.imm = -1;
        return t;
    }
    // the condition inside of !x, x == true, x ^ false and the like
    static Node *peeled(Node *n, bool &inverted) {
        for (;; n = n->a) {
            const bool fixed = n->k == N_BIN && n->b->k == N_NUM && n->b->ty == T_BOOL &&
                               (isCompare(n->a) || isLogic(n->a));
            if (n->k == N_UN && n->op == '!')
                inverted = !inverted;
            else if (fixed && n->op == P2('=', '='))
                inverted ^= !n->b->v;
            else if (fixed && (n->op == P2('!', '=') || n->op == '^'))
                inverted ^= bool(n->b->v);
            else
                return n;
        }
    }
    Test test(Node *n) {
        bool inverted = false;
        n = peeled(n, inverted);
        Test t;
        if (isCompare(n))
            t = compare(n);
        else if (isLogic(n)) {
            // the right side only runs when the left side does not decide
            const int d = nv(T_BOOL, true), end = lab();
            const bool stop = n->op == P2('|', '|');
            move(d, K(T_BOOL, stop));
            branch(n->a, stop, end);
            move(d, truth(n->b));
            label(end);
            t = nonzero(V(T_BOOL, d));
        } else
            t = nonzero(ev(n));
        if (inverted && t.known)
            t.value = !t.value;
        else if (inverted)
            invert(t.op);
        return t;
    }
    // into a register that is written in more than one place
    void move(int d, Val x) {
        const int from = reg(x);
        Op &o = op(isF(x.t) ? O_FMOV : O_MOV);
        o.d = d;
        o.a = from;
        o.sz = widthOf(x.t);
    }
    Test compare(Node *n) {
        if (n->b->k == N_NUM && !n->b->v && (n->op == P2('=', '=') || n->op == P2('!', '='))) {
            Node *masked = n->a;
            while (masked->k == N_CAST && (masked->ty == T_U32 || masked->ty == T_I32))
                masked = masked->a;
            if (masked->k == N_BIN && masked->op == '&')
                return mask(masked, masked != n->a, n->op == P2('!', '='));
        }
        Val a = ev(n->a), b = ev(n->b);
        const Ty t = common(a.t, b.t);
        if (!isF(t) && a.k && b.k)
            return known(fold(n->op, a, b).imm);
        a = cast(a, t);
        b = cast(b, t);
        u16 o = n->op;
        if (isF(t)) {
            if (o == '<' || o == P2('<', '=')) {
                std::swap(a, b);
                o = o == '<' ? u16('>') : P2('>', '=');
            }
            const int x = reg(a), y = reg(b);
            Test test = on(O_BRF, x, widthOf(t),
                           o == '>'              ? C_A
                           : o == P2('>', '=')   ? C_AE
                           : o == P2('=', '=')   ? C_FEQ
                                                 : C_FNE);
            test.op.b = y;
            return test;
        }
        if (a.k) {
            std::swap(a, b);
            o = o == '<'              ? u16('>')
                : o == '>'            ? u16('<')
                : o == P2('<', '=')   ? P2('>', '=')
                : o == P2('>', '=')   ? P2('<', '=')
                                      : o;
        }
        if (b.k && is64(t) && b.imm != int32_t(b.imm))
            b = V(t, reg(b));
        Test test = on(O_BR, reg(a), is64(t) ? 8 : 4, conditionOf(o, isSigned(t)));
        second(test.op, b);
        return test;
    }
    // (a & b) against zero, narrow = only the low 32 bits of it
    Test mask(Node *n, bool narrow, bool want) {
        Val a = integer(ev(n->a)), b = integer(ev(n->b));
        const Ty t = common(a.t, b.t);
        a = cast(a, t);
        b = cast(b, t);
        if (a.k)
            std::swap(a, b);
        if (a.k || (b.k && !b.imm) || (is64(t) && (narrow || (b.k && b.imm != int32_t(b.imm))))) {
            const Val both = a.k ? fold('&', a, b) : alu(A_AND, a, b, t);
            return nonzero(narrow ? cast(both, T_U32) : both, want);
        }
        Test test = on(O_BT, a.v, is64(t) ? 8 : 4, want ? C_NE : C_E);
        second(test.op, b);
        return test;
    }
    Val flag(Test t) {
        if (t.known)
            return K(T_BOOL, t.value);
        t.op.code = t.op.code == O_BR ? O_SET : t.op.code == O_BT ? O_SETT : O_SETF;
        F.ops.push_back(t.op);
        return to(F.ops.back(), T_BOOL);
    }
    // jumps when n is want, goes on otherwise
    virtual void branch(Node *n, bool want, int target, u8 flags = 0) {
        n = peeled(n, want);
        if (isLogic(n)) {
            if ((n->op == P2('|', '|')) == want) {
                branch(n->a, want, target, flags);
                branch(n->b, want, target, flags);
                return;
            }
            const int skip = lab();
            branch(n->a, !want, skip);
            branch(n->b, want, target, flags);
            label(skip);
            return;
        }
        jump(test(n), want, target, flags);
    }
    void jump(Test t, bool want, int target, u8 flags = 0) {
        if (t.known) {
            if (t.value == want)
                jmp(target);
            return;
        }
        if (!want)
            invert(t.op);
        t.op.lab = target;
        t.op.fl |= flags;
        F.ops.push_back(t.op);
    }
    // condition ? a : b
    Val choose(Node *n) {
        if (auto decided = constant(n->a)) {
            Val x = ev(decided->imm ? n->b : n->c);
            const Ty other = typeOf(decided->imm ? n->c : n->b);
            return x.t == other ? x : cast(x, common(x.t, other));
        }
        std::optional<Test> tested;
        if (simple(n->b) && simple(n->c)) {
            Test t = test(n->a);
            tested = t;
            if (!t.known && t.op.code != O_BRF) {
                Val x = ev(n->b), y = ev(n->c);
                if (!isF(x.t) && !isF(y.t)) {
                    const Ty type = x.t == y.t ? x.t : common(x.t, y.t);
                    const int a = reg(cast(x, type)), b = reg(cast(y, type));
                    if (t.op.code == O_BT)
                        t.op.fl |= F_NEG;
                    t.op.code = O_SEL;
                    t.op.c = a;
                    t.op.e = b;
                    t.op.args = widthOf(type);
                    F.ops.push_back(t.op);
                    return to(F.ops.back(), type);
                }
            }
        }
        const Ty first = typeOf(n->b), other = typeOf(n->c), type = first == other ? first : common(first, other);
        const int d = nv(type, true), no = lab(), end = lab();
        if (tested)
            jump(*tested, false, no);
        else
            branch(n->a, false, no);
        move(d, cast(ev(n->b), type));
        jmp(end);
        label(no);
        move(d, cast(ev(n->c), type));
        label(end);
        return V(type, d);
    }

    // ---- helpers clang compiled once. their names follow from what they are called with
    virtual Val support(const std::string &name, const std::string &targs, std::vector<Val> values, Ty result) = 0;
};
