// writes one windows object file
#include "object.h"
#include <algorithm>
#include <cstring>

std::vector<u8> write_coff(Obj &o) {
    // sections: .text .rdata .data .pdata .xdata
    std::vector<u8> out;
    auto p16 = [&](u32 v) {
        out.push_back(u8(v));
        out.push_back(u8(v >> 8));
    };
    auto p32 = [&](u32 v) {
        p16(v);
        p16(v >> 16);
    };
    std::vector<u8> ro(C_SIZE, 0);
    auto put32 = [&](int at, u32 v, int n) {
        for (int i = 0; i < n; i++)
            memcpy(&ro[at + i * 4], &v, 4);
    };
    auto put64 = [&](int at, u64 v) {
        memcpy(&ro[at], &v, 8);
        memcpy(&ro[at + 8], &v, 8);
    };
    put32(C_ABS32, 0x7fffffff, 4);
    put32(C_SIGN32, 0x80000000, 4);
    put32(C_MIN32, 0x00800000, 4);
    put64(C_ABS64, 0x7fffffffffffffffull);
    put64(C_SIGN64, 1ull << 63);
    put64(C_SWAP8, 0x0010000000000000ull);
    const int NS = 6;
    std::vector<u8> *sec[NS] = {&o.text, &ro, &o.data, &o.pdata, &o.xdata, &o.ctors};
    static const char *nm[NS] = {".text", ".rdata", ".data", ".pdata", ".xdata", ".ctors"};
    static const u32 ch[NS] = {0x60500020, 0x40500040, 0xC0400040, 0x40300040, 0x40300040, 0xC0400040};
    u32 nsym = NS + u32(o.names.size());
    std::vector<Reloc> *rl[NS] = {&o.rt, nullptr, &o.rd, &o.rp, nullptr, &o.rc};
    // pc relative references to constants and sites carry their offset in place
    u32 pos = 20 + 40 * NS, rawAt[NS], relAt[NS], nr[NS];
    for (int i = 0; i < NS; i++) {
        rawAt[i] = pos;
        pos += u32(sec[i]->size());
        pos = (pos + 3) & ~3u;
    }
    for (int i = 0; i < NS; i++) {
        nr[i] = rl[i] ? u32(rl[i]->size()) : 0;
        relAt[i] = pos;
        pos += 10 * (nr[i] + (nr[i] > 0xfffe));
    }
    u32 symAt = pos;
    out.reserve(symAt + nsym * 18 + o.names.size() * 24);
    p16(0x8664);
    p16(NS);
    p32(0);
    p32(symAt);
    p32(nsym);
    p16(0);
    p16(0);
    for (int i = 0; i < NS; i++) {
        char n[8] = {};
        strncpy(n, nm[i], 8);
        out.insert(out.end(), n, n + 8);
        p32(0);
        p32(0);
        p32(u32(sec[i]->size()));
        p32(rawAt[i]);
        p32(nr[i] ? relAt[i] : 0);
        p32(0);
        bool ov = nr[i] > 0xfffe;
        p16(ov ? 0xffff : nr[i]);
        p16(0);
        p32(ch[i] | (ov ? 0x01000000 : 0));
    }
    for (int i = 0; i < NS; i++) {
        out.resize(rawAt[i], 0);
        out.insert(out.end(), sec[i]->begin(), sec[i]->end());
    }
    for (int i = 0; i < NS; i++) {
        out.resize(std::max<size_t>(out.size(), relAt[i]), 0);
        if (!nr[i])
            continue;
        if (nr[i] > 0xfffe) {
            p32(nr[i] + 1);
            p32(0);
            p16(0);
        }
        for (Reloc &r : *rl[i]) {
            p32(r.off);
            u32 s;
            if (i == 3)
                s = r.sym == 0 ? 0 : 4;
            else
                s = r.sym == SYM_CONST ? 1 : r.sym == SYM_DATA ? 2 : r.sym == SYM_TEXT ? 0 : NS + r.sym;
            p32(s);
            p16(r.type);
        }
    }
    std::string str(4, 0);
    std::vector<i64> at(o.names.size(), -1);
    for (auto &d : o.defs)
        at[d.first] = d.second;
    for (int i = 0; i < NS; i++) {
        char n[8] = {};
        strncpy(n, nm[i], 8);
        out.insert(out.end(), n, n + 8);
        p32(0);
        p16(i + 1);
        p16(0);
        out.push_back(3);
        out.push_back(0);
    }
    for (size_t i = 0; i < o.names.size(); i++) {
        const std::string &s = o.names[i];
        if (s.size() <= 8) {
            char n[8] = {};
            memcpy(n, s.data(), s.size());
            out.insert(out.end(), n, n + 8);
        } else {
            p32(0);
            p32(u32(str.size()));
            str += s;
            str += '\0';
        }
        p32(at[i] >= 0 ? u32(at[i]) : 0);
        p16(at[i] >= 0 ? 1 : 0);
        p16(0x20);
        out.push_back(2);
        out.push_back(0);
    }
    u32 sl = u32(str.size());
    memcpy(&str[0], &sl, 4);
    out.insert(out.end(), str.begin(), str.end());
    return out;
}
