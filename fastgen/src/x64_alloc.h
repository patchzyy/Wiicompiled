// control flow, liveness, dead code and register allocation
#pragma once
#include "x64_asm.h"
#include "x64_ops.h"
#include <bit>

struct Alloc {
    Func &F;
    explicit Alloc(Func &function) : F(function) {}

    struct Block {
        int b, e, s0 = -1, s1 = -1;
        int depth = 0;
        bool reach = false;
    };
    std::vector<Block> blocks;
    // register, or -(slot + 2) for a stack slot. -1 = never used
    std::vector<int> loc;
    int slots = 0, spilled = 0;
    u32 used = 0;

    bool sp(int v) const { return loc[v] < -1; }

    // ---- operands
    static bool hasInputs(const Op &o) {
        return o.code == O_HCALL || o.code == O_WCALL || o.code == O_CALLS || o.code == O_STW;
    }
    template <class G> static void uses(const Op &o, const std::vector<int> &args, G g) {
        for (int v : {o.a, o.b, o.c, o.e})
            if (v >= 0)
                g(v);
        if (hasInputs(o))
            for (int i = 0; i < o.nargs; i++)
                if (args[o.args + i] >= 0)
                    g(args[o.args + i]);
    }
    template <class G> static void defs(const Op &o, const std::vector<int> &args, G g) {
        if (o.d >= 0)
            g(o.d);
        if (o.code == O_LDW)
            for (int i = 0; i < o.nargs; i++)
                g(args[o.args + i]);
    }
    template <class G> static void renameUses(Op &o, std::vector<int> &args, G g) {
        for (int *v : {&o.a, &o.b, &o.c, &o.e})
            if (*v >= 0)
                *v = g(*v);
        if (hasInputs(o))
            for (int i = 0; i < o.nargs; i++)
                if (args[o.args + i] >= 0)
                    args[o.args + i] = g(args[o.args + i]);
    }
    template <class G> static void renameDefs(Op &o, std::vector<int> &args, G g) {
        if (o.d >= 0)
            o.d = g(o.d);
        if (o.code == O_LDW)
            for (int i = 0; i < o.nargs; i++)
                args[o.args + i] = g(args[o.args + i]);
    }
    static bool isBranch(const Op &o) {
        switch (o.code) {
        case O_JMP:
        case O_BR:
        case O_BT:
        case O_BRF:
        case O_BSLOT:
            return true;
        }
        return false;
    }
    static bool isCall(const Op &o) {
        return o.code == O_HCALL || o.code == O_WCALL || o.code == O_CALLG || o.code == O_CALLS;
    }
    // must stay even when the result is unused
    static bool effect(const Op &o) {
        if (isBranch(o) || isCall(o))
            return true;
        switch (o.code) {
        case O_LDW: // saved registers are volatile in the c++
            return o.sz > 8;
        case O_LABEL:
        case O_SWITCH:
        case O_RET:
        case O_STC:
        case O_STCI:
        case O_STCX:
        case O_STG:
        case O_STGI:
        case O_STP:
        case O_STPI:
        case O_STS:
        case O_STW:
        case O_LDPAIR:
        case O_STPAIR:
        case O_STSCP:
        case O_SAVEF:
        case O_RESTF:
        case O_CALLB:
        case O_GUARD:
        case O_UNGUARD:
        case O_WIT:
            return true;
        }
        return false;
    }
    static void remove(Op &o) {
        o.code = O_NOP;
        o.a = o.b = o.c = o.d = o.e = o.lab = -1;
        o.nargs = 0;
    }

