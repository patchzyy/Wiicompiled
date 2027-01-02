#pragma once
#include "calls.h"
#include "places.h"
#include "reader.h"
#include "x64.h"
#include "x64_ops.h"
#include <array>
#include <bit>
#include <unordered_set>

namespace driver {
inline constexpr auto operations = [] {
    std::array<sv, 256> names{};
#include "operation_names.inc"
    return names;
}();

enum class Address : u8 { None, Immediate, Context, Indexed, Absolute, Base, Offset, Host, Local };
enum class FrameClass : u8 { Frameless, Small, Large, Probed };
enum class Encoding : u8 { Normal, Call, Copy, Fill, Null, Run, Join, Split };

inline Address addressing(const Op &op) {
    switch (op.code) {
    case O_LDC: case O_STC: case O_STCI: case O_GUARD: case O_UNGUARD:
        return Address::Context;
    case O_LDCX: case O_STCX:
        return Address::Indexed;
    case O_LDW: case O_STW: case O_LDG: case O_STG: case O_STGI:
    case O_LDPAIR: case O_STPAIR: case O_STSCP: case O_LEAG: case O_RANGE:
        if (op.fl & F_HOST) // a store without a pointer is only a call
            return op.code == O_STG && op.c < 0 ? Address::None : Address::Host;
        if (op.a < 0)
            return Address::Absolute;
        return op.imm ? Address::Offset : Address::Base;
    case O_LDP: case O_STP: case O_STPI:
        return Address::Host;
    case O_LDS: case O_STS: case O_LEAS:
        return Address::Local;
    default:
        return op.fl & F_IMMB ? Address::Immediate : Address::None;
    }
}

// the value a load or store moves. floats and integers take their own instructions there
inline int moved_value(const Op &op) {
    switch (op.code) {
    case O_LDC: case O_LDG: case O_LDP:
        return op.d;
    case O_STC:
        return op.a;
    case O_STG:
        return op.b;
    default:
        return -1;
    }
}

struct Kind {
    u8 code, sub, flags, width;
    Address address;
    Encoding encoding;
    FrameClass frame;
    u8 attributes;
    enum : u8 { Spill = 1, Jump = 2, StateFree = 4, SharedCheck = 8, Float = 16, Tail = 32 };

    bool operator==(const Kind &) const = default;
    struct Hash {
        size_t operator()(const Kind &kind) const {
            const auto mixed = std::bit_cast<u64>(kind) * 0x9e3779b97f4a7c15ull;
            return mixed ^ (mixed >> 32);
        }
    };

