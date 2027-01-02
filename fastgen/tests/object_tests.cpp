#include "dsp.h"
#include "manifest.h"
#include "tables.h"
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <set>

namespace {
void check(bool good, const char *why) {
    if (!good)
        throw std::runtime_error(why);
}

template <class F> void rejected(F parse) {
    try {
        parse();
    } catch (const std::runtime_error &) {
        return;
    }
    throw std::runtime_error("expected invalid input to be rejected");
}

std::string change(std::string text, sv before, sv after) {
    text.replace(text.find(before), before.size(), after);
    return text;
}

size_t section(const Bytes &elf, sv name) {
    const size_t headers = object_value<u64>(elf, 40);
    const auto names = headers + object_value<u16>(elf, 62) * 64;
    const size_t strings = object_value<u64>(elf, names + 24);
    for (size_t i = 1; i < object_value<u16>(elf, 60); ++i) {
        const size_t h = headers + i * 64;
        const size_t pos = strings + object_value<u32>(elf, h);
        if (name == reinterpret_cast<const char *>(elf.data() + pos))
            return h;
    }
    throw std::runtime_error("missing ELF section " + std::string(name));
}

void objects() {
    const auto constants = object_constants();
    check(constants.size() == C_MIN64 + 16, "constant table size");
    for (size_t offset = C_MIN64; offset < constants.size(); offset += sizeof(double))
        check(object_value<double>(constants, offset) == std::numeric_limits<double>::min(), "minimum normal double");

    Obj o;
    o.defs.emplace_back(o.sym("guarded_function"), 0);
    o.text = {0x53, 0x48, 0x83, 0xec, 0x20, 0xe8, 0, 0, 0, 0, 0x48, 0x83, 0xc4, 0x20, 0x5b, 0xc3};
    o.rt.push_back({6, o.sym("callee"), REL32});
    o.epilogues.emplace_back(10, 15);
    o.unwind(0, 16, {{5, 0x32}, {1, 0x30}}, 5, {{5, 10, 0x80000000u, 16}});
    const auto coff = write_coff(o);
    check(object_value<u16>(coff, 0) == 0x8664, "COFF machine");
    const size_t xdata = 20 + 4 * 40;
    check(coff.at(object_value<u32>(coff, xdata + 20)) == 0x11, "COFF unwind flags");
    check(object_value<u16>(coff, xdata + 32) == 1, "COFF handler count");
    check(object_value<u16>(coff, object_value<u32>(coff, xdata + 24) + 8) == ADDR32NB, "COFF handler RVA");
    const auto elf = write_elf(o);
    check(object_value<u32>(elf, 0) == 0x464c457f && object_value<u16>(elf, 18) == 62, "ELF machine");
    const size_t textRel = object_value<u64>(elf, section(elf, ".rela.text") + 24);
    check(object_value<u64>(elf, textRel) == 6 && object_value<i64>(elf, textRel + 16) == -4, "ELF call addend");
    const size_t exception = object_value<u64>(elf, section(elf, ".gcc_except_table") + 24);
    check(object_value<u32>(elf, exception) == 1 && object_value<u32>(elf, exception + 12) == 0x80000000u,
          "ELF guard mask");
    check(object_value<u64>(elf, section(elf, ".rela.eh_frame") + 32) == 3 * 24, "ELF frame relocations");
    check(object_value<u64>(elf, section(elf, ".note.GNU-stack") + 8) == 0, "non-executable stack");
    check(write_elf(o) == elf && write_coff(o) == coff, "writers mutated the object");
    o.defs.push_back(o.defs.front());
    rejected([&] { write_coff(o); });
    rejected([&] { write_elf(o); });

    Obj multi;
    // 512 kib frame, two exits, and a register above r7.
    multi.text = {0x41, 0x54, 0x48, 0x81, 0xec, 0, 0, 8, 0,
                  0x48, 0x81, 0xc4, 0, 0, 8, 0, 0x41, 0x5c, 0xc3,
                  0x48, 0x81, 0xc4, 0, 0, 8, 0, 0x41, 0x5c, 0xe9, 0, 0, 0, 0};
    multi.epilogues = {{9, 18}, {19, 28}};
    multi.unwind(0, object_offset(multi.text.size()), {{9, 0x11}, {0, 0}, {8, 0}, {2, 0xc0}}, 9);
    const auto framed = write_elf(multi);
    check(object_value<u64>(framed, section(framed, ".eh_frame") + 32) > 40, "large frame CFI");
    multi.epilogues.back().second--;
    rejected([&] { write_elf(multi); });

    Obj rip;
    rip.text = {0x80, 0x3d, 0xff, 0xff, 0xff, 0xff, 0x01};
    rip.rt.push_back({2, SYM_DATA, REL32});
    const auto relative = write_elf(rip);
    const size_t rel = object_value<u64>(relative, section(relative, ".rela.text") + 24);
    check(object_value<i64>(relative, rel + 16) == -5, "ELF signed addend with trailing byte");
    rip.rt.back().off = 4;
    rejected([&] { write_coff(rip); });
    rejected([&] { write_elf(rip); });

    Obj large;
    for (u32 i = 0; i < 65536; ++i) {
        large.rd.push_back({8 * i, SYM_DATA, ADDR64});
        append_value(large.data, u64(i));
    }
    const auto data = write_coff(large);
    const auto h = 20 + 2 * 40;
    check(object_value<u16>(data, h + 32) == 65535 && (object_value<u32>(data, h + 36) & 0x01000000),
          "COFF relocation overflow");
    check(object_value<u32>(data, object_value<u32>(data, h + 24)) == 65537, "COFF sentinel count");
}

struct Arm64Target {
    const bool windows = g_windows, arm64 = g_arm64, macos = g_macos;

