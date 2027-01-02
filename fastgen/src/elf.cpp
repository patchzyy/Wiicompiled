#include "object.h"
#include "target.h"
#include <array>

namespace {
enum : u16 {
    Null, Text, Rodata, Data, Init, Frames, Stack, TextRel, DataRel, InitRel, FrameRel, Symbols, Strings, Names,
    ExceptionTable, Count
};
enum : u32 { Absolute64 = 1, Pc32 = 2, Plt32 = 4 };
enum : u32 {
    ArmAbsolute64 = 257, ArmPc32 = 261, ArmPage21 = 275, ArmPageOffset12 = 277, ArmJump26 = 282, ArmCall26 = 283
};
// the first three local symbol indices match their section indices.
constexpr u32 exceptionSymbol = Data + 1;
constexpr u32 firstGlobal = exceptionSymbol + 1;

struct Section {
    const char *name;
    u32 type;
    u64 flags;
    u64 alignment;
    u64 stride = 0;
    u32 link = 0;
    u32 info = 0;
    Bytes bytes{};
    u64 offset = 0;
};

u32 add_string(Bytes &strings, sv name) {
    const u32 offset = object_offset(strings.size());
    strings.insert(strings.end(), name.begin(), name.end());
    strings.push_back(0);
    return offset;
}

void symbol(Bytes &table, u32 name, u8 info, u16 section, u64 value = 0) {
    append_value(table, name);
    table.push_back(info);
    table.push_back(0);
    append_value(table, section);
    append_value(table, value);
    append_value(table, u64(0));
}

void rela(Bytes &out, u64 offset, u32 sym, u32 type, i64 addend) {
    append_value(out, offset);
    append_value(out, (u64(sym) << 32) | type);
    append_value(out, addend);
}

u32 instruction_type(u16 type, u32 instruction) {
    if (type == BRANCH26 && (instruction & 0x7c000000) == 0x14000000)
        return instruction >> 31 ? ArmCall26 : ArmJump26;
    if (type == PAGE21 && (instruction & 0x9f000000) == 0x90000000)
        return ArmPage21;
    if (type == PAGEOFF12 && (instruction & 0xffc00000) == 0x91000000)
        return ArmPageOffset12;
    throw std::runtime_error("unsupported ELF relocation");
}

void relocate(Bytes &bytes, Bytes &out, const std::vector<Reloc> &relocs, size_t globals) {
    out.reserve(relocs.size() * 24);
    for (const Reloc &r : relocs) {
        u32 index;
        switch (r.sym) {
        case SYM_TEXT: index = Text; break;
        case SYM_CONST: index = Rodata; break;
        case SYM_DATA: index = Data; break;
        default:
            if (r.sym >= globals)
                throw std::runtime_error("invalid ELF relocation symbol");
            index = firstGlobal + r.sym;
        }
        if (r.type == ADDR64) {
            rela(out, r.off, index, g_arm64 ? u32(ArmAbsolute64) : u32(Absolute64), object_value<i64>(bytes, r.off) + r.addend);
            std::memset(bytes.data() + r.off, 0, 8);
        } else if (g_arm64) {
            rela(out, r.off, index, instruction_type(r.type, object_value<u32>(bytes, r.off)), r.addend);
        } else if (r.type == REL32) {
            // coff counts from the end of the field, elf from its beginning.
            const i64 addend = i64(object_value<int32_t>(bytes, r.off)) - 4;
            const bool branch = index >= firstGlobal && r.off && (bytes[r.off - 1] == 0xe8 || bytes[r.off - 1] == 0xe9);
            rela(out, r.off, index, branch ? Plt32 : Pc32, addend);
            std::memset(bytes.data() + r.off, 0, 4);
        } else {
            throw std::runtime_error("unsupported ELF relocation");
        }
    }
}

struct Step {
    u32 pc;
    u32 bytes;
    int reg; // -1 for a stack allocation
};

std::vector<Step> prologue(const Obj &o, u32 at, u32 begin, u32 end) {
    const auto &x = o.xdata;
    if ((object_value<u8>(x, at) != 1 && x[at] != 0x11) || object_value<u8>(x, at + 3) != 0)
        throw std::runtime_error("unsupported frame descriptor");
    const u32 size = x[at + 1];
    const u32 slots = x[at + 2];
    if (size > end - begin || size_t(at) + 4 + 2 * slots > x.size())
        throw std::runtime_error("invalid prologue");
    std::vector<Step> steps;
    for (u32 i = 0; i < slots; ++i) {
        const size_t pos = size_t(at) + 4 + 2 * i;
        const u32 pc = x[pos], op = x[pos + 1] & 15, arg = x[pos + 1] >> 4;
        if (pc > size)
            throw std::runtime_error("unwind code outside prologue");
        if (op == 0) {
            steps.push_back({begin + pc, 8, int(arg)});
        } else if (op == 2) {
            steps.push_back({begin + pc, 8 * (arg + 1), -1});
        } else if (op == 1 && arg <= 1 && i + 1 + arg < slots) {
            const u32 bytes = arg ? object_value<u32>(x, pos + 2) : object_value<u16>(x, pos + 2) * 8u;
            if (bytes == 0 || (bytes & 7))
                throw std::runtime_error("invalid stack allocation");
            steps.push_back({begin + pc, bytes, -1});
            i += 1 + arg;
        } else {
            throw std::runtime_error("unsupported unwind operation");
        }
    }
    return steps;
}

class Cfi {
    Bytes &out, &relocs, &lsda;
    const u32 personality;
    u32 guardedCie = 0;
    u32 pc = 0;
    u32 cfa = 8;
    static constexpr u8 dwarf[] = {0, 2, 1, 3, 7, 6, 4, 5, 8, 9, 10, 11, 12, 13, 14, 15};

