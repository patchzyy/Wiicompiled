// reads the translator's c++ dialect and lowers it to ops
#pragma once
#include "ir.h"
#include <mutex>
#include <set>
#include <map>
struct Bail {
    std::string why;
};
enum Tk : u8 { K_ID, K_NUM, K_FNUM, K_STR, K_P, K_END };
struct Tok {
    Tk k;
    u8 tight;
    u16 p;
    sv s;
    u64 v;
}; // tight: '<' follows the identifier directly
inline constexpr u16 P2(char a, char b) {
    return u16(u8(a) | u8(b) << 8);
}

struct Lexer {
    std::vector<Tok> t;
    static bool idc(char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
    }
    void run(const char *p, const char *e) {
        t.clear();
        while (p < e) {
            char c = *p;
            if (c == ' ' || c == '\n' || c == '\r' || c == '\t') {
                p++;
                continue;
            }
            if (c == '#') {
                while (p < e && *p != '\n') {
                    if (*p == '\\' && p[1] == '\n')
                        p++;
                    p++;
                }
                continue;
            }
            if (c == '/' && p[1] == '/') {
                while (p < e && *p != '\n')
                    p++;
                continue;
            }
            if (c == '/' && p[1] == '*') {
                p += 2;
                while (p < e && !(*p == '*' && p[1] == '/'))
                    p++;
                p += 2;
                continue;
            }
            if (c >= '0' && c <= '9') {
                const char *s = p;
                u64 v = 0;
                bool f = false;
                if (c == '0' && (p[1] == 'x' || p[1] == 'X')) {
                    p += 2;
                    for (;; p++) {
                        char h = *p;
                        if (h >= '0' && h <= '9')
                            v = v * 16 + (h - '0');
                        else if (h >= 'a' && h <= 'f')
                            v = v * 16 + (h - 'a' + 10);
                        else if (h >= 'A' && h <= 'F')
                            v = v * 16 + (h - 'A' + 10);
                        else
                            break;
                    }
                } else {
                    for (; *p >= '0' && *p <= '9'; p++)
                        v = v * 10 + (*p - '0');
                    if (*p == '.') {
                        f = true;
                        p++;
                        while (idc(*p))
                            p++;
                    }
                }
                bool u = false, l = false;
                while (idc(*p)) {
                    if (*p == 'u' || *p == 'U')
                        u = true;
                    if (*p == 'l' || *p == 'L')
                        l = true;
                    p++;
                }
                t.push_back({f ? K_FNUM : K_NUM, u8((u ? 1 : 0) | (l ? 2 : 0)), 0, sv(s, p - s), v});
                continue;
            }
            if (idc(c)) {
                const char *s = p;
                while (idc(*p) || (*p == ':' && p[1] == ':' && ++p))
                    p++;
                t.push_back({K_ID, u8(*p == '<'), 0, sv(s, p - s), 0});
                continue;
            }
            if (c == '"') {
                const char *s = p++;
                while (*p != '"') {
                    if (*p == '\\')
                        p++;
                    p++;
                }
                p++;
                t.push_back({K_STR, 0, 0, sv(s, p - s), 0});
                continue;
            }
            u16 two = P2(c, p[1]);
            if (two == P2('=', '=') || two == P2('!', '=') || two == P2('<', '=') || two == P2('>', '=') ||
                two == P2('<', '<') || two == P2('>', '>') || two == P2('&', '&') || two == P2('|', '|') ||
                two == P2('-', '>') || two == P2('[', '[') || two == P2(']', ']')) {
                if (two == P2(']', ']') && false) {
                }
                t.push_back({K_P, 0, two, sv(p, 2), 0});
                p += 2;
                continue;
            }
            t.push_back({K_P, 0, u16(u8(c)), sv(p, 1), 0});
            p++;
        }
        t.push_back({K_END, 0, 0, sv(), 0});
    }
};

enum Nk : u8 { N_NUM, N_FNUM, N_VAR, N_CTX, N_CTXF, N_CALL, N_CAST, N_BIN, N_UN, N_COND, N_IDX, N_LIST, N_FIELD };
struct Node {
    Nk k;
    Ty ty;
    u16 op;
    sv s;
    i64 v;
    Node *a, *b, *c;
    std::vector<Node *> args;
    std::vector<i64> targs;
    sv tstr;
};

struct Val {
    Ty t = T_VOID;
    bool k = false;
    int v = -1;
    i64 imm = 0;
};
struct Addr {
    int base = -1;
    i64 disp = 0;
};
struct Var {
    sv name;
    Ty ty;
    int vreg = -1;
    int arr = -1;
    int arrn = 0;
    bool site = false;
    u8 range = 0;
    bool ext = false;
}; // range: 1 = stack, always valid
struct VReg {
    u8 fp;
    u8 sz;
    bool var;
    bool known = false;
    i64 kv = 0;
    int kblk = -1;
};
struct Call {
    std::string sym;
};

// helpers compiled once by clang, shared by all shards
struct Support {
    std::mutex m;
    std::map<std::string, std::string> f;
    std::set<std::string> blocked;
    std::string get(const std::string &sig, const std::string &body) { // body contains NAME
        u64 h = 1469598103934665603ull;
        for (char c : sig)
            h = (h ^ u8(c)) * 1099511628211ull;
        char n[40];
        snprintf(n, sizeof n, "fgh_%016llx", (unsigned long long)h);
        std::lock_guard<std::mutex> g(m);
        auto it = f.find(n);
        if (it == f.end()) {
            std::string b = body;
            size_t p = b.find("NAME");
            b.replace(p, 4, n);
            f[n] = b;
        }
        return n;
    }
};
extern Support g_support;
extern u32 g_createPath;
extern std::unordered_map<u32, std::string> g_native; // address -> ready-made typed call

struct Func {
    sv name;
    u32 addr = 0;
    std::vector<Op> ops;
    std::vector<VReg> vr;
    std::vector<int> args;
    std::vector<std::string> syms;
    std::unordered_map<std::string, int> symIx;
    int nlab = 0, arrBytes = 0, sites = 0;
    int warmEnd = 0;
    bool jump = false;
    void reset() {
        ops.clear();
        vr.clear();
        args.clear();
        syms.clear();
        symIx.clear();
        nlab = 0;
        arrBytes = 0;
        sites = 0;
    }
    int sym(const std::string &s) {
        auto it = symIx.find(s);
        if (it != symIx.end())
            return it->second;
        int i = (int)syms.size();
        syms.push_back(s);
        symIx[s] = i;
        return i;
    }
};

struct Front {
    Func &F;
    std::vector<Tok> &T;
    size_t p = 0;
    std::vector<Node> pool;
    size_t np = 0;
    std::unordered_map<sv, int> vix;
    std::vector<Var> vars;
    std::unordered_map<sv, int> labs;
    int jumpReg = -1;
    int epoch = 0; // constant knowledge is valid inside one straight run
    std::vector<std::pair<size_t, size_t>> dummy;
    struct Cold {
        int lab, back;
        size_t tokB, tokE;
    };
    std::vector<Cold> cold;
    sv curBreak;
    int breakLab = -1, retLab = -1;
    Front(Func &f, std::vector<Tok> &t) : F(f), T(t) { pool.resize(4096); }

    [[noreturn]] void bail(const std::string &w) { throw Bail{w}; }
    bool isP(u16 c, int o = 0) { return T[p + o].k == K_P && T[p + o].p == c; }
    bool isId(sv s, int o = 0) { return T[p + o].k == K_ID && T[p + o].s == s; }
    void need(u16 c) {
        if (!isP(c))
            bail("syntax:" + std::string(T[p].s.substr(0, 30)));
        p++;
    }
    bool eat(u16 c) {
        if (isP(c)) {
            p++;
            return true;
        }
        return false;
    }
    Node *nn(Nk k) {
        if (np >= pool.size())
            bail("expr too big");
        Node *n = &pool[np++];
        n->k = k;
        n->ty = T_VOID;
        n->op = 0;
        n->s = sv();
        n->v = 0;
        n->a = n->b = n->c = nullptr;
        n->args.clear();
        n->targs.clear();
        n->tstr = sv();
        return n;
    }

