#include "object.h"
#include <map>
#include <unordered_set>

namespace {
// the numbers of an object start at 1. behind these every table of guards has a section
enum : u32 { Text, Constants, Data, Init, Unwind };
constexpr const char *localNames[] = {"l_fg_text", "l_fg_const", "l_fg_data"};

// the upper byte of a relocation: whether it is relative, the size, whether the rest is a symbol, and the type
constexpr u32 Relative = 1 << 24, Word = 2 << 25, Pointer = 3 << 25, Symbolic = 1 << 27;
constexpr u32 Branch26 = 2u << 28 | Symbolic | Word | Relative;
constexpr u32 Page21 = 3u << 28 | Symbolic | Word | Relative;
constexpr u32 PageOffset12 = 4u << 28 | Symbolic | Word;
constexpr u32 Addend = 10u << 28 | Word; // for the relocation behind it
constexpr u32 addendLimit = 1 << 23;     // 24 bits with the sign
constexpr u32 Global = 1u << 31;         // the rest is an index in the names, otherwise in the locals

struct Relocation {
    u32 at, kind, target;
};

struct Section {
    const char *segment, *name;
    u32 alignment; // as a power of two
    u32 flags;
    Bytes bytes{};
    std::vector<Relocation> relocs{};
    u64 address = 0;
    u32 relocOffset = 0;
};

void fixed_name(Bytes &out, sv name) {
    const size_t pos = out.size();
    out.resize(pos + 16);
    std::memcpy(out.data() + pos, name.data(), name.size());
}

u32 add_string(Bytes &strings, sv prefix, sv name) {
    const u32 offset = object_offset(strings.size());
    strings.insert(strings.end(), prefix.begin(), prefix.end());
    strings.insert(strings.end(), name.begin(), name.end());
    strings.push_back(0);
    return offset;
}

u32 instruction_kind(u16 type) {
    switch (type) {
    case BRANCH26: return Branch26;
    case PAGE21: return Page21;
    case PAGEOFF12: return PageOffset12;
    default: throw std::runtime_error("unsupported Mach-O relocation");
    }
}

class Writer {
    const Obj &o;
    const std::vector<i64> definitions;
    std::vector<Section> sections;
    std::vector<std::pair<u32, u32>> locals; // section and offset
    std::map<std::pair<u32, u32>, u32> localIndex;

    u32 local(u32 section, u32 offset) {
        if (offset > sections[section].bytes.size())
            throw std::runtime_error("Mach-O reference outside section");
        const auto [it, added] = localIndex.try_emplace({section, offset}, object_offset(locals.size()));
        if (added)
            locals.emplace_back(section, offset);
        return it->second;
    }

    void relocate(u32 index, const std::vector<Reloc> &relocs) {
        Section &s = sections[index];
        for (const Reloc &r : relocs) {
            const bool pointer = r.type == ADDR64;
            i64 addend = r.addend;
            if (pointer)
                addend += object_value<i64>(s.bytes, r.off);
            else
                object_value<u32>(s.bytes, r.off);
            // the linker wants initializers without an addend, they get a symbol like everything too far away for one.
            const bool exact = index == Init || (!pointer && addend >= addendLimit);
            u32 target;
            if (r.sym < o.names.size()) {
                if (exact && addend)
                    throw std::runtime_error("unsupported Mach-O addend");
                target = Global | r.sym;
            } else {
                u32 section;
                switch (r.sym) {
                case SYM_TEXT: section = Text; break;
                case SYM_CONST: section = Constants; break;
                case SYM_DATA: section = Data; break;
                default: throw std::runtime_error("invalid Mach-O relocation symbol");
                }
                target = local(section, exact ? object_offset(size_t(addend)) : 0);
                if (exact)
                    addend = 0;
            }
            if (pointer) {
                std::memcpy(s.bytes.data() + r.off, &addend, sizeof(addend));
                s.relocs.push_back({r.off, Pointer | Symbolic, target});
            } else {
                if (addend)
                    s.relocs.push_back({r.off, Addend, u32(addend)});
                s.relocs.push_back({r.off, instruction_kind(r.type), target});
            }
        }
    }

