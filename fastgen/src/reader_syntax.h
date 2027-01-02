// expressions as trees, and the names they can use. part of reader.h
#pragma once
#include "reader_lexer.h"
#include <deque>

enum Nk : u8 { N_NUM, N_FNUM, N_STR, N_VAR, N_CTX, N_CTXF, N_CALL, N_CAST, N_BIN, N_UN, N_COND, N_IDX, N_LIST, N_FIELD };
struct Node {
    Nk k;
    Ty ty;
    u16 op;
    sv s;
    i64 v;
    Node *a, *b, *c;
    std::vector<Node *> args;
    std::vector<i64> targs;
    sv tstr;       // the template arguments as written
    size_t at = 0; // token of a call's name
};

// what a uint8_t* stands for. a stack range and a range that is only read are kept as their guest address,
// which also tells if the c++ has a pointer: it has none when they run past the end of the address space
enum RangeKind : u8 {
    R_NONE, // no range
    R_OPEN, // declared, resolved later
    R_STACK,
    R_HOST, // host pointer of a range that is written, null when device registers are close
    R_READ,
    R_PAIRS // address of paired stores that passed the window check
};

struct Var {
    sv name;
    Ty ty = T_VOID;
    int vreg = -1;
    // the value while it is known
    int constAt = -1;
    i64 constant = 0;
    // arrays and call sites
    int arr = -1, arrn = 0, count = 0; // offset, element size and number of elements
    bool site = false;
    // ranges
    u8 range = R_NONE;
    int validAt = -1;     // while it is known if there is a pointer
    bool missing = false; // then there is none
    bool fits = false;    // there always is one
    i64 length = 0;       // of a range that is kept as an address
    i64 disp = 0;     // R_PAIRS: added to the register
    // registers of words that were read at once
    std::vector<int> words;
    sv shape;        // "words" or "pair"
    int source = -1; // the range a pair came from
};

// reading and naming. what a name means outside of the variables is up to the calls
struct Syntax {
    Func &F;
    const std::vector<Tok> &T;
    size_t p = 0;
    std::vector<Var> vars;
    std::unordered_map<sv, int> vix;
    std::vector<std::pair<sv, int>> scope; // names of the open blocks with what they hid
    size_t blockStart = 0;
    bool jumpFrame = false;

    Syntax(Func &function, const std::vector<Tok> &tokens) : F(function), T(tokens) {}
    virtual ~Syntax() = default;
    virtual Node *outsideName(sv text) = 0;
    virtual Node *plainer(Node *n) { return n; } // a call that is easier to read as an expression

    [[noreturn]] void bail(const std::string &what) const { throw Bail{what}; }
    static std::string quote(sv text) { return " '" + std::string(text.substr(0, 60)) + "'"; }

    // ---- tokens. the last one is K_END, which nothing steps over
    const Tok &peek(size_t ahead) const { return T[std::min(p + ahead, T.size() - 1)]; }
    bool isP(u16 c, int ahead = 0) const { return peek(ahead).k == K_P && peek(ahead).p == c; }
    bool isId(sv s, int ahead = 0) const { return peek(ahead).k == K_ID && peek(ahead).s == s; }
    void need(u16 c) {
        if (!isP(c))
            bail("expected" + quote(spell(c)) + ", found" + quote(T[p].s));
        p++;
    }
    static std::string spell(u16 c) { return c > 0xff ? std::string{char(c), char(c >> 8)} : std::string(1, char(c)); }
    bool eat(u16 c) {
        const bool found = isP(c);
        p += found;
        return found;
    }
    void expect(sv text) {
        if (!isId(text))
            bail("expected" + quote(text) + ", found" + quote(T[p].s));
        p++;
    }
    sv name() {
        if (T[p].k != K_ID)
            bail("expected a name, found" + quote(T[p].s));
        return T[p++].s;
    }

    // ---- names
    int decl(sv text, Ty type) {
        auto known = vix.find(text);
        if (known != vix.end())
            for (size_t i = blockStart; i < scope.size(); i++)
                if (scope[i].first == text)
                    bail("declared twice:" + quote(text));
        const int index = int(vars.size());
        Var v;
        v.name = text;
        v.ty = type;
        F.vr.push_back({u8(isF(type)), widthOf(type), true});
        v.vreg = int(F.vr.size()) - 1;
        vars.push_back(std::move(v));
        scope.push_back({text, known == vix.end() ? -1 : known->second});
        vix[text] = index;
        return index;
    }
    void leave(size_t mark) {
        for (; scope.size() > mark; scope.pop_back()) {
            auto [text, hidden] = scope.back();
            if (hidden < 0)
                vix.erase(text);
            else
                vix[text] = hidden;
        }
    }
    static u8 widthOf(Ty t) { return t == T_PAIR || t == T_F64 || t == T_EXT || is64(t) ? 8 : 4; }