    // ---- control flow
    void cfg() {
        auto &P = F.ops;
        blocks.clear();
        std::vector<int> target(F.nlab, -1);
        int begin = 0;
        const int n = int(P.size());
        for (int i = 0; i < n; i++) {
            if (P[i].code == O_LABEL) {
                if (i > begin)
                    blocks.push_back({begin, i});
                begin = i;
                target[P[i].lab] = int(blocks.size());
            } else if (P[i].code == O_RET || isBranch(P[i])) {
                blocks.push_back({begin, i + 1});
                begin = i + 1;
            }
        }
        if (begin < n)
            blocks.push_back({begin, n});
        const int nb = int(blocks.size());
        for (int i = 0; i < nb; i++) {
            const Op &last = P[blocks[i].e - 1];
            if (isBranch(last)) {
                blocks[i].s1 = target[last.lab];
                if (blocks[i].s1 < 0)
                    throw Bail{"missing label"};
            }
            if (last.code != O_JMP && last.code != O_RET) {
                if (i + 1 < nb)
                    blocks[i].s0 = i + 1;
            }
        }
        std::vector<int> work;
        auto visit = [&](int i) {
            if (i >= 0 && !blocks[i].reach) {
                blocks[i].reach = true;
                work.push_back(i);
            }
        };
        if (nb)
            visit(0);
        while (!work.empty()) {
            const Block block = blocks[work.back()];
            work.pop_back();
            visit(block.s0);
            visit(block.s1);
        }
        for (int i = 0; i < nb; i++) {
            Block &block = blocks[i];
            if (block.reach) {
                const Op &last = P[block.e - 1];
                if (i + 1 == nb && last.code != O_RET && last.code != O_JMP)
                    throw Bail{"function runs past its end"};
                continue;
            }
            for (int k = block.b; k < block.e; k++)
                if (P[k].code != O_LABEL)
                    remove(P[k]);
            block.s0 = block.s1 = -1;
        }
        // cold code at the end returns to the hot path, that is no loop
        for (int i = 0; i < nb && blocks[i].b < F.warmEnd; i++)
            if (blocks[i].s1 >= 0 && blocks[i].s1 <= i && i - blocks[i].s1 < 4000)
                for (int k = blocks[i].s1; k <= i; k++)
                    if (blocks[k].depth < 4)
                        blocks[k].depth++;
    }

    // ---- liveness, only variables that cross blocks get a bit
    int W = 1;
    std::vector<u64> li, lo, ue, df;
    std::vector<int> gix, gv;
    static bool bit(const u64 *w, int i) { return w[i >> 6] >> (i & 63) & 1; }
    static void set(u64 *w, int i) { w[i >> 6] |= 1ull << (i & 63); }
    template <class G> void each(const std::vector<u64> &sets, int block, G g) const {
        const u64 *s = &sets[size_t(block) * W];
        for (int w = 0; w < W; w++)
            for (u64 m = s[w]; m; m &= m - 1)
                g(w * 64 + std::countr_zero(m));
    }

    void live() {
        auto &P = F.ops;
        const int nb = int(blocks.size()), nv = int(F.vr.size());
        gix.assign(nv, -1);
        gv.clear();
        std::vector<int> seen(nv, -1);
        for (int b = 0; b < nb; b++)
            for (int i = blocks[b].b; i < blocks[b].e; i++) {
                uses(P[i], F.args, [&](int v) {
                    if (seen[v] != b && gix[v] < 0) {
                        gix[v] = int(gv.size());
                        gv.push_back(v);
                    }
                });
                defs(P[i], F.args, [&](int v) { seen[v] = b; });
            }
        W = std::max(1, (int(gv.size()) + 63) / 64);
        const size_t size = size_t(nb) * W;
        for (auto *sets : {&li, &lo, &ue, &df})
            sets->assign(size, 0);
        for (int b = 0; b < nb; b++) {
            u64 *used_ = &ue[size_t(b) * W], *defined = &df[size_t(b) * W];
            for (int i = blocks[b].b; i < blocks[b].e; i++) {
                uses(P[i], F.args, [&](int v) {
                    if (gix[v] >= 0 && !bit(defined, gix[v]))
                        set(used_, gix[v]);
                });
                defs(P[i], F.args, [&](int v) {
                    if (gix[v] >= 0)
                        set(defined, gix[v]);
                });
            }
        }
        for (bool changed = true; changed;) {
            changed = false;
            for (int b = nb - 1; b >= 0; b--) {
                u64 *in = &li[size_t(b) * W], *out = &lo[size_t(b) * W];
                for (int s : {blocks[b].s0, blocks[b].s1})
                    if (s >= 0)
                        for (int w = 0; w < W; w++)
                            out[w] |= li[size_t(s) * W + w];
                for (int w = 0; w < W; w++) {
                    const u64 next = ue[size_t(b) * W + w] | (out[w] & ~df[size_t(b) * W + w]);
                    changed |= next != in[w];
                    in[w] = next;
                }
            }
        }
    }

