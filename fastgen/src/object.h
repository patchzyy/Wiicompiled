#pragma once
#include "ir.h"
#include <limits>
#include <stdexcept>

using Bytes = std::vector<u8>;

inline u32 object_offset(size_t size) {
    if (size > std::numeric_limits<u32>::max())
        throw std::runtime_error("object exceeds 32-bit offset range");
    return u32(size);
}

template <typename T> inline void append_value(Bytes &bytes, T value) {
    const size_t pos = bytes.size();
    bytes.resize(pos + sizeof(T));
    std::memcpy(bytes.data() + pos, &value, sizeof(T));
}

template <typename T> inline T object_value(const Bytes &bytes, size_t pos) {
    T v;
    if (pos > bytes.size() || bytes.size() - pos < sizeof(T))
        throw std::runtime_error("invalid object offset");
    std::memcpy(&v, bytes.data() + pos, sizeof(T));
    return v;
}

inline void align_bytes(Bytes &bytes, size_t alignment, u8 fill = 0) {
    while (bytes.size() % alignment)
        bytes.push_back(fill);
}

enum : u32 { SYM_CONST = 0x80000000u, SYM_DATA, SYM_TEXT, SYM_XDATA };
enum { C_ABS32 = 0, C_SIGN32 = 16, C_MIN32 = 32, C_SWAP32 = 48, C_ABS64 = 80, C_SIGN64 = 96, C_MIN64 = 112 };

inline Bytes object_constants() {
    Bytes ro;
    ro.reserve(C_MIN64 + 16);
    for (u32 v : {0x7fffffffu, 0x80000000u, 0x00800000u})
        for (int i = 0; i < 4; ++i)
            append_value(ro, v);
    for (int i = 0; i < 32; ++i) // byte order of eight words
        ro.push_back(u8((i & 15) ^ 3));
    for (u64 v : {0x7fffffffffffffffull, 1ull << 63, 0x0010000000000000ull})
        for (int i = 0; i < 2; ++i)
            append_value(ro, v);
    return ro;
}

// relocation numbers match amd64 coff. addends are stored in the section bytes.
enum : u16 { ADDR64 = 1, ADDR32NB = 3, REL32 = 4 };
struct Reloc {
    u32 off;
    u32 sym;
    u16 type;
};

struct GuardRegion {
    u32 begin, end, mask, offset;
};

struct Obj {
    Bytes text, data, pdata, xdata, ctors;
    std::vector<Reloc> rt, rp, rd, rc, rx;
    std::vector<std::string> names;
    std::unordered_map<std::string, u32> ix;
    std::vector<std::pair<u32, u32>> defs; // symbol, text offset
    std::vector<std::pair<u32, u32>> epilogues; // first stack adjustment, ret

    u32 sym(const std::string &s) {
        const auto [it, inserted] = ix.try_emplace(s, object_offset(names.size()));
        if (inserted)
            names.push_back(s);
        return it->second;
    }

    std::vector<i64> definitions() const {
        std::vector<i64> at(names.size(), -1);
        for (auto [id, off] : defs) {
            if (id >= names.size() || off >= text.size())
                throw std::runtime_error("invalid text definition");
            if (at[id] >= 0)
                throw std::runtime_error("duplicate object definition " + names[id]);
            at[id] = off;
        }
        return at;
    }

    // reverse prologue order, including the extra slots of large stack allocations.
    void unwind(u32 begin, u32 end, const std::vector<std::pair<u8, u16>> &codes, u8 prologue,
                const std::vector<GuardRegion> &guards = {}) {
        if (begin >= end || end > text.size() || end - begin < prologue || codes.size() > 255)
            throw std::runtime_error("invalid function unwind range");
        const u32 at = object_offset(xdata.size());
        xdata.insert(xdata.end(), {u8(guards.empty() ? 1 : 0x11), prologue, u8(codes.size()), 0});
        for (auto [offset, op] : codes) {
            if (op > 255)
                throw std::runtime_error("invalid unwind code");
            xdata.push_back(offset);
            xdata.push_back(u8(op));
        }
        align_bytes(xdata, 4);
        if (!guards.empty()) {
            rx.push_back({object_offset(xdata.size()), 0, ADDR32NB});
            append_value(xdata, u32(0)); // unwind handler rva
            append_value(xdata, object_offset(guards.size()));
            for (const auto &guard : guards) {
                if (guard.begin >= guard.end || guard.end > end - begin || guard.begin < prologue)
                    throw std::runtime_error("invalid FPR guard range");
                append_value(xdata, guard.begin);
                append_value(xdata, guard.end);
                append_value(xdata, guard.mask);
                append_value(xdata, guard.offset);
            }
        }
        const u32 pos = object_offset(pdata.size());
        append_value(pdata, begin);
        append_value(pdata, end);
        append_value(pdata, at);
        rp.push_back({pos, SYM_TEXT, ADDR32NB});
        rp.push_back({pos + 4, SYM_TEXT, ADDR32NB});
        rp.push_back({pos + 8, SYM_XDATA, ADDR32NB});
    }
};

std::vector<u8> write_coff(Obj &o);
std::vector<u8> write_elf(Obj &o);
