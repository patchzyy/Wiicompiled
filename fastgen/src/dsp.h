// writes the game's sound chip programs: for every word the same check, call, check as the c++ version
#pragma once
#include "object.h"
enum {
    D_PC = 72,
    D_CTL = 74,
    D_EXC = 76,
    D_IRAM = 78,
    D_IRQ = 29532,
    D_IMAGE = 29544
}; // layout of WiiDsp::Core, asserted in dsp/ops.cpp
struct Dsp {
    Obj O;
    std::vector<u8> &X = O.text;
    void b(std::initializer_list<int> l) {
        for (int x : l)
            X.push_back(u8(x));
    }
    void d4(u32 v) {
        for (int i = 0; i < 4; i++)
            X.push_back(u8(v >> 8 * i));
    }
    void d2(u32 v) {
        X.push_back(u8(v));
        X.push_back(u8(v >> 8));
    }
    void slot(const std::string &s, u32 add) {
        b({0xFF, 0x15});
        O.rt.push_back({u32(X.size()), O.sym(s), 4});
        d4(add);
    }
    std::vector<u32> ex;
    void toExit(int cc) {
        b({0x0F, 0x80 | cc});
        ex.push_back(u32(X.size()));
        d4(0);
    }
    void fix(u32 at, u32 to) {
        u32 v = to - (at + 4);
        memcpy(&X[at], &v, 4);
    }
    void program(const std::string &name, const std::vector<u16> &w) {
        while (X.size() & 15)
            X.push_back(0xCC);
        u32 beg = u32(X.size());
        O.defs.push_back({O.sym(name), beg});
        ex.clear();
        std::vector<u32> at;
        b({0x53, 0x56, 0x57, 0x48, 0x83, 0xEC, 0x40});
        b({0x48, 0x89, 0xCB, 0x89, 0xD7, 0x31, 0xF6, 0x0F, 0xB7, 0x43, D_PC, 0x3D});
        d4(u32(w.size()));
        toExit(C_AE);
        b({0x48, 0x8D, 0x0D});
        u32 tab = u32(X.size());
        d4(0);
        b({0x48, 0x63, 0x04, 0x81, 0x48, 0x01, 0xC8, 0xFF, 0xE0});
        for (u32 i = 0; i < w.size(); i++) {
            u16 op = w[i];
            at.push_back(u32(X.size()));
            b({0x66, 0x81, 0xBB});
            d4(D_IRAM + 2 * i);
            d2(op);
            toExit(C_NE);
            if (op < 0x3000) {
                b({0x48, 0x89, 0xD9});
                slot("dsp_whole_" + std::to_string(op >> 10), (op & 1023) * 8);
            } else {
                bool lo = op < 0x4000;
                u32 mv = lo ? op & 0x7f : 128 + (op & 0xff), mn = lo ? (op - 0x3000) >> 7 : 32 + ((op - 0x4000) >> 8);
                b({0x48, 0x89, 0xD9, 0x48, 0x8D, 0x54, 0x24, 0x20});
                slot("dsp_moves", mv * 8);
                b({0x48, 0x89, 0xD9, 0x48, 0x8D, 0x54, 0x24, 0x20});
                slot("dsp_mains", mn * 8);
            }
            b({0xFF, 0xC6});
            if (i % 64 == 63) {
                b({0xE9});
                ex.push_back(u32(X.size()));
                d4(0);
                continue;
            }
            b({0x39, 0xFE});
            toExit(C_E);
            b({0x66, 0x81, 0x7B, D_PC});
            d2(i + 1);
            toExit(C_NE);
            b({0x80, 0x7B, D_EXC, 0});
            toExit(C_NE);
            b({0x80, 0xBB});
            d4(D_IRQ);
            b({0});
            toExit(C_NE);
            b({0xF6, 0x43, D_CTL, 4});
            toExit(C_NE);
        }
        u32 e = u32(X.size());
        for (u32 x : ex)
            fix(x, e);
        b({0x89, 0xF0, 0x48, 0x83, 0xC4, 0x40, 0x5F, 0x5E, 0x5B, 0xC3});
        u32 end = u32(X.size());
        while (X.size() & 3)
            X.push_back(0xCC);
        fix(tab, u32(X.size()));
        u32 t = u32(X.size());
        for (u32 a : at)
            d4(a - t);
        u32 xa = u32(O.xdata.size());
        for (int v : {1, 7, 4, 0, 7, 0x72, 3, 0x70, 2, 0x60, 1, 0x30})
            O.xdata.push_back(u8(v));
        u32 p = u32(O.pdata.size()), v[3] = {beg, end, xa};
        O.pdata.resize(p + 12);
        memcpy(&O.pdata[p], v, 12);
        O.rp.push_back({p, 0, 3});
        O.rp.push_back({p + 4, 0, 3});
        O.rp.push_back({p + 8, 1, 3});
    }
    // reads the translator's c++ version until the translator hands over the words itself
    bool read(const std::string &s) {
        std::vector<std::vector<u16>> pr;
        size_t p = 0;
        const char *k = "if (c.iram[";
        while ((p = s.find(k, p)) != std::string::npos) {
            p += strlen(k);
            u32 i = u32(strtoul(&s[p], nullptr, 10));
            size_t q = s.find("0x", p);
            u32 w = u32(strtoul(&s[q], nullptr, 16));
            if (i == 0)
                pr.push_back({});
            if (pr.empty() || pr.back().size() != i)
                return false;
            pr.back().push_back(u16(w));
        }
        for (size_t i = 0; i < pr.size(); i++)
            program("dsp_program_" + std::to_string(i), pr[i]);
        while (X.size() & 15)
            X.push_back(0xCC);
        O.defs.push_back({O.sym("_ZN6WiiDsp11RunCompiledERNS_4CoreEj"), u32(X.size())});
        b({0x85, 0xD2, 0x0F, 0x84});
        u32 z = u32(X.size());
        d4(0);
        b({0x8B, 0x81});
        d4(D_IMAGE);
        p = s.find("unsigned RunCompiled(");
        if (p == std::string::npos)
            return false;
        while ((p = s.find("case 0x", p)) != std::string::npos) {
            u32 id = u32(strtoul(&s[p + 5], nullptr, 16));
            size_t q = s.find("= Program", p);
            u32 n = u32(strtoul(&s[q + 9], nullptr, 10));
            if (n >= pr.size())
                return false;
            b({0x3D});
            d4(id);
            b({0x0F, 0x84});
            O.rt.push_back({u32(X.size()), O.sym("dsp_program_" + std::to_string(n)), 4});
            d4(0);
            p = q;
        }
        fix(z, u32(X.size()));
        b({0x31, 0xC0, 0xC3});
        return true;
    }
};
