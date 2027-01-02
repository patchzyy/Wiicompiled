// the runtime's helpers: small ones become ops, the others call what clang compiled once. part of reader.h
#pragma once
#include "reader_memory.h"
#include <cstdio>
#include <set>
#include <utility>

struct Helpers : MemoryReader {
    using MemoryReader::MemoryReader;
    virtual bool leaves(Node *n, Val &value) = 0; // calls of guest functions and everything around them

    int jumpReg = -1;
    const std::set<std::string> *auditHelpers = nullptr;

    Node *contextWord(sv name) {
        Node *n = nn(N_CTXF);
        n->s = name;
        n->ty = T_U32;
        return n;
    }
    // forms that work on the context are the ones on words with its fields, and a bit of cr is a mask,
    // so a test of it is one instruction
    Node *plainer(Node *n) override {
        const bool field = n->s == "SetCR" || n->s == "SetCRFloat";
        if (field || n->s == "GetCRBit") {
            arguments(n, field ? 4 : 3);
            if (n->args[0]->k != N_CTX)
                bail("arguments of" + quote(n->s));
            n->args[0] = contextWord("cr");
            if (n->s == "SetCR")
                n->args.insert(n->args.begin() + 1, contextWord("xer"));
            n->s = n->s == "SetCR" ? "SetCRResident" : field ? "SetCRFloatResident" : "GetCRBitResident";
        }
        if (n->s != "GetCRBitResident")
            return n;
        arguments(n, 3);
        const Node *number = n->args[1], *bit = n->args[2];
        if (number->k != N_NUM || bit->k != N_NUM || u64(number->v) > 7 || u64(bit->v) > 3)
            bail("arguments of" + quote(n->s));
        Node *cr = nn(N_CAST), *mask = nn(N_BIN), *set = nn(N_BIN);
        cr->ty = T_U32;
        cr->a = n->args[0];
        mask->op = '&';
        mask->a = cr;
        mask->b = Syntax::number(T_U32, i64(1) << ((7 - number->v) * 4 + 3 - bit->v));
        set->op = P2('!', '=');
        set->a = mask;
        set->b = Syntax::number(T_U32, 0);
        return set;
    }

    // ---- arguments, converted like the c++ does
    Val f32(Node *n) { return cast(ev(n), T_F32); }
    Val f64(Node *n) { return cast(ev(n), T_F64); }
    Val word(Node *n) { return cast(integer(ev(n)), T_U32); }
    static Val as(Ty t, Val x) {
        x.t = t;
        return x;
    }
    Val pair(Node *n) {
        Val x = ev(n);
        if (x.k && !isF(x.t))
            x = cast(x, T_F64);
        if (x.t != T_PAIR && x.t != T_F64)
            bail("expected a pair");
        return as(T_PAIR, x);
    }
    // arithmetic does not care whether a single still has its loaded bits
    Val single(Node *n) {
        const Val x = ev(isCall(n, "PpcLoadedSingle") && n->args.size() == 1 ? n->args[0] : n);
        if (x.t != T_F32 && x.t != T_EXT)
            bail("expected a single");
        return cast(x, T_F32);
    }
    Val widened(Node *n) { // of PpcWidenSingleInline's argument
        return isCall(n, "PpcLoadedSingle") ? op1(O_WIDEN, single(n), T_F64, 4) : cast(single(n), T_F64);
    }
    // narrowing takes back what widening did
    Val narrowed(Node *n) {
        if (isCall(n, "PpcWidenSingleInline") && n->args.size() == 1)
            return single(n->args[0]);
        return op1(O_NARROW, f64(n), T_F32);
    }
    Val splat(Val x) { return op1(O_BC1, x, T_PAIR); }
    Val broadcast(Node *n, bool second) {
        return isCall(n, "PpcSplatPairInline") ? ev(n) : op1(second ? O_BC1 : O_BC0, pair(n), T_PAIR);
    }
    Val floatOf(Val x) {
        x = cast(integer(x), T_U32);
        if (x.k)
            return op1(O_MOVD, x, T_F32, 4);
        Op &last = F.ops.back();
        if (last.d == x.v && (last.code == O_LDG || last.code == O_LDP) && last.sz == 4 && !F.vr[x.v].var) {
            F.vr[x.v].fp = 1;
            return V(T_F32, x.v);
        }
        return op1(O_MOVD, x, T_F32, 4);
    }
    Val extended(Node *n) {
        const Val x = ev(n);
        if (x.t != T_EXT && x.t != T_F32)
            bail("expected a second lane");
        return cast(x, T_EXT);
    }
    // what a paired store writes. a source still has the doubles, they are converted for the type in gqr
    Val storeValue(Node *source, Val gqr) {
        if (!isCall(source, "PpcPsqStoreSource"))
            return f64(source);
        if (source->args.empty() || source->args.size() > 2)
            bail("arguments of 'PpcPsqStoreSource'");
        std::vector<Val> lanes{gqr, f64(source->args[0])};
        if (source->args.size() == 2)
            lanes.push_back(as(T_F64, extended(source->args[1])));
        return support("FgPsqStoreValue", "", lanes, T_F64);
    }

