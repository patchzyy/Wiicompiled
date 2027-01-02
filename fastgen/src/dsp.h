#pragma once
#include "object.h"
#include "table_reader.h"
#include "target.h"
#include <array>
#include <unordered_set>

// checked against WiiDsp::Core by support/dsp_ops.cpp.
struct Dsp {
    Obj O;
    size_t count = 0;

private:
    static constexpr u32 Pc = 72, Control = 74, Exceptions = 76, Iram = 78, Irq = 29532, Image = 29544;
    static constexpr u32 Words = 4096, Block = 64;
    static constexpr auto Entry = "_ZN6WiiDsp11RunCompiledERNS_4CoreEj";
    using Program = std::array<u16, Words>;
    std::vector<u32> exits;
    std::vector<u32> programs;

    u32 pos() const { return object_offset(O.text.size()); }
    void emit(std::initializer_list<u8> bytes) { O.text.insert(O.text.end(), bytes); }
    void dword(u32 v) { append_value(O.text, v); }
    void word(u16 v) { append_value(O.text, v); }

    u32 hole() {
        const u32 at = pos();
        dword(0);
        return at;
    }

    void fix(u32 at, u32 target) {
        const i64 delta = i64(target) - (at + 4);
        if (delta < INT32_MIN || delta > INT32_MAX)
            throw std::runtime_error("DSP branch out of range");
        const auto displacement = int32_t(delta);
        std::memcpy(O.text.data() + at, &displacement, 4);
    }

    void exitIf(u8 condition) {
        emit({0x0f, u8(0x80 | condition)});
        exits.push_back(hole());
    }

    void operation(const std::string &table, u32 index, bool writeBack = false) {
        // core in rcx/rdi, WriteBack in the local area above win64 shadow space.
        emit({0x48, 0x89, u8(g_windows ? 0xd9 : 0xdf)});
        if (writeBack)
            emit({0x48, 0x8d, u8(g_windows ? 0x54 : 0x74), 0x24, 0x20});
        emit({0xff, 0x15});
        O.rt.push_back({pos(), O.sym(table), REL32});
        dword(index * 8);
    }

    void instruction(u16 op) {
        if (op < 0x3000) {
            operation("dsp_whole_" + std::to_string(op >> 10), op & 1023);
            return;
        }
        const bool shortMove = op < 0x4000;
        const u32 move = shortMove ? (op & 0x7f) : 128 + (op & 0xff);
        const u32 main = shortMove ? (op - 0x3000) >> 7 : 32 + ((op - 0x4000) >> 8);
        operation("dsp_moves", move, true);
        operation("dsp_mains", main, true);
    }

    u32 enter() {
        align_bytes(O.text, 16, 0xcc);
        const u32 begin = pos();
        exits.clear();
        // rbx = core, r12d = budget, r13d = executed. all three survive host calls.
        emit({0x53, 0x41, 0x54, 0x41, 0x55, 0x48, 0x83, 0xec, 0x40});
        emit({0x48, 0x89, u8(g_windows ? 0xcb : 0xfb)});
        emit({0x41, 0x89, u8(g_windows ? 0xd4 : 0xf4)});
        return begin;
    }

    void leave(u32 begin) {
        for (const auto exit : exits)
            fix(exit, pos());
        const u32 epilogue = pos();
        emit({0x48, 0x83, 0xc4, 0x40, 0x41, 0x5d, 0x41, 0x5c, 0x5b});
        O.epilogues.emplace_back(epilogue, pos());
        emit({0xc3});
        O.unwind(begin, pos(), {{9, 0x72}, {5, 0xd0}, {3, 0xc0}, {1, 0x30}}, 9);
    }

    void program(const Program &words) {
        const u32 begin = enter();
        programs.push_back(begin);
        emit({0x45, 0x31, 0xed, 0x0f, 0xb7, 0x43, Pc, 0x3d});
        dword(Words);
        emit({0x0f, 0x80 | C_AE});
        const u32 outside = hole();
        emit({0x48, 0x8d, 0x0d});
        const u32 table = hole();
        emit({0x48, 0x63, 0x04, 0x81, 0x48, 0x01, 0xc8, 0xff, 0xe0});

        std::array<u32, Words> entry{};
        for (u32 pc = 0; pc < Words; ++pc) {
            entry[pc] = pos();
            emit({0x66, 0x81, 0xbb});
            dword(Iram + 2 * pc);
            word(words[pc]);
            exitIf(C_NE);
            instruction(words[pc]);
            emit({0x41, 0xff, 0xc5}); // ++executed
            if ((pc + 1) % Block == 0) {
                emit({0xe9});
                exits.push_back(hole());
                continue;
            }
            emit({0x45, 0x39, 0xe5});
            exitIf(C_E);
            emit({0x66, 0x81, 0x7b, Pc});
            word(u16(pc + 1));
            exitIf(C_NE);
            emit({0x80, 0x7b, Exceptions, 0});
            exitIf(C_NE);
            emit({0x80, 0xbb});
            dword(Irq);
            emit({0});
            exitIf(C_NE);
            emit({0xf6, 0x43, Control, 4});
            exitIf(C_NE);
        }
        fix(outside, pos());
        for (const auto exit : exits)
            fix(exit, pos());
        exits.clear();
        emit({0x44, 0x89, 0xe8}); // return executed
        leave(begin);
        align_bytes(O.text, 4, 0xcc);
        const u32 base = pos();
        fix(table, base);
        for (const auto target : entry)
            dword(target - base);
    }