    void dce() {
        auto &P = F.ops;
        std::vector<u32> alive(F.vr.size(), 0);
        u32 stamp = 0;
        for (int b = int(blocks.size()) - 1; b >= 0; b--) {
            stamp++;
            each(lo, b, [&](int g) { alive[gv[g]] = stamp; });
            for (int i = blocks[b].e - 1; i >= blocks[b].b; i--) {
                Op &o = P[i];
                if (o.code == O_NOP)
                    continue;
                if ((o.code == O_MOV || o.code == O_FMOV) && o.d == o.a) {
                    remove(o);
                    continue;
                }
                bool wanted = effect(o);
                defs(o, F.args, [&](int v) { wanted |= alive[v] == stamp; });
                if (!wanted) {
                    remove(o);
                    continue;
                }
                if (isCall(o) && o.d >= 0 && alive[o.d] != stamp)
                    o.d = -1;
                defs(o, F.args, [&](int v) { alive[v] = stamp - 1; });
                uses(o, F.args, [&](int v) { alive[v] = stamp; });
            }
        }
    }

    // gives every independent value of a variable its own vreg
    void webs() {
        if (gv.empty())
            return;
        auto &P = F.ops;
        const int nb = int(blocks.size());
        int total = 0;
        std::vector<int> rank(size_t(nb) * W * 2);
        for (int b = 0; b < nb; b++)
            for (int side = 0; side < 2; side++)
                for (int w = 0; w < W; w++) {
                    rank[(size_t(b) * 2 + side) * W + w] = total;
                    total += std::popcount((side ? lo : li)[size_t(b) * W + w]);
                }
        std::vector<int> parent(total);
        for (int i = 0; i < total; i++)
            parent[i] = i;
        auto find = [&](int x) {
            while (parent[x] != x)
                x = parent[x] = parent[parent[x]];
            return x;
        };
        auto node = [&](int b, int side, int g) {
            const u64 word = (side ? lo : li)[size_t(b) * W + (g >> 6)];
            return rank[(size_t(b) * 2 + side) * W + (g >> 6)] + std::popcount(word & ((1ull << (g & 63)) - 1));
        };
        for (int b = 0; b < nb; b++) {
            for (int s : {blocks[b].s0, blocks[b].s1})
                if (s >= 0)
                    each(li, s, [&](int g) { parent[find(node(b, 1, g))] = find(node(s, 0, g)); });
            each(li, b, [&](int g) {
                if (bit(&lo[size_t(b) * W], g) && !bit(&df[size_t(b) * W], g))
                    parent[find(node(b, 0, g))] = find(node(b, 1, g));
            });
        }
        std::vector<int> name(total, -1);
        std::vector<char> taken(gv.size(), 0);
        auto fresh = [&](int v) {
            const auto copy = F.vr[v];
            F.vr.push_back(copy);
            return int(F.vr.size()) - 1;
        };
        auto nameOf = [&](int b, int side, int g) {
            const int root = find(node(b, side, g));
            if (name[root] < 0) {
                name[root] = taken[g] ? fresh(gv[g]) : gv[g];
                taken[g] = 1;
            }
            return name[root];
        };
        const int known = int(gix.size());
        auto global = [&](int v) { return v < known ? gix[v] : -1; };
        std::vector<int> current(gv.size()), stamp(gv.size(), -1), last(gv.size());
        for (int b = 0; b < nb; b++) {
            if (!blocks[b].reach)
                continue;
            for (int i = blocks[b].b; i < blocks[b].e; i++)
                defs(P[i], F.args, [&](int v) {
                    if (global(v) >= 0)
                        last[global(v)] = i;
                });
            for (int i = blocks[b].b; i < blocks[b].e; i++) {
                renameUses(P[i], F.args, [&](int v) {
                    const int g = global(v);
                    if (g < 0)
                        return v;
                    if (stamp[g] != b) {
                        stamp[g] = b;
                        current[g] = nameOf(b, 0, g);
                    }
                    return current[g];
                });
                renameDefs(P[i], F.args, [&](int v) {
                    const int g = global(v);
                    if (g < 0)
                        return v;
                    stamp[g] = b;
                    const bool out = last[g] == i && bit(&lo[size_t(b) * W], g);
                    return current[g] = out ? nameOf(b, 1, g) : fresh(v);
                });
            }
        }
    }