    explicit Arm64Target(bool mac) {
        g_windows = false;
        g_arm64 = true;
        g_macos = mac;
    }
    ~Arm64Target() {
        g_windows = windows;
        g_arm64 = arm64;
        g_macos = macos;
    }
};

Obj armObject() {
    Obj o;
    for (int i = 0; i < 20; ++i)
        append_value(o.text, 0xd503201fu); // nop
    const auto instruction = [&](u32 at, u32 code, u32 symbol, u16 type, u32 addend = 0) {
        std::memcpy(o.text.data() + at, &code, sizeof(code));
        o.rt.push_back({at, symbol, type, addend});
    };
    // the import comes first, the symbol table has to put it last.
    instruction(16, 0x94000000, o.sym("callee"), BRANCH26);
    o.defs.emplace_back(o.sym("linked"), 0);
    instruction(20, 0x14000000, o.sym("tail"), BRANCH26);
    instruction(24, 0x90000000, SYM_DATA, PAGE21, 8);
    instruction(28, 0x91000000, SYM_DATA, PAGEOFF12, 8);
    instruction(32, 0x90000001, SYM_CONST, PAGE21);
    instruction(36, 0x91000021, SYM_CONST, PAGEOFF12);
    // the second function and the initializer behind it have no name.
    o.frames.push_back({0, 48, 12, true, 3, 1, 80, {{16, 20, 0x80004000u, 16}}});
    o.frames.push_back({48, 64, 4, false, 0, 0, 32});
    o.rd = {{0, SYM_TEXT, ADDR64}, {8, SYM_CONST, ADDR64, 16}, {16, SYM_DATA, ADDR64, 4},
            {24, o.sym("linked"), ADDR64}};
    for (u64 value : {48, 0, 8, 0})
        append_value(o.data, value);
    o.rc.push_back({0, SYM_TEXT, ADDR64});
    append_value(o.ctors, u64(64));
    return o;
}

Bytes slice(const Bytes &bytes, size_t at, size_t size) {
    check(at <= bytes.size() && size <= bytes.size() - at, "slice outside object");
    return Bytes(bytes.begin() + at, bytes.begin() + at + size);
}

void armElf() {
    const Arm64Target target(false);
    Obj o = armObject();
    const auto elf = write_elf(o);
    check(object_value<u16>(elf, 18) == 183, "arm64 ELF machine");
    check(object_value<u64>(elf, section(elf, ".text") + 48) == 16, "arm64 ELF text alignment");
    const auto contents = [&](sv name) {
        const size_t h = section(elf, name);
        return slice(elf, object_value<u64>(elf, h + 24), object_value<u64>(elf, h + 32));
    };
    struct Rela {
        u64 at;
        u32 type, symbol;
        i64 addend;
    };
    const auto relocations = [&](sv name, const std::vector<Rela> &expected) {
        const Bytes bytes = contents(name);
        check(bytes.size() == expected.size() * 24, "arm64 ELF relocation count");
        for (size_t i = 0; i < expected.size(); ++i) {
            const auto &r = expected[i];
            check(object_value<u64>(bytes, i * 24) == r.at && object_value<u32>(bytes, i * 24 + 8) == r.type &&
                      object_value<u32>(bytes, i * 24 + 12) == r.symbol && object_value<i64>(bytes, i * 24 + 16) == r.addend,
                  "arm64 ELF relocation");
        }
    };
    // text, rodata, data and the guards are 1 to 4, then callee, linked, tail and the handler.
    relocations(".rela.text", {{16, 283, 5, 0}, {20, 282, 7, 0}, {24, 275, 3, 8}, {28, 277, 3, 8},
                               {32, 275, 2, 0}, {36, 277, 2, 0}});
    relocations(".rela.data", {{0, 257, 1, 48}, {8, 257, 2, 16}, {16, 257, 3, 12}, {24, 257, 6, 0}});
    relocations(".rela.init_array", {{0, 257, 1, 64}});
    relocations(".rela.eh_frame", {{43, 261, 8, 0}, {64, 261, 1, 0}, {73, 261, 4, 0}, {112, 261, 1, 48}});
    check(contents(".data") == Bytes(32), "arm64 ELF addends left in the data");

    const Bytes frames = {
        20, 0, 0, 0, 0, 0, 0, 0, 1, 'z', 'R', 0, 1, 0x78, 30, 1, 0x1b, 0x0c, 31, 0, 0, 0, 0, 0,
        28, 0, 0, 0, 0, 0, 0, 0, 1, 'z', 'P', 'L', 'R', 0, 1, 0x78, 30, 7, 0x1b, 0, 0, 0, 0, 0x1b, 0x1b, 0x0c, 31, 0, 0, 0, 0, 0,
        // x29 + 16, then x29, x30, x19 to x22, d8 and d9
        44, 0, 0, 0, 36, 0, 0, 0, 0, 0, 0, 0, 48, 0, 0, 0, 4, 0, 0, 0, 0, 0x4c, 0x0c, 29, 16, 0x9d, 2, 0x9e, 1,
        0x93, 3, 0x94, 4, 0x95, 5, 0x96, 6, 5, 72, 7, 5, 73, 8, 0, 0, 0, 0, 0,
        // sp + 32
        20, 0, 0, 0, 108, 0, 0, 0, 0, 0, 0, 0, 16, 0, 0, 0, 0, 0x44, 0x0c, 31, 32, 0, 0, 0};
    check(contents(".eh_frame") == frames, "arm64 CFI");
    check(contents(".gcc_except_table") == o.guards(0), "arm64 ELF guards");
    check(o.guards(0) == Bytes{1, 0, 0, 0, 16, 0, 0, 0, 20, 0, 0, 0, 0, 0x40, 0, 0x80, 16, 0, 0, 0}, "arm64 guard data");
    check(write_elf(o) == elf, "arm64 ELF writer mutated the object");

    const auto invalid = [](auto change) {
        Obj broken = armObject();
        change(broken);
        rejected([&] { write_elf(broken); });
        rejected([&] { write_macho(broken); });
    };
    invalid([](Obj &b) { b.rt[0].type = REL32; });
    invalid([](Obj &b) { b.rt[0].off = 78; });
    invalid([](Obj &b) { b.rt[0].sym = SYM_XDATA; });
    invalid([](Obj &b) { b.defs.push_back(b.defs.front()); });
    invalid([](Obj &b) { b.frames[0].prologue = 52; });
    invalid([](Obj &b) { b.frames[0].size = 48; });
    invalid([](Obj &b) { b.frames[1].size = 24; });
    invalid([](Obj &b) { b.frames[1].begin = 44; });
    invalid([](Obj &b) { b.frames[1].end = 84; });
    invalid([](Obj &b) { b.frames[0].guards[0].begin = 8; });
    invalid([](Obj &b) { b.frames[0].guards[0].end = 52; });
    invalid([](Obj &b) { b.frames[1].guards = {{4, 8, 1, 0}}; });
    o.rt[0].type = PAGE21;
    rejected([&] { write_elf(o); });
}

struct MachSymbol {
    std::string name;
    u8 type, section;
    u64 value;
};

struct MachObject {
    static constexpr size_t Commands = 32, Sections = Commands + 72;
    Bytes bytes;