    static Ty tyOf(sv s) {
        if (s == "uint32_t")
            return T_U32;
        if (s == "int32_t" || s == "int")
            return T_I32;
        if (s == "uint64_t")
            return T_U64;
        if (s == "int64_t")
            return T_I64;
        if (s == "uint8_t")
            return T_U8;
        if (s == "int8_t")
            return T_I8;
        if (s == "uint16_t")
            return T_U16;
        if (s == "int16_t")
            return T_I16;
        if (s == "float")
            return T_F32;
        if (s == "double" || s == "PPC_FPR")
            return T_F64;
        if (s == "PpcPairVec")
            return T_PAIR;
        if (s == "bool")
            return T_BOOL;
        return T_VOID;
    }
    // ---- expressions
    static int prec(u16 o) {
        switch (o) {
        case u16('*'):
        case u16('/'):
        case u16('%'):
            return 10;
        case u16('+'):
        case u16('-'):
            return 9;
        case P2('<', '<'):
        case P2('>', '>'):
            return 8;
        case u16('<'):
        case u16('>'):
        case P2('<', '='):
        case P2('>', '='):
            return 7;
        case P2('=', '='):
        case P2('!', '='):
            return 6;
        case u16('&'):
            return 5;
        case u16('^'):
            return 4;
        case u16('|'):
            return 3;
        case P2('&', '&'):
            return 2;
        case P2('|', '|'):
            return 1;
        }
        return 0;
    }
    Node *expr() {
        Node *c = bin(1);
        if (eat('?')) {
            Node *n = nn(N_COND);
            n->a = c;
            n->b = expr();
            need(':');
            n->c = expr();
            return n;
        }
        return c;
    }
    Node *bin(int lv) {
        Node *l = unary();
        for (;;) {
            if (T[p].k != K_P)
                return l;
            u16 o = T[p].p;
            int q = prec(o);
            if (!q || q < lv)
                return l;
            p++;
            Node *r = bin(q + 1);
            Node *n = nn(N_BIN);
            n->op = o;
            n->a = l;
            n->b = r;
            l = n;
        }
    }
    Node *unary() {
        if (isP('-') || isP('~') || isP('!') || isP('&')) {
            u16 o = T[p++].p;
            Node *n = nn(N_UN);
            n->op = o;
            n->a = unary();
            return n;
        }
        return post(prim());
    }
    Node *post(Node *n) {
        for (;;) {
            if (eat('.')) {
                sv f = T[p++].s;
                if (f == "d")
                    continue;
                Node *m = nn(N_FIELD);
                m->a = n;
                m->s = f;
                n = m;
                continue;
            }
            if (eat('[')) {
                Node *m = nn(N_IDX);
                m->a = n;
                m->b = expr();
                need(']');
                n = m;
                continue;
            }
            return n;
        }
    }
    Node *prim() {
        Tok &t = T[p];
        if (t.k == K_NUM) {
            p++;
            Node *n = nn(N_NUM);
            n->v = (i64)t.v;
            n->ty = (t.tight & 2)      ? ((t.tight & 1) ? T_U64 : T_I64)
                    : (t.tight & 1)    ? T_U32
                    : t.v > 0x7fffffff ? T_I64
                                       : T_I32;
            return n;
        }
        if (t.k == K_FNUM) {
            p++;
            if (t.v != 0 || t.s.substr(0, 3) != "0.0")
                bail("fnum");
            Node *n = nn(N_FNUM);
            n->ty = t.s.back() == 'f' ? T_F32 : T_F64;
            return n;
        }
        if (eat('(')) {
            Node *n = expr();
            need(')');
            return n;
        }
        if (eat('{')) {
            Node *n = nn(N_LIST);
            if (!isP('}'))
                do
                    n->args.push_back(expr());
                while (eat(','));
            need('}');
            return n;
        }
        if (t.k == K_STR) {
            p++;
            return nn(N_NUM);
        }
        if (t.k != K_ID)
            bail("prim:" + std::string(t.s.substr(0, 20)));
        p++;
        if (t.s == "jump_frame") {
            Node *n = nn(jumpFrame && isP('.') ? N_CALL : N_NUM);
            if (n->k == N_NUM)
                return n;
            p++;
            sv m = T[p++].s;
            n->s = m == "TakeLanding"   ? "jump_frame.TakeLanding"
                   : m == "Mark"        ? "jump_frame.Mark"
                   : m == "MarkContext" ? "jump_frame.MarkContext"
                                        : "";
            if (n->s.empty())
                bail("jump call");
            need('(');
            if (!isP(')'))
                n->args.push_back(expr());
            need(')');
            return n;
        }
        if (t.s == "static_cast") {
            need('<');
            Ty ty = tyOf(T[p++].s);
            if (ty == T_VOID)
                bail("cast type");
            need('>');
            need('(');
            Node *n = nn(N_CAST);
            n->ty = ty;
            n->a = expr();
            need(')');
            return n;
        }
        if (t.s == "ctx") {
            if (!isP(P2('-', '>'))) {
                Node *n = nn(N_CTX);
                n->ty = T_CTX;
                return n;
            }
            p++;
            Node *n = nn(N_CTXF);
            n->s = T[p++].s;
            if (n->s == "gpr" || n->s == "fpr" || n->s == "gqr") {
                need('[');
                if (T[p].k != K_NUM)
                    bail("ctx index");
                n->v = (i64)T[p++].v;
                need(']');
            }
            return n;
        }
        if (t.s == "nullptr") {
            Node *n = nn(N_NUM);
            n->ty = T_PTR;
            return n;
        }
        if (t.s == "true" || t.s == "false") {
            Node *n = nn(N_NUM);
            n->ty = T_BOOL;
            n->v = t.s == "true";
            return n;
        }
        std::vector<i64> ta;
        sv ts;
        if (t.tight) { // template arguments
            const char *b = T[p].s.data();
            p++;
            if (!isP('>'))
                do {
                    bool neg = eat('-');
                    if (T[p].k == K_NUM)
                        ta.push_back(neg ? -(i64)T[p].v : (i64)T[p].v);
                    else if (isId("true"))
                        ta.push_back(1);
                    else if (isId("false"))
                        ta.push_back(0);
                    else if (tyOf(T[p].s))
                        ta.push_back(0);
                    else
                        bail("targ");
                    p++;
                } while (eat(','));
            if (!isP('>'))
                bail("targ end");
            ts = sv(b, T[p].s.data() + 1 - b);
            p++;
        }
        if (isP('(') || (isP('{') && vix.find(t.s) == vix.end())) {
            u16 cl = isP('(') ? ')' : '}';
            p++;
            Node *n = nn(N_CALL);
            n->s = t.s;
            n->targs = ta;
            n->tstr = ts;
            if (!isP(cl))
                do
                    n->args.push_back(expr());
                while (eat(','));
            need(cl);
            return n;
        }
        if (ta.size() || ts.size())
            bail("template value:" + std::string(t.s));
        auto it = vix.find(t.s);
        if (it == vix.end())
            bail("unknown name:" + std::string(t.s.substr(0, 40)));
        Node *n = nn(N_VAR);
        n->v = it->second;
        n->ty = vars[it->second].ty;
        return n;
    }
    // ---- emission
    int nv(Ty t, bool var = false) {
        F.vr.push_back({u8(isF(t)), u8(t == T_PAIR || t == T_F64 || is64(t) ? 8 : 4), var});
        return (int)F.vr.size() - 1;
    }
    int lab() { return F.nlab++; }
    Op &op(u8 c) {
        F.ops.push_back(Op{});
        Op &o = F.ops.back();
        o.code = c;
        o.d = o.a = o.b = o.c = o.e = -1;
        o.lab = -1;
        o.sz = 4;
        return o;
    }
    void label(int l) {
        op(O_LABEL).lab = l;
        epoch++;
    }
    void jmp(int l) { op(O_JMP).lab = l; }
    Val K(Ty t, i64 v) {
        Val r;
        r.t = t;
        r.k = true;
        r.imm = norm(t, v);
        return r;
    }
    static i64 norm(Ty t, i64 v) {
        switch (t) {
        case T_BOOL:
            return v != 0;
        case T_U8:
            return u8(v);
        case T_I8:
            return (int8_t)v;
        case T_U16:
            return u16(v);
        case T_I16:
            return (int16_t)v;
        case T_U32:
            return u32(v);
        case T_I32:
            return (int32_t)v;
        default:
            return v;
        }
    }
    Val V(Ty t, int v) {
        Val r;
        r.t = t;
        r.v = v;
        return r;
    }
    int reg(const Val &x) { // value in a register
        if (!x.k)
            return x.v;
        int d = nv(x.t);
        if (isF(x.t)) {
            op(O_FZERO).d = d;
            return d;
        }
        Op &o = op(O_MOVI);
        o.d = d;
        o.imm = is64(x.t) ? x.imm : (i64)u32(x.imm);
        o.sz = is64(x.t) ? 8 : 4;
        return d;
    }
    Val rd(int vi) {
        Var &v = vars[vi];
        if (v.arr >= 0)
            bail("array value");
        VReg &r = F.vr[v.vreg];
        if (r.known && r.kblk == epoch && !r.fp)
            return K(v.ty, r.kv);
        return V(v.ty, v.vreg);
    }
    void wr(int vi, Val x) {
        Var &v = vars[vi];
        if (v.vreg < 0)
            bail("write array");
        if (v.ext && x.t == T_F32 && !x.k)
            x = f1(O_WIDEN, x, T_F64, 4);
        x = cast(x, v.ty);
        VReg &r = F.vr[v.vreg];
        r.known = false;
        if (x.k && !r.fp) {
            r.known = true;
            r.kv = x.imm;
            r.kblk = epoch;
            Op &o = op(O_MOVI);
            o.d = v.vreg;
            o.imm = is64(x.t) ? x.imm : (i64)u32(x.imm);
            o.sz = r.sz;
            return;
        }
        if (x.k) {
            op(O_FZERO).d = v.vreg;
            return;
        }
        // the value was just computed into a temporary: compute it into the variable instead
        Op &l = F.ops.back();
        if (l.d == x.v && !F.vr[x.v].var && F.vr[x.v].fp == r.fp && l.code != O_MOV) {
            l.d = v.vreg;
            return;
        }
        Op &o = op(r.fp ? O_FMOV : O_MOV);
        o.d = v.vreg;
        o.a = x.v;
        o.sz = r.sz;
    }
    Val cast(Val x, Ty t) {
        if (x.t == t)
            return x;
        if (isF(t) != isF(x.t) || (isF(t))) {
            if (isF(t) && isF(x.t)) {
                if (x.k) {
                    x.t = t;
                    return x;
                }
                if (t == T_F64 && x.t == T_F32) {
                    Op &o = op(O_SS2SD);
                    o.a = x.v;
                    int d = o.d = nv(T_F64);
                    return V(t, d);
                }
                if (t == T_F32 && x.t == T_F64) {
                    Op &o = op(O_SD2SS);
                    o.a = x.v;
                    int d = o.d = nv(T_F32);
                    return V(t, d);
                }
            }
            bail("float cast");
        }
        if (x.k)
            return K(t, x.imm);
        int ss = x.t == T_BOOL || x.t == T_U8 || x.t == T_I8 ? 1
                 : x.t == T_U16 || x.t == T_I16              ? 2
                 : is64(x.t)                                 ? 8
                                                             : 4,
            ds = t == T_U8 || t == T_I8     ? 1
                 : t == T_U16 || t == T_I16 ? 2
                 : is64(t)                  ? 8
                                            : 4;
        if (t == T_BOOL) {
            Op &o = op(O_SETT);
            o.sub = C_NE;
            o.a = x.v;
            o.imm = -1;
            o.sz = is64(x.t) ? 8 : 4;
            int d = o.d = nv(t);
            return V(t, d);
        }
        if (ds == 8) {
            if (ss == 8) {
                x.t = t;
                return x;
            }
            Op &o = op(O_EXT);
            o.sub = isSigned(x.t) ? E_SX32 : E_MOV32;
            o.sz = 8;
            o.a = x.v;
            int d = o.d = nv(t);
            return V(t, d);
        }
        if (ds == 4) {
            if (ss == 8) {
                Op &o = op(O_EXT);
                o.sub = E_MOV32;
                o.a = x.v;
                int d = o.d = nv(t);
                return V(t, d);
            }
            x.t = t;
            return x;
        }
        if (ss < ds && !(isSigned(x.t) && !isSigned(t))) {
            x.t = t;
            return x;
        }
        Op &o = op(O_EXT);
        o.sub = ds == 1 ? (isSigned(t) ? E_SX8 : E_ZX8) : (isSigned(t) ? E_SX16 : E_ZX16);
        o.a = x.v;
        int d = o.d = nv(t);
        return V(t, d);
    }
    static Ty promote(Ty t) { return t < T_U32 ? T_I32 : t; }
    static Ty common(Ty a, Ty b) {
        a = promote(a);
        b = promote(b);
        if (a == T_PTR || b == T_PTR)
            return T_PTR;
        return a == T_U64 || b == T_U64   ? T_U64
               : a == T_I64 || b == T_I64 ? T_I64
               : a == T_U32 || b == T_U32 ? T_U32
                                          : T_I32;
    }
    Val alu(u8 s, Val a, Val b, Ty t) {
        if (a.k && !b.k && s != A_SUB)
            std::swap(a, b);
        if (b.k && !a.k) {
            i64 c = b.imm;
            if ((s == A_ADD || s == A_SUB || s == A_OR || s == A_XOR) && c == 0) {
                a.t = t;
                return a;
            }
            if (s == A_AND && !is64(t) && u32(c) == 0xffffffffu) {
                a.t = t;
                return a;
            }
            if (s == A_AND && c == 0)
                return K(t, 0);
        }
        if (b.k && is64(t) && (b.imm > 0x7fffffffll || b.imm < -0x80000000ll))
            b = V(t, reg(b));
        int ra = reg(a), rb = b.k ? -1 : b.v;
        Op &o = op(O_ALU);
        o.sub = s;
        o.a = ra;
        o.b = rb;
        o.imm = b.k ? (is64(t) ? b.imm : (i64)(int32_t)b.imm) : 0;
        if (b.k)
            o.fl = F_IMMB;
        o.sz = is64(t) ? 8 : 4;
        int d = o.d = nv(t);
        return V(t, d);
    }
    static int ccOf(u16 o, bool sg) {
        switch (o) {
        case u16('<'):
            return sg ? C_L : C_B;
        case u16('>'):
            return sg ? C_G : C_A;
        case P2('<', '='):
            return sg ? C_LE : C_BE;
        case P2('>', '='):
            return sg ? C_GE : C_AE;
        case P2('=', '='):
            return C_E;
        case P2('!', '='):
            return C_NE;
        }
        return -1;
    }
    static bool isCmp(Node *n) { return n->k == N_BIN && ccOf(n->op, true) >= 0; }
    static bool evalCC(int cc, i64 a, i64 b, bool u) {
        switch (cc) {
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
        case C_AE:
            return u64(a) >= u64(b);
        }
        (void)u;
        return false;
    }
    Val ev(Node *n) {
        switch (n->k) {
        case N_NUM:
            return K(n->ty, n->v);
        case N_FNUM: {
            Val r;
            r.t = n->ty;
            r.k = true;
            return r;
        }
        case N_VAR:
            if (vars[n->v].ext) {
                std::vector<Val> a{rd((int)n->v)};
                return support("FgPs1Value", "", a, T_F32);
            }
            return rd((int)n->v);
        case N_CTX: {
            Val r;
            r.t = T_CTX;
            return r;
        }
        case N_CTXF:
            return ldctx(n);
        case N_CAST:
            return cast(ev(n->a), n->ty);
        case N_FIELD:
            bail("field:" + std::string(n->s));
        case N_LIST:
            bail("list value");
        case N_IDX: {
            if (n->a->k != N_VAR || vars[n->a->v].arr < 0 || n->b->k != N_NUM)
                bail("index value");
            Var &v = vars[n->a->v];
            if (v.arrn != 4)
                bail("small index");
            Op &o = op(O_LDS);
            o.imm = v.arr + n->b->v * 4;
            o.sz = 4;
            int d = o.d = nv(T_U32);
            return V(T_U32, d);
        }
        case N_COND: {
            Val c;
            if (isCmp(n->a) || n->a->k != N_NUM) {
                int cc;
                Op cmp = cmpOp(n->a, cc);
                if (cc < 0)
                    return ev(cmp.imm ? n->b : n->c);
                size_t m = F.ops.size();
                Val y = ev(n->b), z = ev(n->c);
                Ty t = common(y.t, z.t);
                if (isF(t) || isF(y.t))
                    bail("fp select");
                y = cast(y, t);
                z = cast(z, t);
                bool pure = true;
                for (size_t i = m; i < F.ops.size(); i++)
                    if (F.ops[i].code == O_LABEL || F.ops[i].code == O_LDG || F.ops[i].code == O_HCALL)
                        pure = false;
                if (!pure)
                    bail("select with effects");
                // constants may follow the compare, everything else is emitted before it
                int b = reg(y), c2 = reg(z);
                Op s = cmp;
                s.code = O_SEL;
                s.c = b;
                s.e = c2;
                s.sub = (u8)cc;
                if (cmp.code == O_BT)
                    s.fl |= F_NEG;
                else if (cmp.code == O_BRF)
                    bail("fp cond select");
                int d = nv(t);
                s.d = d;
                s.lab = -1;
                s.args = is64(t) ? 8 : 4;
                F.ops.push_back(s);
                return V(t, d);
            }
            return ev(n->a->v ? n->b : n->c);
        }
        case N_UN: {
            if (n->op == '!') {
                int cc;
                Op c = cmpOp(n, cc);
                return setOf(c, cc);
            }
            Val a = ev(n->a);
            if (isF(a.t)) {
                if (n->op != '-' || a.k)
                    bail("fp unary");
                Op &o = op(O_FNEG);
                o.a = a.v;
                o.sz = a.t == T_F32 ? 4 : 8;
                if (a.t == T_PAIR)
                    bail("neg pair");
                int d = o.d = nv(a.t);
                return V(a.t, d);
            }
            Ty t = promote(a.t);
            if (a.k)
                return K(t, n->op == '-' ? -a.imm : ~a.imm);
            if (n->op == '&')
                bail("address of");
            Op &o = op(n->op == '-' ? O_NEG : O_NOT);
            o.a = a.v;
            o.sz = is64(t) ? 8 : 4;
            int d = o.d = nv(t);
            return V(t, d);
        }
        case N_BIN:
            return evBin(n);
        case N_CALL:
            return call(n);
        }
        bail("node");
    }
    Val setOf(Op c, int cc) {
        if (cc < 0)
            return K(T_BOOL, c.imm);
        c.code = c.code == O_BR ? O_SET : c.code == O_BT ? O_SETT : O_SETF;
        c.sub = (u8)cc;
        int d = nv(T_BOOL);
        c.d = d;
        c.lab = -1;
        F.ops.push_back(c);
        return V(T_BOOL, d);
    }
    Val evBin(Node *n) {
        u16 o = n->op;
        if (ccOf(o, true) >= 0) {
            int cc;
            Op c = cmpOp(n, cc);
            return setOf(c, cc);
        }
        if (o == P2('&', '&') || o == P2('|', '|')) {
            Val a = ev(n->a), b = ev(n->b);
            a = cast(a, T_BOOL);
            b = cast(b, T_BOOL);
            if (a.k)
                return o == P2('&', '&') ? (a.imm ? b : a) : (a.imm ? a : b);
            if (b.k)
                return o == P2('&', '&') ? (b.imm ? a : b) : (b.imm ? b : a);
            return alu(o == P2('&', '&') ? A_AND : A_OR, a, b, T_BOOL);
        }
        Val a = ev(n->a), b = ev(n->b);
        if (isF(a.t) || isF(b.t)) { // plain host arithmetic, no guest NaN rules
            int k = o == '+' ? 0 : o == '-' ? 1 : o == '*' ? 2 : o == '/' ? 3 : -1;
            if (k < 0 || !isF(a.t) || !isF(b.t) || a.t == T_PAIR || b.t == T_PAIR)
                bail("fp infix");
            Ty t = a.t == T_F64 || b.t == T_F64 ? T_F64 : T_F32;
            a = cast(a, t);
            b = cast(b, t);
            int x = reg(a), y = reg(b);
            Op &q = op(O_FBIN);
            q.a = x;
            q.b = y;
            q.sub = (u8)k;
            q.sz = t == T_F64 ? 8 : 4;
            q.fl = F_PURE;
            int d = q.d = nv(t);
            return V(t, d);
        }
        if (o == P2('<', '<') || o == P2('>', '>')) {
            Ty t = promote(a.t);
            if (!b.k) {
                if (o != P2('<', '<') && isSigned(t))
                    bail("var sar");
                int ra = reg(a), rb = b.v;
                Op &q = op(O_SHV);
                q.sub = o == P2('<', '<') ? S_SHL : S_SHR;
                q.a = ra;
                q.b = rb;
                q.sz = is64(t) ? 8 : 4;
                int d = q.d = nv(t);
                return V(t, d);
            }
            if (a.k)
                return K(t, o == P2('<', '<') ? i64(u64(a.imm) << b.imm)
                            : isSigned(t)     ? a.imm >> b.imm
                                              : i64(u64(is64(t) ? a.imm : (i64)u32(a.imm)) >> b.imm));
            if (!b.imm) {
                a.t = t;
                return a;
            }
            Op &q = op(O_SH);
            q.sub = o == P2('<', '<') ? S_SHL : isSigned(t) ? S_SAR : S_SHR;
            q.a = a.v;
            q.imm = b.imm;
            q.sz = is64(t) ? 8 : 4;
            int d = q.d = nv(t);
            return V(t, d);
        }
        Ty t = common(a.t, b.t);
        a = cast(a, t);
        b = cast(b, t);
        if (a.k && b.k) {
            i64 x = a.imm, y = b.imm;
            switch (o) {
            case u16('+'):
                return K(t, x + y);
            case u16('-'):
                return K(t, x - y);
            case u16('*'):
                return K(t, i64(u64(x) * u64(y)));
            case u16('&'):
                return K(t, x & y);
            case u16('|'):
                return K(t, x | y);
            case u16('^'):
                return K(t, x ^ y);
            }
            bail("const op");
        }
        switch (o) {
        case u16('+'):
            return alu(A_ADD, a, b, t);
        case u16('-'):
            if (b.k)
                return alu(A_ADD, a, K(t, -b.imm), t);
            return alu(A_SUB, a, b, t);
        case u16('&'):
            return alu(A_AND, a, b, t);
        case u16('|'):
            return alu(A_OR, a, b, t);
        case u16('^'):
            return alu(A_XOR, a, b, t);
        case u16('*'): {
            if (a.k)
                std::swap(a, b);
            if (b.k && b.imm > 0 && (b.imm & (b.imm - 1)) == 0) {
                int s = __builtin_ctzll(b.imm);
                if (!s)
                    return a;
                Op &q = op(O_SH);
                q.sub = S_SHL;
                q.a = a.v;
                q.imm = s;
                q.sz = is64(t) ? 8 : 4;
                int d = q.d = nv(t);
                return V(t, d);
            }
            if (b.k && is64(t) && b.imm != (int32_t)b.imm)
                b = V(t, reg(b));
            Op &q = op(O_IMUL);
            q.a = a.v;
            q.b = b.k ? -1 : b.v;
            q.imm = (int32_t)b.imm;
            if (b.k)
                q.fl = F_IMMB;
            q.sz = is64(t) ? 8 : 4;
            int d = q.d = nv(t);
            return V(t, d);
        }
        }
        bail("infix op");
    }
    // a compare that the caller turns into a branch, a set or a select. cc < 0: constant, value in imm
    Op cmpOp(Node *n, int &cc) {
        Op o{};
        o.d = o.a = o.b = o.c = o.e = -1;
        o.lab = -1;
        o.sz = 4;
        o.code = O_BR;
        bool inv = false;
        while (n->k == N_UN && n->op == '!') {
            inv = !inv;
            n = n->a;
        }
        if (n->k == N_BIN && ccOf(n->op, true) >= 0) {
            Node *m = n->a;
            while (m->k == N_CAST && !isF(m->ty) && (m->ty == T_U32 || m->ty == T_I32) && m->a->k == N_BIN)
                m = m->a;
            if (m->k == N_BIN && m->op == '&' && n->b->k == N_NUM && n->b->v == 0 &&
                (n->op == P2('=', '=') || n->op == P2('!', '='))) {
                Val a = ev(m->a), b = ev(m->b);
                if (!(a.k && b.k) && !is64(a.t) && !is64(b.t)) {
                    if (a.k)
                        std::swap(a, b);
                    o.code = O_BT;
                    o.a = a.v;
                    o.b = b.k ? -1 : b.v;
                    o.imm = b.k ? (i64)(int32_t)b.imm : 0;
                    if (b.k)
                        o.fl = F_IMMB;
                    cc = ccOf(n->op, true);
                    if (inv)
                        cc ^= 1;
                    return o;
                }
                Val r = K(common(a.t, b.t), a.imm & b.imm);
                if (!a.k || !b.k)
                    bail("64-bit test");
                cc = -1;
                o.imm = (evalCC(ccOf(n->op, true), r.imm, 0, false)) != inv;
                return o;
            }
            Val a = ev(n->a), b = ev(n->b);
            if (isF(a.t) || isF(b.t)) {
                if (a.t != b.t && !(a.k || b.k)) {
                    a = cast(a, T_F64);
                    b = cast(b, T_F64);
                }
                int ra = reg(a), rb = reg(b);
                o.code = O_BRF;
                o.sz = a.t == T_F32 ? 4 : 8;
                switch (n->op) {
                case u16('>'):
                    cc = C_A;
                    break;
                case P2('>', '='):
                    cc = C_AE;
                    break;
                case u16('<'):
                    cc = C_A;
                    std::swap(ra, rb);
                    break;
                case P2('<', '='):
                    cc = C_AE;
                    std::swap(ra, rb);
                    break;
                case P2('=', '='):
                    cc = C_FEQ;
                    break;
                default:
                    cc = C_FNE;
                }
                o.a = ra;
                o.b = rb;
                if (inv) {
                    if (cc == C_A)
                        cc = C_BE;
                    else if (cc == C_AE)
                        cc = C_B;
                    else
                        cc ^= 1;
                }
                return o;
            }
            Ty t = common(a.t, b.t);
            a = cast(a, t);
            b = cast(b, t);
            bool u = !isSigned(t);
            u16 op2 = n->op;
            if (a.k && b.k) {
                cc = -1;
                o.imm = evalCC(ccOf(op2, !u), a.imm, b.imm, u) != inv;
                return o;
            }
            if (a.k) {
                std::swap(a, b);
                op2 = op2 == '<'            ? '>'
                      : op2 == '>'          ? '<'
                      : op2 == P2('<', '=') ? P2('>', '=')
                      : op2 == P2('>', '=') ? P2('<', '=')
                                            : op2;
            }
            if (b.k && is64(t) && b.imm != (int32_t)b.imm)
                b = V(t, reg(b));
            cc = ccOf(op2, !u);
            if (inv)
                cc ^= 1;
            o.a = a.v;
            o.b = b.k ? -1 : b.v;
            o.imm = (i64)(int32_t)b.imm;
            if (b.k)
                o.fl = F_IMMB;
            o.sz = is64(t) ? 8 : 4;
            return o;
        }
        Val a = ev(n);
        if (a.t == T_CTX)
            bail("ctx test");
        if (a.k) {
            cc = -1;
            o.imm = (a.imm != 0) != inv;
            return o;
        }
        if (isF(a.t))
            bail("fp truth");
        o.code = O_BT;
        o.a = a.v;
        o.fl = F_IMMB;
        o.imm = -1;
        o.sz = is64(a.t) ? 8 : 4;
        cc = inv ? C_E : C_NE;
        return o;
    }
    // branch to l when n is (want); fall through otherwise. returns -1 unknown, 0 never, 1 always
    int branch(Node *n, bool want, int l) {
        while (n->k == N_UN && n->op == '!') {
            want = !want;
            n = n->a;
        }
        if (n->k == N_BIN && (n->op == P2('&', '&') || n->op == P2('|', '|'))) {
            bool isAnd = n->op == P2('&', '&');
            if (isAnd != want) {
                int a = branch(n->a, want, l);
                if (a == 1)
                    return 1;
                int b = branch(n->b, want, l);
                if (b == 1)
                    return 1;
                return a == 0 && b == 0 ? 0 : -1;
            }
            int skip = lab();
            int a = branch(n->a, !want, skip);
            if (a == 1) {
                label(skip);
                return 0;
            }
            int b = branch(n->b, want, l);
            label(skip);
            return a == 0 ? b : b == 0 ? 0 : -1;
        }
        int cc;
        Op c = cmpOp(n, cc);
        if (cc < 0) {
            if ((c.imm != 0) == want) {
                jmp(l);
                return 1;
            }
            return 0;
        }
        if (!want) {
            if (c.code == O_BRF) {
                if (cc == C_A)
                    cc = C_BE;
                else if (cc == C_AE)
                    cc = C_B;
                else if (cc == C_BE)
                    cc = C_A;
                else if (cc == C_B)
                    cc = C_AE;
                else
                    cc ^= 1;
            } else
                cc ^= 1;
        }
        c.sub = (u8)cc;
        c.lab = l;
        F.ops.push_back(c);
        return -1;
    }
    // ---- context and memory
    static int ctxOff(Node *n, Ty &t) {
        sv s = n->s;
        t = T_U32;
        if (s == "gpr")
            return int(n->v * 4);
        if (s == "fpr") {
            t = T_F64;
            return int(152 + n->v * 8);
        }
        if (s == "gqr")
            return int(408 + n->v * 4);
        if (s == "cr")
            return 128;
        if (s == "lr")
            return 132;
        if (s == "ctr")
            return 136;
        if (s == "xer")
            return 140;
        if (s == "fpscr")
            return 144;
        if (s == "pc")
            return 148;
        if (s == "hid0")
            return 440;
        if (s == "hid1")
            return 444;
        if (s == "hid2")
            return 448;
        if (s == "srr0")
            return 452;
        if (s == "srr1")
            return 456;
        if (s == "msr")
            return 460;
        return -1;
    }
    Val ldctx(Node *n) {
        Ty t;
        int o = ctxOff(n, t);
        if (o < 0)
            bail("ctx field:" + std::string(n->s));
        Op &q = op(O_LDC);
        q.imm = o;
        q.sz = isF(t) ? 8 : 4;
        int d = q.d = nv(t);
        return V(t, d);
    }
    void stctx(Node *n, Val x) {
        Ty t;
        int o = ctxOff(n, t);
        if (o < 0)
            bail("ctx field");
        x = cast(x, t);
        if (x.k && !isF(t)) {
            Op &q = op(O_STCI);
            q.imm = x.imm;
            q.a = -1;
            q.lab = o;
            return;
        }
        int r = reg(x);
        Op &q = op(O_STC);
        q.imm = o;
        q.a = r;
        q.sz = isF(t) ? 8 : 4;
    }
    Addr addr(Node *n) {
        while (n->k == N_CAST && n->ty == T_U32)
            n = n->a;
        if (n->k == N_BIN && n->op == '+' && n->b->k == N_NUM) {
            Addr a = addr(n->a);
            a.disp += (int32_t)n->b->v;
            return fixA(a);
        }
        if (n->k == N_BIN && n->op == '+' && n->b->k == N_UN && n->b->op == '-' && n->b->a->k == N_NUM) {
            Addr a = addr(n->a);
            a.disp -= (int32_t)n->b->a->v;
            return fixA(a);
        }
        Val v = ev(n);
        if (is64(v.t) || isF(v.t))
            bail("addr type");
        if (v.k)
            return Addr{-1, (i64)u32(v.imm)};
        return Addr{v.v, 0};
    }
    Addr fixA(Addr a) {
        if (a.base < 0) {
            a.disp = (i64)u32(a.disp);
            return a;
        }
        if (a.disp > 32767 || a.disp < -32768) {
            Op &o = op(O_ALU);
            o.sub = A_ADD;
            o.a = a.base;
            o.imm = (int32_t)a.disp;
            o.fl = F_IMMB;
            int d = o.d = nv(T_U32);
            return Addr{d, 0};
        }
        return a;
    }
    Addr plus(Addr a, i64 d) {
        a.disp += d;
        return fixA(a);
    }
    Val load(Addr a, int sz, Ty t) {
        Op &o = op(O_LDG);
        o.a = a.base;
        o.imm = a.disp;
        o.sz = (u8)sz;
        int d = o.d = nv(t);
        return V(t, d);
    }
    void store(Addr a, int sz, Val x, bool chk, int host = -1, i64 hoff = 0) {
        if (a.base < 0)
            chk = (u32(a.disp) & 0xFE000000u) == 0xCC000000u;
        int r = x.k && !isF(x.t) ? -1 : reg(x);
        Op &o = op(O_STG);
        o.a = a.base;
        o.imm = a.disp;
        o.sz = (u8)sz;
        o.b = r;
        if (r < 0) {
            o.fl |= F_IMMB;
            o.lab = (int)(u32)x.imm;
            if (sz == 8)
                bail("imm64 store");
        }
        if (host >= 0) {
            o.c = host;
            o.args = (int)hoff;
            o.fl |= F_HOST;
        } else if (chk)
            o.fl |= F_CHK;
    }
    void storeWide(Addr a, Node *n, int half, bool chk, int host, i64 hoff) { // (hi << k) | lo as two stores
        while (n->k == N_CAST)
            n = n->a;
        if (n->k != N_BIN || n->op != '|')
            bail("pair shape");
        Node *h = n->a;
        while (h->k == N_CAST && h->a->k == N_BIN)
            h = h->a;
        if (h->k != N_BIN || h->op != P2('<', '<') || h->b->v != half * 8)
            bail("pair shift");
        Val x = bitsOf(h->a), y = bitsOf(n->b);
        store(a, half, x, chk, host, hoff);
        store(plus(a, half), half, y, chk, host, hoff + half);
    }
    Val bitsOf(Node *n) {
        while (n->k == N_CAST && n->ty == T_U64)
            n = n->a;
        if (n->k == N_CALL && n->s == "PpcBitCastToU32Inline")
            return ev(n->args[0]);
        return ev(n);
    }
    // ---- helpers
    Val f1(u8 c, Val a, Ty t, int sz = 8, u8 sub = 0, u8 fl = 0) {
        int r = reg(a);
        Op &o = op(c);
        o.a = r;
        o.sz = (u8)sz;
        o.sub = sub;
        o.fl = fl;
        int d = o.d = nv(t);
        return V(t, d);
    }
    Val f2(u8 c, Val a, Val b, Ty t, int sz, u8 sub, u8 fl = 0) {
        int x = reg(a), y = reg(b);
        Op &o = op(c);
        o.a = x;
        o.b = y;
        o.sz = (u8)sz;
        o.sub = sub;
        o.fl = fl;
        int d = o.d = nv(t);
        return V(t, d);
    }
    Val f3(u8 c, Val a, Val b, Val e, Ty t, int sz, u8 sub, u8 fl = 0) {
        int x = reg(a), y = reg(b), z = reg(e);
        Op &o = op(c);
        o.a = x;
        o.b = y;
        o.c = z;
        o.sz = (u8)sz;
        o.sub = sub;
        o.fl = fl;
        int d = o.d = nv(t);
        return V(t, d);
    }
    Val asF32(Val v) {
        if (v.t == T_F32)
            return v;
        bail("want f32");
    }
    Val single(Node *n) {
        if (n->k == N_CALL && n->s == "PpcLoadedSingle")
            return asF32(ev(n->args[0]));
        return asF32(ev(n));
    }
    Val pairOf(Val v) {
        if (v.t == T_F64)
            v.t = T_PAIR;
        if (v.t != T_PAIR)
            bail("want pair");
        return v;
    }
    static const char *cty(Ty t) {
        switch (t) {
        case T_BOOL:
            return "bool";
        case T_U8:
            return "uint8_t";
        case T_I8:
            return "int8_t";
        case T_U16:
            return "uint16_t";
        case T_I16:
            return "int16_t";
        case T_U32:
            return "uint32_t";
        case T_I32:
            return "int32_t";
        case T_U64:
            return "uint64_t";
        case T_I64:
            return "int64_t";
        case T_PTR:
            return "uint8_t*";
        case T_F32:
            return "float";
        case T_F64:
            return "double";
        case T_PAIR:
            return "PpcPairVec";
        case T_CTX:
            return "CpuContext*";
        default:
            return "void";
        }
    }
    static bool has(sv s, const char *w) { return s.find(w) != sv::npos; }
    static Ty retOf(sv s) {
        static const std::unordered_map<sv, Ty> m = {{"PPC_Fctiwz", T_F64},
                                                     {"PPC_Fctiw", T_F64},
                                                     {"PPC_Frsqrte", T_F64},
                                                     {"PPC_Fres", T_F64},
                                                     {"PPC_Fsel", T_F64},
                                                     {"PpcFresScalarInline", T_F64},
                                                     {"PpcLoadPairPsqFloatDInline", T_F64},
                                                     {"PpcPackPairedInline", T_F64},
                                                     {"PpcWidenLaneInline", T_F64},
                                                     {"PpcWidenSingleBitsInline", T_F64},
                                                     {"PpcForce25BitInline", T_F64},
                                                     {"PpcFaddInline", T_F64},
                                                     {"PpcFsubInline", T_F64},
                                                     {"PpcFmulInline", T_F64},
                                                     {"PpcFdivInline", T_F64},
                                                     {"PpcFmulsInline", T_F64},
                                                     {"PpcFaddsInline", T_F64},
                                                     {"PpcFsubsInline", T_F64},
                                                     {"PpcFdivsInline", T_F64},
                                                     {"PpcFmulsSingleMultiplierInline", T_F64},
                                                     {"PpcRoundPs0Inline", T_F64},
                                                     {"PPC_PsFromScalarInline", T_F64},
                                                     {"PPC_PsToScalarInline", T_F64},
                                                     {"PpcWidenSingleInline", T_F64},
                                                     {"PpcMaddInline", T_F64},
                                                     {"PPC_Mftb", T_U32},
                                                     {"PPC_Mftbu", T_U32},
                                                     {"PPC_ReadSpr", T_U32},
                                                     {"PPC_Lwarx", T_U32},
                                                     {"PPC_StwcxWithContext", T_U32},
                                                     {"PPC_LoadHalfwordByteReverse", T_U32},
                                                     {"PPC_LoadWordByteReverse", T_U32},
                                                     {"PPC_Sraw", T_U32},
                                                     {"PPC_Divwu", T_U32},
                                                     {"PPC_Divw", T_I32},
                                                     {"PpcCrLogicalResident", T_U32},
                                                     {"PpcMcrfResident", T_U32},
                                                     {"PpcCrSetBitResident", T_U32},
                                                     {"PPC_ReadTimeBase", T_U64},
                                                     {"PPC_GetCarry", T_U32},
                                                     {"PPC_WriteSpr", T_VOID},
                                                     {"OS_HLE_ServicePollLoop", T_VOID},
                                                     {"PPC_StoreHalfwordByteReverse", T_VOID},
                                                     {"PPC_StoreWordByteReverse", T_VOID},
                                                     {"MemoryInline::FlatZero32", T_VOID},
                                                     {"PPC_CheckSummaryOverflow", T_VOID},
                                                     {"PPC_CheckGqrInvariant", T_VOID},
                                                     {"PPC_TrapWord", T_VOID},
                                                     {"PPC_Mtfsf", T_VOID},
                                                     {"PPC_Mtfsb1", T_VOID},
                                                     {"PPC_Mtfsb0", T_VOID},
                                                     {"PPC_Mffs", T_F64},
                                                     {"PPC_WriteSegment", T_VOID},
                                                     {"PPC_ReadSegment", T_U32},
                                                     {"PPC_ReturnFromInterrupt", T_VOID},
                                                     {"VI_HLE_ReadCableStatus", T_U16},
                                                     {"DSP_HLE_ReadControl", T_U16},
                                                     {"DSP_HLE_WriteControl", T_VOID},
                                                     {"WPAD_HLE_ReadSensorBar", T_U32},
                                                     {"ReportMissingCpuTarget", T_VOID}};
        auto i = m.find(s);
        if (i != m.end())
            return i->second;
        static const std::unordered_map<sv, Ty> all = {
#include "helper_returns.inc"
        };
        i = all.find(s);
        if (i != all.end())
            return i->second;
        if (s.substr(0, 8) == "PPC_PsqL")
            return T_F64;
        if (s.substr(0, 9) == "PPC_PsqSt")
            return T_VOID;
        if (s.substr(0, 6) == "PPC_Ps")
            return T_F64;
        if (s.substr(0, 10) == "PpcRounded" || (has(s, "SingleInline") && s.substr(0, 4) == "PpcF") ||
            s == "PpcMaddSingleInline" || s == "PpcForceSingleValueInline" || s == "PpcNarrowPairedOperandInline")
            return T_F32;
        if (s.substr(0, 3) == "Ppc" && (has(s, "PairInline") || has(s, "BroadcastInline") || has(s, "LanesInline")))
            return T_PAIR;
        return T_CTX; // unknown
    }
    Val support(const std::string &name, const std::string &targs, std::vector<Val> &a, Ty ret,
                const std::string &extra = "", int src = -1) {
        std::string sig = name + targs + "(", par, arg;
        int n = 0;
        std::vector<int> rs;
        for (Val &v : a)
            if (v.t != T_CTX && v.t != T_PTR && !isF(v.t) && (!is64(v.t) || v.k))
                v = cast(v, T_U32);
        for (Val &v : a) {
            char b[16];
            snprintf(b, sizeof b, "a%d", n++);
            if (n > 1) {
                par += ", ";
                arg += ", ";
            }
            par += cty(v.t);
            par += " ";
            par += b;
            if (n - 1 == src) {
                arg += "PpcPsqStoreSource{";
                arg += b;
                arg += "}";
                sig += "src ";
            } else
                arg += b;
            sig += cty(v.t);
            sig += ",";
        }
        std::string body = "extern \"C\" __attribute__((sysv_abi)) " +
                           std::string(ret == T_BOOL || ret == T_U8 || ret == T_U16 ? "uint32_t"
                                       : ret == T_I8 || ret == T_I16                ? "int32_t"
                                                                                    : cty(ret)) +
                           " NAME(" + par + ") { " + (ret == T_VOID ? "" : "return ") + name + targs + "(" + arg +
                           extra + "); }";
        std::string s = g_support.get(sig + extra, body);
        for (Val &v : a)
            rs.push_back(v.t == T_CTX ? -2 : reg(v));
        int at = (int)F.args.size();
        F.args.insert(F.args.end(), rs.begin(), rs.end());
        int q = F.sym(s);
        Op &o = op(O_HCALL);
        o.imm = q;
        o.args = at;
        o.nargs = (int)rs.size();
        o.sz = ret == T_U64 || ret == T_F64 || ret == T_PAIR ? 8 : 4;
        epoch++;
        if (ret == T_VOID)
            return Val{};
        int d = F.ops.back().d = nv(ret);
        return V(ret, d);
    }
    static Node *unsrc(Node *x, bool &w) {
        w = false;
        if (x->k == N_CALL && x->s == "PpcPsqStoreSource") {
            w = true;
            return x->args[0];
        }
        return x;
    }
    std::string known(const std::string &nm, std::string t, std::vector<Val> &a,
                      size_t at) { // an unusual scale goes to the version that takes it at run time
        size_t c = t.rfind(',');
        if (c == std::string::npos)
            return nm;
        std::string q = t.substr(c + 2, t.size() - c - 4);
        if (strtoul(q.c_str(), nullptr, 0) == 0)
            return nm;
        (void)at;
        return "";
    }
    Val generic(Node *n, Ty ret, const char *as = nullptr) {
        std::vector<Val> a;
        int src = -1;
        for (Node *x : n->args) {
            bool w;
            Node *y = unsrc(x, w);
            if (w)
                src = (int)a.size();
            if (y->k == N_CALL && (y->s == "PpcLoadedSingle" || y->s == "PpcExtendedPs1"))
                bail("wrapped arg:" + std::string(n->s));
            a.push_back(ev(y));
        }
        return psq(as ? as : std::string(n->s), std::string(n->tstr), a, ret, src);
    }
    Val psq(std::string nm, std::string t, std::vector<Val> &a, Ty ret,
            int src) { // constant scales other than 0 use the form that takes the scale as a value
        if (nm.substr(0, 12) == "PPC_PsqLKnow" || nm.substr(0, 13) == "PPC_PsqStKnow") {
            u32 q = u32(strtoul(t.substr(t.rfind(',') + 2).c_str(), nullptr, 0));
            if (q) {
                if (has(nm, "Scalar")) {
                    Val v = f1(O_BC1, f1(O_NARROW, a.back(), T_F32), T_PAIR);
                    v.t = T_F64;
                    a.back() = v;
                }
                bool ld = nm[7] == 'L';
                u32 h = ld ? q >> 16 : q & 0xffff, ty = h & 7, sc = h >> 8 & 63;
                if (ty >= 1 && ty <= 3)
                    bail("psq type"); // the same code with the scale as a value
                std::string ta = t.substr(0, 3) + ", " + std::to_string(ty) + "u>";
                a.erase(a.begin());
                a.push_back(K(T_U32, sc));
                return support(ld ? "FgPsqL" : "FgPsqSt", ta, a, ret, "", src < 0 ? -1 : src - 1);
            }
        }
        return support(nm, t, a, ret, "", src);
    }
    Val refs(const std::string &name, const std::string &targs, std::vector<Node *> &A,
             int nout) { // helpers that change their arguments get an array
        int base = (F.arrBytes + 15) & ~15;
        F.arrBytes = base + 4 * (int)A.size();
        std::string arg, sig = name + targs + "refs";
        for (size_t i = 0; i < A.size(); i++) {
            int r = reg(cast(ev(A[i]), T_U32));
            Op &o = op(O_STS);
            o.a = r;
            o.imm = base + 4 * (i64)i;
            o.sz = 4;
            arg += (i ? ", p[" : "p[") + std::to_string(i) + "]";
        }
        Op &l = op(O_LEAS);
        l.imm = base;
        int d = l.d = nv(T_PTR);
        std::string s = g_support.get(sig, "extern \"C\" __attribute__((sysv_abi)) void NAME(uint32_t* p) { " + name +
                                               targs + "(" + arg + "); }");
        int at = (int)F.args.size();
        F.args.push_back(d);
        int q = F.sym(s);
        Op &o = op(O_HCALL);
        o.imm = q;
        o.args = at;
        o.nargs = 1;
        epoch++;
        for (int i = 0; i < nout; i++) {
            if (A[i]->k != N_VAR)
                bail("ref arg");
            Op &z = op(O_LDS);
            z.imm = base + 4 * i;
            z.sz = 4;
            int x = z.d = nv(T_U32);
            wr((int)A[i]->v, V(T_U32, x));
        }
        return Val{};
    }
    void slotCall(const char *fn, u32 target, bool slot = true,
                  int more = -1) { // generic helper(ctx, target, cache slot of this call site)
        std::vector<int> a{-2, reg(K(T_U32, target))};
        if (slot)
            a.push_back(-10 - F.sites++);
        if (more >= 0)
            a.push_back(more);
        int at = (int)F.args.size();
        F.args.insert(F.args.end(), a.begin(), a.end());
        int q = F.sym(fn);
        Op &o = op(O_HCALL);
        o.imm = q;
        o.args = at;
        o.nargs = (int)a.size();
        epoch++;
    }
    void fifo(const char *s, Val v) {
        int r = reg(v);
        int at = (int)F.args.size();
        F.args.push_back(r);
        int q = F.sym(s);
        Op &o = op(O_WCALL);
        o.imm = q;
        o.args = at;
        o.nargs = 1;
    }
    void hostRange(Node *r, bool write, int &host, bool &chk) {
        host = -1;
        chk = true;
        if (r->k == N_NUM)
            return;
        if (r->k != N_VAR)
            bail("range arg");
        Var &v = vars[r->v];
        if (v.range == 1) {
            chk = false;
            return;
        }
        if (v.range == 2) {
            host = v.vreg;
            return;
        }
    }
    Val call(Node *n) {
        sv s = n->s;
        auto &A = n->args;
        i64 D = n->targs.size() ? n->targs[0] : 0;
        if (s.substr(0, 14) == "MemoryInline::") {
            sv m = s.substr(14);
            bool isD = m.size() && m.back() == 'D' && m.substr(0, 4) == "Flat";
            if (isD)
                m = m.substr(0, m.size() - 1);
            i64 dd = isD ? D : 0;
            if (m.substr(0, 8) == "FlatRead") {
                sv w = m.substr(8);
                if (w == "Witness") {
                    Val v = ev(A[0]);
                    if (!v.k)
                        op(O_WIT).a = v.v;
                    return Val{};
                }
                Addr a = plus(addr(A[0]), dd);
                if (w == "32")
                    return load(a, 4, T_U32);
                if (w == "8")
                    return load(a, 1, T_U8);
                if (w == "16")
                    return load(a, 2, T_U16);
                if (w == "Float64")
                    return load(a, 8, T_F64);
                if (w == "Float32")
                    return f1(O_WIDEN, load(a, 4, T_F32), T_F64, 4);
            }
            if (m.substr(0, 9) == "FlatWrite") {
                sv w = m.substr(9);
                bool chk = true;
                if (w.substr(0, 3) == "Ram") {
                    chk = false;
                    w = w.substr(3);
                } else if (w.substr(0, 9) == "AfterRead") {
                    chk = false;
                    w = w.substr(9);
                }
                Addr a = plus(addr(A[0]), dd);
                Val v = ev(A[1]);
                if (w == "32")
                    store(a, 4, cast(v, T_U32), chk);
                else if (w == "8")
                    store(a, 1, cast(v, T_U8), chk);
                else if (w == "16")
                    store(a, 2, cast(v, T_U16), chk);
                else if (w == "Float64")
                    store(a, 8, v, chk);
                else if (w == "Float32Native")
                    store(a, 4, asF32(v), chk);
                else if (w == "Float32")
                    store(a, 4, cvs(v), chk);
                else
                    bail("mem:" + std::string(m));
                return Val{};
            }
            if (m.substr(0, 12) == "ReadResolved") {
                sv w = m.substr(12);
                if (A.size() != 3)
                    bail("resolved read");
                Addr a = addr(A[2]);
                if (w == "32")
                    return load(a, 4, T_U32);
                if (w == "8")
                    return load(a, 1, T_U8);
                if (w == "16")
                    return load(a, 2, T_U16);
                if (w == "Float64")
                    return load(a, 8, T_F64);
                if (w == "Float32")
                    return f1(O_WIDEN, load(a, 4, T_F32), T_F64, 4);
            }
            if (m.substr(0, 13) == "WriteResolved") {
                sv w = m.substr(13);
                int h;
                bool chk;
                if (A.size() != 4)
                    bail("resolved write");
                hostRange(A[0], true, h, chk);
                i64 off = ev(A[1]).imm;
                Addr a = addr(A[2]);
                Val v = ev(A[3]);
                if (w == "32")
                    store(a, 4, cast(v, T_U32), chk, h, off);
                else if (w == "8")
                    store(a, 1, cast(v, T_U8), chk, h, off);
                else if (w == "16")
                    store(a, 2, cast(v, T_U16), chk, h, off);
                else if (w == "Float64")
                    store(a, 8, v, chk, h, off);
                else if (w == "Float32Native")
                    store(a, 4, asF32(v), chk, h, off);
                else if (w == "Float32")
                    store(a, 4, cvs(v), chk, h, off);
                else
                    bail("mem:" + std::string(m));
                return Val{};
            }
            if (m == "ConvertPpcDoubleToSingleBits")
                return cvs(ev(A[0]));
            if (m == "FlatZero32")
                return generic(n, T_VOID);
            if (m == "CopyByteLoopPrefix")
                return refs(std::string(s), std::string(n->tstr), A, 3);
            bail("mem:" + std::string(m));
        }
        if (s == "Memory::Read32" || s == "Memory::Read16" || s == "Memory::Read8") {
            return generic(n, s.back() == '2' ? T_U32 : s.back() == '6' ? T_U16 : T_U8);
        }
        if (s == "PpcBitCastToFloatInline") {
            Val v = ev(A[0]);
            v = cast(v, T_U32);
            if (!v.k && F.ops.back().d == v.v && F.ops.back().code == O_LDG && F.ops.back().sz == 4 && !F.vr[v.v].var) {
                F.vr[v.v].fp = 1;
                return V(T_F32, v.v);
            }
            int r = reg(v);
            Op &o = op(O_MOVD);
            o.a = r;
            int d = o.d = nv(T_F32);
            return V(T_F32, d);
        }
        if (s == "PpcBitCastToU32Inline") {
            Val v = ev(A[0]);
            int r = reg(v);
            Op &o = op(O_MOVR);
            o.a = r;
            int d = o.d = nv(T_U32);
            return V(T_U32, d);
        }
        if (s == "PPC_FprLowWordInline") {
            Val v = ev(A[0]);
            int r = reg(v);
            Op &o = op(O_MOVR);
            o.a = r;
            int d = o.d = nv(T_U32);
            return V(T_U32, d);
        }
        if (s == "PpcRotl32Inline") {
            Val v = ev(A[0]), c = ev(A[1]);
            if (c.k) {
                if (v.k) {
                    u32 x = (u32)v.imm;
                    int k = c.imm & 31;
                    return K(T_U32, k ? (x << k | x >> (32 - k)) : x);
                }
                if (!(c.imm & 31))
                    return cast(v, T_U32);
                Op &o = op(O_SH);
                o.sub = S_ROL;
                o.a = v.v;
                o.imm = c.imm & 31;
                int d = o.d = nv(T_U32);
                return V(T_U32, d);
            }
            int a = reg(v);
            Op &o = op(O_SHV);
            o.sub = S_ROL;
            o.a = a;
            o.b = c.v;
            int d = o.d = nv(T_U32);
            return V(T_U32, d);
        }
        if (s == "PPC_Slw" || s == "PPC_Srw") {
            Val v = ev(A[0]), c = ev(A[1]);
            int a = reg(v), b = reg(c);
            Op &o = op(O_SHV);
            o.sub = s == "PPC_Slw" ? S_SHL : S_SHR;
            o.fl = F_CHK;
            o.a = a;
            o.b = b;
            int d = o.d = nv(T_U32);
            return V(T_U32, d);
        }
        if (s == "PPC_CntlzwInline") {
            int a = reg(ev(A[0]));
            Op &o = op(O_CLZ);
            o.a = a;
            int d = o.d = nv(T_U32);
            return V(T_U32, d);
        }
        if (s == "PpcLoadedSingle")
            return asF32(ev(A[0]));
        if (s == "PpcExtendedPs1") {
            Val v = ev(A[0]);
            return v.t == T_F32 ? f1(O_WIDEN, v, T_F64, 4) : v;
        }
        if (s == "PpcWidenSingleInline") {
            if (A[0]->k == N_CALL && A[0]->s == "PpcLoadedSingle")
                return f1(O_WIDEN, single(A[0]), T_F64, 4);
            return cast(asF32(ev(A[0])), T_F64);
        }
        if (s == "PpcWidenLaneInline")
            return f1(O_WIDEN, asF32(ev(A[0])), T_F64, 4);
        if (s == "PpcWidenSingleBitsInline" && A.size() == 1) {
            Val v = bitsOf(A[0]);
            if (v.t != T_F32) {
                int r = reg(v);
                Op &o = op(O_MOVD);
                o.a = r;
                int d = o.d = nv(T_F32);
                v = V(T_F32, d);
            }
            return f1(O_WIDEN, v, T_F64, 4);
        }
        static const std::unordered_map<sv, int> ar = {
            {"PpcFaddsSingleInline", 0},  {"PpcFsubsSingleInline", 1},  {"PpcFmulsSingleInline", 2},
            {"PpcFdivsSingleInline", 3},  {"PpcFaddInline", 8},         {"PpcFsubInline", 9},
            {"PpcFmulInline", 10},        {"PpcFdivInline", 11},        {"PpcRoundedFaddInline", 16},
            {"PpcRoundedFsubInline", 17}, {"PpcRoundedFmulInline", 18}, {"PpcRoundedFdivInline", 19},
            {"PpcAddPairInline", 24},     {"PpcSubPairInline", 25},     {"PpcMulPairInline", 26},
            {"PpcDivPairInline", 27}};
        auto it = ar.find(s);
        if (it != ar.end() && A.size() == 2) {
            int k = it->second & 7, cls = it->second >> 3;
            if (cls == 0)
                return f2(O_FBIN, single(A[0]), single(A[1]), T_F32, 4, (u8)k);
            if (cls == 3)
                return f2(O_PBIN, pairOf(ev(A[0])), pairOf(ev(A[1])), T_PAIR, 8, (u8)k);
            Val a = ev(A[0]), b = ev(A[1]);
            if (a.t != T_F64 || b.t != T_F64)
                bail("arith type");
            return cls == 1 ? f2(O_FBIN, a, b, T_F64, 8, (u8)k) : f2(O_FBIN, a, b, T_F32, 8, (u8)k, F_MIN);
        }
        if (s == "PpcForceSingleValueInline")
            return f1(O_FORCES, ev(A[0]), T_F32);
        if (s == "PpcForce25BitInline")
            return f1(O_F25, ev(A[0]), T_F64);
        if (s == "PpcNarrowPairedOperandInline") {
            if (A[0]->k == N_CALL && A[0]->s == "PpcWidenSingleInline") {
                Node *q = A[0]->args[0];
                return q->k == N_CALL ? single(q) : asF32(ev(q));
            }
            return f1(O_NARROW, ev(A[0]), T_F32);
        }
        if (s == "PpcPsToM128Inline")
            return pairOf(ev(A[0]));
        if (s == "PpcM128ToPsInline") {
            Val v = pairOf(ev(A[0]));
            v.t = T_F64;
            return v;
        }
        if (s == "PpcGetPs1Inline") {
            Val v = pairOf(ev(A[0]));
            return f1(O_FMOV, v, T_F32);
        }
        if (s == "PpcGetPs0Inline")
            return f1(O_GETPS0, pairOf(ev(A[0])), T_F32);
        if (s == "PpcBroadcastPs0Inline") {
            if (A[0]->k == N_CALL && A[0]->s == "PpcSplatPairInline")
                return ev(A[0]);
            return f1(O_BC0, pairOf(ev(A[0])), T_PAIR);
        }
        if (s == "PpcBroadcastPs1Inline") {
            if (A[0]->k == N_CALL && A[0]->s == "PpcSplatPairInline")
                return ev(A[0]);
            return f1(O_BC1, pairOf(ev(A[0])), T_PAIR);
        }
        if (s == "PpcSplatPairInline") {
            Val v = ev(A[0]);
            return f1(O_BC1, asF32(v), T_PAIR);
        }
        if (s == "PPC_PsFromScalarInline") {
            Val v;
            if (A[0]->k == N_CALL && A[0]->s == "PpcWidenSingleInline") {
                Node *q = A[0]->args[0];
                v = q->k == N_CALL ? single(q) : asF32(ev(q));
            } else
                v = f1(O_NARROW, ev(A[0]), T_F32);
            v = f1(O_BC1, v, T_PAIR);
            v.t = T_F64;
            return v;
        }
        if (s == "PPC_PsToScalarInline") {
            Val v = f1(O_GETPS0, pairOf(ev(A[0])), T_F32);
            return f1(O_WIDEN, v, T_F64, 4);
        }
        if (s == "PpcPackPairedInline") {
            Val a = asF32(ev(A[0])), b = asF32(ev(A[1]));
            Val r = f2(O_PACK, a, b, T_PAIR, 8, 0);
            r.t = T_F64;
            return r;
        }
        if (s == "PpcPackPairedBitsInline") {
            Val a = ev(A[0]), b = ev(A[1]);
            int x = reg(a), y = reg(b);
            Op &o = op(O_PACKI);
            o.a = x;
            o.b = y;
            int d = o.d = nv(T_F64);
            return V(T_F64, d);
        }
        if (s == "PpcMergePairInline" && n->targs.size() == 2)
            return f2(O_MERGE, pairOf(ev(A[0])), pairOf(ev(A[1])), T_PAIR, 8, u8(n->targs[0] * 2 + n->targs[1]));
        if (s == "PpcNegPairInline")
            return f1(O_PNEG, pairOf(ev(A[0])), T_PAIR);
        if (s == "PpcAbsPairInline")
            return f1(O_PABS, pairOf(ev(A[0])), T_PAIR);
        if (s == "PpcFmaddPairInline" || s == "PpcFmsubPairInline")
            return f3(O_PFMA, pairOf(ev(A[0])), pairOf(ev(A[1])), pairOf(ev(A[2])), T_PAIR, 8, 0,
                      s[5] == 's' ? F_SUBT : 0);
        if (s == "PpcFmaddBroadcastInline") {
            Val a = pairOf(ev(A[0]));
            Val b = A[1]->k == N_CALL && A[1]->s == "PpcSplatPairInline"
                        ? ev(A[1])
                        : f1(D ? O_BC1 : O_BC0, pairOf(ev(A[1])), T_PAIR);
            Val c = pairOf(ev(A[2]));
            return f3(O_PFMA, a, b, c, T_PAIR, 8, 0, 0);
        }
        if (s == "PpcMaddSingleInline")
            return f3(O_FMAS, single(A[0]), single(A[1]), single(A[2]), T_F32, 4, 0,
                      u8((n->targs[0] ? F_SUBT : 0) | (n->targs[1] ? F_NEG : 0)));
        if (s == "std::fabs") {
            Val v = ev(A[0]);
            return f1(O_FABS, v, v.t, v.t == T_F32 ? 4 : 8);
        }
        if (s == "SetCRResident") {
            if (A[0]->k != N_VAR)
                bail("cr target");
            int cv = (int)A[0]->v;
            Val x = ev(A[1]);
            i64 f = ev(A[2]).imm & 7;
            int sh = int(7 - f) * 4;
            if (A.size() == 5) {
                Val a = ev(A[3]), b = ev(A[4]);
                bool sg = a.t == T_I32;
                if (a.k && b.k) {
                    bool lt = sg ? (int32_t)a.imm < (int32_t)b.imm : u32(a.imm) < u32(b.imm);
                    Val v = K(T_U32, lt ? 8 : a.imm == b.imm ? 2 : 4);
                    return crSet(cv, v, x, sh);
                }
                int cr = reg(rd(cv)), ra = reg(a), rx = x.k ? -1 : x.v;
                if (x.k && x.imm >> 31)
                    bail("so const");
                Op &o = op(O_CRT);
                o.a = cr;
                o.b = ra;
                o.c = b.k ? -1 : b.v;
                o.imm = (int32_t)b.imm;
                o.e = rx;
                o.sub = sg;
                o.lab = sh;
                if (b.k)
                    o.fl = F_IMMB;
                int d = o.d = nv(T_U32);
                wr(cv, V(T_U32, d));
                return Val{};
            }
            return crSet(cv, ev(A[3]), x, sh);
        }
        if (s == "SetCRFloatResident") {
            int cv = (int)A[0]->v;
            Val fv = ev(A[1]);
            int sh = int(7 - (fv.imm & 7)) * 4;
            Val a = ev(A[2]), b = ev(A[3]);
            if (a.t != b.t && !a.k && !b.k) {
                a = cast(a, T_F64);
                b = cast(b, T_F64);
            }
            int cr = reg(rd(cv)), ra = reg(a), rb = reg(b);
            Op &o = op(O_CRF);
            o.a = cr;
            o.b = ra;
            o.c = rb;
            o.lab = sh;
            o.sz = a.t == T_F32 ? 4 : 8;
            int d = o.d = nv(T_U32);
            wr(cv, V(T_U32, d));
            return Val{};
        }
        if (s == "PpcSetPairedFprInline") {
            if (A[0]->k != N_VAR)
                bail("fpr target");
            Val v = ev(A[1]);
            wr((int)A[0]->v, v);
            return Val{};
        }
        if (s == "PPC_PsqLKnownInline" || s == "PPC_PsqLKnownStackInline") {
            if (n->targs.size() == 3 && n->targs[0] == 0 && n->targs[2] == 0) {
                Addr a = addr(A[1]);
                return psql(a, s == "PPC_PsqLKnownStackInline");
            }
            return generic(n, T_F64);
        }
        if (s == "PpcLoadPairPsqFloatDInline")
            return psql(addr(A[0]), false);
        if (s == "PPC_PsqStKnownInline" || s == "PPC_PsqStKnownStackInline") {
            if (n->targs.size() == 3 && n->targs[0] == 0 && n->targs[2] == 0) {
                Addr a = addr(A[1]);
                if (A[2]->k == N_CALL && A[2]->s == "PpcPsqStoreSource")
                    bail("psq source");
                Val v = ev(A[2]);
                if (v.t != T_F64)
                    bail("psq st type");
                psqst(a, v);
                return Val{};
            }
            return generic(n, T_VOID);
        }
        if (s == "PpcStoreQuietPairPsqFloatInline") {
            Addr a = addr(A[0]);
            Val v = pairOf(ev(A[1]));
            psqst(a, v);
            return Val{};
        }
        if (s == "PpcStorePairPsqFloatStackFromScalarDInline") {
            Addr a = addr(A[0]);
            int r = reg(ev(A[1]));
            Op &o = op(O_STSCP);
            o.a = a.base;
            o.imm = a.disp;
            o.b = r;
            o.fl = F_CHK;
            return Val{};
        }
        if (s == "PPC_PsqStKnownScalarInline" && n->targs[0] == 0 && n->targs[2] == 0) {
            Addr a = addr(A[1]);
            if (A[2]->k == N_CALL && A[2]->s == "PpcWidenSingleInline") {
            }
            int r = reg(ev(A[2]));
            Op &o = op(O_STSCP);
            o.a = a.base;
            o.imm = a.disp;
            o.b = r;
            o.fl = F_CHK;
            return Val{};
        }
        if (s == "PpcSaveStackFprsInline") { // doubles = pairs - 8
            if (A[2]->k != N_LIST || A[1]->k != N_VAR)
                bail("save fprs");
            Addr a = stackPairs;
            i64 m = (i64)A[2]->args.size();
            for (i64 i = m - 1; i >= 0; i--) {
                int r = reg(ev(A[2]->args[i]));
                Addr x = plus(a, i * 16), y = plus(a, i * 16 - 8);
                {
                    Op &o = op(O_STG);
                    o.a = y.base;
                    o.imm = y.disp;
                    o.b = r;
                    o.sz = 8;
                }
                Op &o = op(O_STSCP);
                o.a = x.base;
                o.imm = x.disp;
                o.b = r;
            }
            return Val{};
        }
        if (s == "PpcRestoreStackFprInline") {
            Addr a = rangeAddr(A[0]);
            return load(a, 8, T_F64);
        }
        if (s == "PpcRestoreStackFprsInline") {
            Addr a = rangeAddr(A[0]);
            if (A[1]->k != N_VAR || A[2]->k != N_VAR)
                bail("restore");
            Val hi = load(plus(a, 16), 8, T_F64), lo = load(a, 8, T_F64);
            wr((int)A[1]->v, lo);
            wr((int)A[2]->v, hi);
            return Val{};
        }
        if (s == "GX_HLE_FIFO_Write8" || s == "GX_HLE_FIFO_Write16" || s == "GX_HLE_FIFO_Write32") {
            fifo(std::string(s).c_str(), ev(A[0]));
            return Val{};
        }
        if (s == "GX_HLE_FIFO_WriteFloat") {
            fifo("GX_HLE_FIFO_WriteFloat", asF32(ev(A[0])));
            return Val{};
        }
        if (s == "GX_HLE_FIFO_WriteBurst") {
            if (A[0]->k != N_VAR || vars[A[0]->v].arr < 0)
                bail("burst");
            Op &l = op(O_LEAS);
            l.imm = vars[A[0]->v].arr;
            int d = l.d = nv(T_PTR);
            int c = reg(ev(A[1]));
            int at = (int)F.args.size();
            F.args.push_back(d);
            F.args.push_back(c);
            int q = F.sym("GX_HLE_FIFO_WriteBurst");
            Op &o = op(O_WCALL);
            o.imm = q;
            o.args = at;
            o.nargs = 2;
            return Val{};
        }
        if (s == "MKW_STATIC_TRANSLATED_CALL" || s == "MKW_STATIC_TRANSLATED_GUARDED_CALL")
            bail("call in expr");
        if (s == "InvokeDirectCpu") {
            u32 t = u32(D);
            auto it = g_native.find(t);
            if (it != g_native.end()) {
                int at = (int)F.args.size();
                F.args.push_back(-2);
                int q = F.sym(it->second);
                Op &o = op(O_HCALL);
                o.imm = q;
                o.args = at;
                o.nargs = 1;
                epoch++;
            } else if (t == g_createPath)
                bail("call with options");
            else
                slotCall("fgc_direct", t);
            return Val{};
        }
        if (s == "InvokeGuestLongjmp") {
            bool own = A[1]->k == N_UN && A[1]->op == '&';
            if (own && !jumpFrame)
                bail("jump frame use");
            slotCall("fgc_longjmp", u32(D), true, own ? jumpReg : reg(K(T_PTR, 0)));
            return Val{};
        }
        if (s == "jump_frame.TakeLanding") {
            std::vector<Val> a{V(T_PTR, jumpReg)};
            return support("fgc_landing", "", a, T_BOOL);
        }
        if (s == "jump_frame.Mark" || s == "jump_frame.MarkContext") {
            std::vector<Val> a{V(T_PTR, jumpReg)};
            Val c;
            c.t = T_CTX;
            a.push_back(c);
            support(s.back() == 'k' ? "fgc_mark" : "fgc_markctx", "", a, T_VOID);
            return Val{};
        }
        if (s == "UNDEFINED") {
            u32 w = u32(ev(A[1]).imm);
            u32 pc = u32(ev(A[0]).imm);
            std::vector<Val> a{K(T_U32, pc), K(T_U32, w)};
            support("FgUndefined", "", a, T_VOID);
            return Val{};
        }
        if (s == "GX_HLE_FIFO_WriteCommand") {
            int r[3];
            for (int i = 0; i < 3; i++)
                r[i] = reg(ev(A[i]));
            int at = (int)F.args.size();
            for (int x : r)
                F.args.push_back(x);
            int q = F.sym("GX_HLE_FIFO_WriteCommand");
            Op &o = op(O_WCALL);
            o.imm = q;
            o.args = at;
            o.nargs = 3;
            return Val{};
        }
        if (s == "PpcSqrtHighWordPrefix")
            return refs(std::string(s), "", A, 5);
        if (s == "PpcSqrtLowWordPrefix")
            return refs(std::string(s), "", A, 6);
        if (s == "InvokeIndirectCpu" || s == "InvokeIndirectJump") {
            Val t = ev(A[0]);
            int r = reg(t);
            bool site = A.size() == 3;
            std::string nm(s);
            std::string body = "extern \"C\" __attribute__((sysv_abi)) void NAME(uint32_t t, CpuContext* c, "
                               "IndirectDispatchSite* s) { " +
                               nm + "(t, c, s); }";
            if (!site)
                body =
                    "extern \"C\" __attribute__((sysv_abi)) void NAME(uint32_t t, CpuContext* c) { " + nm + "(t, c); }";
            std::string q = g_support.get(nm + (site ? "3" : "2"), body);
            int at = (int)F.args.size();
            F.args.push_back(r);
            F.args.push_back(-2);
            if (site) {
                if (A[2]->k != N_UN || A[2]->a->k != N_VAR || !vars[A[2]->a->v].site)
                    bail("site");
                F.args.push_back(-10 - vars[A[2]->a->v].arr);
            }
            int y = F.sym(q);
            Op &o = op(O_HCALL);
            o.imm = y;
            o.args = at;
            o.nargs = site ? 3 : 2;
            epoch++;
            return Val{};
        }
        if (s == "MkwStateFreeAbiEnabled" || s == "TryInvokeResidentNativeCpu")
            return K(T_BOOL, 0);
        if (s == "PPC_PsqStKnownResolvedInline") {
            bool w;
            Node *y = unsrc(A[4], w);
            if (y->k == N_CALL && y->s == "PpcExtendedPs1")
                bail("wrapped arg:" + std::string(s));
            std::vector<Val> a;
            Val c;
            c.t = T_CTX;
            a.push_back(c);
            a.push_back(ev(A[3]));
            a.push_back(ev(y));
            return psq("PPC_PsqStKnownInline", std::string(n->tstr), a, T_VOID, w ? 2 : -1);
        }
        if (s == "PPC_PsqLKnownResolvedInline") {
            std::vector<Val> a;
            Val c;
            c.t = T_CTX;
            a.push_back(c);
            a.push_back(ev(A[3]));
            return psq("PPC_PsqLKnownInline", std::string(n->tstr), a, T_F64, -1);
        }
        Ty r = retOf(s);
        if (r == T_CTX)
            bail("helper:" + std::string(s));
        return generic(n, r);
    }
    Addr stackPairs;
    std::vector<std::pair<int, Addr>>
        stackRange;           // guest address of each stack range, valid while the base is unchanged
    Addr rangeAddr(Node *n) { // guest_range_N + k
        i64 k = 0;
        if (n->k == N_BIN && n->op == '+') {
            k = n->b->v;
            n = n->a;
        }
        if (n->k != N_VAR)
            bail("range expr");
        Var &v = vars[n->v];
        if (v.range != 1 && v.range != 3)
            bail("range kind");
        Addr a;
        a.base = v.vreg;
        a.disp = k;
        hostBase = true;
        return a;
    }
    bool hostBase = false;
    Val cvs(Val v) {
        if (v.t != T_F64)
            bail("cvs type");
        int r = reg(v);
        Op &o = op(O_CVS);
        o.a = r;
        int d = o.d = nv(T_U32);
        return V(T_U32, d);
    }
    Val psql(Addr a, bool) {
        Op &o = op(O_LDPAIR);
        o.a = a.base;
        o.imm = a.disp;
        o.fl = F_CHK;
        int d = o.d = nv(T_F64);
        return V(T_F64, d);
    }
    void psqst(Addr a, Val v) {
        int r = reg(v);
        Op &o = op(O_STPAIR);
        o.a = a.base;
        o.imm = a.disp;
        o.b = r;
        o.fl = F_CHK;
    }
    Val crSet(int cv, Val v, Val x, int sh) {
        Val c = rd(cv);
        if (x.k && x.imm >> 31)
            bail("so const");
        if (c.k && v.k && x.k) {
            wr(cv, K(T_U32, (c.imm & ~(0xfull << sh)) | (v.imm << sh)));
            return Val{};
        }
        int cr = reg(c), b = v.k ? -1 : v.v;
        Op &o = op(O_CRI);
        o.a = cr;
        o.b = b;
        o.imm = v.imm;
        if (v.k)
            o.fl = F_IMMB;
        o.c = x.k ? -1 : x.v;
        o.lab = sh;
        int d = o.d = nv(T_U32);
        wr(cv, V(T_U32, d));
        return Val{};
    }
    // ---- statements
    std::vector<std::pair<sv, int>> scope;
    std::vector<std::pair<int, int>> coldRange;
    std::vector<int> breakStack;
    int decl(sv name, Ty t, bool inPtr = false) {
        if (vix.count(name))
            bail("shadowed name");
        Var v;
        v.name = name;
        v.ty = t;
        v.vreg = nv(t, true);
        if (inPtr) {
        }
        vars.push_back(v);
        int i = (int)vars.size() - 1;
        vix[name] = i;
        scope.push_back({name, i});
        return i;
    }
    void skipBlock() {
        need('{');
        int d = 1;
        while (d) {
            if (T[p].k == K_END)
                bail("eof");
            if (isP('{'))
                d++;
            else if (isP('}'))
                d--;
            p++;
        }
    }
    void skipStmt() {
        if (isP('{')) {
            skipBlock();
            return;
        }
        while (!isP(';')) {
            if (T[p].k == K_END)
                bail("eof");
            p++;
        }
        p++;
    }
    void skipElse() {
        while (isId("else")) {
            p++;
            if (isId("if")) {
                p++;
                skipParen();
                attr();
            }
            skipStmt();
        }
    }
    void skipParen() {
        need('(');
        int d = 1;
        while (d) {
            if (T[p].k == K_END)
                bail("eof");
            if (isP('('))
                d++;
            else if (isP(')'))
                d--;
            p++;
        }
    }
    int attr() {
        int r = 0;
        while (isP(P2('[', '['))) {
            p++;
            r = isId("likely") ? 1 : isId("unlikely") ? 2 : 0;
            p++;
            if (!isP(P2(']', ']')))
                bail("attr");
            p++;
        }
        return r;
    }
    int labOf(sv s) {
        auto it = labs.find(s);
        if (it != labs.end())
            return it->second;
        int l = lab();
        labs[s] = l;
        return l;
    }
    void block() {
        need('{');
        size_t m = scope.size();
        while (!isP('}')) {
            if (T[p].k == K_END)
                bail("eof");
            stmt();
        }
        p++;
        while (scope.size() > m) {
            vix.erase(scope.back().first);
            scope.pop_back();
        }
    }
    struct PairRef {
        int range;
        i64 off;
        int sz;
    };
    std::unordered_map<sv, PairRef> prefs;
    Val rangeLoad(int r, i64 off, int sz) {
        Var &v = vars[r];
        if (v.range == 1 || v.range == 3) {
            Addr a;
            a.base = v.vreg;
            a.disp = off;
            return load(a, sz, sz == 4 ? T_U32 : sz == 2 ? T_U16 : T_U8);
        }
        if (v.range != 2)
            bail("range use");
        Op &o = op(O_LDP);
        o.a = v.vreg;
        o.imm = off;
        o.sz = (u8)sz;
        int d = o.d = nv(T_U32);
        return V(T_U32, d);
    }
    Val evx(Node *n) { // also fields of resolved pairs and saved words
        if (n->k == N_IDX && n->a->k == N_FIELD && n->a->s == "words" && n->a->a->k == N_VAR) {
            auto it = prefs.find(vars[n->a->a->v].name);
            if (it == prefs.end())
                bail("words");
            return rangeLoad(it->second.range, it->second.off + n->b->v * 4, 4);
        }
        if (n->k == N_FIELD && n->a->k == N_VAR && (n->s == "first" || n->s == "second")) {
            auto it = prefs.find(vars[n->a->v].name);
            if (it == prefs.end())
                bail("pair field");
            return rangeLoad(it->second.range, it->second.off + (n->s == "second" ? it->second.sz : 0), it->second.sz);
        }
        return ev(n);
    }
    void fixFields(Node *&n) { // rewrite pair fields nested in an expression into plain loads is not needed often
        if (n->k == N_CALL)
            for (Node *&x : n->args)
                if (x->k == N_FIELD && (x->s == "first" || x->s == "second")) {
                    Val v = evx(x);
                    int id = tmpVar(v);
                    Node *m = nn(N_VAR);
                    m->v = id;
                    m->ty = v.t;
                    x = m;
                } else if (x->k == N_CALL)
                    fixFields(x);
    }
    int tmpVar(Val v) {
        Var x;
        x.ty = v.t;
        x.vreg = reg(v);
        vars.push_back(x);
        return (int)vars.size() - 1;
    }
    void setRange(int vi, Node *c) { // guest_range_N = Resolve...
        Var &v = vars[vi];
        u8 kind = 0;
        if (c->s == "MemoryInline::ResolveStackRangeHost")
            kind = 1;
        else if (c->s == "MemoryInline::ResolveRangeHost") {
            if (c->args.size() != 5 || c->args[1]->k != N_NUM)
                bail("range args");
            kind = c->args[4]->v ? 2 : 3;
        } else
            bail("range source:" + std::string(c->s.substr(0, 40)));
        if (v.range && v.range != kind)
            bail("range kinds");
        v.range = kind;
        if (kind != 2) {
            F.vr[v.vreg].sz = 4;
            v.ty = T_U32;
            Val a;
            Addr x = addr(c->args[0]);
            if (kind == 3)
                x = plus(x, c->args[1]->v);
            if (x.base < 0)
                a = K(T_U32, x.disp);
            else
                a = alu(A_ADD, V(T_U32, x.base), K(T_U32, x.disp), T_U32);
            wr(vi, a);
            return;
        }
        Addr x = plus(addr(c->args[0]), c->args[1]->v);
        Op &o = op(O_RANGE);
        o.a = x.base;
        o.imm = x.disp;
        o.lab = (int)c->args[2]->v;
        o.sz = 8;
        o.d = v.vreg;
        F.vr[v.vreg].known = false;
    }
    void exprStmt(Node *n) {
        if (n->k != N_CALL)
            bail("expr statement");
        if (n->s == "MemoryInline::WriteStackGprs") {
            Node *r = n->args[0];
            i64 k = 0;
            if (r->k == N_BIN) {
                k = r->b->v;
                r = r->a;
            }
            if (r->k != N_VAR)
                bail("gprs range");
            Var &v = vars[r->v];
            Node *l = n->args[1];
            while (l->k == N_LIST && l->args.size() == 1 && l->args[0]->k == N_LIST)
                l = l->args[0];
            if (l->k != N_LIST)
                bail("gprs list");
            for (size_t i = 0; i < l->args.size(); i++) {
                Val x = cast(ev(l->args[i]), T_U32);
                Addr a;
                if (v.range == 1 || v.range == 3) {
                    a.base = v.vreg;
                    a.disp = k + i64(i) * 4;
                    store(a, 4, x, false);
                } else if (v.range == 2) {
                    store(a, 4, x, false, v.vreg, k + i64(i) * 4);
                    F.ops.back().fl |= F_PURE;
                } else
                    bail("gprs kind");
            }
            return;
        }
        ev(n);
    }
    void stmt() {
        np = 0;
        attr();
        Tok &t = T[p];
        if (isP('{')) {
            block();
            return;
        }
        if (eat(';'))
            return;
        if (t.k != K_ID)
            bail("stmt:" + std::string(t.s.substr(0, 20)));
        if (T[p + 1].k == K_P && T[p + 1].p == ':' && t.s != "default") {
            label(labOf(t.s));
            p += 2;
            if (isP('}'))
                return;
            return;
        }
        if (t.s == "goto") {
            p++;
            jmp(labOf(T[p++].s));
            need(';');
            return;
        }
        if (t.s == "return") {
            p++;
            if (!isP(';'))
                bail("return value");
            p++;
            op(O_RET);
            return;
        }
        if (t.s == "break") {
            p++;
            need(';');
            if (breakStack.empty())
                bail("break");
            jmp(breakStack.back());
            return;
        }
        if (t.s == "case" || t.s == "default")
            bail("stray case");
        if (t.s == "if") {
            ifStmt();
            return;
        }
        if (t.s == "switch") {
            switchStmt();
            return;
        }
        if (t.s == "static") {
            if (!isId("IndirectDispatchSite", 1))
                bail("static");
            p += 2;
            int v = decl(T[p++].s, T_PTR);
            vars[v].site = true;
            vars[v].arr = F.sites++;
            need(';');
            return;
        }
        if (t.s == "MKW_STATIC_TRANSLATED_CALL" || t.s == "MKW_STATIC_TRANSLATED_GUARDED_CALL") {
            callStmt(t.s.size() > 27);
            return;
        }
        if (t.s == "while" || t.s == "for" || t.s == "do" || t.s == "try" || t.s == "extern" || t.s == "union" ||
            t.s == "struct")
            bail(std::string(t.s));
        bool cst = false;
        if (t.s == "const") {
            cst = true;
            p++;
        }
        if (isId("auto")) {
            p++;
            if (isP('*'))
                bail("auto*");
            sv nm = T[p++].s;
            need('=');
            Node *n = expr();
            need(';');
            if (n->k != N_CALL)
                bail("auto init");
            PairRef r;
            if (n->s == "MemoryInline::ReadResolvedPair32" || n->s == "MemoryInline::ReadResolvedPair16") {
                if (n->args[0]->k != N_VAR)
                    bail("pair range");
                r = {(int)n->args[0]->v, n->args[1]->v, n->s.back() == '2' ? 4 : 2};
            } else if (n->s == "MemoryInline::ReadStackGprs") {
                Node *x = n->args[0];
                i64 k = 0;
                if (x->k == N_BIN) {
                    k = x->b->v;
                    x = x->a;
                }
                if (x->k != N_VAR)
                    bail("saved range");
                r = {(int)x->v, k, 4};
            } else
                bail("auto:" + std::string(n->s));
            decl(nm, T_U64);
            prefs[nm] = r;
            return;
        }
        Ty ty = Front::tyOf(T[p].s);
        if (ty != T_VOID && T[p].k == K_ID) {
            bool fprT = T[p].s == "PPC_FPR";
            p++;
            bool ptr = eat('*');
            if (ptr && isId("const"))
                p++;
            sv nm = T[p++].s;
            if (T[p - 1].k != K_ID)
                bail("decl name");
            if (ptr) {
                if (ty != T_U8)
                    bail("pointer");
                int v = decl(nm, T_PTR);
                {
                    Op &o = op(O_MOVI);
                    o.d = vars[v].vreg;
                    o.sz = 8;
                }
                if (eat('=')) {
                    Node *n = expr();
                    if (n->k == N_CALL)
                        setRange(v, n);
                    else if (n->k != N_NUM)
                        bail("pointer init");
                }
                need(';');
                return;
            }
            if (eat('[')) {
                Node *n = expr();
                need(']');
                if (n->k != N_NUM)
                    bail("array size");
                int v = decl(nm, ty);
                int es = ty == T_U8 ? 1 : ty == T_U16 ? 2 : ty == T_U32 ? 4 : 0;
                if (!es)
                    bail("array type");
                F.arrBytes = (F.arrBytes + 15) & ~15;
                vars[v].arr = F.arrBytes;
                vars[v].arrn = es;
                F.arrBytes += int(n->v) * es;
                if (eat('{')) {
                    if (!isP('}'))
                        bail("array init");
                    p++;
                }
                if (eat('='))
                    bail("array init");
                need(';');
                return;
            }
            if (eat('=')) {
                if (fprT && isId("PPC_FPR")) {
                    p++;
                    need('{');
                    need('}');
                    need(';');
                    int v = decl(nm, ty);
                    op(O_FZERO).d = vars[v].vreg;
                    return;
                }
                Node *n = expr();
                need(';');
                fixFields(n);
                Val x = evx(n);
                int v = decl(nm, ty);
                wr(v, x);
                return;
            }
            if (eat('{')) {
                if (!isP('}')) {
                    Node *n = expr();
                    need('}');
                    need(';');
                    Val x = ev(n);
                    int v = decl(nm, ty);
                    wr(v, x);
                    return;
                }
                p++;
                need(';');
                int v = decl(nm, ty);
                Val z;
                z.t = ty;
                z.k = true;
                wr(v, z);
                return;
            }
            need(';');
            decl(nm, ty);
            return;
        }
        if (isId("PpcExtendedPs1") && T[p + 1].k == K_ID) {
            p++;
            sv nm = T[p++].s;
            if (isP('{')) {
                p++;
                need('}');
            }
            need(';');
            int v = decl(nm, T_F64);
            vars[v].ext = true;
            Val z;
            z.t = T_F64;
            z.k = true;
            wr(v, z);
            return;
        }
        if (cst)
            bail("const:" + std::string(T[p].s));
        Node *l = post(unary());
        if (eat('=')) {
            Node *r = expr();
            need(';');
            if (l->k == N_VAR && vars[l->v].ty == T_PTR) {
                if (r->k != N_CALL)
                    bail("range assign");
                setRange((int)l->v, r);
                return;
            }
            if (l->k == N_VAR && vars[l->v].range) {
                if (r->k != N_CALL)
                    bail("range assign");
                setRange((int)l->v, r);
                return;
            }
            fixFields(r);
            Val x = evx(r);
            if (l->k == N_VAR) {
                wr((int)l->v, x);
                return;
            }
            if (l->k == N_CTXF) {
                stctx(l, x);
                return;
            }
            if (l->k == N_IDX && l->a->k == N_VAR && vars[l->a->v].arr >= 0 && l->b->k == N_NUM) {
                Var &v = vars[l->a->v];
                x = cast(x, v.ty);
                int q = reg(x);
                Op &o = op(O_STS);
                o.a = q;
                o.imm = v.arr + l->b->v * v.arrn;
                o.sz = (u8)v.arrn;
                return;
            }
            bail("assign target");
        }
        need(';');
        exprStmt(l);
    }
    void callStmt(bool guard) {
        p++;
        need('(');
        if (T[p].k != K_NUM)
            bail("call");
        u32 target = (u32)T[p++].v;
        need(',');
        if (!isId("MKW_TRANSLATED_BODY"))
            bail("call body");
        p++;
        need('(');
        sv fn = T[p++].s;
        need(')');
        need(',');
        p++;
        u32 mask = 0;
        if (guard) {
            need(',');
            mask = (u32)T[p++].v & 0xffffc000u;
        }
        need(')');
        need(';');
        if (target == g_createPath)
            bail("call with options");
        std::vector<std::pair<int, int>> sv_;
        for (int i = 14; i < 32; i++)
            if (mask >> i & 1) {
                Op &o = op(O_LDC);
                o.imm = 152 + i * 8;
                o.sz = 8;
                int d = o.d = nv(T_F64);
                sv_.push_back({i, d});
            }
        int q = F.sym(std::string(fn));
        op(O_CALLG).imm = q;
        for (auto &s : sv_) {
            Op &o = op(O_STC);
            o.imm = 152 + s.first * 8;
            o.a = s.second;
            o.sz = 8;
        }
    }
    void ifStmt() {
        p++;
        if (isP('(') && (isId("MkwStateFreeAbiEnabled", 1) || isId("const", 1))) {
            skipParen();
            attr();
            skipStmt();
            if (isId("else")) {
                p++;
                stmt();
            }
            return;
        }
        if (isP('(') && isId("auto", 1)) { // if (auto* x = ResolvePsqPairHostD<D>(a); x) [[likely]] {..} else {..}
            p += 2;
            need('*');
            sv nm = T[p++].s;
            need('=');
            Node *n = expr();
            need(';');
            p++;
            if (eat(P2('&', '&')))
                p++;
            need(')');
            attr();
            if (n->k != N_CALL || n->s != "MemoryInline::ResolvePsqPairHostD")
                bail("if auto");
            Addr a = addr(n->args[0]);
            int lc = lab(), le = lab();
            Op &o = op(O_BR);
            o.sub = 99;
            o.a = a.base;
            o.imm = a.disp;
            o.lab = lc;
            o.fl = F_COLDBR;
            Addr old = stackPairs;
            stackPairs = a;
            size_t m = scope.size();
            decl(nm, T_PTR);
            stmt();
            while (scope.size() > m) {
                vix.erase(scope.back().first);
                scope.pop_back();
            }
            stackPairs = old;
            label(le);
            if (!isId("else"))
                bail("pairs else");
            p++;
            int b = (int)F.ops.size();
            label(lc);
            stmt();
            jmp(le);
            coldRange.push_back({b, (int)F.ops.size()});
            epoch++;
            return;
        }
        need('(');
        Node *c = expr();
        need(')');
        int at = attr();
        (void)at;
        // the pair store covers both words, its fallback writes the same words one by one
        {
            Node *x = c;
            bool neg = false;
            while (x->k == N_UN && x->op == '!') {
                neg = !neg;
                x = x->a;
            }
            if (x->k == N_CALL &&
                (x->s == "MemoryInline::WriteResolvedPair32" || x->s == "MemoryInline::WriteResolvedPair16")) {
                if (!neg)
                    bail("pair store test");
                Node *r = x->args[0];
                if (r->k != N_VAR)
                    bail("pair store range");
                Var &v = vars[r->v];
                int h = x->s.back() == '2' ? 4 : 2;
                if (v.range == 1) {
                    Addr a;
                    a.base = v.vreg;
                    a.disp = x->args[1]->v;
                    storeWide(a, x->args[2], h, false, -1, 0);
                    skipStmt();
                    return;
                }
                // checked range: the fallback statements already do exactly the two stores
                stmt();
                return;
            }
            if (x->k == N_FIELD && x->s == "valid" && x->a->k == N_VAR) {
                auto it = prefs.find(vars[x->a->v].name);
                if (it == prefs.end() || neg)
                    bail("valid");
                u8 k = vars[it->second.range].range;
                if (k == 1 || k == 3) {
                    stmt();
                    skipElse();
                } else {
                    skipStmt();
                    if (!isId("else"))
                        bail("valid else");
                    p++;
                    stmt();
                }
                return;
            }
            if (x->k == N_VAR && vars[x->v].range) {
                if (neg)
                    bail("neg range");
                u8 k = vars[x->v].range;
                if (k != 2) {
                    stmt();
                    skipElse();
                    return;
                }
            }
            if (x->k == N_VAR && vars[x->v].ty == T_PTR && !vars[x->v].range)
                bail("unset range");
        }
        fixFields(c);
        if (isP('{') && isId("goto", 1) && T[p + 3].k == K_P && T[p + 3].p == ';' && T[p + 4].k == K_P &&
            T[p + 4].p == '}' && !isId("else", 5)) {
            int l = labOf(T[p + 2].s);
            branch(c, true, l);
            p += 5;
            return;
        }
        int le = lab();
        int k = branch(c, false, le);
        if (k == 0) {
            stmt();
            skipElse();
            label(le);
            epoch--;
            return;
        } // always taken
        if (k == 1) {
            F.ops.pop_back();
            skipStmt();
            label(le);
            epoch--;
            if (isId("else")) {
                p++;
                if (isId("if"))
                    ifStmt();
                else
                    stmt();
            }
            return;
        }
        stmt();
        if (isId("else")) {
            p++;
            int l2 = lab();
            jmp(l2);
            label(le);
            if (isId("if"))
                ifStmt();
            else
                stmt();
            label(l2);
        } else
            label(le);
    }
    void switchStmt() {
        p++;
        need('(');
        Node *n = expr();
        need(')');
        Val v = ev(n);
        v = cast(v, T_U32);
        int r = reg(v);
        {
            int c = nv(T_U32);
            Op &o = op(O_MOV);
            o.d = c;
            o.a = r;
            r = c;
        }
        need('{');
        std::vector<std::pair<u32, int>> cs;
        int ldef = -1, lend = lab();
        std::unordered_map<size_t, int> at;
        int d = 0;
        for (size_t q = p; d >= 0; q++) {
            Tok &t = T[q];
            if (t.k == K_END)
                bail("eof");
            if (t.k == K_P && t.p == '{')
                d++;
            else if (t.k == K_P && t.p == '}')
                d--;
            else if (d == 0 && t.k == K_ID && t.s == "case") {
                if (T[q + 1].k != K_NUM)
                    bail("case value");
                int l = lab();
                cs.push_back({(u32)T[q + 1].v, l});
                at[q] = l;
            } else if (d == 0 && t.k == K_ID && t.s == "default") {
                ldef = lab();
                at[q] = ldef;
            }
        }
        std::sort(cs.begin(), cs.end());
        int dl = ldef >= 0 ? ldef : lend;
        search(r, cs, 0, (int)cs.size(), dl);
        breakStack.push_back(lend);
        size_t m = scope.size();
        while (!isP('}')) {
            auto it = at.find(p);
            if (it != at.end()) {
                label(it->second);
                p += T[p].s == "case" ? 2 : 1;
                need(':');
                continue;
            }
            stmt();
        }
        p++;
        breakStack.pop_back();
        while (scope.size() > m) {
            vix.erase(scope.back().first);
            scope.pop_back();
        }
        label(lend);
    }
    void cmpbr(int r, u32 k, int cc, int l) {
        Op &o = op(O_BR);
        o.a = r;
        o.imm = (int32_t)k;
        o.fl = F_IMMB;
        o.sub = (u8)cc;
        o.lab = l;
    }
    void search(int r, std::vector<std::pair<u32, int>> &c, int a, int b, int dl) {
        if (b - a <= 3) {
            for (int i = a; i < b; i++)
                cmpbr(r, c[i].first, C_E, c[i].second);
            jmp(dl);
            return;
        }
        int m = (a + b) / 2, l = lab();
        cmpbr(r, c[m].first, C_AE, l);
        search(r, c, a, m, dl);
        op(O_LABEL).lab = l;
        search(r, c, m, b, dl);
    }