    // ---- saved registers that only move between the context and guest memory become one vector
    struct Range {
        i64 begin, end;
    };
    // what an op reads or writes of the context by itself
    static bool contextRange(const Op &o, Range &r, bool &write) {
        int size = o.sz;
        r.begin = o.imm;
        write = o.code != O_LDC;
        switch (o.code) {
        case O_LDC:
        case O_STC:
            size = o.sz == 8 ? 8 : 4;
            break;
        case O_STCI:
            size = 4;
            r.begin = o.lab;
            break;
        case O_LDW:
        case O_STW:
            if (!(o.fl & F_CTX))
                return false;
            write = o.code == O_LDW;
            r.begin = o.lab;
            break;
        default:
            return false;
        }
        r.end = r.begin + size;
        return true;
    }
    // can not run code that looks at the context. a guest access that faults is fine: the handler is noexcept,
    // never changes a register and goes back to the same access
    static bool quiet(const Op &o) {
        switch (o.code) {
        case O_STG:
            return o.fl & F_HOST ? o.fl & F_PURE : !(o.fl & F_CHK);
        case O_NOP:
        case O_LABEL:
        case O_JMP:
        case O_BR:
        case O_BT:
        case O_BRF:
        case O_BSLOT:
        case O_MOV:
        case O_MOVI:
        case O_ALU:
        case O_IMUL:
        case O_SH:
        case O_SHV:
        case O_NOT:
        case O_NEG:
        case O_EXT:
        case O_SET:
        case O_SETT:
        case O_SETF:
        case O_SEL:
        case O_CLZ:
        case O_CRI:
        case O_CRT:
        case O_CRF:
        case O_LDC:
        case O_STC:
        case O_STCI:
        case O_LDG:
        case O_LDP:
        case O_LDW:
        case O_STW:
        case O_RANGE:
        case O_LDS:
        case O_STS:
        case O_LEAS:
        case O_SYM:
        case O_FMOV:
        case O_FZERO:
        case O_MOVD:
        case O_MOVR:
        case O_WIT:
            return true;
        }
        return false;
    }
    static bool neighbours(const std::vector<i64> &at, const std::vector<Range> &others) {
        for (size_t i = 0; i < at.size(); i++)
            if (at[i] != at[0] + i64(i) * 4)
                return false;
        for (const Range &r : others)
            if (r.begin < at[0] + i64(at.size()) * 4 && r.end > at[0])
                return false;
        return true;
    }
    static constexpr int nearby = 1024; // ops to look at for one block of registers

