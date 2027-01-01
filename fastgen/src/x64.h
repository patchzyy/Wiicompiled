// liveness, register allocation, x64 encoding
#pragma once
#include "object.h"
#include <bit>
struct Func;
enum { RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8, R9, R10, R11, R12, R13, R14, R15 };
struct Back {
    Func &F;
    Obj &O;
    std::vector<u8> &X;
    Back(Func &f, Obj &o) : F(f), O(o), X(o.text) {}
    struct Blk {
        int b, e, s0 = -1, s1 = -1;
        std::vector<int> sx;
        int depth = 0;
        bool reach = false;
    };
    std::vector<Blk> B;
    std::vector<int> labBlk;
    std::vector<int> loc; // register, or -(slot+2)
    int slots = 0;
    u32 used = 0;
    bool calls = false;
    int frame = 0, arrOff = 0, slotOff = 0;
    std::vector<u8> deadOp;
    std::vector<u64> li, lo, ue, df;
    int W = 0;

    template <class G> static void uses(const Op &o, const std::vector<int> &args, G g) {
        if (o.a >= 0)
            g(o.a);
        if (o.b >= 0)
            g(o.b);
        if (o.c >= 0)
            g(o.c);
        if (o.e >= 0)
            g(o.e);
        if (o.code == O_HCALL || o.code == O_WCALL)
            for (int i = 0; i < o.nargs; i++)
                if (args[o.args + i] >= 0)
                    g(args[o.args + i]);
    }
    template <class G> static void usesMut(Op &o, std::vector<int> &args, G g) {
        if (o.a >= 0)
            o.a = g(o.a);
        if (o.b >= 0)
            o.b = g(o.b);
        if (o.c >= 0)
            o.c = g(o.c);
        if (o.e >= 0)
            o.e = g(o.e);
        if (o.code == O_HCALL || o.code == O_WCALL)
            for (int i = 0; i < o.nargs; i++)
                if (args[o.args + i] >= 0)
                    args[o.args + i] = g(args[o.args + i]);
    }
    static bool effect(u8 c) {
        switch (c) {
        case O_LABEL:
        case O_JMP:
        case O_BR:
        case O_BT:
        case O_BRF:
        case O_SWITCH:
        case O_RET:
        case O_STC:
        case O_STCI:
        case O_STG:
        case O_STP:
        case O_STPI:
        case O_STGI:
        case O_STS:
        case O_LDPAIR:
        case O_STPAIR:
        case O_STSCP:
        case O_HCALL:
        case O_WCALL:
        case O_CALLB:
        case O_CALLG:
        case O_WIT:
        case O_PARAM:
            return true;
        }
        return false;
    }
    static bool isBr(const Op &o) {
        return o.lab >= 0 && (o.code == O_JMP || o.code == O_BR || o.code == O_BT || o.code == O_BRF);
    }

    void cfg() {
        B.clear();
        labBlk.assign(F.nlab, -1);
        auto &P = F.ops;
        int n = (int)P.size();
        int b = 0;
        for (int i = 0; i < n; i++) {
            if (P[i].code == O_LABEL && i > b) {
                B.push_back({b, i});
                b = i;
            }
            if (P[i].code == O_LABEL)
                labBlk[P[i].lab] = (int)B.size();
            if (P[i].code == O_RET || P[i].code == O_JMP || isBr(P[i])) {
                B.push_back({b, i + 1});
                b = i + 1;
            }
        }
        if (b < n)
            B.push_back({b, n});
        int nb = (int)B.size();
        for (int i = 0; i < nb; i++) {
            Op &l = P[B[i].e - 1];
            if (isBr(l)) {
                B[i].s1 = labBlk[l.lab];
                if (B[i].s1 < 0)
                    throw Bail{"missing label"};
            }
            if (l.code != O_JMP && l.code != O_RET && i + 1 < nb)
                B[i].s0 = i + 1;
        }
        // reachability
        std::vector<int> st{0};
        if (nb)
            B[0].reach = true;
        while (!st.empty()) {
            int x = st.back();
            st.pop_back();
            for (int s : {B[x].s0, B[x].s1})
                if (s >= 0 && !B[s].reach) {
                    B[s].reach = true;
                    st.push_back(s);
                }
        }
        for (int i = 0; i < nb; i++) {
            if (!B[i].reach) {
                for (int k = B[i].b; k < B[i].e; k++)
                    if (P[k].code != O_LABEL)
                        P[k].code = O_NOP;
                B[i].s0 = B[i].s1 = -1;
            }
        }
        for (int i = 0; i < nb; i++)
            if (B[i].s1 >= 0 && B[i].s1 <= i && P[B[i].b].code != O_NOP && i - B[i].s1 < 4000)
                for (int k = B[i].s1; k <= i; k++)
                    if (B[k].depth < 4)
                        B[k].depth++;
    }
    static bool bit(const u64 *w, int i) { return w[i >> 6] >> (i & 63) & 1; }
    static void set(u64 *w, int i) { w[i >> 6] |= 1ull << (i & 63); }
    static void clr(u64 *w, int i) { w[i >> 6] &= ~(1ull << (i & 63)); }

    std::vector<int> gix, gv; // dense index of variables that live across blocks
    void live() {
        int nb = (int)B.size(), nv = (int)F.vr.size();
        gix.assign(nv, -1);
        gv.clear();
        auto &P = F.ops;
        // a vreg needs a global bit when it is used before its definition in some block
        std::vector<int> seen(nv, -1);
        for (int b = 0; b < nb; b++)
            for (int i = B[b].b; i < B[b].e; i++) {
                uses(P[i], F.args, [&](int v) {
                    if (seen[v] != b && gix[v] < 0) {
                        gix[v] = (int)gv.size();
                        gv.push_back(v);
                    }
                });
                if (P[i].d >= 0)
                    seen[P[i].d] = b;
            }
        W = (int(gv.size()) + 63) / 64;
        if (!W)
            W = 1;
        size_t z = size_t(nb) * W;
        li.assign(z, 0);
        lo.assign(z, 0);
        ue.assign(z, 0);
        df.assign(z, 0);
        for (int b = 0; b < nb; b++) {
            u64 *u = &ue[size_t(b) * W], *d = &df[size_t(b) * W];
            for (int i = B[b].b; i < B[b].e; i++) {
                uses(P[i], F.args, [&](int v) {
                    int g = gix[v];
                    if (g >= 0 && !bit(d, g))
                        set(u, g);
                });
                if (P[i].d >= 0 && gix[P[i].d] >= 0)
                    set(d, gix[P[i].d]);
            }
        }
        bool ch = true;
        while (ch) {
            ch = false;
            for (int b = nb - 1; b >= 0; b--) {
                u64 *I = &li[size_t(b) * W], *Q = &lo[size_t(b) * W];
                for (int s : {B[b].s0, B[b].s1})
                    if (s >= 0) {
                        u64 *S = &li[size_t(s) * W];
                        for (int w = 0; w < W; w++)
                            Q[w] |= S[w];
                    }
                for (int w = 0; w < W; w++) {
                    u64 n = ue[size_t(b) * W + w] | (Q[w] & ~df[size_t(b) * W + w]);
                    if (n != I[w]) {
                        I[w] = n;
                        ch = true;
                    }
                }
            }
        }
    }
    // removes dead ops; true when something went away that may make more dead
    void dce() {
        auto &P = F.ops;
        int nb = (int)B.size(), nv = (int)F.vr.size();
        std::vector<u32> lv(nv, 0);
        u32 st = 0;
        for (int b = nb - 1; b >= 0; b--) {
            st++;
            u64 *Q = &lo[size_t(b) * W];
            for (int w = 0; w < W; w++)
                for (u64 m = Q[w]; m; m &= m - 1)
                    lv[gv[w * 64 + std::countr_zero(m)]] = st;
            for (int i = B[b].e - 1; i >= B[b].b; i--) {
                Op &o = P[i];
                if (o.code == O_NOP)
                    continue;
                if (o.d >= 0 && lv[o.d] != st) {
                    if (!effect(o.code)) {
                        o.code = O_NOP;
                        o.a = o.b = o.c = o.e = o.d = -1;
                        continue;
                    }
                    if (o.code == O_HCALL)
                        o.d = -1;
                }
                if (o.d >= 0)
                    lv[o.d] = st - 1;
                if (o.code == O_MOV || o.code == O_FMOV)
                    if (o.d == o.a) {
                        lv[o.d] = st;
                        o.code = O_NOP;
                        o.a = o.d = -1;
                        continue;
                    }
                uses(o, F.args, [&](int v) { lv[v] = st; });
            }
        }
    }
    // gives every independent value its own vreg
    void webs() {
        auto &P = F.ops;
        int nb = (int)B.size();
        if (gv.empty())
            return;
        std::vector<int> baseI(nb + 1), baseO(nb + 1);
        int tot = 0;
        std::vector<int> rk(size_t(nb) * W * 2);
        auto count = [&](std::vector<u64> &s, int b, int off) {
            u64 *q = &s[size_t(b) * W];
            for (int w = 0; w < W; w++) {
                rk[(size_t(b) * 2 + off) * W + w] = tot;
                tot += std::popcount(q[w]);
            }
        };
        for (int b = 0; b < nb; b++) {
            count(li, b, 0);
            count(lo, b, 1);
        }
        std::vector<int> uf(tot);
        for (int i = 0; i < tot; i++)
            uf[i] = i;
        auto fd = [&](int x) {
            while (uf[x] != x)
                x = uf[x] = uf[uf[x]];
            return x;
        };
        auto id = [&](std::vector<u64> &s, int b, int off, int g) {
            u64 w = s[size_t(b) * W + (g >> 6)];
            return rk[(size_t(b) * 2 + off) * W + (g >> 6)] + std::popcount(w & ((1ull << (g & 63)) - 1));
        };
        for (int b = 0; b < nb; b++)
            for (int w = 0; w < W; w++) {
                for (int s : {B[b].s0, B[b].s1})
                    if (s >= 0)
                        for (u64 m = li[size_t(s) * W + w]; m; m &= m - 1) {
                            int g = w * 64 + std::countr_zero(m);
                            uf[fd(id(lo, b, 1, g))] = fd(id(li, s, 0, g));
                        }
                for (u64 m = li[size_t(b) * W + w] & lo[size_t(b) * W + w] & ~df[size_t(b) * W + w]; m; m &= m - 1) {
                    int g = w * 64 + std::countr_zero(m);
                    uf[fd(id(li, b, 0, g))] = fd(id(lo, b, 1, g));
                }
            }
        std::vector<int> name(tot, -1);
        std::vector<char> taken(gv.size(), 0);
        auto fresh = [&](int v) {
            auto q = F.vr[v];
            F.vr.push_back(q);
            return (int)F.vr.size() - 1;
        };
        auto nameOf = [&](int node, int g) {
            int r = fd(node);
            if (name[r] < 0) {
                if (!taken[g]) {
                    taken[g] = 1;
                    name[r] = gv[g];
                } else
                    name[r] = fresh(gv[g]);
            }
            return name[r];
        };
        std::vector<int> cur(gv.size()), stamp(gv.size(), -1);
        for (int b = 0; b < nb; b++) {
            if (!B[b].reach)
                continue;
            // last definition of each live-out variable carries the outgoing name
            std::vector<std::pair<int, int>> &last = lastDef;
            last.clear();
            std::vector<int> &ld = ldv;
            if (ld.size() < gv.size())
                ld.resize(gv.size());
            for (int i = B[b].b; i < B[b].e; i++)
                if (P[i].d >= 0) {
                    int g = gix[P[i].d];
                    if (g >= 0)
                        ld[g] = i;
                }
            for (int i = B[b].b; i < B[b].e; i++) {
                usesMut(P[i], F.args, [&](int v) {
                    int g = v < (int)gix.size() ? gix[v] : -1;
                    if (g < 0)
                        return v;
                    if (stamp[g] != b) {
                        stamp[g] = b;
                        cur[g] = nameOf(id(li, b, 0, g), g);
                    }
                    return cur[g];
                });
                if (P[i].d >= 0) {
                    int v = P[i].d, g = v < (int)gix.size() ? gix[v] : -1;
                    if (g >= 0) {
                        stamp[g] = b;
                        bool out = ld[g] == i && bit(&lo[size_t(b) * W], g);
                        cur[g] = out ? nameOf(id(lo, b, 1, g), g) : fresh(v);
                        P[i].d = cur[g];
                    }
                }
            }
        }
    }
    std::vector<std::pair<int, int>> lastDef;
    std::vector<int> ldv;