    explicit MachObject(Obj &o) : bytes(write_macho(o)) {}

    u32 count() const { return object_value<u32>(bytes, Commands + 64); }
    size_t header(u32 index) const { return Sections + 80 * index; }
    u64 address(u32 index) const { return object_value<u64>(bytes, header(index) + 32); }
    std::string name(u32 index) const {
        const auto *text = reinterpret_cast<const char *>(bytes.data() + header(index));
        return std::string(text, strnlen(text, 16)) + "," + std::string(text + 16, strnlen(text + 16, 16));
    }
    Bytes contents(u32 index) const {
        return slice(bytes, object_value<u32>(bytes, header(index) + 48), object_value<u64>(bytes, header(index) + 40));
    }
    // pairs of an offset and the packed half
    std::vector<std::pair<u32, u32>> relocations(u32 index) const {
        std::vector<std::pair<u32, u32>> found;
        const u32 at = object_value<u32>(bytes, header(index) + 56);
        for (u32 i = 0; i < object_value<u32>(bytes, header(index) + 60); ++i)
            found.emplace_back(object_value<u32>(bytes, at + 8 * i), object_value<u32>(bytes, at + 8 * i + 4));
        return found;
    }
    size_t version() const { return header(count()); }
    size_t symbolCommand() const { return version() + 24; }
    std::vector<MachSymbol> symbols() const {
        const u32 table = object_value<u32>(bytes, symbolCommand() + 8);
        const u32 strings = object_value<u32>(bytes, symbolCommand() + 16);
        std::vector<MachSymbol> found;
        for (u32 i = 0; i < object_value<u32>(bytes, symbolCommand() + 12); ++i) {
            const size_t at = table + 16 * i;
            found.push_back({reinterpret_cast<const char *>(bytes.data() + strings + object_value<u32>(bytes, at)),
                             bytes.at(at + 4), bytes.at(at + 5), object_value<u64>(bytes, at + 8)});
        }
        return found;
    }
};

void armMacho() {
    const Arm64Target target(true);
    Obj o = armObject();
    const MachObject mach(o);
    const auto &bytes = mach.bytes;
    check(object_value<u32>(bytes, 0) == 0xfeedfacf && object_value<u32>(bytes, 4) == 0x0100000c &&
              object_value<u32>(bytes, 12) == 1 && object_value<u32>(bytes, 16) == 4 && object_value<u32>(bytes, 24) == 0,
          "Mach-O header");
    check(mach.symbolCommand() + 24 + 80 == 32 + object_value<u32>(bytes, 20), "Mach-O command size");
    check(object_value<u32>(bytes, mach.version()) == 0x32 && object_value<u32>(bytes, mach.version() + 8) == 1 &&
              object_value<u32>(bytes, mach.version() + 12) == 0x000c0000,
          "Mach-O system version");

    const std::pair<const char *, u32> sections[] = {
        {"__text,__TEXT", 0x80000400}, {"__const,__TEXT", 0}, {"__data,__DATA", 0},
        {"__mod_init_func,__DATA", 9}, {"__compact_unwind,__LD", 0x02000000}, {"__gcc_except_tab,__TEXT", 0}};
    check(mach.count() == std::size(sections), "Mach-O section count");
    for (u32 i = 0; i < std::size(sections); ++i) {
        const u32 offset = object_value<u32>(bytes, mach.header(i) + 48);
        const u32 alignment = 1u << object_value<u32>(bytes, mach.header(i) + 52);
        check(mach.name(i) == sections[i].first && object_value<u32>(bytes, mach.header(i) + 64) == sections[i].second,
              "Mach-O section");
        check(mach.address(i) % alignment == 0 && offset % alignment == 0, "Mach-O section alignment");
    }
    check(object_value<u32>(bytes, mach.header(0) + 52) == 4, "Mach-O text alignment");
    check(mach.contents(0) == o.text && mach.contents(1) == object_constants(), "Mach-O contents");

    const MachSymbol symbols[] = {
        {"l_fg_text", 0x0e, 1, 0},  {"l_fg_const", 0x0e, 2, mach.address(1)}, {"l_fg_data", 0x0e, 3, mach.address(2)},
        {"l_fg_text", 0x0e, 1, 64}, {"l_fg_text", 0x0e, 1, 48},               {"_linked", 0x0f, 1, 0},
        {"_callee", 0x01, 0, 0},    {"_tail", 0x01, 0, 0},                    {"_fg_unwind_dwarf", 0x01, 0, 0}};
    const auto found = mach.symbols();
    check(found.size() == std::size(symbols), "Mach-O symbol count");
    for (size_t i = 0; i < found.size(); ++i)
        check(found[i].name == symbols[i].name && found[i].type == symbols[i].type &&
                  found[i].section == symbols[i].section && found[i].value == symbols[i].value,
              "Mach-O symbol");
    const u32 ranges[] = {0x0b, 80, 0, 5, 5, 1, 6, 3};
    for (size_t i = 0; i < std::size(ranges); ++i)
        check(object_value<u32>(bytes, mach.symbolCommand() + 24 + 4 * i) == ranges[i], "Mach-O symbol order");

    using Relocations = std::vector<std::pair<u32, u32>>;
    check(mach.relocations(0) == Relocations{{36, 0x4c000001}, {32, 0x3d000001}, {28, 0xa4000008}, {28, 0x4c000002},
                                             {24, 0xa4000008}, {24, 0x3d000002}, {20, 0x2d000007}, {16, 0x2d000006}},
          "Mach-O text relocations");
    check(mach.relocations(2) == Relocations{{24, 0x0e000005}, {16, 0x0e000002}, {8, 0x0e000001}, {0, 0x0e000000}},
          "Mach-O data relocations");
    const Bytes data = mach.contents(2);
    for (size_t i = 0; const u64 addend : {48, 16, 12, 0})
        check(object_value<u64>(data, 8 * i++) == addend, "Mach-O data addend");
    // an initializer is a symbol of its own.
    check(mach.relocations(3) == Relocations{{0, 0x0e000003}} && mach.contents(3) == Bytes(8), "Mach-O initializer");

    const Bytes unwind = mach.contents(4);
    check(unwind.size() == 2 * 32, "compact unwind size");
    check(object_value<u64>(unwind, 0) == 0 && object_value<u32>(unwind, 8) == 48 &&
              object_value<u32>(unwind, 12) == 0x44000103 && object_value<u64>(unwind, 24) == mach.address(5),
          "linked compact unwind");
    check(object_value<u64>(unwind, 32) == 48 && object_value<u32>(unwind, 40) == 16 &&
              object_value<u32>(unwind, 44) == 0x02002000 && object_value<u64>(unwind, 48) == 0 &&
              object_value<u64>(unwind, 56) == 0,
          "frameless compact unwind");
    check(mach.relocations(4) == Relocations{{32, 0x06000001}, {24, 0x06000006}, {16, 0x0e000008}, {0, 0x06000001}},
          "compact unwind relocations");
    check(mach.contents(5) == o.guards(0), "Mach-O guards");
    check(write_macho(o) == bytes, "Mach-O writer mutated the object");

    // ld64.lld only knows the section of a guard table, so different tables can't share one.
    Obj tables = armObject();
    tables.frames[1] = tables.frames[0];
    tables.frames[0] = {0, 24, 12, true, 31, 15, 160, tables.frames[1].guards};
    tables.frames[1].begin = 24;
    check(MachObject(tables).count() == 6, "equal guard tables");
    check(object_value<u32>(MachObject(tables).contents(4), 12) == 0x44000f1f, "every saved pair");
    tables.frames[1].guards[0].mask = 1;
    const MachObject separate(tables);
    check(separate.count() == 7 && separate.contents(6) == tables.guards(1) &&
              object_value<u64>(separate.contents(4), 56) == separate.address(6),
          "separate guard tables");

    Obj plain = armObject();
    plain.frames[0].guards.clear();
    const MachObject unguarded(plain);
    check(unguarded.count() == 5 && unguarded.symbols().back().name == "_tail" &&
              object_value<u32>(unguarded.contents(4), 12) == 0x04000103,
          "Mach-O without guards");
    plain.frames[1].size = 4095 * 16;
    check(object_value<u32>(MachObject(plain).contents(4), 44) == 0x02fff000, "largest frameless stack");
    plain.frames[1].size += 16;
    rejected([&] { write_macho(plain); });

    // further away than the addend of a relocation reaches
    Obj far = armObject();
    constexpr u32 distance = 1 << 23;
    far.data.resize(distance + 8);
    far.rt[2].addend = far.rt[3].addend = distance;
    const MachObject distant(far);
    const auto relocations = distant.relocations(0);
    check(relocations.size() == 6 && relocations[2] == std::pair<u32, u32>{28, 0x4c000003} &&
              relocations[3] == std::pair<u32, u32>{24, 0x3d000003} &&
              distant.symbols()[3].value == distant.address(2) + distance,
          "distant Mach-O data");
    far.rt[0].addend = distance;
    rejected([&] { write_macho(far); });
}

void tables() {
    const std::string reg = R"(// Translator-owned bulk registration; do not edit.
#include "guest_abi/guest_abi.h"
#include <cstddef>
extern "C" void sample(CpuContext* ctx);
MKW_DECLARE_TRANSLATED_BODY(sample);
namespace {
const BulkTranslatedFunctionRecord kRecords[] = {
    {0x80000000u, "name with \"quotes\" \\ ok", &sample, FunctionKind::ModTranslated, true, 0x00000000u, 101u, 18446744073709551615ull, true, MKW_TRANSLATED_BODY_POINTER(sample)},
};
const BulkTranslatedFunctionRegistrar kRegistrar(kRecords, std::size(kRecords));
} // namespace
)";
    Tables t;
    t.registration(reg);
    const auto &o = t.O;
    check(t.count == 1 && o.data.at(24) == 1 && o.data.at(25) == 1 && o.data.at(48) == 1, "mod record");
    check(object_value<u32>(o.data, 32) == 101 && object_value<u64>(o.data, 40) == ~u64(0), "mod metadata");
    check(std::string(reinterpret_cast<const char *>(o.data.data() + 64)) == "name with \"quotes\" \\ ok", "escaping");
    check(o.names.at(o.rt.back().sym).back() == (g_windows ? 'y' : 'm'), "registrar size_t mangling");
    check(o.rd.size() == (g_windows ? 3u : 2u), "only Win64 records relocate a separate body");
    check(o.names.at(o.rd.at(1).sym) == "sample", "public entry");
    if (g_windows)
        check(o.names.at(o.rd.at(2).sym) == "sample_sysv", "body ABI");
    else
        check(object_value<u64>(o.data, 56) == 0, "Linux has no separate body");
    check(o.text[2] == (g_windows ? 0x0d : 0x3d), "registrar first argument");
    const auto elf = write_elf(t.O);
    check(object_value<u32>(elf, section(elf, ".init_array") + 4) == 14, "ELF startup array");
    rejected([&] { Tables{}.registration(change(reg, "ModTranslated", "Typo")); });
    rejected([&] { Tables{}.registration(change(reg, "615ull", "616ull")); });
    rejected([&] { Tables{}.registration(change(reg, "POINTER(sample)", "POINTER(other)")); });
    rejected([&] { Tables{}.registration(reg.substr(0, reg.size() / 2)); });

