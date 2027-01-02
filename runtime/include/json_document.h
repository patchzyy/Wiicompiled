#pragma once

#include <charconv>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

// a strict reader for the json files the build tool and the launchers put next to the game.
namespace Json {

struct Member;
struct Value;
using Array = std::vector<Value>;
using Object = std::vector<Member>;

// kept as text: the files only hold whole numbers that matter here, and those must stay exact
struct Number {
    std::string text;
};

struct Value {
    std::variant<std::nullptr_t, bool, Number, std::string, Array, Object> data;

    bool IsNull() const { return std::holds_alternative<std::nullptr_t>(data); }
    const std::string* Text() const { return std::get_if<std::string>(&data); }
    const Array* List() const { return std::get_if<Array>(&data); }
    const bool* Bool() const { return std::get_if<bool>(&data); }

    std::optional<uint64_t> Integer() const {
        const auto* number = std::get_if<Number>(&data);
        if (!number) return std::nullopt;
        uint64_t value = 0;
        const char* end = number->text.data() + number->text.size();
        const auto result = std::from_chars(number->text.data(), end, value);
        if (result.ec != std::errc{} || result.ptr != end) return std::nullopt;
        return value;
    }

    // null when this is no object or has no such member
    const Value* Find(std::string_view name) const;
};

struct Member {
    std::string name;
    Value value;
};

inline const Value* Value::Find(std::string_view name) const {
    const auto* object = std::get_if<Object>(&data);
    if (!object) return nullptr;
    for (const Member& member : *object) {
        if (member.name == name) return &member.value;
    }
    return nullptr;
}

namespace Detail {

class Parser {
public:
    explicit Parser(std::string_view source) : text(source) {}

    std::optional<Value> Document() {
        Value value;
        if (!Read(value, 0)) return std::nullopt;
        SkipSpace();
        if (at != text.size()) return std::nullopt;
        return value;
    }

private:
    static constexpr int kMaxDepth = 32;

    void SkipSpace() {
        while (at < text.size() && std::string_view(" \t\r\n").find(text[at]) != std::string_view::npos) ++at;
    }

    bool Take(char c) {
        if (at >= text.size() || text[at] != c) return false;
        ++at;
        return true;
    }

    bool Word(std::string_view word) {
        if (text.substr(at, word.size()) != word) return false;
        at += word.size();
        return true;
    }

    bool Digits() {
        const size_t start = at;
        while (at < text.size() && text[at] >= '0' && text[at] <= '9') ++at;
        return at != start;
    }

    bool ReadNumber(Value& out) {
        const size_t start = at;
        Take('-');
        if (!Take('0') && !Digits()) return false;
        if (Take('.') && !Digits()) return false;
        if (Take('e') || Take('E')) {
            if (!Take('+')) Take('-');
            if (!Digits()) return false;
        }
        out.data = Number{std::string(text.substr(start, at - start))};
        return true;
    }

    bool ReadHex(uint32_t& unit) {
        if (text.size() - at < 4) return false;
        const auto result = std::from_chars(text.data() + at, text.data() + at + 4, unit, 16);
        if (result.ec != std::errc{} || result.ptr != text.data() + at + 4) return false;
        at += 4;
        return true;
    }

    bool ReadUnicode(std::string& out) {
        uint32_t code = 0;
        if (!ReadHex(code) || (code >= 0xdc00 && code < 0xe000)) return false;
        if (code >= 0xd800 && code < 0xdc00) {
            uint32_t low = 0;
            if (!Word("\\u") || !ReadHex(low) || low < 0xdc00 || low >= 0xe000) return false;
            code = 0x10000 + ((code - 0xd800) << 10) + (low - 0xdc00);
        }
        if (code < 0x80) {
            out.push_back(static_cast<char>(code));
            return true;
        }
        const int tail = code < 0x800 ? 1 : code < 0x10000 ? 2 : 3;
        constexpr uint8_t lead[] = {0, 0xc0, 0xe0, 0xf0};
        out.push_back(static_cast<char>(lead[tail] | (code >> (6 * tail))));
        for (int i = tail - 1; i >= 0; --i) out.push_back(static_cast<char>(0x80 | ((code >> (6 * i)) & 0x3f)));
        return true;
    }

    bool ReadString(std::string& out) {
        if (!Take('"')) return false;
        while (at < text.size()) {
            const char c = text[at++];
            if (c == '"') return true;
            if (static_cast<unsigned char>(c) < 0x20) return false;
            if (c != '\\') {
                out.push_back(c);
                continue;
            }
            if (at >= text.size()) return false;
            const char escape = text[at++];
            if (escape == 'u') {
                if (!ReadUnicode(out)) return false;
                continue;
            }
            constexpr std::string_view names = "\"\\/bfnrt";
            constexpr std::string_view values = "\"\\/\b\f\n\r\t";
            const size_t index = names.find(escape);
            if (index == std::string_view::npos) return false;
            out.push_back(values[index]);
        }
        return false;
    }

    bool ReadArray(Value& out, int depth) {
        Array items;
        SkipSpace();
        if (!Take(']')) {
            do {
                if (!Read(items.emplace_back(), depth + 1)) return false;
                SkipSpace();
            } while (Take(','));
            if (!Take(']')) return false;
        }
        out.data = std::move(items);
        return true;
    }

    bool ReadObject(Value& out, int depth) {
        Object members;
        SkipSpace();
        if (!Take('}')) {
            do {
                SkipSpace();
                Member member;
                if (!ReadString(member.name)) return false;
                // a name that is there twice could mean something else to another reader
                for (const Member& other : members) {
                    if (other.name == member.name) return false;
                }
                SkipSpace();
                if (!Take(':') || !Read(member.value, depth + 1)) return false;
                members.push_back(std::move(member));
                SkipSpace();
            } while (Take(','));
            if (!Take('}')) return false;
        }
        out.data = std::move(members);
        return true;
    }

    bool Read(Value& out, int depth) {
        if (depth > kMaxDepth) return false;
        SkipSpace();
        if (at >= text.size()) return false;
        switch (text[at]) {
        case '{': ++at; return ReadObject(out, depth);
        case '[': ++at; return ReadArray(out, depth);
        case '"': {
            std::string value;
            if (!ReadString(value)) return false;
            out.data = std::move(value);
            return true;
        }
        case 't': out.data = true; return Word("true");
        case 'f': out.data = false; return Word("false");
        case 'n': out.data = nullptr; return Word("null");
        default: return ReadNumber(out);
        }
    }

    std::string_view text;
    size_t at = 0;
};

} // namespace Detail

// nullopt for anything that is not one complete json document
inline std::optional<Value> Parse(std::string_view text) {
    return Detail::Parser(text).Document();
}

} // namespace Json
