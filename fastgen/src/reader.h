// reads the translator's c++ dialect and lowers it to ops, one definition at a time.
// reader_lexer.h    tokens
// reader_syntax.h   expressions and names
// reader_values.h   numbers, tests and branches
// reader_memory.h   guest memory and ranges
// reader_helpers.h  the runtime's helpers
// calls_unit.h      what a piece of output consists of
// calls_reader.h    everything that leaves the function
// this file         statements
#pragma once
#include "calls.h"
#include "reader_helpers.h"

#include "calls_unit.h"

#include "calls_reader.h"

struct Front : Helpers {
    CallReader<Front> calls;

    Front(Func &function, const std::vector<Tok> &tokens, const Unit &unit, CallTraits &traits)
        : Helpers(function, tokens), calls(*this, unit, traits) {}

    Node *outsideName(sv text) override { return calls.name(text); }
    Val raw(Node *n) override { return calls.raw(n); }
    bool leaves(Node *n, Val &value) override { return calls.call(n, value); }

    // on an error p is the token it is about
    void function(const Definition &definition) {
        p = definition.body;
        F.reset();
        calls.begin(definition);
        need('{');
        F.jump = jumpFrame = isId("GuestJumpFrame");
        if (jumpFrame)
            landingFrame();
        else {
            statements();
            op(O_RET);
        }
        if (p != definition.end)
            bail("code after the function");
        for (const auto &[name, known] : labels)
            if (!known.placed) {
                p = known.token;
                bail("missing label" + quote(name));
            }
        calls.finish();
        moveCold();
    }

    // ---- statements, also for calls
    void stmt() {
        const size_t start = p;
        try {
            lower();
        } catch (...) { // a statement is read before it is lowered, so p can be behind it
            if (!std::exchange(located, true))
                p = start;
            throw;
        }
    }
    // the next one can not run
    void skipStmt() {
        unreachable([&] { stmt(); });
    }
    enum Hint { H_NONE, H_LIKELY, H_UNLIKELY };
    Hint attr() {
        Hint hint = H_NONE;
        while (eat(P2('[', '['))) {
            const sv what = name();
            if (what == "likely")
                hint = H_LIKELY;
            else if (what == "unlikely")
                hint = H_UNLIKELY;
            else if (what != "maybe_unused")
                bail("attribute" + quote(what));
            need(P2(']', ']'));
        }
        return hint;
    }

  private:
    bool located = false; // p is where the error is
    void lower() {
        np = 0;
        attr();
        if (isP('{')) {
            p++;
            scoped([&] { statements(); });
            return;
        }
        if (eat(';'))
            return;
        if (T[p].k != K_ID)
            bail("statement starts with" + quote(T[p].s));
        if (calls.statement())
            return;
        const sv first = T[p].s;
        if (first == "if")
            ifStmt();
        else if (first == "switch")
            switchStmt();
        else if (first == "goto") {
            p++;
            const int target = labelOf(p).number;
            name();
            need(';');
            jmp(target);
        } else if (first == "break") {
            if (breaks.empty())
                bail("break outside of a switch");
            p++;
            need(';');
            jmp(breaks.back());
        } else if (first == "static") {
            p++;
            expect("IndirectDispatchSite");
            Var &v = vars[decl(name(), T_PTR)];
            v.site = true;
            v.arr = F.sites++;
            need(';');
        } else if (first == "volatile") {
            // a saved link register. nothing else can see the variable, so it is like any other
            p++;
            if (!isId("uint32_t") || peek(1).k != K_ID || !isP('=', 2))
                bail("volatile variable");
            declaration();
        } else if (isP(':', 1) && first != "case" && first != "default") {
            Label &label = labelOf(p);
            if (label.placed)
                bail("label is there twice:" + quote(first));
            label.placed = true;
            userLabels++;
            p += 2;
            this->label(label.number);
        } else {
            const bool constant = isId("const");
            p += constant;
            if (isId("auto"))
                group();
            else if (tyOf(T[p].s) != T_VOID && (peek(1).k == K_ID || isP('*', 1)))
                declaration();
            else if (constant)
                bail("declaration of" + quote(T[p].s));
            else
                expression();
        }
    }