    std::string dispatch = R"(// Translator-owned immutable indirect dispatch table; do not edit.
#include "guest_abi/guest_abi.h"
#include <iterator>
extern "C" void sample(CpuContext* ctx);
MKW_DECLARE_TRANSLATED_BODY(sample);
namespace {
const RawDispatchRecord kEntries[] = {
    MKW_GUARDED_INDIRECT_RECORD(0x80000000u, sample, 0x00004000u),
    {0x80002000u, &sample, 0x00000000u, false, MKW_TRANSLATED_BODY_POINTER(sample)},
};
const StaticIndirectDispatchPage kPages_80[] = {
    {0u, 1u, 0u},
    {0u, 0u, 0u},
    {1u, 1u, 0u},
};
const StaticIndirectDispatchSegment kSegments[256] = {
)";
    for (int i = 0; i < 256; ++i)
        dispatch += i == 128 ? "    {kPages_80, 0x000u, 3u},\n" : "    {nullptr, 0u, 0u},\n";
    dispatch += R"(};
const StaticIndirectDispatchTable kTable{"mod", kSegments, kEntries, std::size(kEntries), true};
const StaticIndirectDispatchTableRegistrar kRegistrar(&kTable);
} // namespace
)";
    Tables d;
    d.dispatch(dispatch);
    check(d.count == 2 && d.O.ix.contains("fgc_guarded_body"), "guarded dispatch");
    check(d.O.ix.contains("sample_sysv") == g_windows, "guarded target");
    check(object_value<u32>(d.O.data, 80 + 16) == 1, "page gap");
    rejected([&] { Tables{}.dispatch(change(dispatch, "{1u, 1u,", "{0u, 1u,")); });
    rejected([&] { Tables{}.dispatch(change(dispatch, "0x000u, 3u", "0x001u, 3u")); });
    rejected([&] { Tables{}.dispatch(dispatch + "unknown\n"); });
}

