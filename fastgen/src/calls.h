// which function a call reaches: the sdk's natives, this game's addresses and the traits of one shard
#pragma once
#include "../support/calls_table.h"
#include "ir.h"
#include <charconv>
#include <cstdio>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>

// kept in the sub field of every call operation
enum CallRoute : u8 {
    CALL_HELPER,
    CALL_BODY,
    CALL_BODY_GUARDED,
    CALL_NATIVE,
    CALL_NATIVE_TYPED,
    CALL_NATIVE_PURE,
    CALL_REGISTRY,
    CALL_DISPATCHED,
    CALL_STATE_FREE,
    CALL_NEVER,
    CALL_RUNTIME,
};

inline sv call_route_name(u8 route) {
    static constexpr sv names[] = {"helper",      "body",     "body_guarded", "native",    "native_typed", "native_pure",
                                   "registry",    "dispatched", "statefree",  "never",     "runtime"};
    return route < std::size(names) ? names[route] : throw std::runtime_error("unknown call route");
}

namespace calls {
inline u32 number(sv text, int base) {
    u32 value = 0;
    auto end = text.data() + text.size();
    auto parsed = std::from_chars(text.data(), end, value, base);
    if (text.empty() || parsed.ec != std::errc{} || parsed.ptr != end)
        throw std::runtime_error("invalid number in call data: " + std::string(text));
    return value;
}

inline u32 literal(sv text) { // 0x8000ABCDu
    if (!text.starts_with("0x") || !text.ends_with('u'))
        throw std::runtime_error("expected an address: " + std::string(text));
    return number(text.substr(2, text.size() - 3), 16);
}

inline std::string hex(u32 value) {
    char text[11];
    snprintf(text, sizeof text, "0x%08X", value);
    return text;
}

// arguments of NAME(...), split at the commas
inline std::optional<std::vector<sv>> arguments(sv line, sv name, sv end) {
    if (!line.starts_with(name) || line.size() <= name.size() || line[name.size()] != '(')
        return std::nullopt;
    if (!line.ends_with(end))
        throw std::runtime_error("unexpected call data: " + std::string(line));
    line = line.substr(name.size() + 1, line.size() - name.size() - 1 - end.size());
    std::vector<sv> parts;
    for (;;) {
        auto comma = line.find(", ");
        parts.push_back(line.substr(0, comma));
        if (comma == sv::npos)
            return parts;
        line.remove_prefix(comma + 2);
    }
}

template <class F> void lines(sv text, F consume) {
    while (!text.empty()) {
        auto newline = text.find('\n');
        sv line = text.substr(0, newline);
        text.remove_prefix(newline == sv::npos ? text.size() : newline + 1);
        if (line.ends_with('\r'))
            line.remove_suffix(1);
        if (!line.empty() && !line.starts_with("//"))
            consume(line);
    }
}
} // namespace calls

// read only once built, shared by all workers
class CallTable {
  public:
    struct Native {
        const NativeCallInfo *info;
        std::string name; // as it appears in the helper symbols
    };

    CallTable(sv symbols, const std::set<u32> &disabledNatives, const std::set<std::string> &helpers)
        : disabled(disabledNatives) {
        constexpr u32 firstMissing = 0xF0000000u; // the game does not have these
        std::map<sv, u32> addresses;
        calls::lines(symbols, [&](sv line) {
            auto parts = calls::arguments(line, "GUEST_SYMBOL", ")");
            if (!parts || parts->size() != 2 || !addresses.emplace((*parts)[0], calls::literal((*parts)[1])).second)
                throw std::runtime_error("unexpected guest symbol: " + std::string(line));
        });
        auto require = [&](const std::string &helper) {
            if (!helpers.contains(helper))
                throw std::runtime_error("missing SDK helper: " + helper);
        };
        for (sv name : {"fgc_direct", "fgc_known", "fgc_options", "fgc_active", "fgc_registered", "fgc_indirect_cpu",
                        "fgc_indirect_cpu_site", "fgc_indirect_jump", "fgc_indirect_jump_site", "fgc_longjmp"})
            require(std::string(name));
        for (const auto &info : native_call_table()) {
            if (info.kind == NativeKind::None && !info.options)
                continue;
            std::string name(info.symbol);
            std::replace(name.begin(), name.end(), ':', '_');
            if (info.kind != NativeKind::None)
                require("fgn_" + name);
            if (info.pure)
                require("fgr_" + name);
            auto found = addresses.find(info.symbol);
            if (found == addresses.end())
                throw std::runtime_error("the generated symbols do not have " + std::string(info.symbol));
            u32 address = found->second;
            if (info.options)
                optionSymbols.push_back(info.symbol);
            if (address >= firstMissing)
                continue;
            if (info.options)
                withOptions.insert(address);
            if (info.kind != NativeKind::None && !disabled.contains(address) &&
                !natives.emplace(address, Native{&info, std::move(name)}).second)
                throw std::runtime_error("two natives share " + calls::hex(address));
        }
    }

    const Native *native(u32 address) const {
        auto found = natives.find(address);
        return found == natives.end() ? nullptr : &found->second;
    }
    bool options(u32 address) const { return withOptions.contains(address); }
    bool is_disabled(u32 address) const { return disabled.contains(address); }
    const std::vector<sv> &option_symbols() const { return optionSymbols; }

