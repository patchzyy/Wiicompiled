// lowers small pieces of translated code, and has a made up game with every function the sdk knows
#pragma once
#include "a64.h"
#include "calls.h"
#include "reader.h"
#include "testing.h"
#include "x64.h"
#include <memory>

namespace game {
inline u32 address(const NativeCallInfo &info) {
    return 0x80100000u + u32(&info - native_call_table().data()) * 16;
}

// as it appears in the helper symbols
inline std::string helper_name(const NativeCallInfo &info) {
    std::string name(info.symbol);
    std::replace(name.begin(), name.end(), ':', '_');
    return name;
}

// guest_symbols_translated.inc
inline std::string symbols() {
    std::string text;
    for (const auto &info : native_call_table())
        text += "GUEST_SYMBOL(" + std::string(info.symbol) + ", " + calls::hex(address(info)) + "u)\n";
    return text;
}

// what helpers.txt lists for calls
inline std::set<std::string> helpers() {
    std::set<std::string> names;
    for (const char *name : {"direct", "known", "options", "active", "registered", "indirect_cpu", "indirect_cpu_site",
                             "indirect_jump", "indirect_jump_site", "longjmp"})
        names.insert(std::string("fgc_") + name);
    for (const auto &info : native_call_table()) {
        names.insert("fgn_" + helper_name(info));
        names.insert("fgr_" + helper_name(info));
    }
    return names;
}

inline const CallTable &table() {
    static const CallTable calls(symbols(), {}, helpers());
    return calls;
}
} // namespace game

// the addresses an operand can hold: a register plus a distance, or -1 and a number
using Target = std::pair<int, i64>;
using Targets = std::vector<Target>;

struct Lowered : Func {
    std::vector<size_t> positions(u8 code) const {
        std::vector<size_t> found;
        for (size_t i = 0; i < ops.size(); ++i)
            if (ops[i].code == code)
                found.push_back(i);
        return found;
    }
    int count(u8 code) const { return int(positions(code).size()); }
    // the first of exactly this many
    const Op &only(u8 code, int many = 1) const {
        check(count(code) == many, "expected " + std::to_string(many) + " of op " + std::to_string(code) + ", found " +
                                       std::to_string(count(code)));
        return ops[positions(code)[0]];
    }
    bool warm(const Op &o) const { return &o - ops.data() < warmEnd; }
    std::vector<size_t> callsOf(const std::string &symbol) const {
        std::vector<size_t> found;
        for (size_t i = 0; i < ops.size(); ++i)
            if (Back::isCall(ops[i]) && syms.at(size_t(ops[i].imm)) == symbol)
                found.push_back(i);
        return found;
    }
    const Op &onlyCall(const std::string &symbol) const {
        const auto found = callsOf(symbol);
        check(found.size() == 1, std::to_string(found.size()) + " calls of " + symbol);
        return ops[found[0]];
    }
    // calls of a helper with this signature
    int calls(const std::string &signature) const { return int(callsOf(Helpers::symbolOf(signature)).size()); }
    int argument(const Op &o, int index) const {
        check(index < o.nargs, "call argument");
        return args.at(size_t(o.args + index));
    }
    Targets targets(int value, i64 more = 0) const {
        Targets out;
        for (const Op &o : ops) {
            if (o.d != value)
                continue;
            if (o.code == O_MOVI)
                out.push_back({-1, i64(u32(o.imm + more))});
            else if (o.code == O_ALU && o.sub == A_ADD && o.fl & F_IMMB)
                out.push_back({o.a, o.imm + more});
            else if (o.code == O_MOV)
                out.push_back({o.a, more});
        }
        return out;
    }
};

// everything fastgen made of one piece of code
struct Piece {
    std::unique_ptr<std::string> text = std::make_unique<std::string>(); // behind the names
    Unit unit;
    std::vector<Lowered> functions;
    std::string routes; // "construct route" of every call, in order

    const Lowered &operator[](sv name) const {
        for (const auto &function : functions)
            if (function.name == name)
                return function;
        throw std::runtime_error("missing function " + std::string(name));
    }
    const Lowered &first() const { return functions.at(0); }
};

// at = the place in the source where a function was refused
inline Piece lower(const std::string &source, const CallTable &table, const std::string &traitsHeader, size_t *at = nullptr) {
    // in the order of CallRoute
    static const std::vector<std::string> routeNames{"helper",       "body",        "body_guarded", "native",
                                                     "native_typed", "native_pure", "registry",     "dispatched",
                                                     "statefree",    "never",       "runtime"};
    Piece out;
    *out.text = source + std::string(8, '\0');
    Lexer lexer;
    lexer.run(out.text->data(), out.text->data() + source.size());
    out.unit = read_unit(lexer.t);
    CallTraits traits(table, traitsHeader);
    for (const auto &definition : out.unit.definitions) {
        Lowered function;
        function.name = definition.name;
        Front front(function, lexer.t, out.unit, traits);
        try {
            front.function(definition);
        } catch (...) {
            if (at)
                *at = size_t(lexer.t.at(front.p).s.data() - out.text->data());
            throw;
        }
        for (const auto &[token, site] : front.calls.sites)
            out.routes += (out.routes.empty() ? "" : ", ") + std::string(site.construct) + " " + routeNames.at(site.route);
        out.functions.push_back(std::move(function));
    }
    return out;
}

// for the current target
inline Obj assemble(Func function) {
    Obj object;
    if (g_arm64)
        ArmBack(function, object).run();
    else
        Back(function, object).run();
    return object;
}