std::string dspSource(bool exhaustive = false) {
    std::string s = "#include \"dsp/execute.h\"\nnamespace WiiDsp {\nnamespace {\n"
                    "template<u16 op> [[gnu::noinline]] void RunOp(Core& c) { ExecuteFixed<op>(c); }\n";
    const int images = exhaustive ? 16 : 2;
    for (int id = 0; id < images; ++id) {
        const auto name = "Program" + std::to_string(id);
        for (int block = 0; block < 64; ++block) {
            s += "unsigned " + name + "Block" + std::to_string(block) + "(Core& c, unsigned budget) {\n"
                 "    unsigned executed = 0;\n    switch (c.pc) {\n";
            for (int i = 0; i < 64; ++i) {
                const auto pc = std::to_string(block * 64 + i);
                char encoded[5]{};
                std::snprintf(encoded, sizeof(encoded), "%04x", unsigned(id * 4096 + block * 64 + i));
                const std::string word = exhaustive ? encoded : (!id ? "0000" : (i % 2 ? "ffff" : "3000"));
                s += "    case " + pc + ":\n        if (c.iram[" + pc + "] != 0x" + word + ") return executed;\n"
                     "        RunOp<0x" + word + ">(c);\n        ++executed;\n";
                if (i < 63)
                    s += "        if (executed == budget || c.pc != " + std::to_string(block * 64 + i + 1) +
                         " || c.exceptions || c.irq || (c.control & 4)) return executed;\n        [[fallthrough]];\n";
            }
            s += "    }\n    return executed;\n}\n";
        }
        s += "unsigned " + name + "(Core& c, unsigned budget) {\n    switch (c.pc / 64) {\n";
        for (int block = 0; block < 64; ++block) {
            const auto i = std::to_string(block);
            s += "    case " + i + ": return " + name + "Block" + i + "(c, budget);\n";
        }
        s += "    default: return 0;\n    }\n}\n";
    }
    s += "}\nunsigned RunCompiled(Core& c, unsigned budget) {\n    if (!budget) return 0;\n"
         "    switch (c.imageId) {\n    case 0x00000005u:\n";
    for (int id = 0; id < images; ++id)
        s += "        if (auto n = Program" + std::to_string(id) + "(c, budget)) return n;\n";
    return s + "        return 0;\n    default: return 0;\n    }\n}\n}\n";
}