    void uleb(u32 n) {
        do {
            out.push_back(u8((n & 127) | (n >= 128 ? 128 : 0)));
            n >>= 7;
        } while (n);
    }

    void advance(u32 next) {
        if (next < pc)
            throw std::runtime_error("unordered CFI locations");
        const u32 delta = next - pc;
        if (delta && delta < 64) {
            out.push_back(u8(0x40 | delta));
        } else if (delta) {
            out.push_back(4); // advance_loc4
            append_value(out, delta);
        }
        pc = next;
    }

    void adjust(u32 next, u32 offset) {
        advance(next);
        out.push_back(0x0e); // def_cfa_offset
        uleb(offset);
        cfa = offset;
    }

    void finish(size_t start) {
        align_bytes(out, 8);
        const u32 length = object_offset(out.size() - start - 4);
        std::memcpy(out.data() + start, &length, 4);
    }

    void epilogue(const Obj &o, const std::vector<Step> &steps, u32 at, u32 ret) {
        const u32 saved = cfa;
        advance(at);
        out.push_back(0x0a); // remember_state
        for (const auto &step : steps) {
            if (step.reg < 0) {
                if (at + 3 > ret || o.text[at] != 0x48 || o.text[at + 2] != 0xc4 ||
                    (o.text[at + 1] != 0x83 && o.text[at + 1] != 0x81))
                    throw std::runtime_error("expected stack release in epilogue");
                const bool small = o.text[at + 1] == 0x83;
                const u32 release = small ? object_value<u8>(o.text, at + 3) : object_value<u32>(o.text, at + 3);
                if (release != step.bytes || (small && release > 127))
                    throw std::runtime_error("epilogue stack release does not match prologue");
                at += small ? 4 : 7;
            } else {
                if (step.reg >= 8 && (at >= ret || o.text[at++] != 0x41))
                    throw std::runtime_error("expected extended register pop");
                if (at >= ret || o.text[at++] != 0x58 + (step.reg & 7))
                    throw std::runtime_error("expected pop in epilogue");
            }
            adjust(at, cfa - step.bytes);
            if (step.reg >= 0)
                out.push_back(u8(0xc0 | dwarf[step.reg])); // restore
        }
        if (at != ret || cfa != 8 || (o.text[ret] != 0xc3 && o.text[ret] != 0xe9))
            throw std::runtime_error("invalid epilogue extent");
        advance(ret + (o.text[ret] == 0xe9 ? 5 : 1));
        out.push_back(0x0b); // restore_state for subsequent blocks
        cfa = saved;
    }

    void relative(u32 sym, i64 addend) {
        rela(relocs, out.size(), sym, g_arm64 ? u32(ArmPc32) : u32(Pc32), addend);
        append_value(out, u32(0));
    }