    std::string line() const {
        static constexpr const char *addresses[] = {"none", "imm", "ctx", "indexed", "absolute", "base", "offset",
                                                    "host", "local"};
        static constexpr const char *frames[] = {"frameless", "small", "large", "probed"};
        if (operations[code].empty())
            throw std::runtime_error("unknown IR operation in kinds");
        std::string operation(operations[code]);
        static constexpr const char *encodings[] = {"", "", ".copy", ".fill", ".null", ".run", ".join", ".split"};
        operation += encodings[u8(encoding)];
        if (attributes & SharedCheck)
            operation += ".shared";
        if (attributes & Float)
            operation += ".float";
        if (attributes & Tail)
            operation += ".tail";
        const std::string route = encoding == Encoding::Call ? std::string(call_route_name(sub)) : "none";
        const char *prefix = attributes & Jump ? "jump." : attributes & StateFree ? "statefree." : "";
        return operation + "." + std::to_string(sub) + "." + std::to_string(flags) + " " +
               std::to_string(width * 8) + " " + addresses[u8(address)] + " " + route + " " +
               prefix + frames[u8(frame)] + (attributes & Spill ? " spilled" : " register");
    }
};

using Kinds = std::unordered_set<Kind, Kind::Hash>;
// every kind of one function and what proves it
using KindPlaces = std::unordered_map<Kind, std::vector<Proof>, Kind::Hash>;

// an op after allocation, including spills of call arguments
inline Kind kind_of(const Back &back, size_t i, Back::Path path) {
    const auto &function = back.F;
    const auto &op = function.ops[i];
    auto frame = back.frameSize >= Frame::pageSize - 8 ? FrameClass::Probed : back.frameSize > 128 ? FrameClass::Large :
                 back.frameSize ? FrameClass::Small : FrameClass::Frameless;
    const auto *region = path == Back::Path::Checked ? &back.regions[back.zone[i]] : nullptr;
    const bool nullHost = region && region->range && size_t(region->first) == i;
    bool spill = false;
    auto visit = [&](int v) { spill |= back.sp(v); };
    Back::defs(op, function.args, visit);
    if (op.code == O_STG && (op.fl & F_HOST) && op.c >= 0) {
        // the proof is past the pointer check. only slowWrite reads the guest address.
        visit(op.c);
        if (op.b >= 0 && !(op.fl & F_IMMB))
            visit(op.b);
    } else if (!nullHost) {
        // a refused range only writes its result in this copy
        Back::uses(op, function.args, visit);
    }
    u8 attributes = (spill ? Kind::Spill : 0) | (function.jump ? Kind::Jump : 0) |
                    (function.stateFree ? Kind::StateFree : 0) | (back.tails[i] ? Kind::Tail : 0);
    if (const int moved = moved_value(op); moved >= 0 && function.vr.at(moved).fp)
        attributes |= Kind::Float;
    u8 width = op.sz;
    if (op.code == O_LDPAIR || op.code == O_STPAIR || op.code == O_STSCP || op.code == O_SYM ||
        op.code == O_LEAS || op.code == O_LEAG)
        width = 8;
    else if (op.code == O_SEL)
        width = op.args == 8 ? 8 : 4;
    else if (op.code == O_MOV || op.code == O_FMOV)
        width = function.vr.at(op.d).sz;
    auto encoding = Back::isCall(op) ? Encoding::Call : Encoding::Normal;
    if (((op.code == O_LDG || op.code == O_LDP) && op.d >= 0 && back.raw[op.d]) ||
        (op.code == O_STG && op.b >= 0 && back.raw[op.b]))
        encoding = Encoding::Copy;
    Kind kind{op.code, op.sub, op.fl, width, addressing(op), encoding, frame, attributes};
    if (region) {
        if (nullHost)
            kind.encoding = Encoding::Null;
        return kind;
    }
    if (back.zone[i] >= 0)
        kind.attributes |= Kind::SharedCheck;
    if (path == Back::Path::Run)
        kind.encoding = Encoding::Run;
    else if (path == Back::Path::Split)
        kind.encoding = Encoding::Split;
    else if (back.action[i] >= 0) {
        const auto &fill = back.fills[back.action[i]];
        kind.encoding = fill.way == Back::Fill::Join ? Encoding::Join : Encoding::Fill;
        kind.width = u8(fill.sz);
    }
    return kind;
}

inline void collect_kinds(const Back &back, Kinds &kinds) {
    for (size_t i = 0; i < back.F.ops.size(); ++i) {
        if (Back::silent(back.F.ops[i]) || back.F.ops[i].code == O_LABEL)
            continue;
        if (back.zone[i] >= 0)
            kinds.insert(kind_of(back, i, Back::Path::Checked));
        if (back.action[i] == Back::NORMAL)
            kinds.insert(kind_of(back, i, Back::Path::Normal));
    }
    for (const auto &fill : back.fills) {
        const bool run = fill.way == Back::Fill::Run;
        if (!run)
            kinds.insert(kind_of(back, size_t(fill.members.back()), Back::Path::Normal));
        if (run || fill.checked) // every store has its own code there
            for (int i : fill.members)
                kinds.insert(kind_of(back, size_t(i), run ? Back::Path::Run : Back::Path::Split));
    }
}

// the same kinds with their places. one without a place can't be proven by this function
inline KindPlaces collect_places(const Back &back) {
    Kinds kinds;
    collect_kinds(back, kinds);
    KindPlaces places;
    for (const auto &kind : kinds)
        places[kind];
    each_place(back, [&](int op, Back::Path path, Proof proof) {
        auto found = places.find(kind_of(back, size_t(op), path));
        if (found == places.end())
            throw std::runtime_error("code of an unlisted kind");
        if (found->second.empty() || found->second.back() != proof)
            found->second.push_back(proof);
    });
    return places;
}
} // namespace driver