void allOpcodes() {
    Dsp d;
    d.read(dspSource(true));
    size_t next = 0;
    const auto slot = [&](const std::string &name, u32 index) {
        const auto &ref = d.O.rt.at(next++);
        check(d.O.names.at(ref.sym) == name && object_value<u32>(d.O.text, ref.off) == index * 8,
              "incorrect DSP helper slot");
    };
    for (u32 op = 0; op < 0x3000; ++op)
        slot("dsp_whole_" + std::to_string(op / 1024), op % 1024);
    for (u32 main = 0; main < 224; ++main) {
        const u32 first = main < 32 ? 0 : 128;
        const u32 limit = main < 32 ? 128 : 384;
        for (u32 move = first; move < limit; ++move) {
            slot("dsp_moves", move);
            slot("dsp_mains", main);
        }
    }
    check(d.count == 16 && next == d.O.rt.size(), "DSP opcode inventory");
    if (g_windows) {
        const auto coff = write_coff(d.O);
        check(object_value<u16>(coff, 20 + 32) == 0xffff, "DSP COFF overflow");
    } else {
        const auto elf = write_elf(d.O);
        check(object_value<u64>(elf, section(elf, ".rela.text") + 32) == next * 24, "DSP ELF relocation count");
    }
}

// whether an object for the current target links on this machine
bool native() {
#ifdef _WIN32
    constexpr bool windows = true;
#else
    constexpr bool windows = false;
#endif
#ifdef __APPLE__
    constexpr bool macos = true;
#else
    constexpr bool macos = false;
#endif
#ifdef __aarch64__
    constexpr bool arm64 = true;
#else
    constexpr bool arm64 = false;
#endif
    return g_windows == windows && g_macos == macos && g_arm64 == arm64;
}
Bytes writeObject(Obj &o) { return g_windows ? write_coff(o) : g_macos ? write_macho(o) : write_elf(o); }