    void cies(bool guarded) {
        // at the start of a function the cfa is rsp+8 with rip at cfa-8, or sp with the return address in x30.
        const Bytes entry = g_arm64 ? Bytes{0x0c, 31, 0} : Bytes{0x0c, 7, 8, 0x90, 1};
        const u8 returnAddress = g_arm64 ? 30 : 16;
        // cie: zR, code alignment 1, data alignment -8, pcrel sdata4.
        out = {0, 0, 0, 0, 0, 0, 0, 0, 1, 'z', 'R', 0, 1, 0x78, returnAddress, 1, 0x1b};
        out.insert(out.end(), entry.begin(), entry.end());
        finish(0);
        if (!guarded)
            return;
        // a direct pcrel reference to the statically linked personality.
        guardedCie = object_offset(out.size());
        out.insert(out.end(), {0, 0, 0, 0, 0, 0, 0, 0, 1, 'z', 'P', 'L', 'R', 0, 1, 0x78, returnAddress, 7, 0x1b});
        relative(personality, 0);
        out.insert(out.end(), {0x1b, 0x1b});
        out.insert(out.end(), entry.begin(), entry.end());
        finish(guardedCie);
    }

    // everything of a fde before its instructions
    size_t open(u32 begin, u32 end, const Bytes &guards) {
        if (!guards.empty() && !guardedCie)
            throw std::runtime_error("invalid guard data");
        const size_t start = out.size();
        append_value(out, u32(0));
        append_value(out, object_offset(start + 4 - (guards.empty() ? 0 : guardedCie)));
        relative(Text, begin);
        append_value(out, end - begin);
        out.push_back(guards.empty() ? 0 : 4);
        if (!guards.empty()) {
            relative(exceptionSymbol, i64(lsda.size()));
            lsda.insert(lsda.end(), guards.begin(), guards.end());
        }
        pc = begin;
        return start;
    }

    void arm(const Obj &o) {
        if (o.frames.empty())
            return;
        cies(o.guarded());
        for (size_t i = 0; i < o.frames.size(); ++i) {
            const ArmFrame &f = o.frames[i];
            const size_t start = open(f.begin, f.end, o.guards(i));
            // exceptions only come from calls, so the steps of the prologue don't matter.
            advance(f.begin + f.prologue);
            out.push_back(0x0c); // def_cfa
            out.push_back(f.linked ? 29 : 31);
            uleb(f.linked ? 16 : f.size);
            u32 slot = 0;
            if (f.linked) {
                out.insert(out.end(), {0x80 | 29, 2, 0x80 | 30, 1}); // offset
                slot = 2;
            }
            for (u8 reg = 0; reg < 10; ++reg)
                if (f.gprs >> (reg / 2) & 1)
                    out.insert(out.end(), {u8(0x80 | (19 + reg)), u8(++slot)});
            for (u8 reg = 0; reg < 8; ++reg)
                if (f.fprs >> (reg / 2) & 1)
                    out.insert(out.end(), {5, u8(72 + reg), u8(++slot)}); // offset_extended, v0 is 64
            finish(start);
        }
    }

    void x64(const Obj &o) {
        if (o.pdata.empty())
            return;
        cies(o.guarded());
        auto ep = o.epilogues.begin();
        for (size_t p = 0; p < o.pdata.size(); p += 12) {
            const u32 begin = object_value<u32>(o.pdata, p);
            const u32 end = object_value<u32>(o.pdata, p + 4);
            if (begin >= end || end > o.text.size() || begin < pc)
                throw std::runtime_error("invalid ELF frame range");
            const u32 descriptor = object_value<u32>(o.pdata, p + 8);
            const auto steps = prologue(o, descriptor, begin, end);
            Bytes guards;
            if (o.xdata[descriptor] == 0x11) {
                const size_t slots = o.xdata[descriptor + 2];
                const size_t data = size_t(descriptor) + 8 + ((slots + 1) & ~size_t(1)) * 2;
                const size_t limit = data + 4 + 16ull * object_value<u32>(o.xdata, data);
                if (limit > o.xdata.size())
                    throw std::runtime_error("invalid guard data");
                guards.assign(o.xdata.begin() + data, o.xdata.begin() + limit);
            }
            const size_t start = open(begin, end, guards);
            cfa = 8;
            for (auto it = steps.rbegin(); it != steps.rend(); ++it) {
                adjust(it->pc, cfa + it->bytes);
                if (it->reg >= 0) {
                    out.push_back(u8(0x80 | dwarf[it->reg])); // offset
                    uleb(cfa / 8);
                }
            }
            while (ep != o.epilogues.end() && ep->first < end) {
                if (ep->first < begin || ep->second >= end)
                    throw std::runtime_error("epilogue outside function");
                epilogue(o, steps, ep->first, ep->second);
                ++ep;
            }
            finish(start);
            pc = end;
        }
        if (ep != o.epilogues.end())
            throw std::runtime_error("missing epilogue frame");
    }

public:
    Cfi(Bytes &frames, Bytes &relocations, Bytes &exceptions, u32 handler)
        : out(frames), relocs(relocations), lsda(exceptions), personality(handler) {}