    bool jumpFrame = false;
    void function() { // at '{' of the body
        vix.clear();
        vars.clear();
        labs.clear();
        scope.clear();
        prefs.clear();
        coldRange.clear();
        breakStack.clear();
        epoch = 0;
        F.reset();
        stackPairs = Addr{};
        need('{');
        F.jump = jumpFrame = isId("GuestJumpFrame");
        if (jumpFrame) {
            p += 3;
            if (!isId("guest_jump_entry"))
                bail("jump frame");
            p += 2;
            if (!isId("try"))
                bail("jump try");
            p++;
            need('{');
            jumpReg = nv(T_PTR, true);
            op(O_PARAM).d = jumpReg;
        }
        while (!isP('}')) {
            if (T[p].k == K_END)
                bail("eof");
            stmt();
        }
        p++;
        op(O_RET);
        if (jumpFrame) {
            if (!isId("catch"))
                bail("jump catch");
            while (!isId("guest_jump_entry"))
                p++;
            p++;
            need(';');
            need('}');
        }
        F.warmEnd = (int)F.ops.size();
        if (!coldRange.empty()) {
            std::vector<Op> w, c;
            w.reserve(F.ops.size());
            size_t i = 0;
            for (auto &r : coldRange) {
                w.insert(w.end(), F.ops.begin() + i, F.ops.begin() + r.first);
                c.insert(c.end(), F.ops.begin() + r.first, F.ops.begin() + r.second);
                i = r.second;
            }
            w.insert(w.end(), F.ops.begin() + i, F.ops.end());
            F.warmEnd = (int)w.size();
            w.insert(w.end(), c.begin(), c.end());
            F.ops.swap(w);
        }
    }
};
