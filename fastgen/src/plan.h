// rewrites decided after allocation: shared store checks, merged fills, copies without byte swaps
#pragma once
#include "alloc.h"
#include "target.h"

struct Plan : Alloc {
    using Alloc::Alloc;

    // stores on one base share its check. when it fails an untouched copy with every check runs instead
    struct Region {
        int first, last;
        int key;    // host pointer or guest base
        bool host;  // key is a pointer that may be null
        bool range; // the first op resolves that pointer
        bool pairs; // may not cross the end of the guest space either
    };
    // rising neighbours that store one repeating value, written at the position of the last one.
    // the handler of a held page sees where the first store went and what the page before it has by then,
    // so a run never grows downwards and wide stores stay inside one page
    struct Fill {
        enum Way {
            Run,   // the same stores, only the value is shared
            Join,  // wider stores at a fixed address
            Vector // vector stores. unless the address is fixed a check sends a run over two pages out of line
        } way;
        bool checked;
        i64 offset;
        int bytes, sz;
        int value;   // vreg, -1 = constant
        u32 pattern; // constant in memory order
        std::vector<int> members;
    };
    static constexpr int guestPage = 4096;
    enum : int { NORMAL = -1, SKIP = -2 }; // otherwise an index into fills
    std::vector<Region> regions;
    std::vector<Fill> fills;
    std::vector<int> zone, action;
    std::vector<u8> raw; // values that stay in guest byte order between one load and one store

    static constexpr i64 minDisp = -32768, maxDisp = 32767;

    static bool isStore(const Op &o) { return o.code == O_STG; }
    // what an unproven access has to test first
    static bool guarded(const Op &o, bool &host, int &key) {
        if (isStore(o) && o.fl & F_HOST) {
            host = true;
            key = o.c;
            return o.c >= 0 && !(o.fl & F_PURE);
        }
        host = false;
        key = o.a;
        if (!(o.fl & F_CHK) || o.a < 0 || o.imm < minDisp || o.imm > maxDisp)
            return false;
        // elsewhere a displacement wraps before the access, those pairs test themselves
        const bool pair = o.code == O_LDPAIR || o.code == O_STPAIR || o.code == O_STSCP;
        return isStore(o) || (pair && g_windows);
    }
    static bool straight(const Op &o) {
        return !isBranch(o) && !isCall(o) && o.code != O_LABEL && o.code != O_RET && o.code != O_GUARD &&
               o.code != O_UNGUARD && o.code != O_RES && o.code != O_PARAM;
    }
    bool defines(const Op &o, int v) const {
        bool hit = false;
        defs(o, F.args, [&](int d) { hit |= d == v; });
        return hit;
    }

    void findRegions(const Block &block) {
        constexpr int limit = 48; // every op of a region is emitted twice
        const auto &P = F.ops;
        int free = block.b;
        for (int i = block.b; i < block.e; i++) {
            Region r{i, i, -1, false, false, !isStore(P[i])};
            if (!guarded(P[i], r.host, r.key))
                continue;
            int count = 1, size = 0;
            for (int j = i + 1; j < block.e && size < limit && straight(P[j]); j++) {
                size += P[j].code != O_NOP;
                bool host;
                int key;
                if (guarded(P[j], host, key) && host == r.host && key == r.key) {
                    r.last = j;
                    r.pairs |= !isStore(P[j]);
                    count++;
                }
                if (defines(P[j], r.key))
                    break;
            }
            if (count < 2)
                continue;
            if (r.host) {
                size = 0;
                for (int j = i - 1; j >= free && size < limit / 2 && straight(P[j]); j--) {
                    size += P[j].code != O_NOP;
                    if (!defines(P[j], r.key))
                        continue;
                    if (P[j].code == O_RANGE) {
                        r.first = j;
                        r.range = true;
                    }
                    break;
                }
            }
            for (int j = r.first; j <= r.last; j++)
                zone[j] = int(regions.size());
            regions.push_back(r);
            i = r.last;
            free = i + 1;
        }
    }
    bool proven(int i) const {
        const Op &o = F.ops[i];
        if (zone[i] >= 0) {
            const Region &r = regions[zone[i]];
            bool host;
            int key;
            if (guarded(o, host, key) && host == r.host && key == r.key)
                return true;
        }
        return o.fl & F_HOST ? o.fl & F_PURE : !(o.fl & F_CHK);
    }

