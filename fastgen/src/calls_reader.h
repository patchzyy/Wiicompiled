// lowers every way translated code leaves its function. part of reader.h.
// a condition on a call is answered here when the sdk, the game or the shard already decides it.
// what only the running game knows, a pack that replaced the target, stays a test at run time.
#pragma once

template <class Front> class CallReader {
  public:
    CallReader(Front &front, const Unit &unit, CallTraits &traits) : f(front), unit(unit), traits(traits) {}

    void begin(const Definition &next) {
        definition = &next;
        results.clear();
        activeSlots.clear();
        sites.clear();
        guardArea = -1;
        f.F.stateFree = next.stateFree;
        if (!next.stateFree)
            return;
        // all of them arrive at once, as integers
        std::vector<std::pair<int, int>> floats;
        int index = 0;
        for (const auto &parameter : next.signature.parameters) {
            int variable = f.decl(parameter.name, parameter.type);
            bool isFloat = parameter.type == T_F64;
            int d = isFloat ? f.nv(T_U64) : f.vars[variable].vreg;
            if (isFloat)
                floats.push_back({variable, d});
            Op &o = f.op(O_PARAM);
            o.d = d;
            o.imm = index++;
            o.sz = isFloat ? 8 : 4;
        }
        for (auto [variable, bits] : floats)
            f.wr(variable, fromBits(bits));
    }

    void finish() {
        traits.record(f.F.name, sites);
    }

    // at the start of a statement. false when it is not about a call.
    bool statement() {
        sv word = f.T[f.p].s;
        if (word == "return") {
            result();
            return true;
        }
        if (word == "MKW_STATIC_TRANSLATED_CALL" || word == "MKW_STATIC_TRANSLATED_GUARDED_CALL") {
            fixed(word.ends_with("GUARDED_CALL"));
            return true;
        }
        if (word != "const" || !f.isId("auto", 1) || f.T[f.p + 2].k != K_ID || !f.isP('=', 3) ||
            f.T[f.p + 4].k != K_ID || !unit.signatures.contains(f.T[f.p + 4].s))
            return false;
        sv name = f.T[f.p + 2].s;
        f.p += 4;
        Node *call = f.expr();
        f.need(';');
        auto &signature = unit.signatures.at(call->s);
        if (call->k != N_CALL || signature.shape == Results::None)
            f.bail("state-free result");
        auto values = clone(call, signature);
        results.insert_or_assign(name, Result{&signature, std::move(values)});
        return true;
    }

    // at an if. false when its condition is an ordinary one.
    bool condition() {
        if (!f.isP('(', 1))
            return false;
        if (f.isId("MkwStateFreeAbiEnabled", 2)) {
            stateFreeCondition();
            return true;
        }
        if (f.isId("const", 2)) {
            returnGuard();
            return true;
        }
        if (f.isP('!', 2) && f.isId("TryInvokeResidentNativeCpu", 3)) {
            resident();
            return true;
        }
        return false;
    }

    // a name that is not a variable, already consumed
    Node *name(sv text) {
        if (text == "gqr_entry_profile" && definition->profile) {
            Node *node = f.nn(N_NUM);
            node->ty = T_BOOL;
            node->v = *definition->profile;
            return node;
        }
        auto found = results.find(text);
        if (found == results.end())
            f.bail("unknown name:" + std::string(text.substr(0, 40)));
        const auto &[signature, values] = found->second;
        size_t index = 0;
        if (signature->shape == Results::Pair) {
            f.need('[');
            index = f.T[f.p].k == K_NUM ? f.T[f.p++].v : values.size();
            f.need(']');
        } else if (signature->shape == Results::Fields) {
            f.need('.');
            sv field = f.T[f.p++].s;
            while (index < values.size() && signature->results[index].name != field)
                ++index;
        }
        if (index >= values.size())
            f.bail("state-free result field");
        Node *node = f.nn(N_VAR);
        node->v = values[index];
        node->ty = f.vars[values[index]].ty;
        return node;
    }

    // a call inside an expression. false when it is an ordinary helper.
    bool call(Node *n, Val &value) {
        sv s = n->s;
        value = Val{};
        if (auto found = unit.signatures.find(s); found != unit.signatures.end()) {
            clone(n, found->second);
            return true;
        }
        if (s == unit.profiled) {
            if (n->targs.size() != 1)
                f.bail("gqr copy");
            context(n, 0, 1);
            f.op(O_CALLG).imm = f.F.sym(std::string(s) + (n->targs[0] ? "_true" : "_false"));
            f.F.ops.back().sub = CALL_BODY;
            f.epoch++;
            return true;
        }
        if (unit.entries.contains(s)) {
            if (!n->targs.empty())
                f.bail("call target");
            context(n, 0, 1);
            site("named", 0, CALL_BODY);
            const int symbol = f.F.sym(std::string(s));
            Op &o = list(O_WCALL, {kContext});
            o.imm = symbol;
            o.sub = CALL_BODY;
            f.epoch++;
            return true;
        }
        if (s == "InvokeDirectCpu") {
            context(n, 0, 1);
            direct(target(n));
            return true;
        }
        if (s == "InvokeIndirectCpu" || s == "InvokeIndirectJump") {
            indirect(n, s == "InvokeIndirectJump");
            return true;
        }
        if (s == "InvokeGuestLongjmp") {
            context(n, 0, 2);
            const Node *frame = n->args[1];
            bool own = frame->k == N_UN && frame->op == '&';
            if (own)
                frame = frame->a;
            if (frame->k != N_NUM || frame->ty != (own ? T_VOID : T_PTR)) // &jump_frame or nullptr
                f.bail("jump frame use");
            u32 to = target(n);
            site("longjmp", to, CALL_REGISTRY);
            helper("fgc_longjmp", CALL_REGISTRY,
                   {kContext, word(to), slot(), own ? f.jumpReg : f.reg(f.K(T_PTR, 0))});
            return true;
        }
        if (s == "TranslatedFunctionRegistry::FindByAddressPtr") {
            if (n->args.size() != 1 || !n->targs.empty())
                f.bail("registry arguments");
            int address = f.reg(f.cast(f.ev(n->args[0]), T_U32));
            value = helper("fgc_registered", CALL_HELPER, {address}, T_PTR);
            return true;
        }
        if (s == "MemoryInline::ProbeStackGuard8") {
            if (n->args.size() != 3 || !n->targs.empty())
                f.bail("stack guard arguments");
            std::vector<Val> arguments;
            for (Node *argument : n->args)
                arguments.push_back(f.cast(f.ev(argument), T_U32));
            value = f.support(std::string(s), "", arguments, T_I32);
            return true;
        }
        if (s == "PPC_PsqLResolvedStateInline" || s == "PPC_PsqStResolvedStateInline") {
            // the address is only for a range without a pointer, like in the forms with a context
            const bool load = s == "PPC_PsqLResolvedStateInline";
            if (n->args.size() != (load ? 4u : 5u) || n->targs.size() != 2)
                f.bail("resolved psq");
            f.offset(n->args[2]); // nullptr does not need it, but it has to be one
            auto where = [&] { return f.number(f.resolvedAddress(n->args[1], n->args[2], n->args[3])); };
            const bool direct = f.directStackPsq(n->args[1]);
            const auto lane = "<" + std::to_string(n->targs[0]) + "u";
            value = quantized(n->args[0], where, load ? nullptr : n->args[4],
                              direct ? lane + ">" : lane + ", " + std::to_string(n->targs[1]) + "u, false>", direct);
            return true;
        }
        if (s == "PPC_PsqLStateInline" || s == "PPC_PsqStStateInline") {
            const bool load = s == "PPC_PsqLStateInline";
            if (n->args.size() != (load ? 2u : 3u))
                f.bail("psq arguments");
            auto where = [&] { return f.cast(f.ev(n->args[1]), T_U32); };
            value = quantized(n->args[0], where, load ? nullptr : n->args[2], std::string(n->tstr));
            return true;
        }
        // a clone has no context to name, and the ones with a known gqr do not look at it
        if (definition->stateFree && (s.starts_with("PPC_PsqLKnown") || s.starts_with("PPC_PsqStKnown")) &&
            !n->args.empty() && n->args[0]->k == N_NUM && n->args[0]->ty == T_PTR)
            n->args[0]->k = N_CTX;
        if (s == "MkwStateFreeAbiEnabled" || s == "TryInvokeResidentNativeCpu")
            f.bail("call condition");
        return false;
    }

    // the 64 bits of a guest fpr
    Val raw(Node *n) {
        Val value = f.ev(n->a);
        if (value.t != T_F64)
            f.bail("raw value");
        return f.V(T_U64, toBits(value));
    }

    // fpr.raw = value
    bool assign(Node *to, Node *from) {
        if (to->k != N_FIELD || to->s != "raw")
            return false;
        while (from->k == N_CAST && from->ty == T_U64)
            from = from->a;
        Val value;
        if (from->k == N_FIELD && from->s == "raw") {
            value = f.ev(from->a);
        } else {
            value = fromBits(f.reg(f.cast(f.ev(from), T_U64)));
        }
        if (value.t != T_F64)
            f.bail("raw value");
        if (to->a->k == N_VAR && f.vars[to->a->v].ty == T_F64)
            f.wr(int(to->a->v), value);
        else if (to->a->k == N_CTXF && to->a->s == "fpr")
            f.stctx(to->a, value);
        else
            f.bail("raw target");
        return true;
    }

  private:
    static constexpr int kContext = -2;
    enum Verdict { kOther = 2, kBase = 3 }; // BaseTranslatedCpuVerdict behind the 1 every slot starts with

    struct Result {
        const Signature *signature;
        std::vector<int> values; // variables
    };
    struct Condition {
        bool possible = true;
        std::vector<u32> active; // must still be the base game's own functions
        CallRoute route(CallRoute known) const {
            return !possible ? CALL_NEVER : active.empty() ? known : CALL_RUNTIME;
        }
    };

    Front &f;
    const Unit &unit;
    CallTraits &traits;
    const Definition *definition = nullptr;
    std::unordered_map<sv, Result> results;
    std::unordered_map<u32, int> activeSlots;
    std::map<size_t, CallSite> sites; // by token, which is source order
    size_t at = 0;
    int guardArea = -1;

    void site(sv construct, u32 to, CallRoute route) { site(at, construct, to, route); }
    void site(size_t token, sv construct, u32 to, CallRoute route) {
        if (!sites.emplace(token, CallSite{construct, to, route}).second)
            f.bail("call read twice");
    }

    Op &list(u8 code, const std::vector<int> &values) {
        int first = int(f.F.args.size());
        f.F.args.insert(f.F.args.end(), values.begin(), values.end());
        Op &o = f.op(code);
        o.args = first;
        o.nargs = int(values.size());
        return o;
    }
    int word(u32 value) { return f.reg(f.K(T_U32, value)); }
    int slot() { return -10 - f.F.sites++; }

    Val fromBits(int bits) {
        int d = f.nv(T_F64);
        Op &o = f.op(O_MOVD);
        o.a = bits;
        o.d = d;
        o.sz = 8;
        return f.V(T_F64, d);
    }
    int toBits(Val value) {
        int from = f.reg(value), d = f.nv(T_U64);
        Op &o = f.op(O_MOVR);
        o.a = from;
        o.d = d;
        o.sz = 8;
        return d;
    }
    // clones pass every value in integer registers
    int plain(Val value, Ty type) {
        value = f.cast(value, type);
        return type == T_F64 ? toBits(value) : f.reg(value);
    }

    Val helper(const std::string &name, CallRoute route, const std::vector<int> &values, Ty type = T_VOID) {
        int symbol = f.F.sym(name), d = type == T_VOID ? -1 : f.nv(type);
        Op &o = list(O_HCALL, values);
        o.imm = symbol;
        o.sub = route;
        o.d = d;
        o.sz = is64(type) ? 8 : 4;
        f.epoch++;
        return type == T_VOID ? Val{} : f.V(type, d);
    }

    // the call must name the one context this function has
    void context(const Node *n, size_t index, size_t count) {
        if (n->args.size() != count || n->args[index]->k != N_CTX || definition->stateFree)
            f.bail("call context");
        at = n->at;
    }
    u32 target(const Node *n) {
        if (n->targs.size() != 1 || n->targs[0] <= 0 || u64(n->targs[0]) > 0xffffffffu)
            f.bail("call target");
        return u32(n->targs[0]);
    }
    u32 number() {
        if (f.T[f.p].k != K_NUM || f.T[f.p].v > 0xffffffffu)
            f.bail("call number");
        return u32(f.T[f.p++].v);
    }

    void direct(u32 to) {
        auto route = traits.direct(to);
        site("direct", to, route);
        if (auto native = traits.native(to)) {
            helper("fgn_" + native->name, route, {kContext});
        } else if (auto known = traits.translated(to)) {
            int entry = f.nv(T_PTR), symbol = f.F.sym(known->symbol);
            Op &o = f.op(O_SYM);
            o.d = entry;
            o.imm = symbol;
            o.sz = 8;
            helper("fgc_known", route, {kContext, word(to), entry, word(known->mask)});
        } else {
            helper("fgc_direct", route, {kContext, word(to), slot()});
        }
    }

    void indirect(Node *n, bool jump) {
        bool cached = n->args.size() == 3;
        context(n, 1, cached ? 3 : 2);
        if (!n->targs.empty())
            f.bail("call target");
        site(jump ? "jump" : "indirect", 0, CALL_DISPATCHED);
        std::vector<int> values{f.reg(f.cast(f.ev(n->args[0]), T_U32)), kContext};
        if (cached) {
            const Node *cache = n->args[2];
            if (cache->k != N_UN || cache->op != '&' || cache->a->k != N_VAR || !f.vars[cache->a->v].site)
                f.bail("call site");
            values.push_back(-10 - f.vars[cache->a->v].arr);
        }
        helper(std::string(jump ? "fgc_indirect_jump" : "fgc_indirect_cpu") + (cached ? "_site" : ""), CALL_DISPATCHED,
               values);
    }

    // MKW_STATIC_TRANSLATED_CALL(target, entry, ctx) and the guarded form with a mask
    void fixed(bool guarded) {
        at = f.p++;
        f.need('(');
        u32 to = number();
        f.need(',');
        bool body = f.isId("MKW_TRANSLATED_BODY");
        if (body) {
            ++f.p;
            f.need('(');
        }
        if (f.T[f.p].k != K_ID)
            f.bail("call body");
        std::string entry(f.T[f.p++].s);
        if (body)
            f.need(')');
        f.need(',');
        if (!f.isId("ctx") || definition->stateFree)
            f.bail("call context");
        ++f.p;
        u32 mask = 0;
        if (guarded) {
            f.need(',');
            mask = number() & 0xffffc000u;
            if (!mask)
                f.bail("empty fpr guard");
        }
        f.need(')');
        f.need(';');

        auto route = guarded ? CALL_BODY_GUARDED : CALL_BODY;
        site(guarded ? "static_guarded" : "static", to, route);
        if (traits.options(to))
            helper("fgc_options", CALL_HELPER, {kContext, word(to)});
        if (guarded)
            guard(O_GUARD, mask);
        int symbol = f.F.sym(entry);
        Op &o = body ? f.op(O_CALLG) : list(O_WCALL, {kContext});
        o.imm = symbol;
        o.sub = route;
        f.epoch++;
        if (guarded)
            guard(O_UNGUARD, mask);
    }

    // calls do not overlap, so they share room for the largest mask
    void guard(u8 code, u32 mask) {
        if (guardArea < 0) {
            int most = 0;
            for (size_t t = definition->body; t < definition->end; ++t) {
                if (f.T[t].k != K_ID || f.T[t].s != "MKW_STATIC_TRANSLATED_GUARDED_CALL")
                    continue;
                u64 last = 0;
                for (; t < definition->end && !(f.T[t].k == K_P && f.T[t].p == ';'); ++t)
                    if (f.T[t].k == K_NUM)
                        last = f.T[t].v;
                most = std::max(most, __builtin_popcount(u32(last) & 0xffffc000u));
            }
            guardArea = (f.F.arrBytes + 15) & ~15;
            f.F.arrBytes = guardArea + most * 8;
        }
        Op &o = f.op(code);
        o.imm = mask;
        o.args = guardArea;
        o.sz = 8;
    }

    // three registers bring results back. four values only fit when they are 32 bits, the last two share one.
    static size_t resultWords(const Signature &signature) {
        const auto &fields = signature.results;
        if (fields.size() <= 3)
            return fields.size();
        if (fields.size() > 4 || fields[2].type != T_U32 || fields[3].type != T_U32)
            throw Bail{"state-free result layout"};
        return 3;
    }

    // calls a clone and returns a variable for each of its results
    std::vector<int> clone(Node *n, const Signature &signature) {
        if (n->args.size() != signature.parameters.size() || !n->targs.empty())
            f.bail("state-free arguments");
        std::vector<int> values, words;
        for (size_t i = 0; i < n->args.size(); ++i)
            values.push_back(plain(f.ev(n->args[i]), signature.parameters[i].type));
        const auto &fields = signature.results;
        const size_t count = resultWords(signature);
        const bool shared = fields.size() > count;
        auto wordType = [&](size_t i) { return fields[i].type == T_U32 && !(shared && i == 2) ? T_U32 : T_U64; };
        for (size_t i = 0; i < count; ++i)
            words.push_back(f.nv(wordType(i)));
        int symbol = f.F.sym(std::string(n->s));
        Op &o = list(O_CALLS, values);
        o.sub = CALL_STATE_FREE;
        o.imm = symbol;
        if (count) {
            o.d = words[0];
            o.sz = is64(wordType(0)) ? 8 : 4;
        }
        for (size_t i = 1; i < count; ++i) {
            Op &more = f.op(O_RES);
            more.d = words[i];
            more.sub = u8(i);
            more.sz = is64(wordType(i)) ? 8 : 4;
        }
        f.epoch++;
        std::vector<int> variables;
        for (size_t i = 0; i < fields.size(); ++i) {
            Val value = f.V(wordType(std::min(i, count - 1)), words[std::min(i, count - 1)]);
            if (i == 3)
                value = shift(S_SHR, value.v);
            variables.push_back(f.tmpVar(fields[i].type == T_F64 ? fromBits(value.v) : f.cast(value, fields[i].type)));
        }
        return variables;
    }

    Val shift(u8 kind, int value) {
        int d = f.nv(T_U64);
        Op &o = f.op(O_SH);
        o.sub = kind;
        o.a = value;
        o.imm = 32;
        o.d = d;
        o.sz = 8;
        return f.V(T_U64, d);
    }

    void result() {
        ++f.p;
        const auto &signature = definition->signature;
        std::vector<int> values;
        bool braces = signature.shape != Results::Value && signature.shape != Results::None;
        if (braces)
            f.need('{');
        for (const auto &field : signature.results) {
            if (!values.empty())
                f.need(',');
            values.push_back(plain(f.ev(f.expr()), field.type));
        }
        if (braces)
            f.need('}');
        f.need(';');
        if (resultWords(signature) < values.size()) {
            int low = f.reg(f.cast(f.V(T_U32, values[2]), T_U64)), d = f.nv(T_U64);
            int high = shift(S_SHL, f.reg(f.cast(f.V(T_U32, values[3]), T_U64))).v;
            Op &o = f.op(O_ALU);
            o.sub = A_OR;
            o.a = low;
            o.b = high;
            o.d = d;
            o.sz = 8;
            values[2] = d;
            values.pop_back();
        }
        Op &o = f.op(O_RET);
        int *words[] = {&o.a, &o.b, &o.c};
        for (size_t i = 0; i < values.size(); ++i)
            *words[i] = values[i];
    }

    // terms joined with &&. the ones known now leave only the targets a pack can replace.
    Condition conjunction() {
        Condition all;
        do {
            bool negated = f.eat('!');
            sv word = f.T[f.p].s;
            if (f.T[f.p++].k != K_ID)
                f.bail("call condition");
            bool value;
            if (word == "MkwStateFreeAbiEnabled" || word == "HasRuntimeCallOptions") {
                f.need('(');
                u32 to = number();
                f.need(')');
                traits.ask(to);
                value = word == "MkwStateFreeAbiEnabled" || traits.options(to);
            } else {
                f.need('<');
                u32 to = number();
                f.need('>');
                traits.ask(to);
                if (word == "IsBaseTranslatedCpuTargetActive") {
                    f.need('(');
                    f.need(')');
                    if (negated)
                        f.bail("call condition");
                    if (std::find(all.active.begin(), all.active.end(), to) == all.active.end())
                        all.active.push_back(to);
                    continue;
                }
                f.need(':');
                f.need(':');
                value = trait(word, to, f.T[f.p++].s);
            }
            all.possible &= value != negated;
        } while (f.eat(P2('&', '&')));
        return all;
    }

    bool trait(sv type, u32 to, sv member) {
        auto known = traits.translated(to);
        auto native = traits.native(to);
        if (type == "KnownTranslatedCpuCall") {
            if (member == "kAvailable")
                return known;
            if (member == "kMustRemainDynamicallyDispatchable")
                return !known;
            if (member == "kNonvolatileFprWriteMask") {
                f.need(P2('=', '='));
                return number() == (known ? known->mask : 0xffffc000u);
            }
        } else if (member == "kAvailable") {
            if (type == "KnownNativeCpuCall")
                return native && native->info->kind == NativeKind::Cpu;
            if (type == "KnownTypedNativeCpuCall")
                return native && native->info->kind == NativeKind::Typed;
        }
        f.bail("call condition:" + std::string(type) + "::" + std::string(member));
    }

    void compare(int value, int expected, int cc, int to, bool cold = false, int size = 4) {
        Op &o = f.op(O_BR);
        o.a = value;
        o.imm = expected;
        o.sub = u8(cc);
        o.lab = to;
        o.sz = u8(size);
        o.fl = u8(F_IMMB | (cold ? F_COLDBR : 0));
    }

    void compareSlot(int index, Verdict expected, int cc, int to, bool cold) {
        Op &o = f.op(O_BSLOT);
        o.args = index;
        o.imm = expected;
        o.sub = u8(cc);
        o.lab = to;
        o.fl = u8(cold ? F_COLDBR : 0);
    }

    // goes to slow unless the target is still the base game's function, which never changes once known
    void active(u32 to, int slow) {
        auto [found, added] = activeSlots.try_emplace(to, f.F.sites);
        f.F.sites += added;
        int index = found->second, lookup = f.lab(), known = f.lab();
        compareSlot(index, kBase, C_NE, lookup, true);
        int first = int(f.F.ops.size());
        f.label(lookup);
        compareSlot(index, kOther, C_E, slow, false);
        Val base = helper("fgc_active", CALL_HELPER, {word(to), -10 - index}, T_U32);
        compare(base.v, 0, C_E, slow);
        f.jmp(known);
        f.coldRange.push_back({first, int(f.F.ops.size())});
        f.label(known);
    }

    // the statement at the cursor, outside the hot path
    void cold(int entry, int exit) {
        f.jmp(exit);
        int first = int(f.F.ops.size());
        f.label(entry);
        f.stmt();
        f.jmp(exit);
        f.coldRange.push_back({first, int(f.F.ops.size())});
        f.label(exit);
    }

    void otherwise() {
        if (!f.isId("else"))
            f.bail("call fallback");
        ++f.p;
    }

    void stateFreeCondition() {
        at = f.p;
        f.p += 2;
        u32 to = u32(f.T[f.p + 2].v);
        auto condition = conjunction();
        f.need(')');
        f.attr();
        site("statefree", to, condition.route(CALL_STATE_FREE));
        if (!condition.possible) {
            f.skipStmt();
            otherwise();
            f.stmt();
            return;
        }
        int slow = f.lab(), end = f.lab();
        for (u32 target : condition.active)
            active(target, slow);
        f.stmt();
        otherwise();
        if (condition.active.empty())
            f.skipStmt();
        else
            cold(slow, end);
    }

    // if (const int32_t guard = <condition> ? <probe> : 0) {the callee's short path} else {the call}
    void returnGuard() {
        at = f.p;
        f.p += 3;
        if (!f.isId("int32_t") || f.T[f.p + 1].k != K_ID)
            f.bail("return guard");
        sv name = f.T[f.p + 1].s;
        f.p += 2;
        f.need('=');
        u32 to = f.T[f.p + 2].k == K_NUM ? u32(f.T[f.p + 2].v) : 0;
        auto condition = conjunction();
        f.need('?');
        Node *probe = f.expr();
        f.need(':');
        if (number() != 0)
            f.bail("return guard");
        f.need(')');
        f.attr();
        site("return_guard", to, condition.possible ? CALL_RUNTIME : CALL_NEVER);
        int slow = f.lab(), end = f.lab();
        if (condition.possible)
            for (u32 target : condition.active)
                active(target, slow);
        Val value = f.K(T_I32, 0);
        auto read = [&] { value = f.cast(f.ev(probe), T_I32); };
        if (condition.possible) {
            read();
        } else {
            f.unreachable(read);
            value = f.K(T_I32, 0);
        }
        size_t outer = f.scope.size();
        int variable = f.decl(name, T_I32);
        f.wr(variable, value);
        if (condition.possible) {
            compare(f.reg(f.rd(variable)), 0, C_E, slow, true);
            f.stmt();
        } else {
            f.skipStmt();
        }
        f.leave(outer);
        otherwise();
        if (condition.possible)
            cold(slow, end);
        else
            f.stmt();
    }

    // if (!TryInvokeResidentNativeCpu<target>(&r3 or nullptr, arguments...)) {the call}
    void resident() {
        at = f.p;
        f.p += 2;
        Node *n = f.expr();
        f.need(')');
        f.attr();
        if (n->k != N_UN || n->op != '!' || n->a->k != N_CALL || n->a->args.empty())
            f.bail("resident call");
        n = n->a;
        u32 to = target(n);
        Node *out = n->args[0];
        bool wanted = out->k == N_UN && out->op == '&';
        if (wanted ? out->a->k != N_VAR || f.vars[out->a->v].ty != T_U32 : out->k != N_NUM || out->ty != T_PTR)
            f.bail("resident result");
        auto native = traits.native(to);
        bool possible = native && native->info->pure && !traits.options(to) && native->info->result == wanted &&
                        native->info->arguments == n->args.size() - 1;
        bool declines = possible && native->info->interrupts;
        site("resident", to, !possible ? CALL_NEVER : declines ? CALL_RUNTIME : CALL_NATIVE_PURE);
        std::vector<int> values;
        auto read = [&] {
            for (size_t i = 1; i < n->args.size(); ++i)
                values.push_back(f.reg(f.cast(f.ev(n->args[i]), T_U32)));
        };
        if (!possible) {
            f.unreachable(read);
            f.stmt();
        } else {
            read();
            Val value = helper("fgr_" + native->name, CALL_NATIVE_PURE, values, T_I64);
            int slow = f.lab(), end = f.lab();
            if (declines)
                compare(value.v, -1, C_E, slow, true, 8);
            if (wanted)
                f.wr(int(out->a->v), f.cast(value, T_U32));
            if (declines)
                cold(slow, end);
            else
                f.skipStmt();
        }
        if (f.isId("else"))
            f.bail("resident else");
    }

    // a clone gets the gqr as a value. a load has no source.
    template <class Where>
    Val quantized(Node *gqr, Where where, Node *source, const std::string &targs, bool direct = false) {
        std::vector<Val> values{f.cast(f.ev(gqr), T_U32), where()};
        if (!source)
            return f.support(direct ? "FgPsqLResolved" : "PPC_PsqLStateInline", targs, values, T_F64);
        values.push_back(f.storeValue(source, values[0]));
        return f.support(direct ? "FgPsqStResolved" : "PPC_PsqStStateInline", targs, values, T_VOID);
    }
};