    void unwind() {
        std::unordered_set<u32> named;
        for (const auto &definition : o.defs)
            named.insert(definition.second);
        std::map<Bytes, u32> tables;
        for (size_t i = 0; i < o.frames.size(); ++i) {
            const ArmFrame &f = o.frames[i];
            const Bytes guards = o.guards(i);
            u32 encoding;
            if (f.linked) {
                encoding = 0x04000000 | u32(f.fprs) << 8 | f.gprs;
            } else {
                // without calls nothing unwinds through it, so the saved registers can be left out.
                if (f.size / 16 > 0xfff)
                    throw std::runtime_error("arm64 frame is too large without a frame record");
                encoding = 0x02000000 | f.size / 16 << 12;
            }
            // the linker drops the entry of a function without a symbol
            if (!named.contains(f.begin))
                local(Text, f.begin);
            const u32 at = object_offset(sections[Unwind].bytes.size());
            sections[Unwind].relocs.push_back({at, Pointer, Text + 1});
            if (!guards.empty()) {
                encoding |= 0x40000000;
                // ld64.lld ignores where in a section the table starts, so each has its own.
                const auto [table, added] = tables.try_emplace(guards, object_offset(sections.size()));
                if (added)
                    sections.push_back({"__TEXT", "__gcc_except_tab", 2, 0, guards});
                sections[Unwind].relocs.push_back({at + 16, Pointer | Symbolic, Global | u32(o.names.size())});
                sections[Unwind].relocs.push_back({at + 24, Pointer, table->second + 1});
            }
            Bytes &entry = sections[Unwind].bytes;
            append_value(entry, u64(f.begin));
            append_value(entry, f.end - f.begin);
            append_value(entry, encoding);
            append_value(entry, u64(0)); // personality
            append_value(entry, u64(0)); // guards
        }
    }

    // returns the size of all sections
    u64 layout() {
        u64 end = 0;
        for (Section &s : sections) {
            const u64 mask = (u64(1) << s.alignment) - 1;
            s.address = (end + mask) & ~mask;
            end = s.address + s.bytes.size();
        }
        for (Section &s : sections) {
            // without a symbol the address itself is in the section
            for (const Relocation &r : s.relocs) {
                if (r.kind != Pointer)
                    continue;
                const u64 address = object_value<u64>(s.bytes, r.at) + sections[r.target - 1].address;
                std::memcpy(s.bytes.data() + r.at, &address, sizeof(address));
            }
            // the linker counts on the last one being first
            std::stable_sort(s.relocs.begin(), s.relocs.end(),
                             [](const Relocation &a, const Relocation &b) { return a.at > b.at; });
        }
        return end;
    }

public:
    explicit Writer(const Obj &object) : o(object), definitions(object.definitions()) {
        sections = {
            {"__TEXT", "__text", 4, 0x80000400, o.text}, // only instructions
            {"__TEXT", "__const", 4, 0, object_constants()},
            {"__DATA", "__data", 3, 0, o.data},
            {"__DATA", "__mod_init_func", 3, 9, o.ctors},
            {"__LD", "__compact_unwind", 3, 0x02000000}, // not in the program
        };
        for (u32 section : {Text, Constants, Data})
            local(section, 0);
        relocate(Text, o.rt);
        relocate(Data, o.rd);
        relocate(Init, o.rc);
        unwind();
    }

