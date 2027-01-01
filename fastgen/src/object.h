// one object file before it is written. the same for every system: coff.cpp and elf.cpp turn it into bytes
#pragma once
#include "ir.h"

struct Reloc {
    u32 off;
    u32 sym;
    u16 type;
};
struct Obj { // one output object
    std::vector<u8> text, data, pdata, xdata, ctors;
    std::vector<Reloc> rt, rp, rd, rc;
    std::vector<std::string> names;
    std::unordered_map<std::string, u32> ix;
    std::vector<std::pair<u32, u32>> defs; // symbol, text offset
    u32 sym(const std::string &s) {
        auto i = ix.find(s);
        if (i != ix.end())
            return i->second;
        u32 n = (u32)names.size();
        names.push_back(s);
        ix[s] = n;
        return n;
    }
};
// pseudo symbols: constants and data sections
enum { SYM_CONST = 0x80000000u, SYM_DATA = 0x80000001u, SYM_TEXT = 0x80000002u };
enum { C_ABS32 = 0, C_SIGN32 = 16, C_MIN32 = 32, C_ABS64 = 48, C_SIGN64 = 64, C_SWAP8 = 80, C_F25A = 96, C_SIZE = 112 };

std::vector<u8> write_coff(Obj &o);