void writeFixture(const Bytes &bytes, const char *path) {
    std::ofstream output(path, std::ios::binary);
    output.write(reinterpret_cast<const char *>(bytes.data()), std::streamsize(bytes.size()));
    check(bool(output.flush()), "write object fixture");
}

// saves guest f14 and f31, then throws from a host call. behind it is an initializer
void guard(Obj &o) {
    // the slots are above shadow space.
    o.text = {0x53, 0x48, 0x83, 0xec, 0x30,
              0x48, 0x8d, u8(g_windows ? 0x99 : 0x9f), 0x80, 0, 0, 0,
              0x48, 0x8b, 0x83, 0x88, 0, 0, 0, 0x48, 0x89, 0x44, 0x24, 0x20,
              0x48, 0x8b, 0x83, 0x10, 1, 0, 0, 0x48, 0x89, 0x44, 0x24, 0x28,
              0xe8};
    o.rt.push_back({object_offset(o.text.size()), o.sym("fg_test_throw"), REL32});
    append_value(o.text, u32(0));
    const u32 afterCall = object_offset(o.text.size());
    // keep the return pc inside the body for win64 epilogue recognition.
    o.text.insert(o.text.end(), {0x90, 0x48, 0x83, 0xc4, 0x30, 0x5b, 0xc3});
    o.epilogues.emplace_back(afterCall + 1, afterCall + 6);
    o.unwind(0, object_offset(o.text.size()), {{5, 0x52}, {1, 0x30}}, 5,
             {{afterCall - 5, afterCall, 0x80004000u, 32}});
    append_value(o.ctors, u64(o.text.size()));
    o.text.push_back(0xe9);
    o.rt.push_back({object_offset(o.text.size()), o.sym("fg_test_init"), REL32});
    append_value(o.text, u32(0));
}
void armGuard(Obj &o) {
    constexpr int size = 64, record = 48, saved = 16; // x19 and x20 are between the two
    Arm a(o);
    a.addi(Arm::SP, Arm::SP, -size, 1);
    a.pair(false, false, 29, Arm::LR, Arm::SP, record);
    a.addi(29, Arm::SP, record, 1);
    a.pair(false, false, 20, 19, Arm::SP, record - 16);
    const u32 prologue = a.here();
    a.mov(19, 0, 1); // the unwind handler looks for the context here
    for (int i = 0; i < 2; ++i) {
        a.ldrf(0, 19, 152 + 8 * (i ? 31 : 14), 8);
        a.strf(0, Arm::SP, saved + 8 * i, 8);
    }
    const u32 call = a.here();
    a.call("fg_test_throw");
    const u32 afterCall = a.here();
    a.pair(true, false, 20, 19, Arm::SP, record - 16);
    a.pair(true, false, 29, Arm::LR, Arm::SP, record);
    a.addi(Arm::SP, Arm::SP, size, 1);
    a.ret();
    ArmFrame frame{0, a.here(), prologue, true};
    frame.gprs = 1;
    frame.size = size;
    frame.guards = {{call, afterCall, 0x80004000u, saved}};
    o.frames.push_back(frame);
    a.align();
    append_value(o.ctors, u64(a.here()));
    a.jump("fg_test_init");
}
void guardFixture(const char *path) {
    Obj o;
    o.defs.emplace_back(o.sym("fg_test_guard"), 0);
    o.rc.push_back({0, SYM_TEXT, ADDR64});
    (g_arm64 ? armGuard : guard)(o);
    writeFixture(writeObject(o), path);
}