    Bytes write() {
        // locals, then what is defined here, then what isn't
        std::vector<u32> globals;
        for (const bool defined : {true, false})
            for (u32 i = 0; i < definitions.size(); ++i)
                if ((definitions[i] >= 0) == defined)
                    globals.push_back(i);
        const u32 localCount = object_offset(locals.size());
        const u32 definedCount = object_offset(o.defs.size());
        if (o.guarded())
            globals.push_back(object_offset(o.names.size()));
        const u32 symbolCount = object_offset(localCount + globals.size());
        std::vector<u32> numbers(o.names.size() + 1);
        for (size_t i = 0; i < globals.size(); ++i)
            numbers[globals[i]] = object_offset(localCount + i);

        const u64 size = layout();
        constexpr u32 versionSize = 24, symbolsSize = 24, dynamicSize = 80;
        const u32 segmentSize = object_offset(72 + 80 * sections.size());
        const u32 commandSize = object_offset(u64(segmentSize) + versionSize + symbolsSize + dynamicSize);
        const u32 start = object_offset((32 + u64(commandSize) + 15) & ~u64(15));
        u64 end = (start + size + 7) & ~u64(7);
        for (Section &s : sections) {
            s.relocOffset = object_offset(end);
            end += 8 * s.relocs.size();
        }
        const u32 symbolTable = object_offset(end);
        const u32 stringTable = object_offset(end + 16ull * symbolCount);

        Bytes symbols, strings(1);
        const auto symbol = [&](u32 name, u8 type, u32 section, u64 value) {
            append_value(symbols, name);
            symbols.push_back(type);
            symbols.push_back(u8(section));
            append_value(symbols, u16(0));
            append_value(symbols, value);
        };
        for (const auto &[section, offset] : locals)
            symbol(add_string(strings, "", localNames[section]), 0x0e, section + 1, sections[section].address + offset);
        for (u32 id : globals) {
            const u32 name = add_string(strings, "_", id < o.names.size() ? sv(o.names[id]) : sv("fg_unwind_dwarf"));
            if (id < definitions.size() && definitions[id] >= 0)
                symbol(name, 0x0f, Text + 1, sections[Text].address + u64(definitions[id]));
            else
                symbol(name, 0x01, 0, 0);
        }
        align_bytes(strings, 8);

        Bytes out;
        out.reserve(object_offset(stringTable + strings.size()));
        const auto p32 = [&](std::initializer_list<u32> values) {
            for (u32 value : values)
                append_value(out, value);
        };
        p32({0xfeedfacf, 0x0100000c, 0, 1, 4, commandSize, 0, 0}); // an arm64 object
        p32({0x19, segmentSize});
        fixed_name(out, "");
        append_value(out, u64(0));
        append_value(out, size);
        append_value(out, u64(start));
        append_value(out, size);
        p32({7, 7, object_offset(sections.size()), 0});
        for (const Section &s : sections) {
            fixed_name(out, s.name);
            fixed_name(out, s.segment);
            append_value(out, s.address);
            append_value(out, u64(s.bytes.size()));
            p32({object_offset(start + s.address), s.alignment, s.relocs.empty() ? 0 : s.relocOffset,
                 object_offset(s.relocs.size()), s.flags, 0, 0, 0});
        }
        constexpr u32 oldest = 12 << 16; // macos 12.0
        p32({0x32, versionSize, 1, oldest, oldest, 0});
        p32({2, symbolsSize, symbolTable, symbolCount, stringTable, object_offset(strings.size())});
        p32({0x0b, dynamicSize, 0, localCount, localCount, definedCount, localCount + definedCount,
             symbolCount - localCount - definedCount});
        out.resize(32 + size_t(commandSize));

        for (const Section &s : sections) {
            out.resize(size_t(start + s.address));
            out.insert(out.end(), s.bytes.begin(), s.bytes.end());
        }
        align_bytes(out, 8);
        for (const Section &s : sections) {
            for (const Relocation &r : s.relocs) {
                u32 target = r.target;
                if (r.kind & Symbolic)
                    target = target & Global ? numbers[target & ~Global] : target;
                if (target >= 1 << 24)
                    throw std::runtime_error("too many Mach-O symbols");
                p32({r.at, r.kind | target});
            }
        }
        out.insert(out.end(), symbols.begin(), symbols.end());
        out.insert(out.end(), strings.begin(), strings.end());
        return out;
    }
};
} // namespace

Bytes write_macho(const Obj &o) { return Writer(o).write(); }
