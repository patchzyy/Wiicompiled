#pragma once
#include "ir.h"
#include <charconv>
#include <stdexcept>

// the translator emits fixed lines. keep variable fields bounded by their source view.
class TableReader {
    sv source;
    sv rest;
    std::string context;

public:
    TableReader(sv text, std::string name) : source(text), rest(text), context(std::move(name)) {
        take("\xef\xbb\xbf");
    }

    [[noreturn]] void fail(sv message) const {
        const auto line = 1 + std::count(source.begin(), source.begin() + (source.size() - rest.size()), '\n');
        throw std::runtime_error(context + " line " + std::to_string(line) + ": " + std::string(message));
    }

    bool starts(sv prefix) const { return rest.starts_with(prefix); }

    bool take(sv token) {
        if (!starts(token))
            return false;
        rest.remove_prefix(token.size());
        return true;
    }

    void expect(sv token) {
        if (!take(token))
            fail("expected '" + std::string(token) + "'");
    }

    void line(sv text) {
        expect(text);
        if (!rest.empty() && !take("\r\n") && !take("\n"))
            fail("unexpected text at end of line");
    }

    void finish() {
        if (!rest.empty())
            fail("unexpected trailing input");
    }

    template <class T = u32> T number(int base = 10, size_t digits = 0) {
        T result{};
        const char *first = rest.data();
        const auto [end, ec] = std::from_chars(first, first + rest.size(), result, base);
        if (ec != std::errc() || (digits && size_t(end - first) != digits) ||
            (base == 10 && end - first > 1 && *first == '0'))
            fail("invalid integer");
        rest.remove_prefix(end - first);
        return result;
    }

    u32 hex32() {
        expect("0x");
        const auto result = number(16, 8);
        expect("u");
        return result;
    }

    bool boolean() {
        if (take("true"))
            return true;
        expect("false");
        return false;
    }

    std::string identifier() {
        size_t n = 0;
        for (char c : rest) {
            if (c == '_' || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (n && c >= '0' && c <= '9'))
                ++n;
            else
                break;
        }
        if (!n)
            fail("expected symbol");
        std::string result(rest.substr(0, n));
        rest.remove_prefix(n);
        return result;
    }

    std::string quoted() {
        expect("\"");
        std::string result;
        while (!take("\"")) {
            if (rest.empty() || rest.front() == '\n' || rest.front() == '\r' || rest.front() == '\0')
                fail("unterminated string");
            if (take("\\") && !starts("\\") && !starts("\""))
                fail("invalid string escape");
            result.push_back(rest.front());
            rest.remove_prefix(1);
        }
        return result;
    }
};
