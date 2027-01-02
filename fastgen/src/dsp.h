#pragma once
#include "a64_asm.h"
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
    // arm64: three registers that survive calls, and the frame with the 32 byte WriteBack at its bottom
    enum { ArmCore = 19, ArmBudget, ArmExecuted, ArmScratch = 9, ArmFrameSize = 80 };
    using Program = std::array<u16, Words>;
    std::vector<u32> exits;
    std::vector<u32> programs;
    u32 armPrologue = 0;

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
        if (g_arm64) {
            Arm(O).link(at, target);
            return;
        }
        const i64 delta = i64(target) - (at + 4);
        if (delta < INT32_MIN || delta > INT32_MAX)
            throw std::runtime_error("DSP branch out of range");
        const auto displacement = int32_t(delta);
        std::memcpy(O.text.data() + at, &displacement, 4);
    }

    // jumps return what fix needs to set their target
    u32 jump() {
        if (g_arm64) {
            Arm(O).op(0x14000000);
            return pos() - 4;
        }
        emit({0xe9});
        return hole();
    }
    u32 jumpIf(u8 condition) {
        if (g_arm64) {
            Arm(O).op(0x54000000 | (condition == C_E ? Arm::EQ : condition == C_NE ? Arm::NE : Arm::HS));
            return pos() - 4;
        }
        emit({0x0f, u8(0x80 | condition)});
        return hole();
    }
    void exit() { exits.push_back(jump()); }
    void exitIf(u8 condition) { exits.push_back(jumpIf(condition)); }

    void exitUnless(u32 offset, u16 value) {
        if (g_arm64) {
            Arm a(O);
            a.ldr(ArmScratch, ArmCore, offset, 2);
            a.cmpi(ArmScratch, value);
        } else if (offset == Pc) {
            emit({0x66, 0x81, 0x7b, Pc});
            word(value);
        } else {
            emit({0x66, 0x81, 0xbb});
            dword(offset);
            word(value);
        }
        exitIf(C_NE);
    }
    // leaves when the byte has any of these bits
    void exitWhen(u32 offset, u8 bits = 0xff) {
        if (g_arm64) {
            Arm a(O);
            a.ldr(ArmScratch, ArmCore, offset, 1);
            a.tsti(ArmScratch, bits);
        } else if (bits != 0xff)
            emit({0xf6, 0x43, u8(offset), bits});
        else if (offset < 128)
            emit({0x80, 0x7b, u8(offset), 0});
        else {
            emit({0x80, 0xbb});
            dword(offset);
            emit({0});
        }
        exitIf(C_NE);
    }

    void operation(const std::string &table, u32 index, bool writeBack = false) {
        if (g_arm64) {
            Arm a(O);
            a.mov(0, ArmCore, 1);
            if (writeBack)
                a.movSp(1, Arm::SP);
            a.address(ArmScratch, O.sym(table), index * 8);
            a.ldr(ArmScratch, ArmScratch, 0, 8);
            a.blr(ArmScratch);
            return;
        }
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

    u32 enterArm() {
        Arm a(O);
        a.align();
        const u32 begin = pos();
        a.addi(Arm::SP, Arm::SP, -ArmFrameSize, 1);
        a.pair(false, false, 29, Arm::LR, Arm::SP, 64);
        a.addi(29, Arm::SP, 64, 1);
        a.pair(false, false, 20, 19, Arm::SP, 48);
        a.pair(false, false, 22, 21, Arm::SP, 32);
        armPrologue = pos() - begin;
        a.mov(ArmCore, 0, 1);
        a.mov(ArmBudget, 1);
        return begin;
    }

    void leaveArm(u32 begin) {
        Arm a(O);
        a.pair(true, false, 22, 21, Arm::SP, 32);
        a.pair(true, false, 20, 19, Arm::SP, 48);
        a.pair(true, false, 29, Arm::LR, Arm::SP, 64);
        a.addi(Arm::SP, Arm::SP, ArmFrameSize, 1);
        a.ret();
        ArmFrame frame{begin, pos(), armPrologue, true};
        frame.gprs = 3;
        frame.size = ArmFrameSize;
        O.frames.push_back(frame);
    }

    u32 enter() {
        exits.clear();
        if (g_arm64)
            return enterArm();
        align_bytes(O.text, 16, 0xcc);
        const u32 begin = pos();
        // rbx = core, r12d = budget, r13d = executed. all three survive host calls.
        emit({0x53, 0x41, 0x54, 0x41, 0x55, 0x48, 0x83, 0xec, 0x40});
        emit({0x48, 0x89, u8(g_windows ? 0xcb : 0xfb)});
        emit({0x41, 0x89, u8(g_windows ? 0xd4 : 0xf4)});
        return begin;
    }

    void leave(u32 begin) {
        for (const auto exit : exits)
            fix(exit, pos());
        if (g_arm64) {
            leaveArm(begin);
            return;
        }
        const u32 epilogue = pos();
        emit({0x48, 0x83, 0xc4, 0x40, 0x41, 0x5d, 0x41, 0x5c, 0x5b});
        O.epilogues.emplace_back(epilogue, pos());
        emit({0xc3});
        O.unwind(begin, pos(), {{9, 0x72}, {5, 0xd0}, {3, 0xc0}, {1, 0x30}}, 9);
    }

    // executed = 0, and the instruction at the counter unless that is outside
    void start(u32 &outside, u32 &table) {
        if (g_arm64) {
            Arm a(O);
            a.movi(ArmExecuted, 0);
            a.ldr(ArmScratch, ArmCore, Pc, 2);
            a.cmpi(ArmScratch, Words);
            outside = jumpIf(C_AE);
            table = pos();
            a.adr(10);
            a.accessIndexed(true, false, ArmScratch, 10, ArmScratch, 4, Arm::UXTW, true);
            a.arith(Arm::SUB, 10, 10, ArmScratch, 1);
            a.br(10);
            return;
        }
        emit({0x45, 0x31, 0xed, 0x0f, 0xb7, 0x43, Pc, 0x3d});
        dword(Words);
        outside = jumpIf(C_AE);
        emit({0x48, 0x8d, 0x0d});
        table = hole();
        emit({0x48, 0x63, 0x04, 0x81, 0x48, 0x01, 0xc8, 0xff, 0xe0});
    }

    void program(const Program &words) {
        const u32 begin = enter();
        programs.push_back(begin);
        u32 outside, table;
        start(outside, table);

        std::array<u32, Words> entry{};
        for (u32 pc = 0; pc < Words; ++pc) {
            entry[pc] = pos();
            exitUnless(Iram + 2 * pc, words[pc]);
            instruction(words[pc]);
            if (g_arm64)
                Arm(O).addi(ArmExecuted, ArmExecuted, 1);
            else
                emit({0x41, 0xff, 0xc5}); // ++executed
            if ((pc + 1) % Block == 0) {
                exit();
                continue;
            }
            if (g_arm64)
                Arm(O).cmp(ArmExecuted, ArmBudget);
            else
                emit({0x45, 0x39, 0xe5});
            exitIf(C_E);
            exitUnless(Pc, u16(pc + 1));
            exitWhen(Exceptions);
            exitWhen(Irq);
            exitWhen(Control, 4);
        }
        fix(outside, pos());
        for (const auto exit : exits)
            fix(exit, pos());
        exits.clear();
        if (g_arm64)
            Arm(O).mov(0, ArmExecuted);
        else
            emit({0x44, 0x89, 0xe8}); // return executed
        leave(begin);
        align_bytes(O.text, 4, 0xcc);
        const u32 base = pos();
        fix(table, base);
        // the entries are before the table, arm64 subtracts
        for (const auto target : entry)
            dword(g_arm64 ? base - target : target - base);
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

    void returnZero() {
        if (g_arm64)
            Arm(O).movi(0, 0);
        else
            emit({0x31, 0xc0});
    }

    void loadImage() {
        if (g_arm64) {
            Arm(O).ldr(ArmScratch, ArmCore, Image, 4);
            return;
        }
        emit({0x8b, 0x83});
        dword(Image);
    }

    u32 unlessImage(u32 id) {
        if (g_arm64)
            Arm(O).cmpi(ArmScratch, id);
        else {
            emit({0x3d});
            dword(id);
        }
        return jumpIf(C_NE);
    }

    // leaves when the program executed something
    void tryProgram(u32 target) {
        u32 call;
        if (g_arm64) {
            Arm a(O);
            a.mov(0, ArmCore, 1);
            a.mov(1, ArmBudget);
            call = pos();
            a.op(0x94000000);
            a.cmpi(0, 0);
        } else {
            emit({0x48, 0x89, u8(g_windows ? 0xd9 : 0xdf)});
            emit({0x44, 0x89, u8(g_windows ? 0xe2 : 0xe6), 0xe8});
            call = hole();
            emit({0x85, 0xc0});
        }
        fix(call, target);
        exitIf(C_NE);
    }

    void dispatch(TableReader &r) {
        r.line("unsigned RunCompiled(Core& c, unsigned budget) {");
        r.line("    if (!budget) return 0;");
        r.line("    switch (c.imageId) {");
        const u32 begin = enter();
        O.defs.emplace_back(O.sym(Entry), begin);
        returnZero();
        if (g_arm64)
            Arm(O).cmpi(ArmBudget, 0);
        else
            emit({0x45, 0x85, 0xe4});
        exitIf(C_E);
        loadImage();
        std::unordered_set<u32> images;
        std::vector<bool> used(programs.size(), false);
        while (r.take("    case ")) {
            const u32 id = r.hex32();
            if (!images.insert(id).second)
                r.fail("duplicate DSP image id");
            r.line(":");
            const u32 next = unlessImage(id);
            // hash collisions try each matching image until one actually executes.
            std::unordered_set<u32> candidates;
            while (r.take("        if (auto n = Program")) {
                const u32 id = r.number();
                if (id >= programs.size() || !candidates.insert(id).second)
                    r.fail("invalid DSP image candidate");
                used[id] = true;
                r.line("(c, budget)) return n;");
                tryProgram(programs[id]);
            }
            if (candidates.empty())
                r.fail("missing DSP image candidate");
            r.line("        return 0;");
            exit();
            fix(next, pos());
        }
        if (std::find(used.begin(), used.end(), false) != used.end())
            r.fail("unreferenced DSP program");
        r.line("    default: return 0;");
        r.line("    }");
        r.line("}");
        returnZero();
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
            returnZero();
            if (g_arm64)
                Arm(O).ret();
            else
                emit({0xc3});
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
