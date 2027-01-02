#include "object.h"

namespace {
struct Section {
    const char *name;
    const Bytes &bytes;
    const std::vector<Reloc> *relocs;
    u32 flags;
    u32 dataOffset = 0, relocOffset = 0;

    u32 count() const { return relocs ? object_offset(relocs->size()) : 0; }
    bool overflow() const { return count() >= 0xffff; }
};

void short_name(Bytes &out, sv name) {
    const size_t pos = out.size();
    out.resize(pos + 8, 0);
    std::memcpy(out.data() + pos, name.data(), name.size());
}
} // namespace

Bytes write_coff(const Obj &o) {
    const auto definitions = o.definitions();
    const Bytes constants = object_constants();
    Section sections[] = {
        {".text", o.text, &o.rt, 0x60500020},
        {".rdata", constants, nullptr, 0x40500040},
        {".data", o.data, &o.rd, 0xC0400040},
        {".pdata", o.pdata, &o.rp, 0x40300040},
        {".xdata", o.xdata, &o.rx, 0x40300040},
        {".ctors", o.ctors, &o.rc, 0xC0400040},
    };
    constexpr u32 n = sizeof(sections) / sizeof(Section);
    const auto symbol = [&](u32 id) -> u32 {
        switch (id) {
        case SYM_TEXT: return 0;
        case SYM_CONST: return 1;
        case SYM_DATA: return 2;
        case SYM_XDATA: return 4;
        default:
            if (id >= o.names.size())
                throw std::runtime_error("invalid COFF relocation symbol");
            return n + id;
        }
    };

    size_t pos = 20 + 40 * n;
    for (auto &section : sections) {
        section.dataOffset = object_offset(pos);
        pos += section.bytes.size();
        pos = (pos + 3) & ~size_t(3);
    }
    for (auto &section : sections) {
        section.relocOffset = object_offset(pos);
        pos += 10ull * (size_t(section.count()) + section.overflow());
    }
    Bytes out;
    const u32 symbolTable = object_offset(pos);
    const u32 symbolCount = object_offset(n + o.names.size() + !o.rx.empty());
    out.reserve(object_offset(pos + 18ull * symbolCount + 4));
    auto p16 = [&](u16 v) { append_value(out, v); };
    auto p32 = [&](u32 v) { append_value(out, v); };
    p16(0x8664);
    p16(n);
    p32(0);
    p32(symbolTable);
    p32(symbolCount);
    p32(0);
    for (const auto &section : sections) {
        short_name(out, section.name);
        p32(0);
        p32(0);
        p32(object_offset(section.bytes.size()));
        p32(section.bytes.empty() ? 0 : section.dataOffset);
        p32(section.count() ? section.relocOffset : 0);
        p32(0);
        p16(section.overflow() ? 0xffff : u16(section.count()));
        p16(0);
        p32(section.flags | (section.overflow() ? 0x01000000 : 0));
    }
    for (const auto &section : sections) {
        out.resize(section.dataOffset);
        out.insert(out.end(), section.bytes.begin(), section.bytes.end());
    }
    for (const auto &section : sections) {
        out.resize(section.relocOffset);
        if (!section.count())
            continue;
        if (section.overflow()) {
            p32(section.count() + 1);
            p32(0);
            p16(0);
        }
        for (const Reloc &r : *section.relocs) {
            if ((r.type != REL32 && r.type != ADDR32NB && r.type != ADDR64) ||
                size_t(r.off) + (r.type == ADDR64 ? 8 : 4) > section.bytes.size())
                throw std::runtime_error("invalid COFF relocation");
            p32(r.off);
            p32(section.relocs == &o.rx ? symbolCount - 1 : symbol(r.sym));
            p16(r.type);
        }
    }
    for (u32 i = 0; i < n; ++i) {
        short_name(out, sections[i].name);
        p32(0);
        p16(u16(i + 1));
        p16(0);
        p16(3); // static section symbol
    }
    Bytes strings(4);
    for (size_t i = 0; i < symbolCount - n; ++i) {
        const sv name = i < o.names.size() ? sv(o.names[i]) : sv("fg_unwind_seh");
        if (name.size() <= 8) {
            short_name(out, name);
        } else {
            p32(0);
            p32(object_offset(strings.size()));
            strings.insert(strings.end(), name.begin(), name.end());
            strings.push_back(0);
        }
        const bool defined = i < definitions.size() && definitions[i] >= 0;
        p32(defined ? u32(definitions[i]) : 0);
        p16(defined ? 1 : 0);
        p16(defined ? 0x20 : 0);
        p16(2); // external, no auxiliary records
    }
    const u32 size = object_offset(strings.size());
    std::memcpy(strings.data(), &size, sizeof(size));
    object_offset(out.size() + size);
    out.insert(out.end(), strings.begin(), strings.end());
    return out;
}