    // ---- places that are written
    void assign(Node *to, Val x) {
        if (to->k == N_VAR) {
            wr(int(to->v), x);
        } else if (to->k == N_CTXF) {
            stctx(to, x);
        } else {
            const auto [place, size, type] = arrayPlace(to);
            const int from = reg(cast(x, type));
            Op &o = op(O_STS);
            o.a = from;
            o.imm = place;
            o.sz = u8(size);
        }
    }
    int local(int bytes) {
        const int at = (F.arrBytes + 15) & ~15;
        F.arrBytes = at + ((bytes + 7) & ~7);
        return at;
    }
    void storeLocal(int at, Val x) {
        const int from = reg(x);
        Op &o = op(O_STS);
        o.a = from;
        o.imm = at;
        o.sz = widthOf(x.t);
    }
    Val localAddress(int at) {
        Op &o = op(O_LEAS);
        o.imm = at;
        o.sz = 8;
        return to(o, T_PTR);
    }

    // ---- calls of host functions
    static std::string symbolOf(const std::string &signature) {
        u64 hash = 1469598103934665603ull;
        for (char c : signature)
            hash = (hash ^ u8(c)) * 1099511628211ull;
        char name[24];
        std::snprintf(name, sizeof name, "fgh_%016llx", static_cast<unsigned long long>(hash));
        return name;
    }
    std::string compiledHelper(const std::string &signature) {
        const std::string name = symbolOf(signature);
        if (auditHelpers && !auditHelpers->contains(name))
            bail("missing SDK helper: " + signature + " (" + name + ")");
        return name;
    }
    Op &callHost(u8 code, const std::string &symbol, const std::vector<int> &values) {
        const int first = int(F.args.size()), name = F.sym(symbol);
        F.args.insert(F.args.end(), values.begin(), values.end());
        Op &o = op(code);
        o.imm = name;
        o.args = first;
        o.nargs = int(values.size());
        return o;
    }
    Val support(const std::string &name, const std::string &targs, std::vector<Val> values, Ty result) override {
        static constexpr int context = -2;
        std::string signature = name + targs + "(";
        std::vector<int> registers;
        for (Val &x : values) {
            if (x.t == T_EXT)
                x = cast(x, T_F32);
            else if (!isF(x.t) && !is64(x.t) && x.t != T_CTX)
                x = cast(x, T_U32);
            signature += x.t == T_CTX                     ? "CpuContext*,"
                         : x.t == T_PTR                   ? "uint8_t*,"
                         : x.t == T_U64 || x.t == T_I64   ? "uint64_t,"
                         : x.t == T_F32                   ? "float,"
                         : x.t == T_F64                   ? "double,"
                         : x.t == T_PAIR                  ? "PpcPairVec,"
                                                          : "uint32_t,";
            registers.push_back(x.t == T_CTX ? context : reg(x));
        }
        Op &o = callHost(O_HCALL, compiledHelper(signature), registers);
        if (result == T_VOID)
            return {};
        o.sz = widthOf(result);
        return to(o, result);
    }
    // the first ones are references the helper changes, all of them travel in an array
    void references(Node *n, size_t count, size_t changed) {
        if (n->args.size() != count)
            bail("arguments of" + quote(n->s));
        const int at = local(int(count) * 4);
        for (size_t i = 0; i < count; i++)
            storeLocal(at + int(i) * 4, word(n->args[i]));
        callHost(O_HCALL, compiledHelper(std::string(n->s) + std::string(n->tstr) + "refs"), {localAddress(at).v});
        for (size_t i = 0; i < changed; i++) {
            Op &o = op(O_LDS);
            o.imm = at + i64(i) * 4;
            assign(n->args[i], to(o, T_U32));
        }
    }
    // a function of the sdk with the host's own convention
    void sdk(Node *n, std::initializer_list<Ty> types) {
        arguments(n, types.size());
        std::vector<int> values;
        for (size_t i = 0; i < types.size(); i++)
            values.push_back(reg(cast(ev(n->args[i]), types.begin()[i])));
        callHost(O_WCALL, std::string(n->s), values);
    }

