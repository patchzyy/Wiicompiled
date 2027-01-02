// a made up game that has every function the sdk knows, for tests that lower calls
#pragma once
#include "calls.h"

namespace game {
constexpr u32 firstNative = 0x80100000u;

inline u32 address(const NativeCallInfo &info) {
    return firstNative + u32(&info - native_call_table().data()) * 16;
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
