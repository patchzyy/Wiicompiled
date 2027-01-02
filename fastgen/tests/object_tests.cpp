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

void writeFixture(const Bytes &bytes, const char *path) {
    std::ofstream output(path, std::ios::binary);
    output.write(reinterpret_cast<const char *>(bytes.data()), std::streamsize(bytes.size()));
    check(bool(output.flush()), "write object fixture");
}

void guardFixture(const char *path) {
    Obj o;
    o.defs.emplace_back(o.sym("fg_test_guard"), 0);
    // save guest f14 and f31 above shadow space, then throw from a host call.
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
    o.rc.push_back({0, SYM_TEXT, ADDR64});
    append_value(o.ctors, u64(o.text.size()));
    o.text.push_back(0xe9);
    o.rt.push_back({object_offset(o.text.size()), o.sym("fg_test_init"), REL32});
    append_value(o.text, u32(0));
    writeFixture(g_windows ? write_coff(o) : write_elf(o), path);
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
    check(empty.count == 0 && empty.O.text.size() == 3, "empty DSP");
    Dsp d;
    d.read(text);
    check(d.count == 2 && d.O.rt.size() == 3 * 4096 && d.O.epilogues.size() == 3, "DSP coverage");
    check(d.O.text.at(11) == (g_windows ? 0xcb : 0xfb), "DSP core ABI");
    const auto bytes = g_windows ? write_coff(d.O) : write_elf(d.O);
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
        const std::string source = dspSource();
#ifdef _WIN32
        constexpr bool nativeWindows = true;
#else
        constexpr bool nativeWindows = false;
#endif
        for (bool windows : {true, false}) {
            g_windows = windows;
            tables();
            allOpcodes();
            translatedDsp();
            dsp(source, windows == nativeWindows && argc >= 2 ? argv[1] : nullptr);
            if (windows == nativeWindows && argc == 3)
                guardFixture(argv[2]);
        }
    } catch (const std::exception &e) {
        std::fprintf(stderr, "%s\n", e.what());
        return 1;
    }
}