    // ---- condition register fields
    int crShift(Node *n) {
        const i64 field = literal(n, "condition register field");
        if (field < 0 || field > 7)
            bail("condition register field");
        return int(7 - field) * 4;
    }
    void setCondition(Node *n) {
        arguments(n, n->args.size() == 4 ? 4 : 5);
        const Val cr = word(n->args[0]), xer = word(n->args[1]);
        const int shift = crShift(n->args[2]);
        const bool summary = xer.k && xer.imm >> 31;
        Val a = integer(ev(n->args[3]));
        if (n->args.size() == 5) {
            const Val b = integer(ev(n->args[4]));
            const Ty t = common(a.t, b.t);
            if (is64(t))
                bail("types of a comparison");
            if (!a.k || !b.k) {
                const int from = reg(cr), x = reg(a), bit = xer.k && !summary ? -1 : reg(xer);
                Op &o = op(O_CRT);
                second(o, b);
                o.a = from;
                o.c = std::exchange(o.b, x);
                o.e = bit;
                o.sub = isSigned(t);
                o.lab = shift;
                assign(n->args[0], to(o, T_U32));
                return;
            }
            a = K(T_U32, fold('<', a, b).imm ? 8 : fold('>', a, b).imm ? 4 : 2);
        }
        a = cast(a, T_U32);
        if (summary)
            a = binary('|', a, K(T_U32, 1));
        if (cr.k && a.k && xer.k) {
            assign(n->args[0], K(T_U32, (cr.imm & ~(i64(0xf) << shift)) | (a.imm << shift)));
            return;
        }
        const int from = reg(cr);
        Op &o = op(O_CRI);
        second(o, a);
        o.a = from;
        o.c = xer.k ? -1 : xer.v;
        o.lab = shift;
        assign(n->args[0], to(o, T_U32));
    }
    // -1, 0 or 1
    Val order(Val a, Val b) {
        if (a.k && b.k)
            return K(T_I32, (a.imm > b.imm) - (a.imm < b.imm));
        Test above = on(O_BR, reg(a), 4, C_A);
        above.op.b = reg(b);
        Test below = above;
        below.op.sub = C_B;
        const Val more = cast(flag(above), T_I32), less = cast(flag(below), T_I32);
        return alu(A_SUB, more, less, T_I32);
    }
    // puts four bits in a field that is only known when it runs
    Val intoField(Val cr, Node *field, Val bits) {
        if (field->k != N_BIN || field->op != '&' || field->b->k != N_NUM || u64(field->b->v) > 7)
            bail("condition register field");
        const u16 left = P2('<', '<');
        const Val place = binary(left, binary('^', word(field), K(T_U32, 7)), K(T_U32, 2));
        const Val others = op1(O_NOT, binary(left, K(T_U32, 15), place), T_U32, 4);
        return binary('|', binary('&', cr, others), binary(left, bits, place));
    }
    void setFloatCondition(Node *n) {
        arguments(n, 4);
        const bool fixed = constant(n->args[1]).has_value();
        const int shift = fixed ? crShift(n->args[1]) : 0;
        Val a = ev(n->args[2]), b = ev(n->args[3]);
        const Ty t = isF(a.t) || isF(b.t) ? common(a.t, b.t) : T_F64;
        a = cast(a, t);
        b = cast(b, t);
        const int from = reg(fixed ? word(n->args[0]) : K(T_U32, 0)), x = reg(a), y = reg(b);
        Op &o = op(O_CRF);
        o.a = from;
        o.b = x;
        o.c = y;
        o.lab = shift;
        o.sz = widthOf(t);
        const Val result = to(o, T_U32);
        assign(n->args[0], fixed ? result : intoField(word(n->args[0]), n->args[1], result));
    }

    // ---- paired loads and stores
    void pairAccess(u8 code, Addr at, Val x, bool check = true) {
        const int from = reg(x);
        Op &o = op(code);
        o.a = at.base;
        o.imm = at.disp;
        o.b = from;
        o.fl = check ? F_CHK : 0;
    }
    Val loadPair(Addr at) {
        Op &o = op(O_LDPAIR);
        o.a = at.base;
        o.imm = at.disp;
        o.fl = F_CHK;
        return to(o, T_F64);
    }
    // a resolved windows stack range stays contiguous through the wrap alias
    bool directStackPsq(const Node *pointer) {
        const Var *range = rangeOf(pointer);
        return range && range->range == R_STACK && g_windows;
    }