    struct Label {
        int number;
        size_t token; // where it was seen first
        bool placed = false;
    };
    std::unordered_map<sv, Label> labels;
    std::vector<int> breaks; // ends of the switches around this

    Label &labelOf(size_t token) {
        if (T[token].k != K_ID)
            bail("expected a label, found" + quote(T[token].s));
        auto [found, added] = labels.try_emplace(T[token].s, Label{F.nlab, token});
        F.nlab += added;
        return found->second;
    }
    template <class Read> void scoped(Read read) {
        const size_t mark = scope.size(), outer = std::exchange(blockStart, mark);
        read();
        leave(mark);
        blockStart = outer;
    }
    // up to and with the closing brace
    void statements() {
        while (!eat('}')) {
            if (T[p].k == K_END)
                bail("missing '}'");
            stmt();
        }
    }

    // a function that calls setjmp. every landing starts it again at the top
    void landingFrame() {
        auto words = [&](std::initializer_list<sv> texts) {
            for (sv text : texts) {
                if (T[p].s != text)
                    bail("expected" + quote(text) + " around the landing of a jump");
                p++;
            }
        };
        words({"GuestJumpFrame", "jump_frame", ";"});
        const int entry = lab();
        labels.try_emplace("guest_jump_entry", Label{entry, p, true}); // a longjmp into this frame goes there itself
        words({"guest_jump_entry", ":", "try", "{"});
        jumpReg = nv(T_PTR, true);
        op(O_PARAM).d = jumpReg;
        label(entry);
        scoped([&] { statements(); });
        jmp(entry);
        words({"catch", "(", "const", "GuestJump", "&", "jump", ")", "{", "jump_frame", ".", "Land", "(", "jump", ",",
               "ctx", ")", ";", "}", "goto", "guest_jump_entry", ";", "}"});
    }

    // ---- declarations. a variable without a value starts as zero, so nothing depends on old registers
    void declaration() {
        const Ty type = tyOf(name());
        if (eat('*')) {
            p += isId("const");
            const sv text = name();
            if (type != T_U8)
                bail("pointer" + quote(text));
            Node *value = eat('=') ? expr() : nullptr;
            need(';');
            const int index = declareRange(text);
            if (value && !(value->k == N_NUM && value->ty == T_PTR))
                resolve(index, value);
            return;
        }
        const sv text = name();
        if (eat('[')) {
            const i64 count = literal(expr(), "size of an array");
            need(']');
            array(text, type, count);
            return;
        }
        Node *value = nullptr;
        if (eat('='))
            value = expr();
        else if (eat('{') && !eat('}')) {
            value = expr();
            need('}');
        }
        need(';');
        const Val x = value ? ev(value) : Val{type, true};
        wr(decl(text, type), x);
    }
    void array(sv text, Ty type, i64 count) {
        const int size = bytes(type);
        if (isF(type) || size > 4 || count <= 0 || count > 4096)
            bail("array" + quote(text));
        const bool cleared = eat('{');
        if (cleared)
            need('}');
        need(';');
        const int index = decl(text, type), at = local(int(count) * size);
        Var &v = vars[index];
        v.arr = at;
        v.arrn = size;
        v.count = int(count);
        for (int i = 0; cleared && i < v.count * size; i += 8)
            storeLocal(at + i, K(T_U64, 0));
    }
    // const auto name = a helper that returns several words
    void group() {
        p++;
        const sv text = name();
        need('=');
        Node *n = expr();
        need(';');
        if (isCall(n, "MemoryInline::ReadResolvedPair32") || isCall(n, "MemoryInline::ReadResolvedPair16"))
            declarePair(text, n);
        else if (isCall(n, "MemoryInline::ReadStackGprs"))
            declareWords(text, n);
        else
            bail("value of" + quote(text));
    }
    void expression() {
        Node *left = post(unary());
        if (!eat('=')) {
            if (left->k != N_CALL)
                bail("expected an assignment or a call");
            need(';');
            ev(left);
            return;
        }
        Node *right = expr();
        need(';');
        if (calls.assign(left, right))
            return;
        if (left->k == N_VAR && vars[left->v].range)
            resolve(int(left->v), right);
        else
            assign(left, ev(right));
    }