  private:
    std::unordered_map<u32, Native> natives;
    std::set<u32> disabled, withOptions;
    std::vector<sv> optionSymbols;
};

struct CallSite {
    sv construct;
    u32 target = 0; // 0 = not known before it runs
    u8 route = CALL_HELPER;
};

// the functions the translator bound for one shard, and a record of what became of every call in it
class CallTraits {
  public:
    struct Translated {
        std::string symbol;
        bool body; // emitted by the translator, otherwise a host function
        u32 mask;  // nonvolatile fprs it may write
    };

    static std::string header_name(sv shard) {
        std::string name;
        calls::lines(shard.substr(0, shard.find("\n#line ")), [&](sv line) {
            constexpr sv include = "#include \"";
            if (!line.starts_with(include) || !line.ends_with("_traits.h\""))
                return;
            if (!name.empty())
                throw std::runtime_error("a shard includes one traits header");
            name = line.substr(include.size(), line.size() - include.size() - 1);
        });
        return name;
    }

    CallTraits(const CallTable &table, sv header) : table(table), header(header) {
        calls::lines(header, [&](sv line) {
            if (line == "#pragma once")
                return;
            bool body = true;
            auto parts = calls::arguments(line, "MKW_TRANSLATED_BODY_TRAIT", ");");
            if (!parts) {
                body = false;
                parts = calls::arguments(line, "MKW_TRANSLATED_TRAIT", ");");
            }
            if (!parts || parts->size() != 3 || (*parts)[0].size() != 8 || (*parts)[1].empty())
                throw std::runtime_error("unexpected call trait: " + std::string(line));
            Translated value{std::string((*parts)[1]), body, calls::literal((*parts)[2])};
            if (!traits.emplace(calls::number((*parts)[0], 16), std::move(value)).second)
                throw std::runtime_error("duplicate call trait: " + std::string(line));
        });
    }

    const Translated *translated(u32 address) const {
        auto found = traits.find(address);
        return found == traits.end() ? nullptr : &found->second;
    }
    const CallTable::Native *native(u32 address) const { return table.native(address); }
    bool options(u32 address) const { return table.options(address); }

    // the order InvokeDirectCpu tries them in
    CallRoute direct(u32 address) const {
        if (auto found = native(address))
            return found->info->kind == NativeKind::Cpu ? CALL_NATIVE
                   : found->info->pure                  ? CALL_NATIVE_PURE
                                                        : CALL_NATIVE_TYPED;
        if (auto found = translated(address))
            return found->mask & 0xffffc000u ? CALL_BODY_GUARDED : CALL_BODY;
        return CALL_REGISTRY;
    }

    void record(sv function, const std::map<size_t, CallSite> &found) {
        u32 number = 0;
        for (const auto &[token, site] : found) {
            sites += std::string(function) + "\t" + std::to_string(number++) + "\t" + std::string(site.construct) +
                     "\t" + (site.target ? calls::hex(site.target) : "-") + "\t" +
                     std::string(call_route_name(site.route)) + "\n";
            if (site.target)
                targets.insert(site.target);
        }
    }
    // also the targets a condition asked about
    void ask(u32 target) { targets.insert(target); }

    std::string calls_tsv() const { return sites; }

    // a source file that only compiles when clang agrees with every answer given for this shard
    std::string static_checks() const {
        std::string text = "#include \"guest_abi/guest_abi.h\"\n";
        calls::lines(header, [&](sv line) {
            if (line != "#pragma once")
                text += std::string(line) + "\n";
        });
        auto check = [&](const std::string &condition, bool expected) {
            text += "static_assert((" + condition + ") == " + (expected ? "true" : "false") + ");\n";
        };
        for (u32 target : targets) {
            const auto argument = "<" + calls::hex(target) + "u>";
            auto known = translated(target);
            check("KnownTranslatedCpuCall" + argument + "::kAvailable", known);
            if (known)
                check("KnownTranslatedCpuCall" + argument + "::kNonvolatileFprWriteMask == " + calls::hex(known->mask) +
                          "u && !KnownTranslatedCpuCall" + argument + "::kMustRemainDynamicallyDispatchable",
                      true);
            std::string options;
            for (sv symbol : table.option_symbols())
                options += (options.empty() ? "" : " || ") + calls::hex(target) + "u == GUEST_ADDRESS_OF(\"" +
                           std::string(symbol) + "\")";
            if (!options.empty())
                check(options, table.options(target));
            if (table.is_disabled(target))
                continue; // replaced by the installed pack, the headers do not know
            auto found = native(target);
            auto typed = "KnownTypedNativeCpuCall" + argument;
            check("KnownNativeCpuCall" + argument + "::kAvailable", found && found->info->kind == NativeKind::Cpu);
            check(typed + "::kAvailable", found && found->info->kind == NativeKind::Typed);
            check("IsPureTypedNativeCpuCall<" + typed + ">::value", found && found->info->pure);
        }
        return text;
    }

  private:
    const CallTable &table;
    std::string header, sites;
    std::unordered_map<u32, Translated> traits;
    std::set<u32> targets;
};