    // PPC_Psq[L|St][Known][Stack][Resolved][Gqr][Scalar]Inline<w, i[, gqr]>(ctx, [gqr], [host, offset], address, [value]).
    // with a pointer the address is where that points, the argument is for a range that has none
    Val quantized(Node *n) {
        sv form = n->s.substr(7);
        auto take = [&](sv part) {
            const bool found = form.starts_with(part);
            if (found)
                form.remove_prefix(part.size());
            return found;
        };
        const bool load = take("L");
        if (!load && !take("St"))
            bail("helper" + quote(n->s));
        const bool known = take("Known"), stack = take("Stack"), resolved = take("Resolved"), passed = take("Gqr"),
                   scalar = take("Scalar");
        if (form != "Inline" || (known && passed) || (scalar && (load || !known || resolved)))
            bail("helper" + quote(n->s));
        arguments(n, size_t(2 + passed + 2 * resolved + !load), known ? 3 : 2);
        const i64 w = n->targs[0], i = n->targs[1];
        if (n->args[0]->k != N_CTX || w < 0 || w > 1 || i < 0 || i > 7)
            bail("arguments of" + quote(n->s));
        const size_t first = size_t(1 + passed);
        auto where = [&] {
            return resolved ? resolvedAddress(n->args[first], n->args[first + 1], n->args[first + 2])
                            : address(n->args[first]);
        };

        Val gqr;
        if (known)
            gqr = K(T_U32, n->targs[2]);
        else if (passed)
            gqr = word(n->args[1]);
        else {
            Node *own = nn(N_CTXF);
            own->s = "gqr";
            own->v = i;
            gqr = readContext(own);
        }
        const u32 half = known ? u32(gqr.imm) >> (load ? 16 : 0) : 0;
        const u32 type = half & 7, scale = half >> 8 & 0x3f;
        const bool fixed = known && (type == 0 || type >= 4); // the others are not valid and stop at run time
        const std::string lane = "<" + std::to_string(w) + "u, ", fast = lane + std::to_string(type) + "u>",
                          full = lane + std::to_string(i) + "u, " + (stack ? "true>" : "false>");
        const bool direct = resolved && directStackPsq(n->args[first]);
        const std::string side = "<" + std::to_string(w) + "u>";
        if (load) {
            if (direct)
                return support("FgPsqLResolved", side, {gqr, number(where())}, T_F64);
            if (fixed && type == 0 && w == 0)
                return loadPair(where());
            const Val at = number(where());
            return fixed ? support("FgPsqL", fast, {at, K(T_U32, scale)}, T_F64)
                         : support("PPC_PsqLStateInline", full, {gqr, at}, T_F64);
        }
        const Addr at = where();
        Val value;
        if (scalar) {
            value = type == 0 ? f64(n->args.back()) : as(T_F64, splat(narrowed(n->args.back())));
            if (type == 0 && w == 0) {
                pairAccess(O_STSCP, at, value);
                return {};
            }
            if (type == 0)
                return support(stack ? "PPC_PsqStKnownStackScalarInline" : "PPC_PsqStKnownScalarInline",
                               lane + std::to_string(i) + "u, 0x00000000u>", {{T_CTX}, number(at), value}, T_VOID);
        } else
            value = storeValue(n->args.back(), gqr);
        if (direct)
            support("FgPsqStResolved", side, {gqr, number(at), value}, T_VOID);
        else if (fixed && type == 0 && w == 0)
            pairAccess(O_STPAIR, at, value);
        else if (fixed)
            support("FgPsqSt", fast, {number(at), value, K(T_U32, scale)}, T_VOID);
        else
            support("PPC_PsqStStateInline", full, {gqr, number(at), value}, T_VOID);
        return {};
    }
    // all values first, then from the last pair down: the double, then both lanes
    void saveFloats(Node *n) {
        arguments(n, 3);
        const Var *range = rangeOf(n->args[1]);
        const Node *list = n->args[2];
        if (!range || range->range != R_PAIRS || list->k != N_LIST || list->args.size() < 2 || list->args.size() > 4)
            bail("arguments of" + quote(n->s));
        const Place doubles = place(n->args[0]);
        const Addr pairs = within(*range, 0).at;
        std::vector<Val> values;
        for (Node *value : list->args)
            values.push_back(f64(value));
        for (int i = int(values.size()) - 1; i >= 0; i--) {
            Place at = doubles;
            at.at.disp += i * 16;
            if (!at.host)
                at.at = fit(at.at);
            const Val x = V(T_F64, reg(values[i]));
            store(at, 8, x);
            pairAccess(O_STSCP, plus(pairs, i * 16), x, false);
        }
    }
    // a volatile read in the c++, so it stays when nothing uses the value
    Val restored(Place from) {
        const Val x = load(from, 8, T_F64);
        op(O_WIT).a = x.v;
        return x;
    }
    void restoreFloats(Node *n) {
        arguments(n, 3);
        const Place low = place(n->args[0]);
        Place high = low;
        high.at.disp += 16;
        if (!high.host)
            high.at = fit(high.at);
        const Val second = restored(high), first = restored(low);
        assign(n->args[1], first);
        assign(n->args[2], second);
    }
    // it stops there and says what it did not know
    void undefined(Node *n) {
        arguments(n, 3);
        const Node *text = n->args[2];
        if (text->k != N_STR || text->s.find('\\') != sv::npos)
            bail("text of an unknown instruction");
        const Val pc = word(n->args[0]), code = word(n->args[1]);
        const int at = local(int(text->s.size()) + 1);
        for (size_t i = 0; i <= text->s.size(); i += 8) {
            u64 part = 0;
            const sv piece = text->s.substr(i, 8);
            std::memcpy(&part, piece.data(), piece.size());
            storeLocal(at + int(i), K(T_U64, i64(part)));
        }
        support("FgUndefined", "", {pc, code, localAddress(at)}, T_VOID);
    }