    // ---- allocation
    struct Iv {
        int v;
        float w;
        int len;
        std::vector<std::pair<int, int>> s;
        int hint = -1;
        bool cross = false;
        u8 wcross = 0;
    };
    static constexpr int gpOrder[10] = {RSI, RDI, R8, R9, R10, R11, RBP, R12, R13, R14};
    void alloc() {
        auto &P = F.ops;
        int nb = (int)B.size(), nv = (int)F.vr.size();
        loc.assign(nv, -1);
        std::vector<int> ix(nv, -1), open(nv, -1);
        std::vector<Iv> I;
        I.reserve(nv);
        auto get = [&](int v) -> Iv & {
            if (ix[v] < 0) {
                ix[v] = (int)I.size();
                I.emplace_back();
                I.back().v = v;
                I.back().w = 0;
                I.back().len = 0;
            }
            return I[ix[v]];
        };
        static const float fq[5] = {1, 8, 50, 200, 600};
        std::vector<int> cp; // call positions, negative for win64
        calls = false;
        for (int b = nb - 1; b >= 0; b--) {
            if (!B[b].reach)
                continue;
            float f = fq[B[b].depth];
            if (B[b].b >= F.warmEnd)
                f = 0.01f;
            int S = B[b].b * 2, E = B[b].e * 2;
            u64 *Q = &lo[size_t(b) * W];
            for (int w = 0; w < W; w++)
                for (u64 m = Q[w]; m; m &= m - 1) {
                    int v = gv[w * 64 + std::countr_zero(m)];
                    get(v);
                    open[v] = E;
                }
            for (int i = B[b].e - 1; i >= B[b].b; i--) {
                Op &o = P[i];
                if (o.code == O_NOP)
                    continue;
                if (o.code == O_CALLG || o.code == O_HCALL || o.code == O_WCALL) {
                    calls = true;
                    cp.push_back(o.code == O_WCALL ? -i - 1 : i);
                }
                if (o.d >= 0) {
                    Iv &q = get(o.d);
                    q.w += f;
                    int e = open[o.d] >= 0 ? open[o.d] : i * 2 + 3;
                    q.s.push_back({i * 2 + 2, e});
                    q.len += e - i * 2 - 2;
                    open[o.d] = -1;
                    if (o.code == O_MOV || o.code == O_FMOV) {
                        if (q.hint < 0)
                            q.hint = o.a;
                        Iv &z = get(o.a);
                        if (z.hint < 0)
                            z.hint = o.d;
                    } else if (o.a >= 0 && F.vr[o.a].fp == F.vr[o.d].fp && o.code != O_LDG) {
                        Iv &z = get(o.d);
                        if (z.hint < 0)
                            z.hint = o.a;
                    }
                }
                uses(o, F.args, [&](int v) {
                    Iv &q = get(v);
                    q.w += f;
                    if (open[v] < 0)
                        open[v] = i * 2 + 1;
                });
            }
            u64 *L = &li[size_t(b) * W];
            for (int w = 0; w < W; w++)
                for (u64 m = L[w]; m; m &= m - 1) {
                    int v = gv[w * 64 + std::countr_zero(m)];
                    if (open[v] >= 0) {
                        Iv &q = get(v);
                        q.s.push_back({S, open[v]});
                        q.len += open[v] - S;
                        open[v] = -1;
                    }
                }
            for (int i = B[b].b; i < B[b].e && false; i++) {
            }
        }
        int n = (int)P.size() * 2 + 4, ow = n / 64 + 1;
        occ.assign(size_t(32) * ow, 0); // one bit per position and register
        auto mark = [&](int r, int a, int e) {
            u64 *o = &occ[size_t(r) * ow];
            for (int i = a >> 6; i <= (e - 1) >> 6; i++) {
                u64 m = ~0ull;
                if (i == a >> 6)
                    m &= ~0ull << (a & 63);
                if (i == (e - 1) >> 6)
                    m &= ~0ull >> (63 - ((e - 1) & 63));
                o[i] |= m;
            }
        };
        auto busy = [&](int r, int a, int e) {
            u64 *o = &occ[size_t(r) * ow];
            for (int i = a >> 6; i <= (e - 1) >> 6; i++) {
                u64 m = ~0ull;
                if (i == a >> 6)
                    m &= ~0ull << (a & 63);
                if (i == (e - 1) >> 6)
                    m &= ~0ull >> (63 - ((e - 1) & 63));
                if (o[i] & m)
                    return true;
            }
            return false;
        };
        for (int c : cp) {
            bool win = c < 0;
            int i = win ? -c - 1 : c;
            int q = i * 2 + 1;
            if (!win) {
                for (int r : {RSI, RDI, R8, R9, R10, R11})
                    mark(r, q, q + 1);
                for (int r = 3; r < 16; r++)
                    mark(16 + r, q, q + 1);
            } else {
                for (int r : {R8, R9, R10, R11})
                    mark(r, q, q + 1);
                for (int r = 3; r < 6; r++)
                    mark(16 + r, q, q + 1);
            }
        }
        std::vector<int> ord(I.size());
        for (size_t i = 0; i < ord.size(); i++)
            ord[i] = (int)i;
        for (Iv &q : I)
            q.w /= float(q.len + 4);
        std::sort(ord.begin(), ord.end(), [&](int a, int b) { return I[a].w != I[b].w ? I[a].w > I[b].w : a < b; });
        used = 0;
        slots = 0;
        std::vector<std::vector<std::pair<int, int>>> so;
        for (int k : ord) {
            Iv &q = I[k];
            if (q.s.empty())
                continue;
            bool fp = F.vr[q.v].fp;
            int r = -1;
            auto fits = [&](int x) {
                for (auto &s : q.s)
                    if (busy(x, s.first, s.second))
                        return false;
                return true;
            };
            int h = q.hint >= 0 ? loc[q.hint] : -1;
            if (h >= 0 && F.vr[q.hint].fp == fp) {
                int x = h + (fp ? 16 : 0);
                if (fits(x))
                    r = x;
            }
            if (r < 0) {
                if (fp) {
                    for (int x = 3; x < 16; x++)
                        if (fits(16 + x)) {
                            r = 16 + x;
                            break;
                        }
                } else
                    for (int x : gpOrder) {
                        if (!fits(x))
                            continue;
                        bool cs = x == RBP || x >= R12;
                        if (cs && !(used >> x & 1) && q.w * float(q.len + 4) < 2.5f)
                            continue;
                        r = x;
                        break;
                    }
            }
            if (r < 0) {
                loc[q.v] = -2;
                continue;
            }
            for (auto &s : q.s)
                mark(r, s.first, s.second);
            loc[q.v] = fp ? r - 16 : r;
            if (!fp)
                used |= 1u << r;
        }
        // stack slots, shared by values that are never live together
        std::vector<std::vector<u64>> sl;
        for (int k : ord) {
            Iv &q = I[k];
            if (q.s.empty() || loc[q.v] != -2)
                continue;
            size_t z = 0;
            for (; z < sl.size() && z < 64; z++) {
                bool bad = false;
                for (auto &s : q.s) {
                    for (int i = s.first >> 6; i <= (s.second - 1) >> 6 && !bad; i++) {
                        u64 m = ~0ull;
                        if (i == s.first >> 6)
                            m &= ~0ull << (s.first & 63);
                        if (i == (s.second - 1) >> 6)
                            m &= ~0ull >> (63 - ((s.second - 1) & 63));
                        if (sl[z][i] & m)
                            bad = true;
                    }
                    if (bad)
                        break;
                }
                if (!bad)
                    break;
            }
            if (z == sl.size() || z == 64) {
                z = sl.size();
                sl.emplace_back(ow, 0);
            }
            for (auto &s : q.s)
                for (int i = s.first; i < s.second; i++)
                    sl[z][i >> 6] |= 1ull << (i & 63);
            loc[q.v] = -2 - (int)z;
        }
        slots = (int)sl.size();
    }
    std::vector<u64> occ;
    // ---- x64 encoding
    struct M {
        int base = -1, idx = -1;
        i64 disp = 0;
        u32 rip = 0;
    };
    void b(u8 x) { X.push_back(x); }
    void d32(u32 x) {
        size_t n = X.size();
        X.resize(n + 4);
        memcpy(&X[n], &x, 4);
    }
    void d64(u64 x) {
        d32(u32(x));
        d32(u32(x >> 32));
    }
    void rel(u32 sym, i64 add, int tail = 0) {
        O.rt.push_back({u32(X.size()), sym, 4});
        d32(u32(add - tail));
    }
    void modrm(int reg, const M &m, int tail = 0) {
        reg &= 7;
        if (m.rip) {
            b(u8(reg << 3 | 5));
            rel(m.rip, m.disp, tail);
            return;
        }
        bool sib = m.idx >= 0 || (m.base & 7) == 4;
        int mod = m.disp == 0 && (m.base & 7) != 5 ? 0 : m.disp == (int8_t)m.disp ? 1 : 2;
        b(u8(mod << 6 | reg << 3 | (sib ? 4 : (m.base & 7))));
        if (sib)
            b(u8((m.idx >= 0 ? (m.idx & 7) : 4) << 3 | (m.base & 7)));
        if (mod == 1)
            b(u8(m.disp));
        else if (mod == 2)
            d32(u32(m.disp));
    }
    void rex(int w, int reg, int idx, int base, bool force = false) {
        u8 r = u8(0x40 | w << 3 | (reg >> 3 & 1) << 2 | ((idx >= 0 ? idx : 0) >> 3 & 1) << 1 |
                  ((base >= 0 ? base : 0) >> 3 & 1));
        if (r != 0x40 || force)
            b(r);
    }
    void rr(int op, int reg, int rm, int w = 0, bool f = false) {
        rex(w, reg, -1, rm, f);
        if (op > 0xff) {
            b(0x0f);
        }
        b(u8(op));
        b(u8(0xC0 | (reg & 7) << 3 | (rm & 7)));
    }
    void rm(int op, int reg, const M &m, int w = 0, bool f = false, int tail = 0) {
        rex(w, reg, m.idx, m.base, f);
        if (op > 0xff)
            b(0x0f);
        b(u8(op));
        modrm(reg, m, tail);
    }
    void mov(int d, int s, int w = 0) {
        if (d != s)
            rr(0x8B, d, s, w);
    }
    void movi(int d, u32 v) {
        if (!v) {
            rr(0x33, d, d);
            return;
        }
        rex(0, 0, -1, d);
        b(u8(0xB8 | (d & 7)));
        d32(v);
    }
    void movi_keep(int d, u32 v) {
        rex(0, 0, -1, d);
        b(u8(0xB8 | (d & 7)));
        d32(v);
    }
    void movi64(int d, u64 v) {
        if (v <= 0xffffffffu) {
            movi(d, u32(v));
            return;
        }
        rex(1, 0, -1, d);
        b(u8(0xB8 | (d & 7)));
        d64(v);
    }
    void ali(int s, int r, i64 v, int w = 0) {
        rex(w, 0, -1, r);
        if (v == (int8_t)v) {
            b(0x83);
            b(u8(0xC0 | s << 3 | (r & 7)));
            b(u8(v));
        } else if (r == 0) {
            b(u8(s << 3 | 5));
            d32(u32(v));
        } else {
            b(0x81);
            b(u8(0xC0 | s << 3 | (r & 7)));
            d32(u32(v));
        }
    }
    void alim(int s, const M &m, i64 v, int w = 0) {
        rex(w, 0, m.idx, m.base);
        bool s8 = v == (int8_t)v;
        b(s8 ? 0x83 : 0x81);
        modrm(s, m);
        if (s8)
            b(u8(v));
        else
            d32(u32(v));
    }
    void lea(int d, int base, i64 disp, int idx = -1, int w = 0) {
        if (base < 0) {
            movi_keep(d, u32(disp));
            return;
        }
        if (!disp && idx < 0) {
            mov(d, base, w);
            return;
        }
        M m;
        m.base = base;
        m.idx = idx;
        m.disp = disp;
        rm(0x8D, d, m, w);
    }
    void sh(int s, int r, int c, int w = 0) {
        rex(w, 0, -1, r);
        if (c == 1) {
            b(0xD1);
            b(u8(0xC0 | s << 3 | (r & 7)));
        } else {
            b(0xC1);
            b(u8(0xC0 | s << 3 | (r & 7)));
            b(u8(c));
        }
    }
    void vexp(int pp, int mm, int w, int reg, int v, int idx, int base) {
        int R = !(reg >> 3 & 1), Xx = !((idx >= 0 ? idx : 0) >> 3 & 1), Bb = !((base >= 0 ? base : 0) >> 3 & 1);
        int vv = (~v & 15) << 3;
        if (Xx && Bb && mm == 1 && !w) {
            b(0xC5);
            b(u8(R << 7 | vv | pp));
        } else {
            b(0xC4);
            b(u8(R << 7 | Xx << 6 | Bb << 5 | mm));
            b(u8(w << 7 | vv | pp));
        }
    }
    void v3(int pp, int op, int d, int s1, int s2, int mm = 1, int w = 0) {
        vexp(pp, mm, w, d, s1, -1, s2);
        b(u8(op));
        b(u8(0xC0 | (d & 7) << 3 | (s2 & 7)));
    }
    void v3m(int pp, int op, int d, int s1, const M &m, int mm = 1, int w = 0, int tail = 0) {
        vexp(pp, mm, w, d, s1, m.idx, m.base);
        b(u8(op));
        modrm(d, m, tail);
    }
    void movx(int d, int s) {
        if (d != s) {
            if (s >= 8 && d < 8)
                v3(0, 0x29, s, 0, d);
            else
                v3(0, 0x28, d, 0, s);
        }
    }
    M slot(int v) {
        M m;
        m.base = RSP;
        m.disp = slotOff + (-2 - loc[v]) * 8;
        return m;
    }
    M ctxm(i64 o) {
        M m;
        m.base = RBX;
        m.disp = o - 128;
        return m;
    }
    M con(int o) {
        M m;
        m.rip = SYM_CONST;
        m.disp = o;
        return m;
    }
    int rg(int v, int s) {
        if (loc[v] >= 0)
            return loc[v];
        if (loc[v] == -1)
            throw Bail{"value without a place"};
        rm(0x8B, s, slot(v), F.vr[v].sz == 8);
        return s;
    }
    int xg(int v, int s) {
        if (loc[v] >= 0)
            return loc[v];
        if (loc[v] == -1)
            throw Bail{"value without a place"};
        v3m(F.vr[v].sz == 8 ? 3 : 2, 0x10, s, 0, slot(v));
        return s;
    }
    bool sp(int v) { return loc[v] < -1; }
    int dr(int v, int s) { return loc[v] >= 0 ? loc[v] : s; }
    void wb(int v, int r) {
        if (loc[v] >= 0)
            mov(loc[v], r, F.vr[v].sz == 8);
        else
            rm(0x89, r, slot(v), F.vr[v].sz == 8);
    }
    void wbx(int v, int r) {
        if (loc[v] >= 0)
            movx(loc[v], r);
        else
            v3m(F.vr[v].sz == 8 ? 3 : 2, 0x11, r, 0, slot(v));
    }
    struct Jmp {
        u32 pos;
        int lab;
        u8 cc;
    };
    std::vector<Jmp> js;
    std::vector<u32> lpos; // pos of the opcode
    void jcc(int cc, int l) {
        js.push_back({u32(X.size()), l, u8(cc)});
        b(0x0F);
        b(u8(0x80 | cc));
        d32(0);
    }
    void jmp(int l) {
        js.push_back({u32(X.size()), l, 0xff});
        b(0xE9);
        d32(0);
    }
    int nl() {
        lpos.push_back(0);
        return (int)lpos.size() - 1;
    }
    void lb(int l) { lpos[l] = u32(X.size()); }
    void call(const std::string &s) {
        b(0xE8);
        rel(O.sym(s), 0);
    }
    struct Stub {
        int lab, back;
        u8 kind;
        const char *sym;
        Op o;
        int res;
    };
    std::vector<Stub> st;
    int stub(u8 kind, const char *s, const Op &o, int &back) {
        int l = nl();
        back = nl();
        st.push_back({l, back, kind, s, o, 0});
        return l;
    }
    M gm(const Op &o, int s) {
        M m;
        if (o.a < 0) {
            movi_keep(s, u32(o.imm));
            m.base = R15;
            m.idx = s;
            return m;
        }
        m.base = R15;
        m.idx = rg(o.a, s);
        m.disp = o.imm;
        return m;
    }
    void setcc(int cc, int r) {
        rex(0, 0, -1, r, r >= 4);
        b(0x0F);
        b(u8(0x90 | cc));
        b(u8(0xC0 | (r & 7)));
    }
    void cmov(int cc, int d, int s, int w = 0) { rr(0x140 | cc, d, s, w); }
    void cmpOp(const Op &o) { // sets the flags for br, set, sel
        int w = o.sz == 8;
        if (o.code == O_BRF || o.code == O_SETF) {
            int a = xg(o.a, 0), c = xg(o.b, 1);
            v3(o.sz == 8 ? 1 : 0, 0x2E, a, 0, c);
            return;
        }
        bool test = o.code == O_BT || o.code == O_SETT || (o.code == O_SEL && (o.fl & F_NEG));
        if (test) {
            if ((o.fl & F_IMMB || o.b < 0) && o.imm != -1) {
                if (sp(o.a)) {
                    rex(w, 0, -1, RSP);
                    b(0xF7);
                    modrm(0, slot(o.a));
                } else {
                    int r = loc[o.a];
                    if (!w && u32(o.imm) < 256) {
                        rex(0, 0, -1, r, r >= 4);
                        b(0xF6);
                        b(u8(0xC0 | (r & 7)));
                        b(u8(o.imm));
                        return;
                    }
                    rex(w, 0, -1, r);
                    b(0xF7);
                    b(u8(0xC0 | (r & 7)));
                }
                d32(u32(o.imm));
                return;
            }
            if (o.b < 0) {
                if (sp(o.a))
                    alim(7, slot(o.a), 0, w);
                else
                    rr(0x85, loc[o.a], loc[o.a], w);
                return;
            }
            int a = rg(o.a, RAX);
            if (sp(o.b))
                rm(0x85, a, slot(o.b), w);
            else
                rr(0x85, a, loc[o.b], w);
            return;
        }
        if (o.fl & F_IMMB) {
            if (sp(o.a))
                alim(7, slot(o.a), o.imm, w);
            else if (!o.imm)
                rr(0x85, loc[o.a], loc[o.a], w);
            else
                ali(7, loc[o.a], o.imm, w);
            return;
        }
        int a = rg(o.a, RAX);
        if (sp(o.b))
            rm(0x3B, a, slot(o.b), w);
        else
            rr(0x3B, a, loc[o.b], w);
    }
    void minChk(int r, bool dbl, int lab) {
        v3m(dbl ? 1 : 0, 0x54, 1, r, con(dbl ? C_ABS64 : C_ABS32));
        M m = con(dbl ? C_SWAP8 : C_MIN32);
        v3m(dbl ? 1 : 0, 0x2E, 1, 0, m);
        jcc(C_E, lab);
    }
    void nanChk(int r, bool dbl, int lab) {
        v3(dbl ? 1 : 0, 0x2E, r, 0, r);
        jcc(C_P, lab);
    }
    void pairChk(int r, bool mn, int lab) {
        if (mn) {
            v3m(0, 0x54, 1, r, con(C_ABS32));
            v3m(0, 0xC2, 1, 1, con(C_MIN32), 1, 0, 1);
            b(8);
        } else {
            v3(0, 0xC2, 1, r, r);
            b(3);
        }
        v3(0, 0x50, RAX, 0, 1);
        b(0xA8);
        b(3);
        jcc(C_NE, lab);
    }
    void clr(int d, u32 mask) { ali(A_AND, d, (int32_t)~mask); }
    template <class V>
    void pmove(std::vector<std::pair<int, int>> &mv, V mvf, int tmp) { // dst <- src, resolved as a parallel move
        while (!mv.empty()) {
            bool any = false;
            for (size_t i = 0; i < mv.size(); i++) {
                bool blocked = false;
                for (size_t j = 0; j < mv.size(); j++)
                    if (j != i && mv[j].second == mv[i].first)
                        blocked = true;
                if (!blocked) {
                    if (mv[i].first != mv[i].second)
                        mvf(mv[i].first, mv[i].second);
                    mv.erase(mv.begin() + i);
                    any = true;
                    break;
                }
            }
            if (!any) {
                mvf(tmp, mv[0].second);
                int s = mv[0].second;
                for (auto &m : mv)
                    if (m.second == s)
                        m.second = tmp;
            }
        }
    }
    void xcall(const Op &o) {
        bool win = o.code == O_WCALL;
        static const int si[6] = {RDI, RSI, RDX, RCX, R8, R9}, wi[4] = {RCX, RDX, R8, R9};
        std::vector<std::pair<int, int>> mi, mf;
        std::vector<std::pair<int, int>> late;
        int ni = 0, nf = 0;
        for (int k = 0; k < o.nargs; k++) {
            int v = F.args[o.args + k];
            if (v >= 0 && F.vr[v].fp) {
                int d = win ? k : nf++;
                if (sp(v))
                    late.push_back({100 + d, v});
                else
                    mf.push_back({d, loc[v]});
            } else {
                int d = win ? wi[k] : si[ni++];
                if (v < 0 || sp(v))
                    late.push_back({d, v});
                else
                    mi.push_back({d, loc[v]});
            }
        }
        pmove(mi, [&](int d, int s) { mov(d, s, 1); }, RAX);
        pmove(mf, [&](int d, int s) { movx(d, s); }, 2);
        for (auto &l : late) {
            if (l.first >= 100) {
                int v = l.second;
                v3m(F.vr[v].sz == 8 ? 3 : 2, 0x10, l.first - 100, 0, slot(v));
            } else if (l.second == -2) {
                M m;
                m.base = RBX;
                m.disp = -128;
                rm(0x8D, l.first, m, 1);
            } else if (l.second <= -10) {
                M m;
                m.rip = SYM_DATA;
                m.disp = siteBase + (-10 - l.second) * 8;
                rm(0x8D, l.first, m, 1);
            } else
                rm(0x8B, l.first, slot(l.second), F.vr[l.second].sz == 8);
        }
        call(F.syms[o.imm]);
        if (o.d >= 0) {
            if (F.vr[o.d].fp)
                wbx(o.d, 0);
            else
                wb(o.d, RAX);
        }
    }
    int siteBase = 0;