    std::vector<int> previous; // the only block that leads to this one, or -1
    std::vector<int> useCount, defCount;
    void countOperands() {
        previous.assign(blocks.size(), -1);
        std::vector<int> entries(blocks.size(), 0);
        if (!entries.empty())
            entries[0] = 1;
        for (size_t b = 0; b < blocks.size(); b++)
            for (int s : {blocks[b].s0, blocks[b].s1})
                if (blocks[b].reach && s >= 0)
                    previous[s] = entries[s]++ ? -1 : int(b);
        useCount.assign(F.vr.size(), 0);
        defCount.assign(F.vr.size(), 0);
        for (const Op &o : F.ops) {
            uses(o, F.args, [&](int v) { useCount[v]++; });
            defs(o, F.args, [&](int v) { defCount[v]++; });
        }
    }
    bool isWord(int v) const { return !F.vr[v].fp && F.vr[v].sz != 8; }

    // offset of the context words that still hold every value this op stores, or -1
    i64 savedFrom(int b, int i) const {
        const Op &o = F.ops[i];
        std::vector<int> want(F.args.begin() + o.args, F.args.begin() + o.args + o.nargs);
        std::vector<i64> at(want.size(), -1);
        std::vector<Range> written;
        size_t left = want.size();
        for (int steps = 0; left && steps < nearby; steps++) {
            if (i == blocks[b].b) {
                b = previous[b];
                if (b < 0)
                    return -1;
                i = blocks[b].e;
                continue;
            }
            const Op &before = F.ops[--i];
            bool made = false;
            defs(before, F.args, [&](int v) { made |= std::find(want.begin(), want.end(), v) != want.end(); });
            if (!made) {
                Range r;
                bool write;
                if (!quiet(before))
                    return -1;
                if (contextRange(before, r, write) && write)
                    written.push_back(r);
                continue;
            }
            const bool copy = before.code == O_MOV && isWord(before.a);
            if ((!copy && (before.code != O_LDC || before.sz == 8)) || !isWord(before.d))
                return -1;
            for (size_t k = 0; k < want.size(); k++)
                if (want[k] == before.d) {
                    want[k] = copy ? before.a : -1;
                    if (!copy) {
                        at[k] = before.imm;
                        left--;
                    }
                }
        }
        return !left && neighbours(at, written) ? at[0] : -1;
    }
    // offset of the context words this op restores when its values go nowhere else, or -1.
    // gone = the ops that do it now
    i64 restoredTo(int b, int i, std::vector<int> &gone) const {
        const Op &o = F.ops[i];
        std::vector<int> held(F.args.begin() + o.args, F.args.begin() + o.args + o.nargs);
        std::vector<i64> at(held.size(), -1);
        std::vector<Range> touched;
        auto single = [&](int v) { return isWord(v) && useCount[v] == 1 && defCount[v] == 1; };
        if (!std::all_of(held.begin(), held.end(), single))
            return -1;
        size_t left = held.size();
        for (int steps = 0; left && steps < nearby; steps++) {
            if (++i == blocks[b].e) {
                const int next = blocks[b].s0 < 0 ? blocks[b].s1 : blocks[b].s1 < 0 ? blocks[b].s0 : -1;
                if (next < 0 || previous[next] != b)
                    return -1;
                b = next;
                i = blocks[b].b - 1;
                continue;
            }
            const Op &later = F.ops[i];
            size_t word = held.size();
            uses(later, F.args, [&](int v) {
                const auto it = std::find(held.begin(), held.end(), v);
                if (it != held.end())
                    word = size_t(it - held.begin());
            });
            if (word == held.size()) {
                Range r;
                bool write;
                if (!quiet(later))
                    return -1;
                if (contextRange(later, r, write))
                    touched.push_back(r);
                continue;
            }
            if (later.code == O_MOV && single(later.d))
                held[word] = later.d;
            else if (later.code == O_STC && later.sz != 8) {
                held[word] = -1;
                at[word] = later.imm;
                left--;
            } else
                return -1;
            gone.push_back(i);
        }
        return !left && neighbours(at, touched) ? at[0] : -1;
    }
    bool directWords() {
        bool changed = false;
        countOperands();
        for (int b = 0; b < int(blocks.size()); b++)
            for (int i = blocks[b].b; i < blocks[b].e; i++) {
                Op &o = F.ops[i];
                if ((o.code != O_LDW && o.code != O_STW) || o.sz <= 8)
                    continue;
                std::vector<int> gone;
                const i64 at = o.code == O_STW ? savedFrom(b, i) : restoredTo(b, i, gone);
                if (at < 0)
                    continue;
                for (int k : gone)
                    remove(F.ops[k]);
                o.fl |= F_CTX;
                o.lab = int(at);
                o.nargs = 0;
                changed = true;
            }
        return changed;
    }