    // ---- the ones that are only a few instructions
    using Args = std::vector<Node *>;
    struct Small {
        int args, targs; // -1 = checked by the helper itself
        Val (*lower)(Helpers &, Node *, Args &);
    };
    template <u8 code, u8 kind> static Val arithmetic(Helpers &h, Node *, Args &a) {
        if constexpr (code == O_PBIN) {
            const Val x = h.pair(a[0]), y = h.pair(a[1]);
            return h.op2(O_PBIN, x, y, T_PAIR, 8, kind & 3);
        } else if constexpr (kind < 4) { // singles
            const Val x = h.single(a[0]), y = h.single(a[1]);
            return h.op2(O_FBIN, x, y, T_F32, 4, kind);
        } else { // doubles, from 8 on rounded to a single
            const Val x = h.f64(a[0]), y = h.f64(a[1]);
            return h.op2(O_FBIN, x, y, kind < 8 ? T_F64 : T_F32, 8, kind & 3, kind < 8 ? 0 : F_MIN);
        }
    }
    template <u8 code> static Val onPair(Helpers &h, Node *, Args &a) {
        return h.op1(code, h.pair(a[0]), T_PAIR);
    }
    template <u8 flags> static Val fusedPair(Helpers &h, Node *, Args &a) {
        const Val x = h.pair(a[0]), y = h.pair(a[1]), z = h.pair(a[2]);
        return h.op3(O_PFMA, x, y, z, T_PAIR, 8, flags);
    }
    template <u8 kind> static Val shiftWord(Helpers &h, Node *, Args &a) {
        const Val x = h.word(a[0]), count = h.word(a[1]);
        return h.op2(O_SHV, x, count, T_U32, 4, kind, kind == S_ROL ? 0 : F_CHK);
    }
    static const Small *small(sv name) {
        static const std::unordered_map<sv, Small> all = {
            // bits
            {"PpcBitCastToFloatInline", {1, 0, [](Helpers &h, Node *, Args &a) -> Val {
                 return h.floatOf(h.ev(a[0]));
             }}},
            {"PpcBitCastToU32Inline", {1, 0, [](Helpers &h, Node *, Args &a) -> Val {
                 return h.op1(O_MOVR, h.f32(a[0]), T_U32, 4);
             }}},
            {"PPC_FprLowWordInline", {1, 0, [](Helpers &h, Node *, Args &a) -> Val {
                 return h.op1(O_MOVR, h.f64(a[0]), T_U32, 4);
             }}},
            {"PPC_CntlzwInline", {1, 0, [](Helpers &h, Node *, Args &a) -> Val {
                 return h.op1(O_CLZ, h.word(a[0]), T_U32, 4);
             }}},
            {"CompareUnsigned", {2, 0, [](Helpers &h, Node *, Args &a) -> Val {
                 const Val x = h.word(a[0]), y = h.word(a[1]);
                 return h.order(x, y);
             }}},
            {"PPC_Slw", {2, 0, shiftWord<S_SHL>}},
            {"PPC_Srw", {2, 0, shiftWord<S_SHR>}},
            {"PpcRotl32Inline", {2, 0, [](Helpers &h, Node *n, Args &a) -> Val {
                 const auto count = h.constant(a[1]);
                 if (!count)
                     return shiftWord<S_ROL>(h, n, a);
                 const Val x = h.word(a[0]);
                 const int by = count->imm & 31;
                 if (x.k)
                     return h.K(T_U32, i64(u64(x.imm) << by | u64(x.imm) >> (32 - by)));
                 if (!by)
                     return x;
                 Op &o = h.op(O_SH);
                 o.sub = S_ROL;
                 o.a = x.v;
                 o.imm = by;
                 return h.to(o, T_U32);
             }}},
            {"MemoryInline::ConvertPpcDoubleToSingleBits", {1, 0, [](Helpers &h, Node *, Args &a) -> Val {
                 return h.singleBits(h.f64(a[0]));
             }}},
            // singles and doubles
            {"PPC_FPR", {0, 0, [](Helpers &h, Node *, Args &) -> Val { return h.floating(T_F64, 0); }}},
            {"PpcWidenSingleInline", {1, 0, [](Helpers &h, Node *, Args &a) -> Val { return h.widened(a[0]); }}},
            {"PpcWidenLaneInline", {1, 0, [](Helpers &h, Node *, Args &a) -> Val {
                 return h.op1(O_WIDEN, h.f32(a[0]), T_F64, 4);
             }}},
            {"PpcWidenSingleBitsInline", {1, 0, [](Helpers &h, Node *, Args &a) -> Val {
                 const Val x = isCall(a[0], "PpcBitCastToU32Inline") ? h.f32(a[0]->args.at(0)) : h.floatOf(h.ev(a[0]));
                 return h.op1(O_WIDEN, x, T_F64, 4);
             }}},
            {"PpcForceSingleValueInline", {1, 0, [](Helpers &h, Node *, Args &a) -> Val {
                 return h.op1(O_FORCES, h.f64(a[0]), T_F32);
             }}},
            {"PpcForce25BitInline", {1, 0, [](Helpers &h, Node *, Args &a) -> Val {
                 return h.op1(O_F25, h.f64(a[0]), T_F64);
             }}},
            {"PpcNarrowPairedOperandInline", {1, 0, [](Helpers &h, Node *, Args &a) -> Val {
                 return h.narrowed(a[0]);
             }}},
            // the one for singles is another function
            {"std::sqrt", {1, 0, [](Helpers &h, Node *, Args &a) -> Val {
                 const Val x = h.ev(a[0]);
                 if (x.t == T_F32 || x.t == T_EXT)
                     h.bail("expected a double");
                 return h.support("std::sqrt", "", {h.cast(x, T_F64)}, T_F64);
             }}},
            {"std::fabs", {1, 0, [](Helpers &h, Node *, Args &a) -> Val {
                 Val x = h.ev(a[0]);
                 x = h.cast(x, x.t == T_F32 || x.t == T_EXT ? T_F32 : T_F64);
                 return h.op1(O_FABS, x, x.t, widthOf(x.t));
             }}},
            {"PpcFaddsSingleInline", {2, 0, arithmetic<O_FBIN, 0>}},
            {"PpcFsubsSingleInline", {2, 0, arithmetic<O_FBIN, 1>}},
            {"PpcFmulsSingleInline", {2, 0, arithmetic<O_FBIN, 2>}},
            {"PpcFdivsSingleInline", {2, 0, arithmetic<O_FBIN, 3>}},
            {"PpcFaddInline", {2, 0, arithmetic<O_FBIN, 4>}},
            {"PpcFsubInline", {2, 0, arithmetic<O_FBIN, 5>}},
            {"PpcFmulInline", {2, 0, arithmetic<O_FBIN, 6>}},
            {"PpcFdivInline", {2, 0, arithmetic<O_FBIN, 7>}},
            {"PpcRoundedFaddInline", {2, 0, arithmetic<O_FBIN, 8>}},
            {"PpcRoundedFsubInline", {2, 0, arithmetic<O_FBIN, 9>}},
            {"PpcRoundedFmulInline", {2, 0, arithmetic<O_FBIN, 10>}},
            {"PpcRoundedFdivInline", {2, 0, arithmetic<O_FBIN, 11>}},
            {"PpcMaddSingleInline", {3, 2, [](Helpers &h, Node *n, Args &a) -> Val {
                 const Val x = h.single(a[0]), y = h.single(a[1]), z = h.single(a[2]);
                 return h.op3(O_FMAS, x, y, z, T_F32, 4, u8((n->targs[0] ? F_SUBT : 0) | (n->targs[1] ? F_NEG : 0)));
             }}},
            // pairs
            {"PpcPsToM128Inline", {1, 0, [](Helpers &h, Node *, Args &a) -> Val { return h.pair(a[0]); }}},
            {"PpcM128ToPsInline", {1, 0, [](Helpers &h, Node *, Args &a) -> Val { return as(T_F64, h.pair(a[0])); }}},
            {"PpcGetPs0Inline", {1, 0, [](Helpers &h, Node *, Args &a) -> Val {
                 return h.op1(O_GETPS0, h.pair(a[0]), T_F32);
             }}},
            {"PpcGetPs1Inline", {1, 0, [](Helpers &h, Node *, Args &a) -> Val {
                 return h.op1(O_FMOV, h.pair(a[0]), T_F32);
             }}},
            {"PpcBroadcastPs0Inline", {1, 0, [](Helpers &h, Node *, Args &a) -> Val {
                 return h.broadcast(a[0], false);
             }}},
            {"PpcBroadcastPs1Inline", {1, 0, [](Helpers &h, Node *, Args &a) -> Val {
                 return h.broadcast(a[0], true);
             }}},
            {"PpcSplatPairInline", {1, 0, [](Helpers &h, Node *, Args &a) -> Val { return h.splat(h.f32(a[0])); }}},
            {"PPC_PsFromScalarInline", {1, 0, [](Helpers &h, Node *, Args &a) -> Val {
                 return as(T_F64, h.splat(h.narrowed(a[0])));
             }}},
            {"PPC_PsToScalarInline", {1, 0, [](Helpers &h, Node *, Args &a) -> Val {
                 return h.op1(O_WIDEN, h.op1(O_GETPS0, h.pair(a[0]), T_F32), T_F64, 4);
             }}},
            {"PpcPackPairedInline", {2, 0, [](Helpers &h, Node *, Args &a) -> Val {
                 const Val x = h.f32(a[0]), y = h.f32(a[1]);
                 return h.op2(O_PACK, x, y, T_F64);
             }}},
            {"PpcPackPairedBitsInline", {2, 0, [](Helpers &h, Node *, Args &a) -> Val {
                 const Val x = h.word(a[0]), y = h.word(a[1]);
                 return h.op2(O_PACKI, x, y, T_F64, 4);
             }}},
            {"PpcMergePairInline", {2, 2, [](Helpers &h, Node *n, Args &a) -> Val {
                 const Val x = h.pair(a[0]), y = h.pair(a[1]);
                 return h.op2(O_MERGE, x, y, T_PAIR, 8, u8(n->targs[0] * 2 + n->targs[1]));
             }}},
            {"PpcNegPairInline", {1, 0, onPair<O_PNEG>}},
            {"PpcAbsPairInline", {1, 0, onPair<O_PABS>}},
            {"PpcAddPairInline", {2, 0, arithmetic<O_PBIN, 0>}},
            {"PpcSubPairInline", {2, 0, arithmetic<O_PBIN, 1>}},
            {"PpcMulPairInline", {2, 0, arithmetic<O_PBIN, 2>}},
            {"PpcDivPairInline", {2, 0, arithmetic<O_PBIN, 3>}},
            {"PpcFmaddPairInline", {3, 0, fusedPair<0>}},
            {"PpcFmsubPairInline", {3, 0, fusedPair<F_SUBT>}},
            {"PpcFmaddBroadcastInline", {3, 1, [](Helpers &h, Node *n, Args &a) -> Val {
                 const Val x = h.pair(a[0]), y = h.broadcast(a[1], n->targs[0]), z = h.pair(a[2]);
                 return h.op3(O_PFMA, x, y, z, T_PAIR, 8);
             }}},
            {"PpcSetPairedFprInline", {2, 0, [](Helpers &h, Node *, Args &a) -> Val {
                 h.assign(a[0], h.f64(a[1]));
                 return {};
             }}},
            // second lanes that keep a double
            {"PpcExtendedPs1", {1, 0, [](Helpers &h, Node *, Args &a) -> Val {
                 const Val x = h.ev(a[0]);
                 return x.t == T_F64 ? as(T_EXT, x) : h.cast(x, T_EXT);
             }}},
            {"PpcExtendedPs1.Value", {1, 0, [](Helpers &h, Node *, Args &a) -> Val {
                 return h.support("PpcTruncatePsLaneInline", "", {as(T_F64, h.extended(a[0]))}, T_F64);
             }}},
            {"PpcExtendedPs1.ReciprocalInput", {1, 0, [](Helpers &h, Node *, Args &a) -> Val {
                 return h.support("FgPs1ReciprocalInput", "", {as(T_F64, h.extended(a[0]))}, T_F64);
             }}},
            {"PpcExtendedPs1.RsqrteInput", {1, 0, [](Helpers &h, Node *, Args &a) -> Val {
                 return h.support("FgPs1RsqrteInput", "", {as(T_F64, h.extended(a[0]))}, T_F64);
             }}},
            // paired memory. the displacement only says which window the c++ checks
            {"PpcLoadPairPsqFloatDInline", {1, 1, [](Helpers &h, Node *, Args &a) -> Val {
                 return h.loadPair(h.address(a[0]));
             }}},
            {"PpcStoreQuietPairPsqFloatInline", {2, -1, [](Helpers &h, Node *n, Args &a) -> Val {
                 h.arguments(n, 2, n->targs.empty() ? 0 : 1);
                 const Addr at = h.address(a[0]);
                 h.pairAccess(O_STPAIR, at, h.pair(a[1]));
                 return {};
             }}},
            {"PpcStorePairPsqFloatStackFromScalarDInline", {2, 1, [](Helpers &h, Node *, Args &a) -> Val {
                 const Addr at = h.address(a[0]);
                 h.pairAccess(O_STSCP, at, h.f64(a[1]));
                 return {};
             }}},
            {"PpcSaveStackFprsInline", {3, 0, [](Helpers &h, Node *n, Args &) -> Val { h.saveFloats(n); return {}; }}},
            {"PpcRestoreStackFprInline", {1, 0, [](Helpers &h, Node *, Args &a) -> Val {
                 return h.restored(h.place(a[0]));
             }}},
            {"PpcRestoreStackFprsInline", {3, 0, [](Helpers &h, Node *n, Args &) -> Val {
                 h.restoreFloats(n);
                 return {};
             }}},
            {"MemoryInline::WriteStackGprs", {-1, -1, [](Helpers &h, Node *n, Args &) -> Val {
                 h.writeWords(n);
                 return {};
             }}},
            // condition register
            {"SetCRResident", {-1, 0, [](Helpers &h, Node *n, Args &) -> Val { h.setCondition(n); return {}; }}},
            {"SetCRFloatResident", {4, 0, [](Helpers &h, Node *n, Args &) -> Val {
                 h.setFloatCondition(n);
                 return {};
             }}},
            // helpers that change their arguments
            {"PpcSqrtHighWordPrefix", {5, 0, [](Helpers &h, Node *n, Args &) -> Val {
                 h.references(n, 5, 5);
                 return {};
             }}},
            {"PpcSqrtLowWordPrefix", {7, 0, [](Helpers &h, Node *n, Args &) -> Val {
                 h.references(n, 7, 6);
                 return {};
             }}},
            {"MemoryInline::CopyByteLoopPrefix", {3, 1, [](Helpers &h, Node *n, Args &) -> Val {
                 h.references(n, 3, 3);
                 return {};
             }}},
            {"OSSystemCall", {0, 0, [](Helpers &h, Node *n, Args &) -> Val { h.sdk(n, {}); return {}; }}},
            // graphics fifo
            {"GX_HLE_FIFO_Write8", {1, 0, [](Helpers &h, Node *n, Args &) -> Val { h.sdk(n, {T_U8}); return {}; }}},
            {"GX_HLE_FIFO_Write16", {1, 0, [](Helpers &h, Node *n, Args &) -> Val { h.sdk(n, {T_U16}); return {}; }}},
            {"GX_HLE_FIFO_Write32", {1, 0, [](Helpers &h, Node *n, Args &) -> Val { h.sdk(n, {T_U32}); return {}; }}},
            {"GX_HLE_FIFO_WriteFloat", {1, 0, [](Helpers &h, Node *n, Args &) -> Val {
                 h.sdk(n, {T_F32});
                 return {};
             }}},
            {"GX_HLE_FIFO_WriteCommand", {3, 0, [](Helpers &h, Node *n, Args &) -> Val {
                 h.sdk(n, {T_U8, T_U32, T_U32});
                 return {};
             }}},
            {"GX_HLE_FIFO_WriteBurst", {2, 0, [](Helpers &h, Node *n, Args &a) -> Val {
                 const Var *bytes = a[0]->k == N_VAR ? &h.vars[a[0]->v] : nullptr;
                 const i64 size = h.literal(a[1], "length of a burst");
                 if (!bytes || bytes->arr < 0 || bytes->site || bytes->ty != T_U8 || size < 0 || size > bytes->count)
                     h.bail("bytes of a burst");
                 const int from = h.localAddress(bytes->arr).v;
                 h.callHost(O_WCALL, std::string(n->s), {from, h.reg(h.K(T_U32, size))});
                 return {};
             }}},
            // the landing of a guest setjmp
            {"jump_frame.TakeLanding", {2, 0, [](Helpers &h, Node *, Args &a) -> Val {
                 if (a[0]->k != N_CTX || a[1]->k != N_NUM || a[1]->ty != T_U32)
                     h.bail("jump frame entry");
                 return h.support("fgc_landing", "", {h.V(T_PTR, h.jumpReg), {T_CTX}, h.word(a[1])}, T_BOOL);
             }}},
            {"jump_frame.Mark", {1, 0, [](Helpers &h, Node *, Args &a) -> Val {
                 h.mark(a[0], "fgc_mark");
                 return {};
             }}},
            {"jump_frame.MarkContext", {1, 0, [](Helpers &h, Node *, Args &a) -> Val {
                 h.mark(a[0], "fgc_markctx");
                 return {};
             }}},
            {"UNDEFINED", {3, 0, [](Helpers &h, Node *n, Args &) -> Val { h.undefined(n); return {}; }}},
        };
        const auto found = all.find(name);
        return found == all.end() ? nullptr : &found->second;
    }
    void mark(Node *n, const char *helper) {
        if (n->k != N_CTX)
            bail("context of a jump frame");
        support(helper, "", {V(T_PTR, jumpReg), {T_CTX}}, T_VOID);
    }