    static Ty tyOf(sv s) {
        static const std::unordered_map<sv, Ty> types = {
            {"uint32_t", T_U32}, {"int32_t", T_I32},    {"int", T_I32},     {"uint64_t", T_U64}, {"int64_t", T_I64},
            {"uint8_t", T_U8},   {"int8_t", T_I8},      {"uint16_t", T_U16}, {"int16_t", T_I16}, {"float", T_F32},
            {"double", T_F64},   {"PPC_FPR", T_F64},    {"bool", T_BOOL},   {"PpcPairVec", T_PAIR},
            {"PpcExtendedPs1", T_EXT}};
        auto found = types.find(s);
        return found == types.end() ? T_VOID : found->second;
    }

    // ---- trees. they live until the next statement
    std::deque<Node> pool;
    size_t np = 0;
    Node *nn(Nk kind) {
        if (np == pool.size())
            pool.emplace_back();
        Node *n = &pool[np++];
        n->k = kind;
        n->ty = T_VOID;
        n->op = 0;
        n->s = n->tstr = sv();
        n->v = 0;
        n->a = n->b = n->c = nullptr;
        n->args.clear();
        n->targs.clear();
        n->at = p;
        return n;
    }
    Node *number(Ty type, i64 value) {
        Node *n = nn(N_NUM);
        n->ty = type;
        n->v = value;
        return n;
    }
    static bool isCall(const Node *n, sv text) { return n->k == N_CALL && n->s == text; }