    // ---- conditions
    void otherwise() {
        expect("else");
        stmt();
    }
    // the next statement, away from the code that usually runs. missing = range without a pointer there
    void aside(int entry, int exit, int missing = -1) {
        const int first = int(F.ops.size());
        label(entry);
        if (missing >= 0)
            learn(missing, true);
        stmt();
        jmp(exit);
        coldRange.push_back({first, int(F.ops.size())});
        epoch++;
    }
    void ifStmt() {
        if (calls.condition())
            return;
        p++;
        p += isId("constexpr");
        need('(');
        if (isId("auto")) {
            pairedStores();
            return;
        }
        Node *condition = expr();
        need(')');
        const Hint hint = attr();

        bool straight = true;
        Node *bare = peeled(condition, straight);
        Node *write = isPairWrite(bare);
        std::optional<bool> decided;
        if (write && write->args.size() == 3 && rangeOf(write->args[0]) && sure(*rangeOf(write->args[0]))) {
            branch(write, false, -1); // always stores and never jumps
            decided = straight;
        } else if (auto known = constant(condition))
            decided = known->imm != 0;
        if (decided) {
            *decided ? stmt() : skipStmt();
            if (isId("else")) {
                p++;
                *decided ? skipStmt() : stmt();
            }
            return;
        }

        // one side only runs when this range has no pointer
        const int range = testedRange(bare), missingThen = straight ? -1 : range, missingElse = straight ? range : -1;

        // if (condition) goto label
        const int braces = isP('{');
        if (isId("goto", braces) && isP(';', braces + 2) && (!braces || isP('}', 4)) && !isId("else", 3 + 2 * braces)) {
            branch(condition, true, labelOf(p + braces + 1).number);
            p += size_t(3 + 2 * braces);
            return;
        }
        if (hint == H_UNLIKELY || write) {
            const int entry = lab(), end = lab();
            branch(condition, true, entry, F_COLDBR);
            aside(entry, end, missingThen);
            if (isId("else"))
                otherwise();
            label(end);
            return;
        }
        const bool likely = hint == H_LIKELY || isValid(bare);
        const int no = lab();
        branch(condition, false, no, likely ? F_COLDBR : 0);
        stmt();
        if (!isId("else")) {
            label(no);
            return;
        }
        const int end = lab();
        jmp(end);
        p++;
        if (likely)
            aside(no, end, missingElse);
        else {
            label(no);
            if (missingElse >= 0)
                learn(missingElse, true);
            stmt();
        }
        label(end);
    }
    // if (auto* name = ResolvePsqPairHostD<d>(address); name [&& range]) {saves} else {one by one}
    void pairedStores() {
        expect("auto");
        need('*');
        const sv text = name();
        need('=');
        Node *n = expr();
        need(';');
        if (!isCall(n, "MemoryInline::ResolvePsqPairHostD"))
            bail("value of" + quote(text));
        arguments(n, 1, 1);
        const i64 displacement = n->targs[0];
        if (displacement < -32768 || displacement > 32767 - 7)
            bail("displacement of paired stores");
        const Addr at = address(n->args[0]);
        // everything a displacement can reach from the base has to be fine, not only these pairs
        const Addr window = plus(at, -displacement);
        const int slow = lab(), end = lab();
        Op &check = op(O_BR);
        check.sub = 99;
        check.a = window.base;
        check.imm = window.disp;
        check.lab = slow;
        check.fl = F_COLDBR;
        scoped([&] {
            const int index = declarePairs(text, at);
            Node *condition = expr(), *pairs = isLogic(condition) ? condition->a : condition;
            need(')');
            if (pairs->k != N_VAR || pairs->v != index || (isLogic(condition) && condition->op != P2('&', '&')))
                bail("condition of paired stores");
            branch(condition, false, slow, F_COLDBR);
            attr();
            const int before = std::exchange(frozen, at.base);
            stmt();
            frozen = before;
        });
        jmp(end);
        expect("else");
        aside(slow, end);
        label(end);
    }
    void switchStmt() {
        p++;
        need('(');
        Node *n = expr();
        need(')');
        const int value = reg(cast(integer(ev(n)), T_U32));
        need('{');
        std::vector<std::pair<u32, int>> cases;
        std::unordered_map<size_t, int> places;
        const int end = lab();
        int other = end;
        for (size_t at = p, depth = 1; depth; at++) {
            const Tok &t = T[at];
            if (t.k == K_END)
                bail("missing '}'");
            if (t.k == K_P)
                depth += (t.p == '{') - (t.p == '}');
            if (depth != 1 || t.k != K_ID || (t.s != "case" && t.s != "default"))
                continue;
            const int target = places[at] = lab();
            if (t.s == "default") {
                if (std::exchange(other, target) != end)
                    bail("a switch with two defaults");
                continue;
            }
            if (T[at + 1].k != K_NUM || T[at + 1].v > 0xffffffffu)
                bail("case" + quote(T[at + 1].s));
            cases.push_back({u32(T[at + 1].v), target});
        }
        std::sort(cases.begin(), cases.end());
        if (std::adjacent_find(cases.begin(), cases.end(), [](auto &a, auto &b) { return a.first == b.first; }) !=
            cases.end())
            bail("a case that is there twice");
        search(value, cases, 0, cases.size(), other);
        breaks.push_back(end);
        scoped([&] {
            while (!eat('}')) {
                if (auto place = places.find(p); place != places.end()) {
                    p += T[p].s == "case" ? 2 : 1;
                    need(':');
                    label(place->second);
                } else
                    stmt();
            }
        });
        breaks.pop_back();
        label(end);
    }
    void search(int value, const std::vector<std::pair<u32, int>> &cases, size_t from, size_t to, int other) {
        auto against = [&](u32 number, int condition, int target) {
            Op &o = op(O_BR);
            o.a = value;
            o.imm = int32_t(number);
            o.fl = F_IMMB;
            o.sub = u8(condition);
            o.lab = target;
        };
        if (to - from <= 3) {
            for (; from < to; from++)
                against(cases[from].first, C_E, cases[from].second);
            jmp(other);
            return;
        }
        const size_t middle = (from + to) / 2;
        const int high = lab();
        against(cases[middle].first, C_AE, high);
        search(value, cases, from, middle, other);
        op(O_LABEL).lab = high;
        search(value, cases, middle, to, other);
    }

    // every range ends with a jump. one inside another moves behind it, so code never runs into it
    void moveCold() {
        const int count = int(F.ops.size());
        F.warmEnd = count;
        if (coldRange.empty())
            return;
        std::sort(coldRange.begin(), coldRange.end(),
                  [](auto &a, auto &b) { return a.first != b.first ? a.first < b.first : a.second > b.second; });
        std::vector<int> owner(count), order(count);
        for (size_t i = 0; i < coldRange.size(); i++)
            std::fill(owner.begin() + coldRange[i].first, owner.begin() + coldRange[i].second, int(i) + 1);
        for (int i = 0; i < count; i++)
            order[i] = i;
        std::stable_sort(order.begin(), order.end(), [&](int a, int b) { return owner[a] < owner[b]; });
        F.warmEnd = int(std::count(owner.begin(), owner.end(), 0));
        std::vector<Op> moved;
        moved.reserve(count);
        for (int i : order)
            moved.push_back(F.ops[i]);
        F.ops.swap(moved);
    }
};