    static void index(TableReader &r, u32 expected) {
        if (r.number() != expected)
            r.fail("unexpected DSP program, block or pc index");
    }

    void readProgram(TableReader &r) {
        Program words{};
        const std::string name = "Program" + std::to_string(programs.size());
        for (u32 block = 0; block < Words / Block; ++block) {
            r.expect("unsigned " + name + "Block");
            index(r, block);
            r.line("(Core& c, unsigned budget) {");
            r.line("    unsigned executed = 0;");
            r.line("    switch (c.pc) {");
            for (u32 pc = block * Block; pc < (block + 1) * Block; ++pc) {
                r.expect("    case ");
                index(r, pc);
                r.line(":");
                r.expect("        if (c.iram[");
                index(r, pc);
                r.expect("] != 0x");
                words[pc] = r.number<u16>(16, 4);
                r.line(") return executed;");
                r.expect("        RunOp<0x");
                if (r.number<u16>(16, 4) != words[pc])
                    r.fail("DSP opcode does not match live instruction check");
                r.line(">(c);");
                r.line("        ++executed;");
                if ((pc + 1) % Block) {
                    r.expect("        if (executed == budget || c.pc != ");
                    index(r, pc + 1);
                    r.line(" || c.exceptions || c.irq || (c.control & 4)) return executed;");
                    r.line("        [[fallthrough]];");
                }
            }
            r.line("    }");
            r.line("    return executed;");
            r.line("}");
        }
        r.line("unsigned " + name + "(Core& c, unsigned budget) {");
        r.line("    switch (c.pc / 64) {");
        for (u32 i = 0; i < Words / Block; ++i) {
            r.expect("    case ");
            index(r, i);
            r.expect(": return " + name + "Block");
            index(r, i);
            r.line("(c, budget);");
        }
        r.line("    default: return 0;");
        r.line("    }");
        r.line("}");
        program(words);
    }

    void dispatch(TableReader &r) {
        r.line("unsigned RunCompiled(Core& c, unsigned budget) {");
        r.line("    if (!budget) return 0;");
        r.line("    switch (c.imageId) {");
        const u32 begin = enter();
        O.defs.emplace_back(O.sym(Entry), begin);
        emit({0x31, 0xc0, 0x45, 0x85, 0xe4}); // zero budget
        exitIf(C_E);
        emit({0x8b, 0x83});
        dword(Image);
        std::unordered_set<u32> images;
        std::vector<bool> used(programs.size(), false);
        while (r.take("    case ")) {
            const u32 id = r.hex32();
            if (!images.insert(id).second)
                r.fail("duplicate DSP image id");
            r.line(":");
            emit({0x3d});
            dword(id);
            emit({0x0f, 0x85});
            const u32 next = hole();
            // hash collisions try each matching image until one actually executes.
            std::unordered_set<u32> candidates;
            while (r.take("        if (auto n = Program")) {
                const u32 id = r.number();
                if (id >= programs.size() || !candidates.insert(id).second)
                    r.fail("invalid DSP image candidate");
                used[id] = true;
                r.line("(c, budget)) return n;");
                emit({0x48, 0x89, u8(g_windows ? 0xd9 : 0xdf)});
                emit({0x44, 0x89, u8(g_windows ? 0xe2 : 0xe6), 0xe8});
                const u32 call = hole();
                fix(call, programs[id]);
                emit({0x85, 0xc0});
                exitIf(C_NE);
            }
            if (candidates.empty())
                r.fail("missing DSP image candidate");
            r.line("        return 0;");
            emit({0xe9});
            exits.push_back(hole());
            fix(next, pos());
        }
        if (std::find(used.begin(), used.end(), false) != used.end())
            r.fail("unreferenced DSP program");
        r.line("    default: return 0;");
        r.line("    }");
        r.line("}");
        emit({0x31, 0xc0});
        leave(begin);
    }

public:
    bool read(const std::string &text) {
        TableReader r(text, "WiiDsp::RunCompiled");
        r.line("#include \"dsp/execute.h\"");
        r.line("namespace WiiDsp {");
        if (r.starts("unsigned RunCompiled(Core&,")) {
            r.line("unsigned RunCompiled(Core&, unsigned) { return 0; }");
            O.defs.emplace_back(O.sym(Entry), pos());
            emit({0x31, 0xc0, 0xc3});
        } else {
            r.line("namespace {");
            r.line("template<u16 op> [[gnu::noinline]] void RunOp(Core& c) { ExecuteFixed<op>(c); }");
            do {
                readProgram(r);
            } while (r.starts("unsigned Program"));
            r.line("}");
            dispatch(r);
        }
        r.line("}");
        r.finish();
        count = programs.size();
        return true;
    }
};