    static u32 pattern(u32 v, int sz) {
        return sz == 1 ? u8(v) * 0x01010101u : sz == 2 ? __builtin_bswap16(u16(v)) * 0x00010001u : __builtin_bswap32(v);
    }
    // a guest base may only cover several words where displacements do not wrap
    bool fillable(int i) const {
        const Op &o = F.ops[i];
        if (!isStore(o) || o.sz > 4 || !proven(i))
            return false;
        return o.fl & F_HOST || o.a < 0 || g_windows;
    }
    void findFills(const Block &block) {
        const auto &P = F.ops;
        for (int i = block.b; i < block.e; i++) {
            if (action[i] != NORMAL || !fillable(i))
                continue;
            const Op &first = P[i];
            const bool host = first.fl & F_HOST, constant = first.fl & F_IMMB;
            const int base = host ? first.c : first.a;
            auto offset = [&](const Op &o) { return host ? i64(o.args) : o.imm; };
            const u32 value = constant ? pattern(u32(first.lab), first.sz) : 0;
            const bool bytesEqual = constant && value == u8(value) * 0x01010101u;
            const i64 begin = offset(first);
            i64 end = begin + first.sz;
            std::vector<int> members{i};
            for (int j = i + 1; j < block.e; j++) {
                const Op &o = P[j];
                if (o.code == O_NOP)
                    continue;
                if (zone[j] != zone[i] || !straight(o))
                    break;
                if (fillable(j) && bool(o.fl & F_HOST) == host && (host ? o.c : o.a) == base &&
                    bool(o.fl & F_IMMB) == constant && offset(o) == end &&
                    (constant ? pattern(u32(o.lab), o.sz) == value && (bytesEqual || o.sz == first.sz)
                              : o.b == first.b && o.sz == first.sz)) {
                    end += o.sz;
                    members.push_back(j);
                    continue;
                }
                // nothing that reads memory or is seen from outside may move across the stores
                if (effect(o) || o.code == O_LDG || o.code == O_LDP || o.code == O_LDW || defines(o, base) ||
                    (!constant && defines(o, first.b)))
                    break;
            }
            if (members.size() < (constant ? 2u : 4u))
                continue;
            constexpr size_t most = 8; // stores that cost less than the check for a page
            const i64 bytes = end - begin;
            const bool fixed = !host && base < 0;
            Fill::Way way;
            if (fixed ? (begin & (guestPage - 1)) + bytes <= guestPage : members.size() > most && bytes <= guestPage)
                way = bytes < (fixed && constant ? 16 : 8) ? Fill::Join : Fill::Vector;
            else if (!constant && first.sz > 1)
                way = Fill::Run;
            else
                continue; // nothing to share
            for (int j : members)
                action[j] = SKIP;
            action[members.back()] = int(fills.size());
            fills.push_back({way, way == Fill::Vector && !fixed, begin, int(bytes), first.sz, constant ? -1 : first.b,
                             value, std::move(members)});
        }
    }

    void findCopies() {
        const size_t nv = F.vr.size();
        std::vector<u8> loads(nv, 0), stores(nv, 0), other(nv, 0);
        auto count = [](u8 &n) { n += n < 2; };
        for (const Op &o : F.ops) {
            if (o.code == O_NOP || o.code == O_WIT)
                continue;
            defs(o, F.args, [&](int v) {
                const bool load = (o.code == O_LDG || o.code == O_LDP) && o.sz > 1;
                if (load)
                    loads[v] = loads[v] ? 0xff : o.sz;
                else
                    other[v] = 1;
            });
            uses(o, F.args, [&](int v) {
                if (isStore(o) && v == o.b && v != o.a && v != o.c && !(o.fl & F_IMMB))
                    stores[v] = stores[v] ? 0xfe : o.sz;
                else
                    count(other[v]);
            });
        }
        raw.assign(nv, 0);
        for (size_t v = 0; v < nv; v++)
            raw[v] = loads[v] && loads[v] == stores[v] && !other[v] &&
                     (F.vr[v].fp ? F.vr[v].sz == loads[v] : loads[v] < 8 || F.vr[v].sz == 8);
    }

    void plan() {
        regions.clear();
        fills.clear();
        zone.assign(F.ops.size(), -1);
        action.assign(F.ops.size(), NORMAL);
        for (const Block &block : blocks) {
            if (!block.reach || checkedMemory()) // there every access asks for its own page
                continue;
            if (block.b < F.warmEnd)
                findRegions(block);
            findFills(block);
        }
        findCopies();
    }

    // ---- what every writer needs
    size_t following(size_t i) const {
        do
            i++;
        while (i < F.ops.size() && F.ops[i].code == O_NOP);
        return i;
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
    // all of them happen at once, tmp breaks a circle
    template <class G> static void parallelMove(std::vector<std::pair<int, int>> &moves, int tmp, G move) {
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
};