    static int prec(u16 o) {
        switch (o) {
        case '*':
        case '/':
        case '%':
            return 10;
        case '+':
        case '-':
            return 9;
        case P2('<', '<'):
        case P2('>', '>'):
            return 8;
        case '<':
        case '>':
        case P2('<', '='):
        case P2('>', '='):
            return 7;
        case P2('=', '='):
        case P2('!', '='):
            return 6;
        case '&':
            return 5;
        case '^':
            return 4;
        case '|':
            return 3;
        case P2('&', '&'):
            return 2;
        case P2('|', '|'):
            return 1;
        }
        return 0;
    }
    Node *expr() {
        Node *condition = bin(1);
        if (!eat('?'))
            return condition;
        Node *n = nn(N_COND);
        n->a = condition;
        n->b = expr();
        need(':');
        n->c = expr();
        return n;
    }
    Node *bin(int level) {
        Node *left = unary();
        for (;;) {
            const int q = T[p].k == K_P ? prec(T[p].p) : 0;
            if (!q || q < level)
                return left;
            Node *n = nn(N_BIN);
            n->op = T[p++].p;
            n->a = left;
            n->b = bin(q + 1);
            left = n;
        }
    }
    Node *unary() {
        if (!isP('-') && !isP('~') && !isP('!') && !isP('&'))
            return post(prim());
        Node *n = nn(N_UN);
        n->op = T[p++].p;
        n->a = unary();
        return n;
    }
    std::vector<Node *> list(u16 close) {
        std::vector<Node *> all;
        if (!isP(close))
            do
                all.push_back(expr());
            while (eat(','));
        need(close);
        return all;
    }
    Node *post(Node *n) {
        for (;;) {
            if (eat('.')) {
                const sv field = name();
                const bool fpr = (n->k == N_VAR && n->ty == T_F64) || (n->k == N_CTXF && n->s == "fpr");
                if (field == "d" && fpr)
                    continue;
                if (eat('(')) { // members of PpcExtendedPs1
                    Node *m = nn(N_CALL);
                    m->s = field == "Value"             ? "PpcExtendedPs1.Value"
                           : field == "ReciprocalInput" ? "PpcExtendedPs1.ReciprocalInput"
                           : field == "RsqrteInput"     ? "PpcExtendedPs1.RsqrteInput"
                                                        : "";
                    if (m->s.empty() || !(isCall(n, "PpcExtendedPs1") || (n->k == N_VAR && n->ty == T_EXT)))
                        bail("member" + quote(field));
                    need(')');
                    m->args = {n};
                    n = m;
                    continue;
                }
                Node *m = nn(N_FIELD);
                m->a = n;
                m->s = field;
                n = m;
            } else if (eat('[')) {
                Node *m = nn(N_IDX);
                m->a = n;
                m->b = expr();
                need(']');
                n = m;
            } else
                return n;
        }
    }
    Node *prim() {
        const size_t start = p;
        const Tok &t = T[p];
        switch (t.k) {
        case K_NUM:
            p++;
            return number(t.tight & NUM_LONG       ? (t.tight & NUM_UNSIGNED ? T_U64 : T_I64)
                          : t.tight & NUM_UNSIGNED ? (t.v >> 32 ? T_U64 : T_U32)
                          : t.v <= 0x7fffffff      ? T_I32
                          : t.v <= 0xffffffff && t.s.starts_with("0x") ? T_U32
                                                                       : T_I64,
                          i64(t.v));
        case K_FNUM: {
            p++;
            Node *n = nn(N_FNUM);
            n->ty = t.tight & NUM_FLOAT ? T_F32 : T_F64;
            n->v = i64(t.v);
            return n;
        }
        case K_STR: {
            p++;
            Node *n = nn(N_STR);
            n->s = t.s.substr(1, t.s.size() - 2);
            return n;
        }
        case K_ID:
            break;
        default:
            if (eat('(')) {
                Node *n = expr();
                need(')');
                return n;
            }
            if (eat('{')) {
                Node *n = nn(N_LIST);
                n->args = list('}');
                return n;
            }
            bail("expression starts with" + quote(t.s));
        }
        p++;
        if (t.s == "static_cast") {
            Node *n = nn(N_CAST);
            need('<');
            n->ty = tyOf(T[p].s);
            if (n->ty == T_VOID)
                bail("cast to" + quote(T[p].s));
            p++;
            need('>');
            need('(');
            n->a = expr();
            need(')');
            return n;
        }
        if (t.s == "ctx")
            return context();
        if (t.s == "jump_frame")
            return landing();
        if (t.s == "nullptr")
            return number(T_PTR, 0);
        if (t.s == "true" || t.s == "false")
            return number(T_BOOL, t.s == "true");

        Node *n = nn(N_CALL);
        n->at = start;
        n->s = t.s;
        if (t.tight)
            arguments(n);
        auto known = vix.find(t.s);
        if (isP('(') || (isP('{') && known == vix.end())) {
            const bool braces = isP('{');
            p++;
            n->args = list(braces ? '}' : ')');
            return plainer(n);
        }
        if (t.tight)
            bail("template" + quote(t.s));
        if (known == vix.end())
            return outsideName(t.s);
        n->k = N_VAR;
        n->v = known->second;
        n->ty = vars[known->second].ty;
        return n;
    }
    void arguments(Node *n) {
        const char *begin = T[p].s.data();
        need('<');
        do {
            const bool negative = eat('-');
            if (T[p].k == K_NUM)
                n->targs.push_back(negative ? -i64(T[p].v) : i64(T[p].v));
            else if (!negative && (isId("true") || isId("false")))
                n->targs.push_back(isId("true"));
            else
                bail("template argument" + quote(T[p].s));
            p++;
        } while (eat(','));
        need('>');
        n->tstr = sv(begin, T[p - 1].s.data() + 1 - begin);
    }
    Node *context() {
        Node *n = nn(N_CTX);
        n->ty = T_CTX;
        if (F.stateFree)
            bail("context in a function without one");
        if (!eat(P2('-', '>')))
            return n;
        n->k = N_CTXF;
        n->s = name();
        if (n->s == "gpr" || n->s == "fpr" || n->s == "gqr") {
            need('[');
            if (T[p].k != K_NUM || T[p].v >= (n->s == "gqr" ? 8u : 32u))
                bail("register number" + quote(T[p].s));
            n->v = i64(T[p++].v);
            need(']');
        }
        n->ty = contextField(n).first;
        return n;
    }
    // type and offset. support.cpp checks the offsets against the real struct
    std::pair<Ty, int> contextField(const Node *n) const {
        static const std::unordered_map<sv, int> offsets = {
            {"gpr", 0},    {"cr", 128},  {"lr", 132},   {"ctr", 136},  {"xer", 140},  {"fpscr", 144}, {"pc", 148}, {"fpr", 152},
            {"gqr", 408},  {"hid0", 440}, {"hid1", 444}, {"hid2", 448}, {"srr0", 452}, {"srr1", 456},  {"msr", 460}};
        auto found = offsets.find(n->s);
        if (found == offsets.end())
            bail("context field" + quote(n->s));
        const bool fpr = n->s == "fpr";
        return {fpr ? T_F64 : T_U32, found->second + int(n->v) * (fpr ? 8 : 4)};
    }
    // jump_frame is only used through its members and by address
    Node *landing() {
        if (!jumpFrame)
            bail("no jump frame here");
        if (!eat('.'))
            return number(T_VOID, 0);
        Node *n = nn(N_CALL);
        const sv member = name();
        n->s = member == "TakeLanding"   ? "jump_frame.TakeLanding"
               : member == "Mark"        ? "jump_frame.Mark"
               : member == "MarkContext" ? "jump_frame.MarkContext"
                                         : "";
        if (n->s.empty())
            bail("member" + quote(member));
        need('(');
        n->args = list(')');
        return n;
    }
};