    // ---- allocation by priority. op i reads at 2i, calls clobber at 2i + 1, results start at 2i + 2
    struct Interval {
        int v;
        float weight = 0;
        int length = 0;
        int hint = -1;
        std::vector<std::pair<int, int>> spans;
    };
    struct Occupancy { // one bit per position
        int words;
        std::vector<u64> bits;
        template <class G> static bool walk(int a, int e, G g) {
            for (int i = a >> 6; i <= (e - 1) >> 6; i++) {
                u64 m = ~0ull;
                if (i == a >> 6)
                    m &= ~0ull << (a & 63);
                if (i == (e - 1) >> 6)
                    m &= ~0ull >> (63 - ((e - 1) & 63));
                if (g(i, m))
                    return true;
            }
            return false;
        }
        void mark(int row, int a, int e) {
            u64 *r = &bits[size_t(row) * words];
            walk(a, e, [&](int i, u64 m) {
                r[i] |= m;
                return false;
            });
        }
        bool fits(int row, const Interval &q) const {
            const u64 *r = &bits[size_t(row) * words];
            for (auto [a, e] : q.spans)
                if (walk(a, e, [&](int i, u64 m) { return (r[i] & m) != 0; }))
                    return false;
            return true;
        }
        void mark(int row, const Interval &q) {
            for (auto [a, e] : q.spans)
                mark(row, a, e);
        }
    };
    static constexpr int order[] = {RSI, RDI, R8, R9, R10, R11, RBP, R12, R13, R14};
    static constexpr int kept[] = {RBP, R12, R13, R14};

    std::vector<Interval> intervals(std::vector<int> &calls) {
        auto &P = F.ops;
        const int nv = int(F.vr.size());
        std::vector<int> index(nv, -1), open(nv, -1);
        std::vector<Interval> list;
        list.reserve(nv);
        auto get = [&](int v) -> Interval & {
            if (index[v] < 0) {
                index[v] = int(list.size());
                list.emplace_back();
                list.back().v = v;
            }
            return list[index[v]];
        };
        static constexpr float frequency[5] = {1, 8, 50, 200, 600};
        for (int b = int(blocks.size()) - 1; b >= 0; b--) {
            const Block &block = blocks[b];
            if (!block.reach)
                continue;
            const float weight = block.b >= F.warmEnd ? 0.01f : frequency[block.depth];
            each(lo, b, [&](int g) {
                get(gv[g]);
                open[gv[g]] = block.e * 2;
            });
            for (int i = block.e - 1; i >= block.b; i--) {
                const Op &o = P[i];
                if (o.code == O_NOP)
                    continue;
                if (isCall(o))
                    calls.push_back(i);
                defs(o, F.args, [&](int v) {
                    Interval &q = get(v);
                    const int end = open[v] >= 0 ? open[v] : i * 2 + 3;
                    q.weight += weight;
                    q.spans.push_back({i * 2 + 2, end});
                    q.length += end - i * 2 - 2;
                    open[v] = -1;
                });
                if (o.d >= 0 && o.a >= 0 && o.code != O_LDG && F.vr[o.a].fp == F.vr[o.d].fp) {
                    Interval &to = get(o.d);
                    if (to.hint < 0)
                        to.hint = o.a;
                    if (o.code == O_MOV || o.code == O_FMOV) {
                        Interval &from = get(o.a);
                        if (from.hint < 0)
                            from.hint = o.d;
                    }
                }
                uses(o, F.args, [&](int v) {
                    get(v).weight += weight;
                    if (open[v] < 0)
                        open[v] = i * 2 + 1;
                });
            }
            each(li, b, [&](int g) {
                const int v = gv[g];
                if (open[v] < 0)
                    return;
                Interval &q = get(v);
                q.spans.push_back({block.b * 2, open[v]});
                q.length += open[v] - block.b * 2;
                open[v] = -1;
            });
        }
        return list;
    }