void translatedDsp() {
#ifdef _WIN32
    const auto *root = _wgetenv(L"WIICOMPILED_FASTGEN_CORPUS");
#else
    const auto *root = std::getenv("WIICOMPILED_FASTGEN_CORPUS");
#endif
    if (!root)
        return;
    const std::filesystem::path corpus(root);
    const auto compile = [](const std::filesystem::path &directory) {
        Dsp dsp;
        dsp.read(driver::read_file(directory / "dsp_programs.cpp"));
        const auto bytes = g_windows ? write_coff(dsp.O) : write_elf(dsp.O);
        check(!bytes.empty(), "missing generated DSP object");
        return dsp;
    };
    const auto empty = compile(corpus / "empty_dsp");
    check(empty.count == 0 && empty.O.rt.empty() && empty.O.text == Bytes{0x31, 0xc0, 0xc3},
          "invalid generated DSP empty entry");

    const auto full = compile(corpus);
    check(full.count >= 4, "missing generated DSP images");
    // inspect the actual indexed calls as well as the translator's instruction inventory.
    std::set<std::pair<std::string, u32>> slots;
    for (const auto &r : full.O.rt) {
        check(r.type == REL32 && full.O.text.at(r.off - 2) == 0xff && full.O.text.at(r.off - 1) == 0x15,
              "expected indirect DSP helper call");
        slots.emplace(full.O.names.at(r.sym), object_value<u32>(full.O.text, r.off));
    }
    const auto require = [&](const std::string &name, u32 entries) {
        for (u32 i = 0; i < entries; ++i)
            if (!slots.erase({name, i * 8}))
                throw std::runtime_error("missing DSP call to " + name + "[" + std::to_string(i) + "]");
    };
    for (u32 bank = 0; bank < 12; ++bank)
        require("dsp_whole_" + std::to_string(bank), 1024);
    require("dsp_moves", 384);
    require("dsp_mains", 224);
    check(slots.empty(), "unexpected generated DSP helper slot");
}

void dsp(const std::string &text, const char *path) {
    Dsp empty;
    empty.read("#include \"dsp/execute.h\"\r\nnamespace WiiDsp {\r\n"
               "unsigned RunCompiled(Core&, unsigned) { return 0; }\r\n}\r\n");
    check(empty.count == 0 && empty.O.text.size() == (g_arm64 ? 8 : 3), "empty DSP");
    Dsp d;
    d.read(text);
    // an address takes two instructions on arm64
    check(d.count == 2 && d.O.rt.size() == 3 * 4096 * (g_arm64 ? 2 : 1), "DSP coverage");
    check((g_arm64 ? d.O.frames.size() : d.O.epilogues.size()) == 3, "DSP frames");
    check(g_arm64 || d.O.text.at(11) == (g_windows ? 0xcb : 0xfb), "DSP core ABI");
    const auto bytes = writeObject(d.O);
    if (path)
        writeFixture(bytes, path);
    rejected([&] { Dsp{}.read(change(text, "RunOp<0x0000>", "RunOp<0x0001>")); });
    rejected([&] { Dsp{}.read(change(text, "iram[0]", "iram[1]")); });
    rejected([&] { Dsp{}.read(change(text, "auto n = Program1", "auto n = Program2")); });
    rejected([&] { Dsp{}.read(text.substr(0, text.size() - 10)); });
}
} // namespace

int main(int argc, char **argv) {
    try {
        objects();
        armElf();
        armMacho();
        const std::string source = dspSource();
        const auto fixtures = [&] {
            dsp(source, native() && argc >= 2 ? argv[1] : nullptr);
            if (native() && argc == 3)
                guardFixture(argv[2]);
        };
        for (bool windows : {true, false}) {
            g_windows = windows;
            tables();
            allOpcodes();
            translatedDsp();
            fixtures();
        }
        for (bool mac : {false, true}) {
            const Arm64Target target(mac);
            fixtures();
        }
    } catch (const std::exception &e) {
        std::fprintf(stderr, "%s\n", e.what());
        return 1;
    }
}
