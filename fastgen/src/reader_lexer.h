// tokens of the translator's c++
#pragma once
#include "ir.h"
#include <charconv>
#include <cmath>
#include <cstdlib>

enum Tk : u8 { K_ID, K_NUM, K_FNUM, K_STR, K_P, K_END };
enum : u8 { NUM_UNSIGNED = 1, NUM_LONG = 2, NUM_FLOAT = 4 };
struct Tok {
    Tk k;
    u8 tight; // names: '<' follows directly. numbers: the suffix
    u16 p;
    sv s;
    u64 v; // K_FNUM: the bits of the double
};
inline constexpr u16 P2(char a, char b) {
    return u16(u8(a) | u8(b) << 8);
}

// the text needs a few zero bytes behind its end
struct Lexer {
    std::vector<Tok> t;

    static bool digit(char c) { return c >= '0' && c <= '9'; }
    static bool idc(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || digit(c) || c == '_'; }

    void run(const char *from, const char *to) {
        t.clear();
        begin = p = from;
        end = to;
        guard = sv();
        while (p < end) {
            const char c = *p;
            if (c == ' ' || c == '\n' || c == '\r' || c == '\t')
                p++;
            else if (c == '#')
                directive();
            else if (c == '/' && p[1] == '/')
                line();
            else if (c == '/' && p[1] == '*')
                comment();
            else if (digit(c))
                number();
            else if (idc(c))
                name();
            else if (c == '"')
                string();
            else
                punctuation();
        }
        if (!guard.empty())
            fail("open #ifndef");
        t.push_back({K_END, 0, 0, sv(end, 0), 0});
    }

  private:
    const char *begin = nullptr, *p = nullptr, *end = nullptr;
    // the open #ifndef around a struct
    sv guard;
    bool defined = false;
    size_t guarded = 0; // its first token

    // there is no token yet, so the message has the place
    [[noreturn]] void fail(const std::string &what) const {
        throw Bail{what + " in line " + std::to_string(1 + std::count(begin, std::min(p, end), '\n')) +
                   " of the function"};
    }
    void line() {
        while (p < end && *p != '\n')
            p++;
    }
    // the output is complete without a preprocessor. these only name the source and guard the structs that
    // several functions define. any other one could change what the c++ means
    void directive() {
        const char *start = p;
        line();
        sv whole(start, p - start);
        if (whole.ends_with('\r'))
            whole.remove_suffix(1);
        if ((start != begin && start[-1] != '\n') || !known(whole, start == begin))
            fail("directive " + std::string(whole.substr(1, 60)));
    }
    bool known(sv text, bool first) {
        auto take = [&](sv part) {
            const bool found = text.starts_with(part);
            if (found)
                text.remove_prefix(part.size());
            return found;
        };
        if (!guard.empty()) {
            if (!defined)
                return defined = t.size() == guarded && take("#define ") && take(guard) && text == " 1";
            if (text != "#endif" || !guardsStruct())
                return false;
            guard = sv();
            return true;
        }
        if (text == "#include <cstdint>" || text == "#include \"guest_abi/guest_abi.h\"")
            return true;
        if (take("#line 1 \""))
            return first && text.size() > 1 && text.find('"') == text.size() - 1;
        if (!take("#ifndef ") || !text.starts_with("MkwStateFreeResult_") || !text.ends_with("_DEFINED") ||
            !std::all_of(text.begin(), text.end(), idc))
            return false;
        guard = text;
        defined = false;
        guarded = t.size();
        return true;
    }
    // struct name { ... }; and nothing else
    bool guardsStruct() const {
        auto is = [&](size_t at, char c) { return t[at].k == K_P && t[at].p == u16(c); };
        const size_t last = t.size() - 1;
        if (t.size() < guarded + 5 || t[guarded].s != "struct" ||
            t[guarded + 1].s != guard.substr(0, guard.size() - sv("_DEFINED").size()) || !is(guarded + 2, '{') ||
            !is(last - 1, '}') || !is(last, ';'))
            return false;
        for (size_t at = guarded + 3; at < last - 1; at++)
            if (is(at, '}'))
                return false;
        return true;
    }
    void comment() {
        for (p += 2; !(*p == '*' && p[1] == '/'); p++)
            if (p >= end)
                fail("open comment");
        p += 2;
    }
    void number() {
        const char *start = p;
        const bool hex = *p == '0' && (p[1] == 'x' || p[1] == 'X');
        u64 value = 0;
        auto read = std::from_chars(hex ? p + 2 : p, end, value, hex ? 16 : 10);
        if (read.ec != std::errc{})
            fail("number");
        p = read.ptr;
        const bool real = !hex && (*p == '.' || *p == 'e');
        if (real) {
            // from_chars can't read these on a mac
            char *after = nullptr;
            const double number = std::strtod(start, &after);
            if (after > end || !std::isfinite(number))
                fail("number");
            p = after;
            std::memcpy(&value, &number, sizeof value);
        }
        u8 suffix = 0;
        for (; idc(*p); p++) {
            if (!real && (*p == 'u' || *p == 'U'))
                suffix |= NUM_UNSIGNED;
            else if (!real && (*p == 'l' || *p == 'L'))
                suffix |= NUM_LONG;
            else if (real && (*p == 'f' || *p == 'F'))
                suffix |= NUM_FLOAT;
            else
                fail("number suffix");
        }
        t.push_back({real ? K_FNUM : K_NUM, suffix, 0, sv(start, p - start), value});
    }
    void name() {
        const char *start = p;
        for (;; p++) {
            if (*p == ':' && p[1] == ':' && idc(p[2]))
                p++;
            else if (!idc(*p))
                break;
        }
        t.push_back({K_ID, u8(*p == '<'), 0, sv(start, p - start), 0});
    }
    void string() {
        const char *start = p++;
        for (; *p != '"'; p++) {
            p += *p == '\\';
            if (p >= end || *p == '\n')
                fail("open string");
        }
        p++;
        t.push_back({K_STR, 0, 0, sv(start, p - start), 0});
    }
    void punctuation() {
        static constexpr u16 doubles[] = {P2('=', '='), P2('!', '='), P2('<', '='), P2('>', '='), P2('<', '<'), P2('>', '>'),
                                          P2('&', '&'), P2('|', '|'), P2('-', '>'), P2('[', '['), P2(']', ']')};
        const u16 two = P2(*p, p[1]);
        const bool pair = std::find(std::begin(doubles), std::end(doubles), two) != std::end(doubles);
        if (!pair && sv("(){}[]<>;:,.?=+-*/%&|^!~").find(*p) == sv::npos)
            fail("character");
        t.push_back({K_P, 0, pair ? two : u16(u8(*p)), sv(p, pair ? 2 : 1), 0});
        p += pair ? 2 : 1;
    }
};