    void alloc() {
        loc.assign(F.vr.size(), -1);
        used = 0;
        std::vector<int> calls;
        std::vector<Interval> list = intervals(calls);
        Occupancy regs{int(F.ops.size()) * 2 / 64 + 2, {}};
        regs.bits.assign(size_t(32) * regs.words, 0);
        for (int i : calls) {
            const int at = i * 2 + 1;
            // the win64 callee keeps rsi, rdi and xmm6-15
            const bool win = F.ops[i].code == O_WCALL && g_windows;
            for (int r : {RSI, RDI, R8, R9, R10, R11})
                if (!win || r >= R8)
                    regs.mark(r, at, at + 1);
            for (int r = 3; r < (win ? 6 : 16); r++)
                regs.mark(16 + r, at, at + 1);
        }
        std::vector<int> priority;
        std::vector<float> score(list.size());
        for (size_t i = 0; i < list.size(); i++) {
            score[i] = list[i].weight / float(list[i].length + 4);
            if (!list[i].spans.empty())
                priority.push_back(int(i));
        }
        std::sort(priority.begin(), priority.end(),
                  [&](int a, int b) { return score[a] != score[b] ? score[a] > score[b] : a < b; });
        std::vector<int> stack;
        for (int k : priority) {
            const Interval &q = list[k];
            const bool fp = F.vr[q.v].fp;
            int row = -1;
            if (q.hint >= 0 && loc[q.hint] >= 0 && F.vr[q.hint].fp == fp &&
                regs.fits(loc[q.hint] + (fp ? 16 : 0), q))
                row = loc[q.hint] + (fp ? 16 : 0);
            if (row < 0 && fp) {
                for (int x = 16 + 3; x < 32 && row < 0; x++)
                    if (regs.fits(x, q))
                        row = x;
            } else if (row < 0) {
                for (int x : order) {
                    const bool mustSave = std::find(std::begin(kept), std::end(kept), x) != std::end(kept);
                    // not worth a push and a pop
                    if (mustSave && !(used >> x & 1) && q.weight < 2.5f)
                        continue;
                    if (regs.fits(x, q)) {
                        row = x;
                        break;
                    }
                }
            }
            if (row < 0) {
                stack.push_back(k);
                continue;
            }
            regs.mark(row, q);
            loc[q.v] = row & 15;
            if (!fp)
                used |= 1u << row;
        }
        // values that are never live together share a slot
        spilled = int(stack.size());
        Occupancy memory{regs.words, {}};
        slots = 0;
        for (int k : stack) {
            const Interval &q = list[k];
            int slot = 0;
            while (slot < std::min(slots, 64) && !memory.fits(slot, q))
                slot++;
            if (slot == std::min(slots, 64)) {
                slot = slots++;
                memory.bits.resize(size_t(slots) * memory.words, 0);
            }
            memory.mark(slot, q);
            loc[q.v] = -2 - slot;
        }
    }

    void allocate() {
        cfg();
        live();
        dce();
        live();
        dce();
        live();
        webs();
        if (directWords()) {
            live();
            dce();
        }
        live();
        alloc();
    }
};
