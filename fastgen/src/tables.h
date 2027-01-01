// writes the dispatch table and the function registrations as data
#pragma once
#include "object.h"
struct Tables {
    Obj O;
    std::vector<u8> &D = O.data, &X = O.text;
    void p32(u32 v) {
        for (int i = 0; i < 4; i++)
            D.push_back(u8(v >> 8 * i));
    }
    void p64(u64 v) {
        p32(u32(v));
        p32(u32(v >> 32));
    }
    void ptr(u32 sym, u64 add = 0) {
        O.rd.push_back({u32(D.size()), sym, 1});
        p64(add);
    }
    void ext(const std::string &s) { ptr(O.sym(s)); }
    void x(std::initializer_list<int> l) {
        for (int v : l)
            X.push_back(u8(v));
    }
    void x32(u32 v) {
        for (int i = 0; i < 4; i++)
            X.push_back(u8(v >> 8 * i));
    }
    void unwind(u32 beg, std::vector<int> c, int pl) {
        while (O.xdata.size() & 3)
            O.xdata.push_back(0);
        u32 at = u32(O.xdata.size());
        for (int v : {1, pl, int(c.size() / 2), 0})
            O.xdata.push_back(u8(v));
        for (int v : c)
            O.xdata.push_back(u8(v));
        if (c.size() & 2) {
            O.xdata.push_back(0);
            O.xdata.push_back(0);
        }
        u32 p = u32(O.pdata.size()), v[3] = {beg, u32(X.size()), at};
        O.pdata.resize(p + 12);
        memcpy(&O.pdata[p], v, 12);
        O.rp.push_back({p, 0, 3});
        O.rp.push_back({p + 4, 0, 3});
        O.rp.push_back({p + 8, 1, 3});
    }
    void ctor(const char *fn, u32 table, u64 count) { // runs fn(table, count) before main
        while (X.size() & 15)
            X.push_back(0xCC);
        u32 beg = u32(X.size());
        x({0x48, 0x83, 0xEC, 0x28, 0x48, 0x8D, 0x0D});
        O.rt.push_back({u32(X.size()), SYM_DATA, 4});
        x32(table);
        x({0xBA});
        x32(u32(count));
        x({0xE8});
        O.rt.push_back({u32(X.size()), O.sym(fn), 4});
        x32(0);
        x({0x48, 0x83, 0xC4, 0x28, 0xC3});
        unwind(beg, {4, 0x42}, 4);
        for (int i = 0; i < 8; i++)
            O.ctors.push_back(u8(u64(beg) >> 8 * i));
        O.rc.push_back({u32(O.ctors.size() - 8), SYM_TEXT, 1});
    }
    u32 guarded(const std::string &fn, u32 mask) { // saves the named fprs around the body
        while (X.size() & 15)
            X.push_back(0xCC);
        u32 beg = u32(X.size());
        std::vector<int> r;
        for (int i = 14; i < 32; i++)
            if (mask >> i & 1)
                r.push_back(152 + i * 8);
        u32 fr = u32((r.size() + 1) / 2 * 16);
        x({0x53, 0x48, 0x81, 0xEC});
        x32(fr);
        u32 pl = u32(X.size()) - beg;
        x({0x48, 0x89, 0xFB});
        for (size_t i = 0; i < r.size(); i++) {
            x({0x48, 0x8B, 0x83});
            x32(r[i]);
            x({0x48, 0x89, 0x84, 0x24});
            x32(u32(i * 8));
        }
        x({0xE8});
        O.rt.push_back({u32(X.size()), O.sym(fn + "_sysv"), 4});
        x32(0);
        for (size_t i = 0; i < r.size(); i++) {
            x({0x48, 0x8B, 0x84, 0x24});
            x32(u32(i * 8));
            x({0x48, 0x89, 0x83});
            x32(r[i]);
        }
        x({0x48, 0x81, 0xC4});
        x32(fr);
        x({0x5B, 0xC3});
        unwind(beg, {int(pl), 0x01, int(fr / 8 & 255), int(fr / 8 >> 8), 1, 0x30}, int(pl));
        return beg;
    }
    static u32 num(const char *&p) {
        while (*p == ' ' || *p == ',' || *p == '{')
            p++;
        char *e;
        u32 v = u32(strtoul(p, &e, 0));
        p = e;
        while (*p == 'u' || *p == 'l')
            p++;
        return v;
    }
    static std::string name(const char *&p) {
        while (!Lexer::idc(*p))
            p++;
        const char *s = p;
        while (Lexer::idc(*p))
            p++;
        return std::string(s, p - s);
    }
    bool dispatch(const std::string &s) {
        const char *p = strstr(s.c_str(), "const RawDispatchRecord kEntries[] = {");
        if (!p)
            return false;
        p = strchr(p, '\n') + 1;
        u32 entries = 0;
        u64 n = 0;
        for (; *p != '}'; p = strchr(p, '\n') + 1) {
            const char *q = p;
            while (*q == ' ')
                q++;
            bool g = *q == 'M';
            if (!g && *q != '{')
                return false;
            if (g)
                q = strchr(q, '(') + 1;
            u32 a = num(q);
            std::string f = name(q);
            u32 m = num(q);
            if (!g && name(q) != "false")
                return false;
            bool body = g || (q = strchr(q, ','), q && !strncmp(q, ", MKW_TRANSLATED_BODY_POINTER(", 30));
            p32(a);
            p32(0);
            ext(f);
            p32(m);
            p32(0);
            if (body)
                ext(f + "_sysv");
            else
                p64(0);
            if (g) {
                u32 t = guarded(f, m);
                ptr(SYM_TEXT, t);
            } else
                p64(0);
            n++;
        }
        std::map<std::string, u32> pages;
        while ((p = strchr(p, '\n') + 1), !strncmp(p, "const StaticIndirectDispatchPage ", 33)) {
            const char *q = p + 33;
            pages[name(q)] = u32(D.size());
            p = strchr(p, '\n') + 1;
            for (; *p != '}'; p = strchr(p, '\n') + 1) {
                const char *r = p;
                u32 a = num(r), c = num(r);
                p32(a);
                p32(c);
            }
        }
        if (strncmp(p, "const StaticIndirectDispatchSegment kSegments[256]", 50))
            return false;
        p = strchr(p, '\n') + 1;
        u32 segs = u32(D.size());
        for (; *p != '}'; p = strchr(p, '\n') + 1) {
            const char *q = p;
            std::string f = name(q);
            u32 a = num(q), c = num(q);
            if (f == "nullptr")
                p64(0);
            else
                ptr(SYM_DATA, pages.at(f));
            p32(a | c << 16);
            p32(0);
        }
        p = strchr(p, '\n') + 1;
        const char *q = strchr(p, '"');
        if (!q)
            return false;
        const char *e = strchr(q + 1, '"');
        std::string nm(q + 1, e - q - 1);
        bool so = strstr(e, "true}") && strstr(e, "true}") < strchr(e, '\n');
        u32 ns = u32(D.size());
        for (char c : nm)
            D.push_back(u8(c));
        do
            D.push_back(0);
        while (D.size() & 7);
        u32 t = u32(D.size());
        ptr(SYM_DATA, ns);
        ptr(SYM_DATA, segs);
        ptr(SYM_DATA, entries);
        p64(n);
        p64(so);
        ctor("_Z35RegisterStaticIndirectDispatchTablePK27StaticIndirectDispatchTable", t, 0);
        return true;
    }
    bool registration(const std::string &s) {
        const char *p = strstr(s.c_str(), "const BulkTranslatedFunctionRecord kRecords[] = {");
        if (!p)
            return false;
        p = strchr(p, '\n') + 1;
        u32 t = u32(D.size());
        u64 n = 0;
        std::string str;
        std::vector<std::pair<u32, u32>> fix;
        for (; *p != '}'; p = strchr(p, '\n') + 1) {
            const char *q = p;
            u32 a = num(q);
            std::string nm = name(q), f = name(q);
            if (name(q) != "FunctionKind")
                return false;
            std::string k = name(q);
            int kind = k == "BaseTranslated" ? 0 : k == "ModTranslated" ? 1 : 2;
            bool pres = name(q) == "true";
            u32 mask = num(q), prio = num(q);
            while (*q == ' ' || *q == ',')
                q++;
            char *e;
            u64 mod = strtoull(q, &e, 0);
            q = e;
            while (*q == 'u' || *q == 'l')
                q++;
            bool dyn = name(q) == "true";
            bool body = !strncmp(q, ", MKW_TRANSLATED_BODY_POINTER(", 30);
            p32(a);
            p32(0);
            fix.push_back({u32(D.size()), u32(str.size())});
            p64(0);
            str += nm;
            str += '\0';
            ext(f);
            p32(u32(kind) | u32(pres) << 8);
            p32(mask);
            p32(prio);
            p32(0);
            p64(mod);
            p64(dyn);
            if (body)
                ext(f + "_fast");
            else
                p64(0);
            n++;
        }
        u32 sb = u32(D.size());
        D.insert(D.end(), str.begin(), str.end());
        while (D.size() & 7)
            D.push_back(0);
        for (auto &x : fix) {
            u64 v = sb + x.second;
            memcpy(&D[x.first], &v, 8);
            O.rd.push_back({x.first, SYM_DATA, 1});
        }
        ctor("_Z31RegisterBulkTranslatedFunctionsPK28BulkTranslatedFunctionRecordy", t, n);
        return true;
    }
};