    void emit(const Obj &o) {
        if (g_arm64)
            arm(o);
        else
            x64(o);
    }
};
} // namespace

Bytes write_elf(const Obj &o) {
    const auto definitions = o.definitions();
    Section s[Count] = {
        {"", 0, 0, 0},
        {".text", 1, 6, 16},
        {".rodata", 1, 2, 16},
        {".data", 1, 3, 8},
        {".init_array", 14, 3, 8, 8},
        {".eh_frame", 1, 2, 8},
        {".note.GNU-stack", 1, 0, 1},
        {".rela.text", 4, 0x40, 8, 24, Symbols, Text},
        {".rela.data", 4, 0x40, 8, 24, Symbols, Data},
        {".rela.init_array", 4, 0x40, 8, 24, Symbols, Init},
        {".rela.eh_frame", 4, 0x40, 8, 24, Symbols, Frames},
        {".symtab", 2, 0, 8, 24, Strings, firstGlobal},
        {".strtab", 3, 0, 1},
        {".shstrtab", 3, 0, 1},
        {".gcc_except_table", 1, 2, 4},
    };
    s[Text].bytes = o.text;
    s[Rodata].bytes = object_constants();
    s[Data].bytes = o.data;
    s[Init].bytes = o.ctors;
    auto &symbols = s[Symbols].bytes;
    auto &strings = s[Strings].bytes;
    strings.push_back(0);
    symbol(symbols, 0, 0, Null);
    for (u16 i = Text; i <= Data; ++i)
        symbol(symbols, 0, 3, i); // local section symbols
    symbol(symbols, 0, 3, ExceptionTable);
    for (size_t i = 0; i < o.names.size(); ++i) {
        const u32 name = add_string(strings, o.names[i]);
        if (definitions[i] < 0)
            symbol(symbols, name, 0x10, Null);
        else
            symbol(symbols, name, 0x12, Text, u64(definitions[i]));
    }
    relocate(s[Text].bytes, s[TextRel].bytes, o.rt, o.names.size());
    relocate(s[Data].bytes, s[DataRel].bytes, o.rd, o.names.size());
    relocate(s[Init].bytes, s[InitRel].bytes, o.rc, o.names.size());
    if (o.guarded())
        symbol(symbols, add_string(strings, "fg_unwind_dwarf"), 0x10, Null);
    const u32 personality = object_offset(firstGlobal + o.names.size());
    Cfi(s[Frames].bytes, s[FrameRel].bytes, s[ExceptionTable].bytes, personality).emit(o);

    Bytes out = {0x7f, 'E', 'L', 'F', 2, 1, 1};
    out.resize(16);
    append_value(out, u16(1));  // relocatable
    append_value(out, u16(g_arm64 ? 183 : 62)); // aarch64 or x86-64
    append_value(out, u32(1));
    out.resize(52);
    append_value(out, u16(64));
    append_value(out, u32(0));
    append_value(out, u16(64));
    append_value(out, u16(Count));
    append_value(out, u16(Names));

    std::array<u32, Count> names{};
    for (u16 i = 0; i < Count; ++i)
        names[i] = add_string(s[Names].bytes, s[i].name);
    for (u16 i = 1; i < Count; ++i) {
        align_bytes(out, s[i].alignment);
        s[i].offset = out.size();
        out.insert(out.end(), s[i].bytes.begin(), s[i].bytes.end());
    }
    align_bytes(out, 8);
    const u64 sectionTable = out.size();
    std::memcpy(out.data() + 40, &sectionTable, 8);
    for (u16 i = 0; i < Count; ++i) {
        append_value(out, names[i]);
        append_value(out, s[i].type);
        append_value(out, s[i].flags);
        append_value(out, u64(0));
        append_value(out, s[i].offset);
        append_value(out, u64(s[i].bytes.size()));
        append_value(out, s[i].link);
        append_value(out, s[i].info);
        append_value(out, s[i].alignment);
        append_value(out, s[i].stride);
    }
    return out;
}