    // ---- the ones clang compiled, as generate.py found them in the runtime's headers
    struct Declared {
        Ty result;
        std::vector<Ty> arguments; // anything up to 32 bits is T_U32, the helper narrows it
    };
    static const Declared *declared(sv name) {
        static const std::unordered_map<sv, Declared> all = {
#include "helper_returns.inc"
        };
        const auto found = all.find(name);
        return found == all.end() ? nullptr : &found->second;
    }
    // whole numbers and floats convert among themselves like in c++, nothing else does
    Val passed(Val x, Ty type) {
        if ((x.t == T_CTX || x.t == T_PTR || type == T_CTX) && x.t != type)
            bail("type of an argument");
        return x.t == type ? x : cast(x, type);
    }
    Val call(Node *n) override {
        Val value;
        if (leaves(n, value))
            return value;
        if (const Small *known = small(n->s)) {
            if ((known->args >= 0 && int(n->args.size()) != known->args) ||
                (known->targs >= 0 && int(n->targs.size()) != known->targs))
                bail("arguments of" + quote(n->s));
            return known->lower(*this, n, n->args);
        }
        if (n->s.starts_with("PPC_Psq"))
            return quantized(n);
        if (const Declared *known = declared(n->s)) {
            if (n->args.size() != known->arguments.size())
                bail("arguments of" + quote(n->s));
            std::vector<Val> values;
            for (size_t i = 0; i < n->args.size(); i++)
                values.push_back(passed(ev(n->args[i]), known->arguments[i]));
            return support(std::string(n->s), std::string(n->tstr), values, known->result);
        }
        if (n->s.starts_with("MemoryInline::"))
            return memory(n);
        bail("unknown helper" + quote(n->s));
    }
};