    void emit(const Op &o) {
        int w = o.sz == 8, bk, L;
        switch (o.code) {
        case O_NOP:
        case O_WIT:
            return;
        case O_LABEL:
            lb(o.lab);
            return;
        case O_JMP:
            jmp(o.lab);
            return;
        case O_RET:
            epilogue();
            return;
        case O_BR:
            if (o.sub == 99) {
                lea(RAX, o.a < 0 ? -1 : rg(o.a, RAX), (int32_t)u32(o.imm + 0x34000007));
                ali(7, RAX, 0x02000007);
                jcc(C_B, o.lab);
                return;
            }
            cmpOp(o);
            jcc(o.sub, o.lab);
            return;
        case O_BT:
            cmpOp(o);
            jcc(o.sub, o.lab);
            return;
        case O_BRF:
            cmpOp(o);
            if (o.sub == C_FEQ) {
                int s = nl();
                jcc(C_P, s);
                jcc(C_E, o.lab);
                lb(s);
            } else if (o.sub == C_FNE) {
                jcc(C_P, o.lab);
                jcc(C_NE, o.lab);
            } else
                jcc(o.sub, o.lab);
            return;
        case O_SET:
        case O_SETT:
            cmpOp(o);
            setcc(o.sub, RAX);
            {
                int d = dr(o.d, RAX);
                rr(0x1B6, d, RAX);
                if (sp(o.d))
                    wb(o.d, d);
            }
            return;
        case O_SETF:
            cmpOp(o);
            if (o.sub == C_FEQ) {
                setcc(C_E, RAX);
                setcc(C_P ^ 1, RCX);
                rr(0x22, RAX, RCX);
            } else if (o.sub == C_FNE) {
                setcc(C_NE, RAX);
                setcc(C_P, RCX);
                rr(0x0A, RAX, RCX);
            } else
                setcc(o.sub, RAX);
            rr(0x1B6, RAX, RAX);
            wb(o.d, RAX);
            return;
        case O_SEL: {
            Op c = o;
            cmpOp(c);
            int w2 = o.args == 8;
            int d = dr(o.d, RAX);
            int x = rg(o.c, RCX), y = rg(o.e, RDX);
            if (d == x && d != y)
                cmov(o.sub ^ 1, d, y, w2);
            else {
                mov(d, y, w2);
                cmov(o.sub, d, x, w2);
            }
            if (sp(o.d))
                wb(o.d, d);
            return;
        }
        case O_MOV:
            if (sp(o.d)) {
                int r = rg(o.a, RAX);
                wb(o.d, r);
            } else if (sp(o.a))
                rm(0x8B, loc[o.d], slot(o.a), F.vr[o.a].sz == 8);
            else
                mov(loc[o.d], loc[o.a], F.vr[o.d].sz == 8);
            return;
        case O_MOVI:
            if (w) {
                int d = dr(o.d, RAX);
                movi64(d, u64(o.imm));
                if (sp(o.d))
                    wb(o.d, d);
                return;
            }
            if (sp(o.d)) {
                if (F.vr[o.d].sz == 8) {
                    movi(RAX, u32(o.imm));
                    wb(o.d, RAX);
                    return;
                }
                M m = slot(o.d);
                rex(0, 0, -1, RSP);
                b(0xC7);
                modrm(0, m);
                d32(u32(o.imm));
            } else
                movi(loc[o.d], u32(o.imm));
            return;
        case O_ALU: {
            if (o.fl & F_IMMB) {
                if (sp(o.d) && loc[o.d] == loc[o.a]) {
                    alim(o.sub, slot(o.d), o.imm, w);
                    return;
                }
                int d = dr(o.d, RAX);
                if (o.sub == A_ADD) {
                    int a = rg(o.a, d == RAX ? RAX : d);
                    if (a == d)
                        ali(A_ADD, d, o.imm, w);
                    else
                        lea(d, a, o.imm, -1, w);
                    if (sp(o.d))
                        wb(o.d, d);
                    return;
                }
                if (o.sub == A_AND && !w && (o.imm == 0xff || o.imm == 0xffff)) {
                    int a = rg(o.a, RAX);
                    rr(o.imm == 0xff ? 0x1B6 : 0x1B7, d, a, 0, a >= 4);
                    if (sp(o.d))
                        wb(o.d, d);
                    return;
                }
                int a = rg(o.a, d);
                mov(d, a, w);
                ali(o.sub, d, o.imm, w);
                if (sp(o.d))
                    wb(o.d, d);
                return;
            }
            int a = o.a, c = o.b;
            int d = dr(o.d, RAX);
            bool comm = o.sub != A_SUB;
            if (comm && ((loc[c] >= 0 && loc[c] == d) || (sp(a) && !sp(c))))
                std::swap(a, c);
            if (loc[c] >= 0 && loc[c] == d && loc[a] != d) {
                int x = rg(a, RAX);
                if (x != RAX)
                    mov(RAX, x, w);
                rr(o.sub << 3 | 3, RAX, loc[c], w);
                wb(o.d, RAX);
                return;
            }
            if (o.sub == A_ADD && !sp(a) && !sp(c) && loc[a] != d && loc[c] != d) {
                lea(d, loc[a], 0, loc[c], w);
                if (sp(o.d))
                    wb(o.d, d);
                return;
            }
            int x = rg(a, d);
            mov(d, x, w);
            if (sp(c))
                rm(o.sub << 3 | 3, d, slot(c), w);
            else
                rr(o.sub << 3 | 3, d, loc[c], w);
            if (sp(o.d))
                wb(o.d, d);
            return;
        }
        case O_IMUL: {
            int d = dr(o.d, RAX);
            if (o.fl & F_IMMB) {
                bool s8 = o.imm == (int8_t)o.imm;
                if (sp(o.a)) {
                    M m = slot(o.a);
                    rex(w, d, -1, RSP);
                    b(s8 ? 0x6B : 0x69);
                    modrm(d, m);
                } else {
                    rex(w, d, -1, loc[o.a]);
                    b(s8 ? 0x6B : 0x69);
                    b(u8(0xC0 | (d & 7) << 3 | (loc[o.a] & 7)));
                }
                if (s8)
                    b(u8(o.imm));
                else
                    d32(u32(o.imm));
            } else {
                int a = o.a, c = o.b;
                if (loc[c] >= 0 && loc[c] == d)
                    std::swap(a, c);
                int x = rg(a, d);
                mov(d, x, w);
                if (sp(c))
                    rm(0x1AF, d, slot(c), w);
                else
                    rr(0x1AF, d, loc[c], w);
            }
            if (sp(o.d))
                wb(o.d, d);
            return;
        }
        case O_SH: {
            int d = dr(o.d, RAX);
            if (o.sub == S_ROL) {
                if (sp(o.a)) {
                    M m = slot(o.a);
                    vexp(3, 3, 0, d, 0, -1, RSP);
                    b(0xF0);
                    modrm(d, m);
                } else if (loc[o.a] == d) {
                    sh(S_ROL, d, int(o.imm));
                    if (sp(o.d))
                        wb(o.d, d);
                    return;
                } else
                    v3(3, 0xF0, d, 0, loc[o.a], 3);
                b(u8(32 - o.imm));
                if (sp(o.d))
                    wb(o.d, d);
                return;
            }
            int a = rg(o.a, d);
            mov(d, a, w);
            sh(o.sub, d, int(o.imm), w);
            if (sp(o.d))
                wb(o.d, d);
            return;
        }
        case O_SHV: {
            int a = rg(o.a, RAX), c = rg(o.b, RCX);
            int d = dr(o.d, RAX);
            if (o.sub == S_ROL) {
                mov(RCX, c);
                mov(RAX, a);
                b(0xD3);
                b(0xC0);
                wb(o.d, RAX);
                return;
            }
            int W2 = w || (o.fl & F_CHK);
            v3(o.sub == S_SHL ? 1 : 3, 0xF7, d, c, a, 2, W2);
            if (W2 && !w)
                rr(0x8B, d, d);
            if (sp(o.d))
                wb(o.d, d);
            return;
        }
        case O_NOT:
        case O_NEG: {
            int d = dr(o.d, RAX);
            int a = rg(o.a, d);
            mov(d, a, w);
            rex(w, 0, -1, d);
            b(0xF7);
            b(u8(0xC0 | (o.code == O_NOT ? 2 : 3) << 3 | (d & 7)));
            if (sp(o.d))
                wb(o.d, d);
            return;
        }
        case O_EXT: {
            int a = rg(o.a, RAX), d = dr(o.d, RAX);
            switch (o.sub) {
            case E_ZX8:
                rr(0x1B6, d, a, 0, a >= 4);
                break;
            case E_ZX16:
                rr(0x1B7, d, a);
                break;
            case E_SX8:
                rr(0x1BE, d, a, 0, a >= 4);
                break;
            case E_SX16:
                rr(0x1BF, d, a);
                break;
            case E_MOV32:
                rr(0x8B, d, a);
                break;
            case E_SX32:
                rr(0x63, d, a, 1);
                break;
            }
            if (sp(o.d))
                wb(o.d, d);
            return;
        }
        case O_CLZ: {
            int a = rg(o.a, RAX), d = dr(o.d, RAX);
            b(0xF3);
            rr(0x1BD, d, a);
            if (sp(o.d))
                wb(o.d, d);
            return;
        }
        case O_CRI: {
            u32 m = 0xFu << o.lab;
            int d = loc[o.d] >= 0 && (o.b < 0 || loc[o.b] != loc[o.d]) && (o.c < 0 || loc[o.c] != loc[o.d]) ? loc[o.d]
                                                                                                            : RAX;
            int a = rg(o.a, d);
            mov(d, a);
            clr(d, m);
            if (o.fl & F_IMMB) {
                if (o.imm)
                    ali(A_OR, d, (int32_t)(u32(o.imm) << o.lab));
            } else {
                int x = rg(o.b, RCX);
                mov(RCX, x);
                if (o.lab)
                    sh(S_SHL, RCX, o.lab);
                rr(0x0B, d, RCX);
            }
            if (o.c >= 0) {
                int x = rg(o.c, RCX);
                mov(RCX, x);
                sh(S_SHR, RCX, 31);
                if (o.lab)
                    sh(S_SHL, RCX, o.lab);
                rr(0x0B, d, RCX);
            }
            if (loc[o.d] != d)
                wb(o.d, d);
            return;
        }
        case O_CRT: {
            int a = rg(o.b, RAX);
            if (o.fl & F_IMMB) {
                if (!o.imm)
                    rr(0x85, a, a);
                else
                    ali(7, a, o.imm);
            } else if (sp(o.c))
                rm(0x3B, a, slot(o.c));
            else
                rr(0x3B, a, loc[o.c]);
            movi_keep(RAX, 4u << o.lab);
            movi_keep(RCX, 8u << o.lab);
            movi_keep(RDX, 2u << o.lab);
            cmov(o.sub ? C_L : C_B, RAX, RCX);
            cmov(C_E, RAX, RDX);
            int x = rg(o.a, RCX);
            mov(RCX, x);
            clr(RCX, 0xFu << o.lab);
            rr(0x0B, RAX, RCX);
            if (o.e >= 0) {
                int y = rg(o.e, RCX);
                mov(RCX, y);
                sh(S_SHR, RCX, 31);
                if (o.lab)
                    sh(S_SHL, RCX, o.lab);
                rr(0x0B, RAX, RCX);
            }
            wb(o.d, RAX);
            return;
        }
        case O_CRF: {
            int a = xg(o.b, 0), c = xg(o.c, 1);
            v3(w ? 1 : 0, 0x2E, c, 0, a);
            movi_keep(RAX, 8u << o.lab);
            movi_keep(RCX, 2u << o.lab);
            movi_keep(RDX, 4u << o.lab);
            cmov(C_E, RAX, RCX);
            cmov(C_B, RAX, RDX);
            movi_keep(RCX, 1u << o.lab);
            cmov(C_P, RAX, RCX);
            int x = rg(o.a, RCX);
            mov(RCX, x);
            clr(RCX, 0xFu << o.lab);
            rr(0x0B, RAX, RCX);
            wb(o.d, RAX);
            return;
        }
        case O_LDC:
            if (F.vr[o.d].fp) {
                int d = dr(o.d, 0);
                v3m(w ? 3 : 2, 0x10, d, 0, ctxm(o.imm));
                if (sp(o.d))
                    wbx(o.d, d);
            } else {
                int d = dr(o.d, RAX);
                rm(0x8B, d, ctxm(o.imm));
                if (sp(o.d))
                    wb(o.d, d);
            }
            return;
        case O_STC:
            if (F.vr[o.a].fp) {
                int a = xg(o.a, 0);
                v3m(w ? 3 : 2, 0x11, a, 0, ctxm(o.imm));
            } else {
                int a = rg(o.a, RAX);
                rm(0x89, a, ctxm(o.imm));
            }
            return;
        case O_STCI: {
            M m = ctxm(o.lab);
            rex(0, 0, -1, RBX);
            b(0xC7);
            modrm(0, m);
            d32(u32(o.imm));
            return;
        }
        case O_LDG: {
            M m = gm(o, RCX);
            load(o, m);
            return;
        }
        case O_LDP: {
            M m;
            m.base = rg(o.a, RCX);
            m.disp = o.imm;
            load(o, m);
            return;
        }
        case O_STG:
            store(o);
            return;
        case O_RANGE: {
            int a = o.a < 0 ? -1 : rg(o.a, RAX);
            lea(RAX, a, o.a < 0 ? o.imm : o.imm);
            u32 n = u32(o.lab);
            lea(RCX, RAX, (int32_t)(0x34000000u + n - 1));
            ali(7, RCX, 0x02000000 + n - 1);
            L = stub(3, nullptr, o, bk);
            jcc(C_B, L);
            ali(7, RAX, -(i64)n);
            jcc(C_A, L);
            int d = dr(o.d, RAX);
            lea(d, R15, 0, RAX, 1);
            if (sp(o.d))
                wb(o.d, d);
            lb(bk);
            return;
        }
        case O_STS: {
            M m;
            m.base = RSP;
            m.disp = arrOff + o.imm;
            int a = rg(o.a, RAX);
            if (o.sz == 2)
                b(0x66);
            rm(o.sz == 1 ? 0x88 : 0x89, a, m, 0, o.sz == 1 && a >= 4);
            return;
        }
        case O_PARAM:
            wb(o.d, RSI);
            return;
        case O_LDS: {
            int d = dr(o.d, RAX);
            M m;
            m.base = RSP;
            m.disp = arrOff + o.imm;
            rm(0x8B, d, m);
            if (sp(o.d))
                wb(o.d, d);
            return;
        }
        case O_LEAS: {
            int d = dr(o.d, RAX);
            M m;
            m.base = RSP;
            m.disp = arrOff + o.imm;
            rm(0x8D, d, m, 1);
            if (sp(o.d))
                wb(o.d, d);
            return;
        }
        case O_FMOV:
            if (sp(o.a) && !sp(o.d)) {
                xg2(o.a, loc[o.d]);
                return;
            }
            {
                int a = xg(o.a, 0);
                wbx(o.d, a);
            }
            return;
        case O_FZERO: {
            int d = dr(o.d, 0);
            v3(0, 0x57, d, d, d);
            if (sp(o.d))
                wbx(o.d, d);
            return;
        }
        case O_MOVD: {
            int d = dr(o.d, 0);
            if (sp(o.a))
                v3m(1, 0x6E, d, 0, slot(o.a));
            else
                v3(1, 0x6E, d, 0, loc[o.a]);
            if (sp(o.d))
                wbx(o.d, d);
            return;
        }
        case O_MOVR: {
            if (sp(o.a)) {
                rm(0x8B, dr(o.d, RAX), slot(o.a));
            } else
                v3(1, 0x7E, loc[o.a], 0, dr(o.d, RAX));
            if (sp(o.d))
                wb(o.d, RAX);
            return;
        }
        case O_FNEG:
        case O_FABS: {
            int d = dr(o.d, 0), a = xg(o.a, 0);
            int q = o.code == O_FNEG ? (w ? C_SIGN64 : C_SIGN32) : (w ? C_ABS64 : C_ABS32);
            v3m(w ? 1 : 0, o.code == O_FNEG ? 0x57 : 0x54, d, a, con(q));
            if (sp(o.d))
                wbx(o.d, d);
            return;
        }
        case O_PNEG:
        case O_PABS: {
            int d = dr(o.d, 0), a = xg(o.a, 0);
            v3m(0, o.code == O_PNEG ? 0x57 : 0x54, d, a, con(o.code == O_PNEG ? C_SIGN32 : C_ABS32));
            if (sp(o.d))
                wbx(o.d, d);
            return;
        }
        case O_SS2SD:
        case O_SD2SS: {
            int d = dr(o.d, 0), a = xg(o.a, 0);
            v3(o.code == O_SS2SD ? 2 : 3, 0x5A, d, a, a);
            if (sp(o.d))
                wbx(o.d, d);
            return;
        }
        case O_WIDEN: {
            int a = xg(o.a, 0);
            L = stub(1, "fgs_widen", o, bk);
            nanChk(a, false, L);
            int d = dr(o.d, 0);
            v3(2, 0x5A, d, a, a);
            if (sp(o.d))
                wbx(o.d, d);
            lb(bk);
            return;
        }
        case O_FBIN: {
            static const u8 oc[4] = {0x58, 0x5C, 0x59, 0x5E};
            static const char *ns[3][4] = {{"fgs_adds", "fgs_subs", "fgs_muls", "fgs_divs"},
                                           {"fgs_addd", "fgs_subd", "fgs_muld", "fgs_divd"},
                                           {"fgs_addr", "fgs_subr", "fgs_mulr", "fgs_divr"}};
            int a = xg(o.a, 0), c = xg(o.b, 1),
                d = loc[o.d] >= 0 && loc[o.d] != loc[o.a] && loc[o.d] != loc[o.b] ? loc[o.d] : 0;
            bool rnd = o.fl & F_MIN;
            if (o.fl & F_PURE) {
                v3(w ? 3 : 2, oc[o.sub], d, a, c);
                if (loc[o.d] != d)
                    wbx(o.d, d);
                return;
            }
            L = stub(1, ns[rnd ? 2 : w][o.sub], o, bk);
            if (rnd) {
                v3(3, oc[o.sub], 0, a, c);
                v3(3, 0x5A, d, 0, 0);
                minChk(d, false, L);
            } else {
                v3(w ? 3 : 2, oc[o.sub], d, a, c);
                if (o.sub == 2 || (!w && o.sub == 3))
                    minChk(d, w, L);
                else
                    nanChk(d, w, L);
            }
            if (loc[o.d] != d)
                wbx(o.d, d);
            lb(bk);
            return;
        }
        case O_FMAS: {
            int a = xg(o.a, 1), c = xg(o.b, 2);
            xg2(o.c, 0);
            static const char *ns[4] = {"fgs_fmas", "fgs_fmss", "fgs_fnmas", "fgs_fnmss"};
            int k = (o.fl & F_SUBT ? 1 : 0) | (o.fl & F_NEG ? 2 : 0);
            L = stub(1, ns[k], o, bk);
            v3(1, o.fl & F_SUBT ? 0xBB : 0xB9, 0, a, c, 2);
            minChk(0, false, L);
            int d = dr(o.d, 0);
            if (o.fl & F_NEG) {
                v3m(0, 0x57, d, 0, con(C_SIGN32));
                if (sp(o.d))
                    wbx(o.d, d);
            } else
                wbx(o.d, 0);
            lb(bk);
            return;
        }
        case O_PBIN: {
            static const u8 oc[4] = {0x58, 0x5C, 0x59, 0x5E};
            static const char *ns[4] = {"fgs_padd", "fgs_psub", "fgs_pmul", "fgs_pdiv"};
            int a = xg(o.a, 0), c = xg(o.b, 1),
                d = loc[o.d] >= 0 && loc[o.d] != loc[o.a] && loc[o.d] != loc[o.b] ? loc[o.d] : 0;
            L = stub(1, ns[o.sub], o, bk);
            v3(0, oc[o.sub], d, a, c);
            pairChk(d, o.sub >= 2, L);
            if (loc[o.d] != d)
                wbx(o.d, d);
            lb(bk);
            return;
        }
        case O_PFMA: {
            int a = xg(o.a, 1), c = xg(o.b, 2);
            xg2(o.c, 0);
            L = stub(1, o.fl & F_SUBT ? "fgs_pmsub" : "fgs_pmadd", o, bk);
            v3(1, o.fl & F_SUBT ? 0xBA : 0xB8, 0, a, c, 2);
            pairChk(0, true, L);
            wbx(o.d, 0);
            lb(bk);
            return;
        }
        case O_FORCES: {
            int a = xg(o.a, 0);
            int d = loc[o.d] >= 0 && loc[o.d] != loc[o.a] ? loc[o.d] : 0;
            if (a == 0 && d == 0) {
                movx(2, 0);
                a = 2;
            }
            L = stub(1, "fgs_forces", o, bk);
            v3(3, 0x5A, d, a, a);
            v3(1, 0x7E, d, 0, RAX);
            {
                M m;
                m.base = RAX;
                m.idx = RAX;
                m.disp = -2;
                rm(0x8D, RAX, m);
            }
            ali(7, RAX, 0x01000000);
            jcc(C_B, L);
            if (loc[o.d] != d)
                wbx(o.d, d);
            lb(bk);
            return;
        }
        case O_F25: {
            fbits(o.a, RAX);
            L = stub(1, "fgs_f25", o, bk);
            {
                M m;
                m.base = RAX;
                m.idx = RAX;
                m.disp = -2;
                rm(0x8D, RCX, m, 1);
            }
            sh(S_SHR, RCX, 53, 1);
            jcc(C_E, L);
            ali(7, RCX, 0x7ff);
            jcc(C_E, L);
            ali(A_ADD, RAX, 1 << 27, 1);
            ali(A_AND, RAX, (int32_t)0xF0000000, 1);
            toX(o.d, RAX);
            lb(bk);
            return;
        }
        case O_CVS: {
            fbits(o.a, RAX);
            L = stub(2, "fgs_cvs", o, bk);
            mov(RCX, RAX, 1);
            sh(S_SHR, RCX, 52, 1);
            ali(A_AND, RCX, 0x7ff);
            ali(A_SUB, RCX, 874);
            ali(7, RCX, 22);
            jcc(C_BE, L);
            mov(RCX, RAX, 1);
            sh(S_SHR, RCX, 32, 1);
            ali(A_AND, RCX, (int32_t)0xC0000000);
            sh(S_SHR, RAX, 29, 1);
            ali(A_AND, RAX, 0x3FFFFFFF);
            rr(0x0B, RAX, RCX);
            wb(o.d, RAX);
            lb(bk);
            return;
        }
        case O_NARROW: {
            fbits(o.a, RAX);
            L = stub(1, "fgs_narrow", o, bk);
            sh(S_SHR, RAX, 52, 1);
            ali(A_AND, RAX, 0x7ff);
            ali(7, RAX, 0x7ff);
            jcc(C_E, L);
            ali(A_SUB, RAX, 874);
            ali(7, RAX, 22);
            jcc(C_BE, L);
            int a = xg(o.a, 0), d = dr(o.d, 0);
            v3(3, 0x5A, d, a, a);
            if (sp(o.d))
                wbx(o.d, d);
            lb(bk);
            return;
        }
        case O_GETPS0: {
            int a = xg(o.a, 0), d = dr(o.d, 0);
            v3(2, 0x16, d, 0, a);
            if (sp(o.d))
                wbx(o.d, d);
            return;
        }
        case O_BC0:
        case O_BC1: {
            int a = xg(o.a, 0), d = dr(o.d, 0);
            v3(0, 0xC6, d, a, a);
            b(o.code == O_BC0 ? 0x55 : 0);
            if (sp(o.d))
                wbx(o.d, d);
            return;
        }
        case O_PACK: {
            int a = xg(o.a, 0), c = xg(o.b, 1), d = dr(o.d, 0);
            v3(0, 0x14, d, c, a);
            if (sp(o.d))
                wbx(o.d, d);
            return;
        }
        case O_PACKI: {
            int a = rg(o.a, RAX);
            mov(RAX, a);
            sh(S_SHL, RAX, 32, 1);
            int c = rg(o.b, RCX);
            rr(0x0B, RAX, c, 1);
            toX(o.d, RAX);
            return;
        }
        case O_MERGE: {
            int A = o.sub >> 1, Bq = o.sub & 1, a = xg(o.a, 0), c = xg(o.b, 1), d = dr(o.d, 0);
            if (A && Bq)
                v3(0, 0x14, d, c, a);
            else if (!A && Bq) {
                v3(1, 0x0C, d, c, a, 3);
                b(2);
            } else {
                v3(0, 0xC6, 0, c, a);
                b(u8((1 - Bq) | (1 - A) << 4));
                v3(0, 0xC6, d, 0, 0);
                b(8);
            }
            if (sp(o.d))
                wbx(o.d, d);
            return;
        }
        case O_LDPAIR: {
            L = polChk(o, bk, 4, "fgs_psql");
            M m = gm(o, RCX);
            movbe(m, RAX, 8, false);
            toX(o.d, RAX);
            lb(bk);
            (void)L;
            return;
        }
        case O_STPAIR: {
            L = polChk(o, bk, 5, "fgs_psqst");
            M m = gm(o, RCX);
            int v = xg(o.b, 1);
            v3m(0, 0x54, 0, v, con(C_ABS32));
            v3m(0, 0xC2, 0, 0, con(C_MIN32), 1, 0, 1);
            b(1);
            v3m(0, 0x54, 0, 0, con(C_ABS32));
            v3(0, 0x55, 0, 0, v);
            v3(1, 0x7E, 0, 0, RAX, 1, 1);
            movbe(m, RAX, 8, true);
            lb(bk);
            return;
        }
        case O_STSCP: {
            if (o.fl & F_CHK)
                polChk(o, bk, 5, "fgs_psqscp");
            else
                bk = nl();
            int z = nl(), zb = nl();
            fbits(o.b, RAX);
            mov(RDX, RAX, 1);
            mov(RCX, RAX, 1);
            sh(S_SHR, RDX, 52, 1);
            sh(S_SHR, RCX, 32, 1);
            sh(S_SHR, RAX, 29, 1);
            ali(A_AND, RDX, 0x7ff);
            ali(A_AND, RCX, (int32_t)0xC0000000);
            ali(A_AND, RAX, 0x3FFFFFFF);
            ali(7, RDX, 896);
            jcc(C_BE, z);
            lb(zb);
            rr(0x0B, RCX, RAX);
            M m = gm(o, RAX);
            movbe(m, RCX, 4, true);
            m.disp += 4;
            movbe(m, RCX, 4, true);
            lb(bk);
            zs.push_back({z, zb});
            return;
        }
        case O_HCALL:
        case O_WCALL:
            xcall(o);
            return;
        case O_CALLG:
            call(F.syms[o.imm] + "_fast");
            return;
        }
        throw Bail{"op " + std::to_string(o.code)};
    }
    std::vector<std::pair<int, int>> zs;
    void xg2(int v, int d) {
        if (loc[v] >= 0)
            movx(d, loc[v]);
        else
            v3m(F.vr[v].sz == 8 ? 3 : 2, 0x10, d, 0, slot(v));
    }
    void fbits(int v, int r) {
        if (sp(v))
            rm(0x8B, r, slot(v), 1);
        else
            v3(1, 0x7E, loc[v], 0, r, 1, 1);
    }
    void toX(int v, int r) {
        if (loc[v] >= 0)
            v3(1, 0x6E, loc[v], 0, r, 1, 1);
        else
            rm(0x89, r, slot(v), 1);
    }
    void movbe(const M &m, int r, int sz, bool st_) {
        if (sz == 2)
            b(0x66);
        rex(sz == 8, r, m.idx, m.base);
        b(0x0F);
        b(0x38);
        b(st_ ? 0xF1 : 0xF0);
        modrm(r, m);
    }
    int polChk(const Op &o, int &bk, u8 kind, const char *s) {
        int l = stub(kind, s, o, bk);
        if (o.a < 0) {
            u32 x = u32(o.imm) + 0x34000007u;
            if (x < 0x02000007u)
                jmp(l);
            return l;
        }
        lea(RAX, rg(o.a, RAX), (int32_t)u32(o.imm + 0x34000007));
        ali(7, RAX, 0x02000007);
        jcc(C_B, l);
        return l;
    }
    void load(const Op &o, const M &m) {
        if (F.vr[o.d].fp) {
            movbe(m, RAX, o.sz, false);
            if (o.sz == 8)
                toX(o.d, RAX);
            else if (loc[o.d] >= 0)
                v3(1, 0x6E, loc[o.d], 0, RAX);
            else
                rm(0x89, RAX, slot(o.d));
            return;
        }
        int d = dr(o.d, RAX);
        if (o.sz == 1)
            rm(0x1B6, d, m);
        else if (o.sz == 2) {
            rm(0x1B7, d, m);
            b(0x66);
            rex(0, 0, -1, d);
            b(0xC1);
            b(u8(0xC0 | (d & 7)));
            b(8);
        } else
            movbe(m, d, 4, false);
        if (sp(o.d))
            wb(o.d, d);
    }
    void store(const Op &o) {
        static const char *ns[9] = {0, "fgs_w8", "fgs_w16", 0, "fgs_w32", 0, 0, 0, "fgs_w64"};
        int bk = -1;
        M m;
        if (o.fl & F_HOST) {
            int h = rg(o.c, RCX);
            if (!(o.fl & F_PURE)) {
                int L = stub(2 + 4, ns[o.sz], o, bk);
                rr(0x85, h, h, 1);
                jcc(C_E, L);
            }
            m.base = h;
            m.disp = o.args;
        } else {
            if (o.fl & F_CHK) {
                int L = stub(6, ns[o.sz], o, bk);
                if (o.a < 0) {
                    jmp(L);
                    lb(bk);
                    return;
                }
                lea(RAX, rg(o.a, RAX), (int32_t)u32(o.imm + 0x34000000));
                ali(7, RAX, 0x02000000);
                jcc(C_B, L);
            }
            m = gm(o, RCX);
        }
        if (o.fl & F_IMMB) {
            u32 v = u32(o.lab);
            if (o.sz == 2)
                b(0x66);
            rex(0, 0, m.idx, m.base);
            b(o.sz == 1 ? 0xC6 : 0xC7);
            modrm(0, m);
            if (o.sz == 1)
                b(u8(v));
            else if (o.sz == 2) {
                b(u8(v >> 8));
                b(u8(v));
            } else
                d32(__builtin_bswap32(v));
        } else {
            int r;
            if (F.vr[o.b].fp) {
                r = RDX;
                if (sp(o.b))
                    rm(0x8B, r, slot(o.b), o.sz == 8);
                else
                    v3(1, 0x7E, loc[o.b], 0, r, 1, o.sz == 8);
            } else
                r = rg(o.b, RDX);
            if (o.sz == 1)
                rm(0x88, r, m, 0, r >= 4);
            else
                movbe(m, r, o.sz, true);
        }
        if (bk >= 0)
            lb(bk);
    }
    void stubs() {
        for (auto &z : zs) {
            lb(z.first);
            ali(A_AND, RCX, (int32_t)0x80000000);
            rr(0x33, RAX, RAX);
            jmp(z.second);
        }
        zs.clear();
        for (size_t i = 0; i < st.size(); i++) {
            Stub s = st[i];
            const Op &o = s.o;
            lb(s.lab);
            switch (s.kind) {
            case 1:
            case 2:
                xg2(o.a, 0);
                if (o.b >= 0)
                    xg2(o.b, 1);
                if (o.c >= 0)
                    xg2(o.c, 2);
                call(s.sym);
                if (s.kind == 1)
                    wbx(o.d, 0);
                else
                    wb(o.d, RAX);
                break;
            case 3:
                if (loc[o.d] >= 0)
                    rr(0x33, loc[o.d], loc[o.d]);
                else {
                    M m = slot(o.d);
                    alim(A_AND, m, 0, 1);
                }
                break;
            case 4:
                lea(RAX, o.a < 0 ? -1 : rg(o.a, RAX), o.imm);
                call(s.sym);
                wbx(o.d, 0);
                break;
            case 5:
                lea(RAX, o.a < 0 ? -1 : rg(o.a, RAX), o.imm);
                xg2(o.b, 0);
                call(s.sym);
                break;
            case 6:
                lea(RAX, o.a < 0 ? -1 : rg(o.a, RAX), o.imm);
                if (o.fl & F_IMMB)
                    movi(RCX, u32(o.lab));
                else if (F.vr[o.b].fp)
                    fbits2(o.b, RCX, o.sz == 8);
                else {
                    int r = rg(o.b, RCX);
                    mov(RCX, r);
                }
                call(s.sym);
                break;
            }
            jmp(s.back);
        }
    }
    void fbits2(int v, int r, bool w) {
        if (sp(v))
            rm(0x8B, r, slot(v), w);
        else
            v3(1, 0x7E, loc[v], 0, r, 1, w);
    }
    static constexpr int cs[4] = {RBP, R12, R13, R14};
    void epilogue() {
        if (frame)
            ali(A_ADD, RSP, frame, 1);
        for (int i = 3; i >= 0; i--)
            if (used >> cs[i] & 1) {
                rex(0, 0, -1, cs[i]);
                b(u8(0x58 | (cs[i] & 7)));
            }
        b(0xC3);
    }
    void unwind(u32 beg, u32 end, const std::vector<std::pair<u8, u16>> &codes, u8 prolog) {
        while (O.xdata.size() & 3)
            O.xdata.push_back(0);
        u32 at = u32(O.xdata.size());
        O.xdata.push_back(1);
        O.xdata.push_back(prolog);
        O.xdata.push_back(u8(codes.size()));
        O.xdata.push_back(0);
        for (auto &c : codes) {
            O.xdata.push_back(c.first);
            O.xdata.push_back(u8(c.second));
            if (c.first == 0xFF) {
            }
        }
        if (codes.size() & 1) {
            O.xdata.push_back(0);
            O.xdata.push_back(0);
        }
        u32 p = u32(O.pdata.size());
        O.pdata.resize(p + 12);
        u32 v[3] = {beg, end, at};
        memcpy(&O.pdata[p], v, 12);
        O.rp.push_back({p, 0, 3});
        O.rp.push_back({p + 4, 0, 3});
        O.rp.push_back({p + 8, 1, 3});
    }
    void align() {
        while (X.size() & 15)
            b(0xCC);
    }
    void shrink(u32 beg, size_t r0) {         // near jumps become short where they fit
        std::vector<std::pair<u32, u32>> cut; // position, removed bytes
        for (Jmp &j : js) {
            i64 t = lpos[j.lab], e = j.pos + (j.cc == 0xff ? 5 : 6), d = t - e;
            if (d >= -125 && d <= 127) {
                j.lab = ~j.lab;
                cut.push_back({j.pos + 2, j.cc == 0xff ? 3u : 4u});
            }
        }
        if (!cut.empty()) {
            std::vector<u32> acc(cut.size() + 1, 0);
            for (size_t i = 0; i < cut.size(); i++)
                acc[i + 1] = acc[i] + cut[i].second;
            auto mp = [&](u32 p) {
                size_t k =
                    std::upper_bound(cut.begin(), cut.end(), p,
                                     [](u32 a, const std::pair<u32, u32> &c) { return a < c.first + c.second; }) -
                    cut.begin();
                return p - acc[k];
            };
            for (size_t i = r0; i < O.rt.size(); i++)
                O.rt[i].off = mp(O.rt[i].off);
            for (u32 &l : lpos)
                if (l >= beg)
                    l = mp(l);
            for (Jmp &j : js)
                j.pos = mp(j.pos);
            u32 w_ = cut[0].first, rd = w_;
            for (size_t i = 0; i < cut.size(); i++) {
                u32 n = cut[i].first - rd;
                memmove(&X[w_], &X[rd], n);
                w_ += n;
                rd = cut[i].first + cut[i].second;
            }
            u32 n = u32(X.size()) - rd;
            memmove(&X[w_], &X[rd], n);
            X.resize(w_ + n);
        }
        for (Jmp &j : js) {
            if (j.lab < 0) {
                u32 t = lpos[~j.lab];
                X[j.pos] = j.cc == 0xff ? 0xEB : u8(0x70 | j.cc);
                X[j.pos + 1] = u8(t - (j.pos + 2));
            } else {
                u32 t = lpos[j.lab];
                if (j.cc == 0xff) {
                    X[j.pos] = 0xE9;
                    u32 v = t - (j.pos + 5);
                    memcpy(&X[j.pos + 1], &v, 4);
                } else {
                    u32 v = t - (j.pos + 6);
                    memcpy(&X[j.pos + 2], &v, 4);
                }
            }
        }
    }
    void run() {
        std::string NM(F.name);
        if (F.jump)
            NM += "_jb";
        cfg();
        live();
        dce();
        live();
        dce();
        live();
        webs();
        live();
        alloc();
        siteBase = int(O.data.size());
        for (int i = 0; i < F.sites; i++) {
            u64 one = 1;
            size_t n = O.data.size();
            O.data.resize(n + 8);
            memcpy(&O.data[n], &one, 8);
        }
        bool wc = false;
        for (auto &o : F.ops)
            if (o.code == O_WCALL)
                wc = true;
        int pushes = 0;
        for (int r : cs)
            if (used >> r & 1)
                pushes++;
        arrOff = wc ? 32 : 0;
        slotOff = arrOff + ((F.arrBytes + 15) & ~15);
        frame = slotOff + slots * 8;
        if ((8 + pushes * 8 + frame) & 15)
            frame += 8;
        if (frame > 4000)
            throw Bail{"large frame"};
        align();
        u32 beg = u32(X.size());
        size_t r0 = O.rt.size();
        O.defs.push_back({O.sym(NM + "_fast"), beg});
        std::vector<std::pair<u8, u16>> uc;
        js.clear();
        st.clear();
        zs.clear();
        lpos.assign(F.nlab, 0);
        for (int r : cs)
            if (used >> r & 1) {
                rex(0, 0, -1, r);
                b(u8(0x50 | (r & 7)));
                uc.push_back({u8(X.size() - beg), u16(r << 4)});
            }
        if (frame) {
            ali(A_SUB, RSP, frame, 1);
            if (frame <= 128)
                uc.push_back({u8(X.size() - beg), u16(2 | ((frame - 8) / 8) << 4)});
            else {
                uc.push_back({u8((frame / 8) & 0xff), u16((frame / 8) >> 8)});
                uc.push_back({u8(X.size() - beg), 1});
            }
        }
        u8 pl = u8(X.size() - beg);
        for (size_t i = 0; i < F.ops.size(); i++) {
            const Op &o = F.ops[i];
            if (o.code == O_JMP) {
                size_t k = i + 1;
                bool next = false;
                while (k < F.ops.size() && (F.ops[k].code == O_LABEL || F.ops[k].code == O_NOP)) {
                    if (F.ops[k].code == O_LABEL && F.ops[k].lab == o.lab)
                        next = true;
                    k++;
                }
                if (next)
                    continue;
            }
            emit(o);
        }
        stubs();
        shrink(beg, r0);
        std::reverse(uc.begin(), uc.end());
        unwind(beg, u32(X.size()), uc, pl);
        align();
        u32 s = u32(X.size());
        O.defs.push_back({O.sym(NM + "_sysv"), s});
        b(0x53);
        b(0x41);
        b(0x57);
        ali(A_SUB, RSP, 8, 1);
        u8 p2 = u8(X.size() - s);
        {
            M m;
            m.base = RDI;
            m.disp = 128;
            rm(0x8D, RBX, m, 1);
        }
        movi64(R15, 1ull << 44);
        call(NM + "_fast");
        ali(A_ADD, RSP, 8, 1);
        b(0x41);
        b(0x5F);
        b(0x5B);
        b(0xC3);
        unwind(s, u32(X.size()), {{p2, 2}, {3, u16(15 << 4)}, {1, u16(3 << 4)}}, p2);
        u32 e = u32(X.size());
        O.defs.push_back({O.sym(NM), e});
        {
            b(0x48);
            b(0x8D);
            b(0x15);
            rel(O.sym(NM + "_sysv"), 0);
        }
        b(0xE9);
        rel(O.sym("fg_enter"), 0);
        if (F.jump) { // the public names run the body inside the runtime's jump loop
            std::string P(F.name);
            align();
            O.defs.push_back({O.sym(P + "_fast"), u32(X.size())});
            {
                M m;
                m.base = RBX;
                m.disp = -128;
                rm(0x8D, RDI, m, 1);
            }
            O.defs.push_back({O.sym(P + "_sysv"), u32(X.size())});
            b(0x48);
            b(0x8D);
            b(0x35);
            rel(O.sym(NM + "_sysv"), 0);
            b(0xE9);
            rel(O.sym("fgc_jumprun"), 0);
            align();
            O.defs.push_back({O.sym(P), u32(X.size())});
            b(0x48);
            b(0x8D);
            b(0x15);
            rel(O.sym(P + "_sysv"), 0);
            b(0xE9);
            rel(O.sym("fg_enter"), 0);
        }
    }
};
