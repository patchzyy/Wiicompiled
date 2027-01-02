// lowers small made up pieces of translated code and checks the operations they become
#include "a64.h"
#include "driver.h"
#include "reader.h"
#include "x64.h"
#include <cstdio>
#include <functional>
#include <memory>

namespace {
void check(bool good, const std::string &why) {
    if (!good)
        throw std::runtime_error(why);
}

struct Lowered {
    Func function;
    std::string error; // empty when it was accepted
    size_t line = 0;   // of the statements, where the error was found

    int count(u8 code) const {
        return int(std::count_if(function.ops.begin(), function.ops.end(), [&](const Op &o) { return o.code == code; }));
    }
    // the first of exactly this many
    const Op &only(u8 code, int many = 1) const {
        check(count(code) == many, "expected " + std::to_string(many) + " of op " + std::to_string(code) + ", found " +
                                       std::to_string(count(code)));
        return *std::find_if(function.ops.begin(), function.ops.end(), [&](const Op &o) { return o.code == code; });
    }
    bool warm(const Op &o) const { return &o - function.ops.data() < function.warmEnd; }
    // calls of a helper with this signature
    int calls(const std::string &signature) const {
        const std::string symbol = Helpers::symbolOf(signature);
        return int(std::count_if(function.ops.begin(), function.ops.end(), [&](const Op &o) {
            return o.code == O_HCALL && function.syms.at(size_t(o.imm)) == symbol;
        }));
    }
};

const std::string opening =
    "MKW_TRANSLATED_ENTRY(func_80004000)\n"
    "extern \"C\" void MKW_TRANSLATED_BODY_CALL MKW_TRANSLATED_BODY(func_80004000)(CpuContext* MKW_RESTRICT ctx)\n"
    "{\n";

Lowered read(const std::string &statements, size_t which = 0) {
    Lowered out;
    const std::string source = opening + statements + "\n}\n" + std::string(8, '\0');
    static const CallTable table = [] {
        std::string symbols;
        std::set<std::string> helpers{"fgc_direct",       "fgc_known",        "fgc_options",
                                      "fgc_active",       "fgc_registered",   "fgc_indirect_cpu",
                                      "fgc_longjmp",      "fgc_indirect_cpu_site", "fgc_indirect_jump",
                                      "fgc_indirect_jump_site"};
        u32 address = 0x80100000;
        for (const auto &info : native_call_table()) {
            std::string name(info.symbol);
            symbols += "GUEST_SYMBOL(" + name + ", " + calls::hex(address) + "u)\n";
            address += 16;
            std::replace(name.begin(), name.end(), ':', '_');
            helpers.insert({"fgn_" + name, "fgr_" + name});
        }
        return CallTable(symbols, {}, helpers);
    }();
    CallTraits traits(table, "#pragma once\n");
    Lexer lexer;
    size_t token = 0;
    try {
        lexer.run(source.data(), source.data() + source.size() - 8);
        const Unit unit = read_unit(lexer.t);
        const Definition &definition = unit.definitions.at(which);
        out.function.name = "func_80004000";
        Front front(out.function, lexer.t, unit, traits);
        try {
            front.function(definition);
        } catch (...) {
            token = front.p;
            throw;
        }
        Func copy = out.function;
        Obj object;
        if (g_arm64)
            ArmBack(copy, object).run();
        else
            Back(copy, object).run();
    } catch (const Bail &bail) {
        out.error = bail.why.empty() ? "no reason" : bail.why;
        if (token) {
            const char *statementsBegin = source.data() + opening.size(), *at = lexer.t.at(token).s.data();
            out.line = 1 + std::count(statementsBegin, std::max(at, statementsBegin), '\n');
        }
    }
    return out;
}
Lowered accept(const std::string &statements) {
    Lowered out = read(statements);
    check(out.error.empty(), out.error + " in:\n" + statements);
    return out;
}
void reject(const std::string &statements, size_t line = 0) {
    const Lowered out = read(statements);
    check(!out.error.empty(), "accepted:\n" + statements);
    check(!line || out.line == line, "error \"" + out.error + "\" on line " + std::to_string(out.line) + " of:\n" + statements);
}

const std::string registers = "uint32_t r1 = ctx->gpr[1];\n"
                              "uint32_t r3 = ctx->gpr[3];\n"
                              "uint32_t r4 = ctx->gpr[4];\n"
                              "uint32_t r5 = ctx->gpr[5];\n"
                              "PPC_FPR f1 = ctx->fpr[1];\n"
                              "PPC_FPR f2 = ctx->fpr[2];\n";
Lowered with(const std::string &statements) {
    return accept(registers + statements);
}

void loads() {
    const struct {
        const char *name;
        int size;
    } reads[] = {{"8", 1}, {"16", 2}, {"32", 4}, {"Float32", 4}, {"Float64", 8}};
    for (auto [name, size] : reads) {
        const std::string target = size == 8 || sv(name).starts_with("Float") ? "f1.d" : "r4";
        auto code = with(target + " = MemoryInline::FlatRead" + name + "((r3 + 5));");
        check(code.only(O_LDG).sz == size && code.only(O_LDG).imm == 5, std::string("read of ") + name);
        auto near = with(target + " = MemoryInline::FlatRead" + name + "D<-16>(r1);");
        check(near.only(O_LDG).sz == size && near.only(O_LDG).imm == -16, std::string("displaced read of ") + name);
        check(code.count(O_WIDEN) == (sv(name) == "Float32"), std::string("widening of ") + name);
    }
    auto wide = with("const uint64_t x = MemoryInline::FlatRead64(r3);\nMemoryInline::FlatWrite64(r4, x);");
    check(wide.only(O_LDG).sz == 8 && wide.only(O_STG).sz == 8, "both words in one access");
    check(with("r4 = MemoryInline::FlatRead32((r3 + 32768));").only(O_LDG).imm == 0, "displacement that does not fit");
}

void stores() {
    auto code = with("MemoryInline::FlatWrite16((r3 + 2), static_cast<uint16_t>(r4));");
    check(code.only(O_STG).sz == 2 && code.only(O_STG).fl & F_CHK, "checked store");
    check(!(with("MemoryInline::FlatWriteRam32(r1, r4);").only(O_STG).fl & F_CHK), "store to the stack is checked");
    auto single = with("MemoryInline::FlatWriteFloat32(r3, f1.d);");
    check(single.only(O_STG).sz == 4 && single.count(O_CVS) == 1, "store of a single");
    check(with("MemoryInline::FlatWriteFloat64(r3, f1.d);").only(O_STG).sz == 8, "store of a double");
    // a fixed address is known to be a device or not
    check(!(with("MemoryInline::FlatWrite32(0x80001000u, r4);").only(O_STG).fl & F_CHK), "fixed ram store is checked");
    check(with("MemoryInline::FlatWrite32(0xCC008000u, r4);").only(O_STG).fl & F_CHK, "device store is not checked");
}

// the read before a store that skips its own check has to happen
void witness() {
    auto code = with("MemoryInline::FlatReadWitness(MemoryInline::FlatRead32(r3));\n"
                     "MemoryInline::FlatWriteAfterRead32(r3, 7u);");
    check(code.only(O_WIT).a == code.only(O_LDG).d, "witness of another value");
    check(!(code.only(O_STG).fl & F_CHK), "store after a read is checked again");
}

void numbers() {
    auto sum = accept("uint32_t a = 0xFFFFFFF0u;\nctx->gpr[3] = (a + 0x20u);");
    check(sum.only(O_STCI).imm == 0x10 && sum.only(O_STCI).lab == 12, "constant sum");
    check(accept("uint32_t x;\nctx->gpr[3] = x;").only(O_STCI).imm == 0, "value without an initializer");
    auto byte = with("r4 = static_cast<uint32_t>(static_cast<int8_t>(r3));");
    check(byte.only(O_EXT).sub == E_SX8, "sign of a byte");
    check(with("r4 = (static_cast<int32_t>(r3) >> 16);").only(O_SH).sub == S_SAR, "signed shift");
    check(with("r4 = (r3 >> 16);").only(O_SH).sub == S_SHR, "unsigned shift");
    check(with("r4 = PPC_Slw(r3, r5);").only(O_SHV).fl & F_CHK, "shift by more than 31");
    auto carry = with("const uint64_t wide = static_cast<uint64_t>(r3) + static_cast<uint64_t>(r4);\n"
                      "r5 = static_cast<uint32_t>((wide >> 32) & 1u);");
    check(carry.only(O_SH).sz == 8 && carry.only(O_SH).imm == 32, "carry of a wide sum");
    check(with("r4 = ((static_cast<int32_t>(r3) < 5) ? r3 : 7u);").count(O_SEL) == 1, "choice without a branch");
    reject("ctx->gpr[3] = (1u << 32);", 1);
}

void floats() {
    check(with("f1.d = 1.5;").only(O_MOVD).sz == 8, "double constant");
    check(with("f1.d = 0.0;").count(O_FZERO) == 1, "zero");
    check(with("f1.d = (f1.d + f2.d);").only(O_FBIN).fl & F_PURE, "host addition");
    check(!(with("f1.d = PpcFaddInline(f1.d, f2.d);").only(O_FBIN).fl & F_PURE), "guest addition");
    auto lane = with("PpcExtendedPs1 lane = PpcExtendedPs1(f1.d);\n"
                     "f2.d = lane.ReciprocalInput();\n"
                     "f1.d = PpcPackPairedInline(static_cast<float>(f1.d), lane);");
    check(lane.calls("FgPs1ReciprocalInput(double,") == 1, "input of an extended lane");
    check(lane.calls("FgPs1Value(double,") == 1, "extended lane as a single");
}

void conditions() {
    const std::string end = "ctx->gpr[3] = 1u;\nloc_end:\n{\n    return;\n}";
    for (bool set : {true, false}) {
        auto code = accept("uint32_t cr = ctx->cr;\nif (((true) && ((GetCRBitResident(cr, 0, 2) == " +
                           std::string(set ? "true" : "false") + ")))) {\n    goto loc_end;\n}\n" + end);
        const Op &test = code.only(O_BT);
        check(test.imm == 0x20000000 && test.sub == (set ? C_NE : C_E), "condition register bit");
        check(!code.count(O_SETT) && !code.count(O_BR), "condition register bit goes through a flag");
    }
    for (bool zero : {false, true}) {
        auto code = with("uint32_t ctr = ctx->ctr;\nif ((((ctr != 0) ^ " + std::string(zero ? "true" : "false") +
                         "))) goto loc_end;\n" + end);
        check(code.only(O_BR).sub == (zero ? C_E : C_NE) && !code.count(O_SET) && !code.count(O_ALU), "branch on a counter");
    }
    auto both = with("if (((r3 != 0u) && (MemoryInline::FlatRead32(r3) != 0u))) goto loc_end;\n" + end);
    const auto &ops = both.function.ops;
    auto first = std::find_if(ops.begin(), ops.end(), [](const Op &o) { return o.code == O_BR; });
    check(both.count(O_BR) == 2 && &*first < &both.only(O_LDG), "right side runs before the left side decided");
    for (bool isSigned : {true, false}) {
        const std::string type = isSigned ? "int32_t" : "uint32_t";
        auto code = with("uint32_t cr = ctx->cr;\nuint32_t xer = ctx->xer;\nSetCRResident(cr, xer, 1, static_cast<" + type +
                         ">(r3), static_cast<" + type + ">(5));\nctx->cr = cr;");
        const Op &field = code.only(O_CRT);
        check(field.sub == isSigned && field.lab == 24 && field.imm == 5 && field.fl & F_IMMB, "comparison with " + type);
    }
    check(with("uint32_t cr = ctx->cr;\nSetCRFloatResident(cr, static_cast<uint32_t>(1) & 7u, f1.d, f2.d);").only(O_CRF).lab ==
              24,
          "comparison of floats");
    auto anyField = with("uint32_t cr = ctx->cr;\nSetCRFloatResident(cr, static_cast<uint32_t>(r3) & 7u, f1.d, f2.d);\n"
                         "ctx->cr = cr;");
    check(anyField.only(O_CRF).lab == 0 && anyField.count(O_SHV) == 2 && anyField.count(O_NOT) == 1,
          "comparison into a field that is known later");
    check(with("r3 = 6u;\nSetCRFloat(ctx, static_cast<uint32_t>(r3) & 7u, f1.d, f2.d);").only(O_CRF).lab == 4,
          "field from a register that is known");
    reject("SetCRFloat(ctx, ctx->gpr[3], ctx->fpr[1].d, ctx->fpr[2].d);", 1);
    reject("SetCRFloat(ctx, ctx->gpr[3] & 15u, ctx->fpr[1].d, ctx->fpr[2].d);", 1);
    auto context = with("SetCR(ctx, 7, static_cast<uint32_t>(r3), static_cast<uint32_t>(r4));\n"
                        "SetCRFloat(ctx, 1, f1.d, f2.d);\nif (GetCRBit(ctx, 7, 2)) {\n    ctx->gpr[3] = 1u;\n}");
    check(context.only(O_CRT).sub == 0 && context.only(O_CRT).lab == 0 && context.only(O_CRF).lab == 24 &&
              context.only(O_BT).imm == 2,
          "condition fields of the context");
    auto order = with("r5 = static_cast<uint32_t>(CompareUnsigned(r3, r4));");
    check(order.count(O_SET) == 2 && order.only(O_ALU).sub == A_SUB, "unsigned order");
    reject("uint32_t r3 = ctx->gpr[3];\nctx->gpr[4] = GetCRBitResident(ctx->cr, r3, 1);", 2);
    reject("ctx->gpr[4] = GetCRBitResident(ctx->cr, 8, 1);", 1);
}

const std::string openRange = "uint8_t* range = nullptr;\n";
void ranges() {
    auto stack = with(openRange + "range = MemoryInline::ResolveStackRangeHost((r1 + 16), 112u);\n"
                                  "if (range) [[likely]] {\n"
                                  "    const auto saved = MemoryInline::ReadStackGprs<8>(range + 40u);\n"
                                  "    r3 = saved.words[0];\n"
                                  "    r4 = saved.words[7];\n"
                                  "} else {\n"
                                  "    r3 = MemoryInline::ReadResolved32(range, 40u, (r1 + 56));\n"
                                  "}\n");
    const Op &words = stack.only(O_LDW);
    check(words.sz == 32 && words.nargs == 8 && words.imm == 40 && !(words.fl & F_HOST), "restored registers");
    check(!stack.count(O_LDG) && !stack.count(O_BT) && !stack.count(O_BR), "a stack range is tested");
    auto save = with(openRange + "range = MemoryInline::ResolveStackRangeHost((r1 + 16), 112u);\n"
                                 "if (range) [[likely]] {\n"
                                 "    MemoryInline::WriteStackGprs(range + 8u, {{static_cast<uint32_t>(r3), "
                                 "static_cast<uint32_t>(r4), static_cast<uint32_t>(r5), static_cast<uint32_t>(r3)}});\n"
                                 "}\n");
    check(save.only(O_STW).sz == 16 && save.only(O_STW).nargs == 4 && save.only(O_STW).imm == 8 && !save.count(O_STG),
          "saved registers");

    auto pair = with(openRange + "range = MemoryInline::ResolveRangeHost(r3, 0, 112u, true, false);\n"
                                 "const auto resolved_pair = MemoryInline::ReadResolvedPair32(range, 8u);\n"
                                 "if (resolved_pair.valid) {\n"
                                 "    r4 = resolved_pair.first;\n"
                                 "    r5 = resolved_pair.second;\n"
                                 "} else {\n"
                                 "    r4 = MemoryInline::ReadResolved32(range, 8u, (r3 + 8));\n"
                                 "}\n");
    check(pair.only(O_LDW).sz == 8 && pair.only(O_LDW).nargs == 2 && !pair.count(O_LDG), "pair in one read");

    auto store = with(openRange +
                      "range = MemoryInline::ResolveRangeHost(r3, 0, 112u, false, true);\n"
                      "if (!MemoryInline::WriteResolvedPair32(range, 0u, ((static_cast<uint64_t>(static_cast<uint32_t>(r4)) "
                      "<< 32) | static_cast<uint32_t>(r5)))) {\n"
                      "    MemoryInline::WriteResolved32(range, 0u, r3, r4);\n"
                      "    MemoryInline::WriteResolved32(range, 4u, (r3 + 4), r5);\n"
                      "}\n");
    const Op &both = store.only(O_STW);
    check(store.count(O_RANGE) == 1 && both.sz == 8 && both.nargs == 2 && both.fl & F_HOST && store.warm(both),
          "pair in one store");
    check(store.count(O_STG) == 2, "stores without a pointer");
    for (const Op &o : store.function.ops)
        check(o.code != O_STG || (!store.warm(o) && o.fl & F_HOST && !(o.fl & F_PURE)), "store without a pointer");

    // a range that is written can be missing when it is read
    auto mixed = with(openRange + "range = MemoryInline::ResolveRangeHost(r3, 0, 8u, true, true);\n"
                                  "r4 = MemoryInline::ReadResolved16(range, 4u, (r3 + 4));\n");
    check(mixed.only(O_LDP).sz == 2 && mixed.only(O_LDP).imm == 4 && mixed.warm(mixed.only(O_LDP)), "read through a pointer");
    check(mixed.calls("Memory::Read16(uint32_t,") == 1 && !mixed.warm(mixed.only(O_HCALL)), "read without a pointer");
    auto none = with("r4 = MemoryInline::ReadResolved32(nullptr, 0u, r3);");
    check(none.calls("Memory::Read32(uint32_t,") == 1 && !none.count(O_LDG), "read of no range");
    auto single = with("f1.d = MemoryInline::ReadResolvedFloat32(nullptr, 0u, r3);");
    check(single.calls("Memory::Read32(uint32_t,") == 1 && single.count(O_WIDEN) == 1, "widen single bits without a range");
    auto resolved = with(openRange + "range = MemoryInline::ResolveRangeHost(r3, 0, 8u, true, true);\n"
                                     "f1.d = MemoryInline::ReadResolvedFloat32(range, 0u, r3);\n");
    check(resolved.calls("Memory::Read32(uint32_t,") == 1 && resolved.count(O_WIDEN) == 2, "both paths preserve signalling nans");

    // the body of a loop can come before the block that enters it
    for (bool written : {false, true}) {
        auto loop = with(openRange + "goto loc_enter;\n"
                                     "loc_body:\n{\n    r4 = MemoryInline::ReadResolved32(range, 4u, (r3 + 4));\n"
                                     "    if ((r4 != 0u)) goto loc_body;\n    return;\n}\n"
                                     "loc_enter:\n{\n"
                                     "    range = MemoryInline::ResolveRangeHost(r3, 0, 8u, true, " +
                         (written ? "true" : "false") + ");\n    goto loc_body;\n}\n");
        check(loop.count(O_RANGE) == written && loop.count(O_LDP) == written && loop.count(O_LDG) == !written,
              "range that is resolved further down");
    }
    reject(registers + openRange + "range = MemoryInline::ResolveRangeHost(r3, 0, 8u, true, true);\n"
                                   "range = MemoryInline::ResolveRangeHost(r3, 0, 8u, true, false);",
           7);
    reject(openRange + "ctx->gpr[3] = MemoryInline::ReadResolved32(range, 0u, 0x80001000u);", 2);
    reject(registers + openRange + "range = MemoryInline::ResolveRangeHost(r3, 0, r4, true, false);", 8);
    reject(registers + openRange + "range = MemoryInline::ResolveRangeHost(r3, 0, 8u, true, true);\n"
                                   "const auto pair = MemoryInline::ReadResolvedPair32(range, 0u);\n"
                                   "ctx->gpr[3] = pair.first;",
           9);
}

// the addresses an operand can hold: a register plus a distance, or -1 and a number
using Target = std::pair<int, i64>;
std::vector<Target> targets(const Lowered &code, int value, i64 more = 0) {
    std::vector<Target> out;
    for (const Op &o : code.function.ops) {
        if (o.d != value)
            continue;
        if (o.code == O_MOVI)
            out.push_back({-1, i64(u32(o.imm + more))});
        else if (o.code == O_ALU && o.sub == A_ADD && o.fl & F_IMMB)
            out.push_back({o.a, o.imm + more});
        else if (o.code == O_MOV)
            out.push_back({o.a, more});
    }
    return out;
}
// where the calls of the slow path read, in order
std::vector<Target> fallbacks(const Lowered &code) {
    std::vector<Target> out;
    for (const Op &o : code.function.ops) {
        if (o.code != O_HCALL)
            continue;
        check(!code.warm(o), "fallback on the usual path");
        const int value = code.function.args.at(size_t(o.args));
        const auto known = targets(code, value);
        out.push_back(known.empty() ? Target{value, 0} : known.front());
    }
    return out;
}
// a store the runtime does, because the range has no pointer
bool refused(const Op &o) {
    return o.code == O_STG && o.c < 0 && o.fl & F_HOST && !(o.fl & (F_PURE | F_CHK));
}
// the register a context value was loaded into
int loadedFrom(const Lowered &code, int gpr) {
    for (const Op &o : code.function.ops)
        if (o.code == O_LDC && o.imm == gpr * 4)
            return o.d;
    throw std::runtime_error("r" + std::to_string(gpr) + " is not loaded");
}
// the only test of a range that is kept as an address
const Op &endTest(const Lowered &code, i64 length) {
    const Op &test = code.only(O_BR);
    check(test.sub == C_A && test.imm == -length && test.sz == 4 && test.fl & F_IMMB && test.fl & F_COLDBR && code.warm(test),
          "test for the end of the address space");
    return test;
}
struct System {
    const bool before = g_windows, arm64 = g_arm64;
    explicit System(bool windows, bool arm = false) {
        g_windows = windows;
        g_arm64 = arm;
    }
    ~System() {
        g_windows = before;
        g_arm64 = arm64;
    }
};

// ranges that run past the end of the address space have no pointer
void missingRanges() {
    const std::string read = openRange + "range = MemoryInline::ResolveRangeHost(r5, 0, 112u, true, false);\n",
                      stack = openRange + "range = MemoryInline::ResolveStackRangeHost((r1 + 16), 112u);\n";
    for (bool windows : {true, false}) {
        const System system(windows);
        for (const std::string size : {"32", "16"}) {
            const int half = size == "32" ? 4 : 2;
            const std::string second = std::to_string(8 + half);
            auto pair = with(read + "const auto both = MemoryInline::ReadResolvedPair" + size +
                             "(range, 8u);\nif (both.valid) {\n    r4 = both.first;\n    ctx->gpr[7] = both.second;\n} else {\n"
                             "    r4 = MemoryInline::ReadResolved" + size + "(range, " + second + "u, (r3 + " + second + "));\n"
                             "    ctx->gpr[7] = MemoryInline::ReadResolved" + size + "(range, 8u, (r3 + 8));\n}\n");
            const Op &test = endTest(pair, 112), &wide = pair.only(half == 4 ? u8(O_LDW) : u8(O_LDG));
            check(pair.warm(wide) && wide.sz == half * 2 && wide.a == test.a && wide.imm == 8 && &test < &wide,
                  "pair in one read");
            check(half == 2 || !pair.count(O_LDG), "halves are read from a range without a pointer");
            const int r3 = loadedFrom(pair, 3);
            check(fallbacks(pair) == std::vector<Target>{{r3, 8 + half}, {r3, 8}} &&
                      pair.calls("Memory::Read" + size + "(uint32_t,") == 2,
                  "halves without a pointer, in their order");
        }

        // the address is only used without a pointer
        auto single = with(read + "r4 = MemoryInline::ReadResolved32(range, 8u, (r3 + 4));");
        const Op &load = single.only(O_LDG);
        check(load.a == endTest(single, 112).a && load.imm == 8 && single.warm(load), "read through the range");
        check(targets(single, load.a).back() == Target{loadedFrom(single, 5), 0}, "start of the range");
        check(fallbacks(single) == std::vector<Target>{{loadedFrom(single, 3), 4}}, "address without a pointer");

        // after one read nothing is known about the next, but variables keep their values
        auto twice = with(read + "r3 = 7u;\nr4 = MemoryInline::ReadResolved8(range, 8u, r1);\n"
                                 "f1.d = MemoryInline::ReadResolvedFloat64(range, 16u, r1);\nctx->gpr[6] = r3;");
        check(twice.count(O_BR) == 2 && twice.count(O_HCALL) == 2, "second read of a range");
        check(twice.only(O_STCI).imm == 7, "value from before a read");

        // a range that is known to fit or not to
        auto fixed = with("r3 = 0x80500000u;\n" + openRange +
                          "range = MemoryInline::ResolveRangeHost(0x81800000u, 0, 64u, true, false);\n"
                          "ctx->gpr[4] = MemoryInline::ReadResolved32(range, 8u, (r3 + 8));");
        check(!fixed.count(O_BR) && !fixed.count(O_HCALL) && fixed.only(O_LDG).imm == 8 &&
                  targets(fixed, fixed.only(O_LDG).a).back() == Target{-1, 0x81800000},
              "fixed range and another address");
        for (bool fits : {true, false}) {
            auto last = with(openRange + "range = MemoryInline::ResolveRangeHost(" + (fits ? "0xFFFFFFC0u" : "0xFFFFFFC1u") +
                             ", 0, 64u, true, false);\nr4 = MemoryInline::ReadResolved32(range, 0u, r3);");
            check(last.count(O_BR) == !fits && last.count(O_HCALL) == !fits, "range at the end of the address space");
        }

        // the kind and length come from further down
        auto loop = with(openRange + "goto loc_enter;\n"
                                     "loc_body:\n{\n    r4 = MemoryInline::ReadResolved32(range, 4u, (r3 + 4));\n"
                                     "    if ((r4 != 0u)) goto loc_body;\n    return;\n}\n"
                                     "loc_enter:\n{\n    range = MemoryInline::ResolveRangeHost(r3, 0, 24u, true, false);\n"
                                     "    goto loc_body;\n}\n");
        check(std::count_if(loop.function.ops.begin(), loop.function.ops.end(),
                            [](const Op &o) { return o.code == O_BR && o.sub == C_A && o.imm == -24; }) == 1,
              "length of a range that is resolved further down");

        // one wide access for the saved registers, or one for each without a pointer
        auto restore = with(stack + "if (range) [[likely]] {\n"
                                    "    const auto saved = MemoryInline::ReadStackGprs(range + 40u);\n"
                                    "    r3 = saved.words[0];\n    r4 = saved.words[3];\n} else {\n"
                                    "    r3 = MemoryInline::ReadResolved32(range, 40u, (r1 + 60));\n"
                                    "    r4 = MemoryInline::ReadResolved32(range, 52u, (r1 + 72));\n}\n");
        check(restore.warm(restore.only(O_LDW)) && restore.only(O_LDW).imm == 40 && !restore.count(O_LDG), "restored registers");
        check(restore.count(O_BR) == !windows && restore.count(O_HCALL) == (windows ? 0 : 2), "stack range without a pointer");
        if (!windows) {
            const int r1 = loadedFrom(restore, 1);
            check(endTest(restore, 112).a == restore.only(O_LDW).a, "test of a stack range");
            check(fallbacks(restore) == std::vector<Target>{{r1, 60}, {r1, 72}}, "registers without a pointer");
        }

        auto save = with(stack + "if (!MemoryInline::WriteResolvedPair32(range, 8u, ((static_cast<uint64_t>("
                                 "static_cast<uint32_t>(r4)) << 32) | static_cast<uint32_t>(r5)))) {\n"
                                 "    MemoryInline::WriteResolved32(range, 12u, (r3 + 4), r5);\n"
                                 "    MemoryInline::WriteResolved32(range, 8u, r3, r4);\n}\n");
        check(save.warm(save.only(O_STW)) && save.only(O_STW).sz == 8 && save.only(O_STW).imm == 8, "saved pair");
        check(save.count(O_STG) == (windows ? 0 : 2), "halves of a saved pair");
        if (!windows) {
            endTest(save, 112);
            std::vector<i64> order;
            for (const Op &o : save.function.ops)
                if (o.code == O_STG) {
                    check(!save.warm(o) && o.sz == 4 && o.a == loadedFrom(save, 3) && refused(o), "store without a pointer");
                    order.push_back(o.imm);
                }
            check(order == std::vector<i64>{4, 0}, "order of the halves");
        }

        auto store = with(stack + "MemoryInline::WriteResolvedFloat64(range, 8u, (r3 + 4), f1.d);");
        check(store.count(O_STG) == (windows ? 1 : 2) && store.count(O_BR) == !windows, "stores to a stack range");
        for (const Op &o : store.function.ops)
            if (o.code == O_STG && store.warm(o))
                check(!(o.fl & (F_CHK | F_HOST)) && o.imm == 8 && targets(store, o.a).back() == Target{loadedFrom(store, 1), 16},
                      "store through the range");
            else if (o.code == O_STG)
                check(refused(o) && o.imm == 4 && o.a == loadedFrom(store, 3), "store to the other address");
        for (const std::string size : {"8", "16", "32", "Float32", "Float64"}) {
            const std::string value = size.starts_with("Float") ? "f1.d" : size == "32" ? "r4" : "static_cast<uint" + size + "_t>(r4)";
            auto never = with("MemoryInline::WriteResolved" + size + "(nullptr, 0u, (r3 + 4), " + value + ");");
            check(refused(never.only(O_STG)) && never.only(O_STG).imm == 4, "store of no range");
        }

        auto floats = with(stack + "if (auto* pairs = MemoryInline::ResolvePsqPairHostD<24>((r1 + 24)); pairs && range) {\n"
                                   "    PpcSaveStackFprsInline(range + 0u, pairs, {f1.d, f2.d});\n} else {\n"
                                   "    MemoryInline::WriteResolvedFloat64(range, 0u, (r1 + 16), f1.d);\n}\n");
        check(floats.count(O_BR) == (windows ? 1 : 3), "saved floats only need the range where it can be missing");
    }
    reject(registers + openRange + "range = MemoryInline::ResolveRangeHost(r3, 0, 8u, true, false);\n"
                                   "range = MemoryInline::ResolveRangeHost(r3, 0, 16u, true, false);",
           7);

    // the translator gives every range its own name, so one that is read and one that is written are apart
    const std::string values = "range = MemoryInline::ResolveRangeHost(r4, 0, 196u, true, false);\n"
                               "float single = PpcBitCastToFloatInline(MemoryInline::ReadResolved32(range, 192u, (r4 + 192)));\n",
                      resolve = " = MemoryInline::ResolveRangeHost((r3 + 16), 0, 4u, false, true);\n";
    auto apart = with(openRange + "uint8_t* other = nullptr;\n" + values + "other" + resolve +
                      "MemoryInline::WriteResolvedFloat32Native(other, 0u, (r3 + 16), single);");
    const Op &load = apart.only(O_LDG), &store = apart.only(O_STG), &pointer = apart.only(O_RANGE);
    check(load.imm == 192 && targets(apart, load.a).back() == Target{loadedFrom(apart, 4), 0}, "read of the first range");
    check(pointer.a == loadedFrom(apart, 3) && pointer.imm == 16 && pointer.lab == 4, "second range");
    check(store.c == pointer.d && store.a == pointer.a && store.imm == 16 && !store.args && store.fl & F_HOST &&
              !(store.fl & F_PURE),
          "write to the second range");
    reject(registers + openRange + values + "range" + resolve +
               "MemoryInline::WriteResolvedFloat32Native(range, 0u, (r3 + 16), single);",
           7);
}

// helpers that get an address follow the same rule
void quantizedRanges() {
    for (const std::string known : {"0x00000000u", "0x04040404u"}) {
        const bool floats = known == "0x00000000u";
        auto load = with(openRange + "range = MemoryInline::ResolveRangeHost(r5, 0, 64u, true, false);\n"
                                     "f1.d = PPC_PsqLKnownResolvedInline<0u, 0u, " + known + ">(ctx, range, 8u, (r3 + 4));");
        check(load.count(O_LDPAIR) == floats && load.count(O_HCALL) == !floats, "one paired load");
        const auto &ops = load.function.ops;
        const Op &access = *std::find_if(ops.begin(), ops.end(), [](const Op &o) { return o.code == O_LDPAIR || o.code == O_HCALL; });
        const int from = floats ? access.a : load.function.args.at(size_t(access.args));
        check(load.warm(access) && targets(load, from) == std::vector<Target>{{endTest(load, 64).a, 8}, {loadedFrom(load, 3), 4}},
              "address of a paired load");
    }
    auto fixed = with(openRange + "range = MemoryInline::ResolveRangeHost(0x81800000u, 0, 64u, true, false);\n"
                                  "f1.d = PPC_PsqLKnownResolvedInline<0u, 0u, 0x00000000u>(ctx, range, 8u, (r3 + 4));");
    check(!fixed.count(O_BR) && fixed.only(O_LDPAIR).imm == 8 && fixed.only(O_LDPAIR).a != loadedFrom(fixed, 3),
          "paired load of a range that fits");
    auto store = with(openRange + "range = MemoryInline::ResolveRangeHost(r5, 0, 64u, false, true);\n"
                                  "PPC_PsqStKnownResolvedInline<0u, 0u, 0x00000000u>(ctx, range, 8u, (r3 + 4), f1.d);");
    const Op &low = store.only(O_EXT);
    check(low.sub == E_MOV32 && low.a == store.only(O_RANGE).d && store.only(O_BT).sub == C_E, "address of a pointer");
    check(targets(store, store.only(O_STPAIR).a) == std::vector<Target>{{low.d, 8}, {loadedFrom(store, 3), 4}},
          "address of a paired store");
    auto later = with(openRange + "range = MemoryInline::ResolveRangeHost(r5, 0, 64u, true, false);\n"
                                  "const uint32_t gqr = ctx->gqr[3];\n"
                                  "f1.d = PPC_PsqLResolvedGqrInline<1u, 3u>(ctx, gqr, range, 0u, r3);");
    check(later.calls("PPC_PsqLStateInline<1u, 3u, false>(uint32_t,uint32_t,") == 1 && later.count(O_BR) == 1,
          "paired load with a type of the game");
}

// the test covers all a displacement can reach from the base, and the accesses still start at the first pair
void savedFloats() {
    const auto save = [](const std::string &before, int displacement, const std::string &address) {
        return registers + before + "if (auto* pairs = MemoryInline::ResolvePsqPairHostD<" + std::to_string(displacement) +
               ">(" + address + "); pairs) [[likely]] {\n    PpcSaveStackFprsInline(pairs - 8, pairs, {f1.d, f2.d});\n} else {\n"
               "    MemoryInline::FlatWriteRamFloat64(r1, f1.d);\n}\n";
    };
    const auto pairsAt = [](const Lowered &code) {
        std::vector<Target> out;
        for (const Op &o : code.function.ops)
            if (o.code == O_STSCP) {
                check(code.warm(o) && !(o.fl & F_CHK), "saved pair is checked again");
                out.push_back({o.a, o.imm});
            }
        return out;
    };
    const auto test = [](const Lowered &code) -> const Op & {
        const Op &o = code.only(O_BR);
        check(o.sub == 99 && o.fl & F_COLDBR && o.lab >= 0 && code.warm(o), "test of paired stores");
        check(&o < &code.only(O_STSCP, 2), "pairs are stored before their test");
        return o;
    };
    for (bool windows : {true, false}) {
        const System system(windows);
        // the way the translator writes it
        auto code = accept(save("uint32_t first = (r1 + 24);\n", 24, "first"));
        const Op &window = test(code);
        check(window.imm == -24 && targets(code, window.a, window.imm) == std::vector<Target>{{loadedFrom(code, 1), 0}},
              "base of paired stores");
        check(pairsAt(code) == std::vector<Target>{{window.a, 16}, {window.a, 0}}, "pairs from the last one down");

        auto direct = accept(save("", 40, "(r1 + 24)"));
        const int r1 = loadedFrom(direct, 1);
        check(test(direct).a == r1 && test(direct).imm == -16, "displacement that is not part of the address");
        check(pairsAt(direct) == std::vector<Target>{{r1, 40}, {r1, 24}}, "pairs of a direct address");

        for (int displacement : {-32760, 0, 32760}) {
            auto edge = accept(save("", displacement, "r1"));
            check(test(edge).a == loadedFrom(edge, 1) && test(edge).imm == -displacement, "base at the edge of a displacement");
        }
        // its base no longer fits in an access
        auto far = accept(save("", -32768, "r1"));
        check(test(far).imm == 0 && targets(far, test(far).a) == std::vector<Target>{{loadedFrom(far, 1), 32768}},
              "base that needs a sum of its own");
        check(pairsAt(far).back() == Target{loadedFrom(far, 1), 0}, "pairs of a far base");

        auto fixed = accept(save("", 24, "0x80001018u"));
        check(test(fixed).a == -1 && test(fixed).imm == 0x80001000, "base of a fixed address");
        auto wrapped = accept(save("", 24, "0x00000010u"));
        check(test(wrapped).a == -1 && test(wrapped).imm == 0xfffffff8, "fixed base below zero");
    }
    for (int displacement : {-32769, 32761})
        reject(save("", displacement, "r1"), 7);
}

// every read happens, of two the high one first, no matter which results are used
void restoredFloats() {
    for (bool windows : {true, false})
        for (bool written : {false, true}) { // through an address or a pointer
            const System system(windows);
            const u8 read = written ? O_LDP : O_LDG;
            for (const std::string used : {"", "ctx->fpr[1] = f1;\n", "ctx->fpr[2] = f2;\n", "ctx->fpr[1] = f1;\nctx->fpr[2] = f2;\n"})
                for (bool both : {true, false}) {
                    auto code = with(openRange + "range = MemoryInline::ResolveRangeHost(r3, 0, 64u, true, " +
                                     (written ? "true" : "false") + ");\nif (range) [[likely]] {\n    " +
                                     (both ? "PpcRestoreStackFprsInline(range + 8u, f1.d, f2.d);"
                                           : "f1.d = PpcRestoreStackFprInline(range + 8u);") +
                                     "\n}\n" + used);
                    Func compiled = code.function;
                    Obj object;
                    Back(compiled, object).run();
                    for (const Func *function : {&code.function, &compiled}) {
                        std::vector<i64> places;
                        std::vector<int> values, seen;
                        for (const Op &o : function->ops)
                            if (o.code == read) {
                                check(o.sz == 8 && seen.size() == values.size(), "read of a restored float");
                                places.push_back(o.imm);
                                values.push_back(o.d);
                            } else if (o.code == O_WIT)
                                seen.push_back(o.a);
                        check(places == (both ? std::vector<i64>{24, 8} : std::vector<i64>{8}),
                              "restored floats are not all read, used:\n" + used);
                        check(seen == values, "witness of another restored float");
                    }
                }
        }
}

void quantized() {
    auto pairs = with("PpcSetPairedFprInline(f1, PPC_PsqLKnownInline<0u, 0u, 0x00000000u>(ctx, (r3 + 8)));\n"
                      "PPC_PsqStKnownInline<0u, 0u, 0x00000000u>(ctx, r4, f1.d);");
    check(pairs.only(O_LDPAIR).imm == 8 && pairs.count(O_STPAIR) == 1 && !pairs.count(O_HCALL), "pairs of floats");
    auto quiet = with("PpcStoreQuietPairPsqFloatInline(r3, PpcPsToM128Inline(f1.d));\n"
                      "PpcStoreQuietPairPsqFloatInline<8>((r3 + 8), PpcPsToM128Inline(f2.d));");
    check(quiet.count(O_STPAIR) == 2 && !quiet.count(O_HCALL), "pairs that need no check for nans");
    auto later = with("uint32_t gqr = ctx->gqr[3];\nf1.d = PPC_PsqLGqrInline<1u, 3u>(ctx, gqr, r3);\n"
                      "PPC_PsqStGqrInline<0u, 3u>(ctx, gqr, r4, PpcPsqStoreSource{f1.d});");
    check(later.calls("PPC_PsqLStateInline<1u, 3u, false>(uint32_t,uint32_t,") == 1, "load with a type of the game");
    check(later.calls("PPC_PsqStStateInline<0u, 3u, false>(uint32_t,uint32_t,double,") == 1, "store with a type of the game");
    check(later.calls("FgPsqStoreValue(uint32_t,double,") == 1, "value of a paired store");
    auto known = with("f1.d = PPC_PsqLKnownInline<0u, 2u, 0x05040000u>(ctx, r3);");
    check(known.calls("FgPsqL<0u, 4u>(uint32_t,uint32_t,") == 1, "load of a known type");
    auto reserved = with("f1.d = PPC_PsqLKnownInline<0u, 2u, 0x00010000u>(ctx, r3);");
    check(reserved.calls("PPC_PsqLStateInline<0u, 2u, false>(uint32_t,uint32_t,") == 1, "load of a type that does not exist");
    auto saves = with(openRange + "range = MemoryInline::ResolveStackRangeHost((r1 + 16), 64u);\n"
                                  "if (auto* pairs = MemoryInline::ResolvePsqPairHostD<24>((r1 + 24)); pairs && range) {\n"
                                  "    PpcSaveStackFprsInline(range + 0u, pairs, {f1.d, f2.d});\n"
                                  "} else {\n"
                                  "    MemoryInline::FlatWriteRamFloat64(r1, f1.d);\n"
                                  "}\n");
    check(saves.only(O_BR).sub == 99 && saves.count(O_STSCP) == 2 && saves.count(O_STG) == 3, "saved floats");
    reject("ctx->fpr[1].d = PPC_PsqLKnownInline<0u, 8u, 0u>(ctx, 0x80001000u);", 1);
}

// a resolved pointer is used as it is. only a stack range of windows can run through the alias behind the address
// space, so only there a second test of the address would refuse what the pointer allows
void resolvedPairs() {
    const auto tested = [](const Lowered &code, const std::string &w, const std::string &type) {
        const std::string fast = "<" + w + ", " + type + "u>(", full = "<" + w + ", 3u, false>(";
        int count = code.calls("FgPsqL" + fast + "uint32_t,uint32_t,") + code.calls("FgPsqSt" + fast + "uint32_t,double,uint32_t,") +
                    code.calls("PPC_PsqLStateInline" + full + "uint32_t,uint32_t,") +
                    code.calls("PPC_PsqStStateInline" + full + "uint32_t,uint32_t,double,");
        for (const Op &o : code.function.ops)
            count += (o.code == O_LDPAIR || o.code == O_STPAIR) && o.fl & F_CHK;
        return count;
    };
    const std::string stack = "range = MemoryInline::ResolveStackRangeHost((r1 + 16), 64u);\n",
                      read = "range = MemoryInline::ResolveRangeHost(r5, 0, 64u, true, false);\n",
                      written = "range = MemoryInline::ResolveRangeHost(r5, 0, 64u, false, true);\n";
    for (bool windows : {true, false}) {
        const System system(windows);
        for (const std::string w : {"0u", "1u"})
            for (const std::string type : {"0", "4", "5", "6", "7"})
                for (const std::string form : {"Known", "Gqr", ""})
                    for (bool load : {true, false}) {
                        const std::string call =
                            std::string(load ? "f1.d = PPC_PsqL" : "PPC_PsqSt") + (form == "Known" ? "KnownResolvedInline<" : "Resolved" + form + "Inline<") +
                            w + ", 3u" + (form == "Known" ? ", 0x000" + type + "000" + type + "u" : "") + ">(ctx, " +
                            (form == "Gqr" ? "gqr, " : "") + "range, 8u, (r3 + 4)" + (load ? "" : ", f1.d") + ");\nctx->fpr[1] = f1;";
                        const std::string before = openRange + "uint32_t gqr = ctx->gqr[3];\n";
                        const std::string signature = load ? "FgPsqLResolved<" + w + ">(uint32_t,uint32_t,"
                                                           : "FgPsqStResolved<" + w + ">(uint32_t,uint32_t,double,";
                        const auto pair = with(before + stack + call);
                        check(tested(pair, w, type) == !windows && pair.calls(signature) == windows, "stack pair:\n" + call);
                        if (windows) {
                            const int *values = &pair.function.args.at(size_t(pair.only(O_HCALL).args));
                            const auto at = targets(pair, values[1]);
                            check(at.size() == 1 && at[0].second == 8 &&
                                      targets(pair, at[0].first).back() == Target{loadedFrom(pair, 1), 16},
                                  "address of a stack pair:\n" + call);
                            const auto gqr = targets(pair, values[0]);
                            check(form != "Known" || gqr == std::vector<Target>{{-1, std::stoi(type) * 0x10001}},
                                  "type of a stack pair:\n" + call);
                        }
                        const auto other = with(before + (load ? read : written) + call);
                        check(tested(other, w, type) == 1 && !other.calls(signature), "pair of another range:\n" + call);
                    }
    }
}

void statements() {
    auto link = accept("volatile uint32_t abi_saved_lr_copy_0 = 0;\nuint32_t r3 = ctx->gpr[3];\n"
                       "goto loc_entry;\nloc_entry:\n{\n    abi_saved_lr_copy_0 = ctx->lr;\n    ctx->lr = r3;\n"
                       "    r3 = abi_saved_lr_copy_0;\n    ctx->gpr[3] = r3;\n    return;\n}");
    check(link.count(O_LDC) == 2 && link.count(O_STC) == 2 && !link.count(O_STCI), "saved link register");
    const auto &ops = link.function.ops;
    const auto load = std::find_if(ops.rbegin(), ops.rend(), [](const Op &o) { return o.code == O_LDC; });
    check(std::any_of(ops.begin(), ops.end(), [&](const Op &o) { return o.code == O_MOV && o.a == load->d; }),
          "saved link register is read again");
    for (const char *other : {"volatile uint32_t x;", "volatile uint32_t x{};", "volatile uint32_t* x = nullptr;",
                              "volatile uint32_t x[2];", "volatile double x = 0.0;", "volatile PPC_FPR x = ctx->fpr[1];",
                              "const volatile uint32_t x = 0;", "volatile const uint32_t x = 0;", "volatile = 0;"})
        reject("ctx->gpr[3] = 1u;\n" + std::string(other), 2);
    auto names = with("{\n    const uint32_t r3 = 5u;\n    ctx->gpr[6] = r3;\n}\nctx->gpr[7] = r3;");
    check(names.only(O_STCI).imm == 5 && names.only(O_STC).imm == 28, "name of an inner block");
    reject("uint32_t a = 1u;\nuint32_t a = 2u;", 2);
    auto dead = accept("if (false) {\n    ctx->gpr[3] = 1u;\n} else {\n    ctx->gpr[4] = 2u;\n}");
    check(dead.only(O_STCI).lab == 16, "code that can not run");
    reject("if (false) {\n    mystery(1u);\n}", 2);
    auto rare = with("if ((r3 == 0u)) [[unlikely]] {\n    ctx->gpr[4] = 1u;\n}\nctx->gpr[5] = 2u;");
    for (const Op &o : rare.function.ops)
        check(o.code != O_STCI || rare.warm(o) == (o.lab == 20), "place of rare code");
    auto cases = with("switch (r3) {\ncase 1u:\n    ctx->gpr[4] = 1u;\n    break;\ncase 2u:\n    ctx->gpr[4] = 2u;\n"
                      "    break;\ndefault:\n    ctx->gpr[4] = 3u;\n}");
    check(cases.count(O_BR) == 2 && cases.count(O_STCI) == 3, "switch");
    reject("switch (ctx->gpr[3]) {\ncase 1u:\ncase 1u:\n    break;\n}", 1);
    auto burst = with("uint8_t bytes[5];\nbytes[0] = static_cast<uint8_t>(r3);\nGX_HLE_FIFO_WriteBurst(bytes, 5u);\n"
                      "OSSystemCall();");
    check(burst.only(O_STS).sz == 1 && burst.count(O_WCALL) == 2, "bytes for the fifo");
    reject("uint8_t bytes[5];\nbytes[5] = 0u;", 2);
    reject("uint8_t bytes[5];\nGX_HLE_FIFO_WriteBurst(bytes, 6u);", 2);
    auto unknown = accept("UNDEFINED(0x80004000u, 0x00000001u, \"what the translator knows\");");
    check(unknown.calls("FgUndefined(uint32_t,uint32_t,uint8_t*,") == 1 && unknown.count(O_STS) == 4, "unknown instruction");
}

// arguments have the types of the runtime's own declaration
void arguments() {
    auto wide = with("r4 = PPC_ReadSegment(-2147483648);\nPPC_WriteSegment(-2147483648, r4);");
    check(wide.calls("PPC_ReadSegment(uint32_t,") == 1 && wide.calls("PPC_WriteSegment(uint32_t,uint32_t,") == 1,
          "address that is written as a wide number");
    const auto &ops = wide.function.ops;
    check(std::count_if(ops.begin(), ops.end(), [](const Op &o) { return o.code == O_MOVI && o.imm == 0x80000000; }) == 2,
          "value of a narrowed address");
    auto half = with("const uint64_t wide = static_cast<uint64_t>(r3) + static_cast<uint64_t>(r4);\n"
                     "r5 = Memory::Read32(wide);");
    check(half.calls("Memory::Read32(uint32_t,") == 1 && half.count(O_EXT) >= 1, "low half of a wide number");
    auto single = with("float single = static_cast<float>(f1.d);\nf2.d = PPC_Fctiwz(single);");
    check(single.calls("PPC_Fctiwz(double,") == 1 && single.count(O_SS2SD) == 1, "single for a double");
    check(with("r4 = static_cast<uint32_t>(PPC_Divw(static_cast<int32_t>(r3), 5));").calls("PPC_Divw(uint32_t,uint32_t,") == 1,
          "signed arguments");
    // the translator writes 0 for an operand that is missing
    auto missing = with("f1.d = PPC_PsAddInline(PPC_PsFromScalarInline(1), 0);\nf2.d = std::sqrt(0);");
    check(missing.calls("PPC_PsAddInline(double,double,") == 1 && missing.calls("std::sqrt(double,") == 1,
          "whole numbers for doubles");
    check(with("f2.d = PpcFaddInline(f1.d, 0);").only(O_FBIN).sz == 8, "whole number in a sum of doubles");
    reject("ctx->fpr[1].d = PpcFaddInline(ctx->fpr[1].d, ctx->gpr[3]);", 1);
    reject("ctx->fpr[1].d = std::sqrt(ctx->gpr[3]);", 1);
    reject("ctx->gpr[3] = PPC_ReadSegment();", 1);
    reject("ctx->gpr[3] = PPC_ReadSegment(1u, 2u);", 1);
    reject("ctx->gpr[3] = PPC_ReadSegment(ctx);", 1);
    reject("ctx->gpr[3] = PPC_ReadSegment(nullptr);", 1);
    reject("ctx->gpr[3] = PPC_ReadSegment(ctx->fpr[1].d);", 1);
    reject("ctx->fpr[1].d = PPC_Fctiwz(ctx->gpr[3]);", 1);
    reject("ctx->fpr[1].d = PPC_Fctiwz(PpcPsToM128Inline(ctx->fpr[1].d));", 1);
    reject("ReportMissingCpuTarget(ctx->lr, 0u);", 1);
    check(with("f2.d = std::sqrt(f1.d);").calls("std::sqrt(double,") == 1, "square root");
    reject("ctx->fpr[1].d = std::sqrt(static_cast<float>(ctx->fpr[1].d));", 1);
}

void landing() {
    auto code = accept("GuestJumpFrame jump_frame;\n"
                       "guest_jump_entry:\n"
                       "try {\n"
                       "if (jump_frame.TakeLanding(ctx, 0x80004000u)) {\n"
                       "    switch (ctx->lr) {\n"
                       "    case 0x80004004u: goto guest_jump_80004004;\n"
                       "    default: ReportMissingCpuTarget(ctx->lr, ctx);\n"
                       "    }\n"
                       "}\n"
                       "jump_frame.Mark(ctx);\n"
                       "guest_jump_80004004: ;\n"
                       "return;\n"
                       "} catch (const GuestJump& jump) {\n"
                       "    jump_frame.Land(jump, ctx);\n"
                       "}\n"
                       "goto guest_jump_entry;");
    check(code.function.jump && code.count(O_PARAM) == 1, "landing frame");
    check(code.calls("fgc_landing(uint8_t*,CpuContext*,uint32_t,") == 1 &&
              code.calls("fgc_mark(uint8_t*,CpuContext*,") == 1, "landing calls");
    // a longjmp into its own frame starts over by itself
    auto own = accept("GuestJumpFrame jump_frame;\n"
                      "guest_jump_entry:\n"
                      "try {\n"
                      "InvokeGuestLongjmp<0x80004000u>(ctx, &jump_frame);\n"
                      "goto guest_jump_entry;\n"
                      "} catch (const GuestJump& jump) {\n"
                      "    jump_frame.Land(jump, ctx);\n"
                      "}\n"
                      "goto guest_jump_entry;");
    const Op &entry = own.only(O_LABEL);
    check(own.count(O_JMP) == 2, "jumps to the start of the frame");
    for (const Op &o : own.function.ops)
        check(o.code != O_JMP || o.lab == entry.lab, "jump to another place than the start of the frame");
    reject("jump_frame.Mark(ctx);", 1);
}

void unknownCode() {
    reject("ctx->gpr[3] = 1u;\nmystery(2u);", 2);
    reject("for (;;) { }", 1);
    reject("ctx->gpr[3] = nobody;", 1);
    reject("ctx->gpr[32] = 1u;", 1);
    reject("ctx->other = 1u;", 1);
    reject("ctx->gpr[3] = 1u;\ngoto nowhere;", 2);
    reject("loc_a: ;\nloc_a: ;", 2);
    reject("if (ctx->gpr[3]) [[fallthrough]] {\n}", 1);
    reject("ctx->gpr[3] = PPC_Slw(ctx->gpr[4]);", 1);
    reject("ctx->gpr[3] = MemoryInline::FlatRead24(0x80001000u);", 1);
    reject("ctx->gpr[3] = (ctx->gpr[4] / 2u);", 1);
    reject("ctx->gpr[3] = ctx->gpr[4] + ;", 1);
    reject("#pragma once\n");
    reject("#define TWO \\\n 2\n");
    reject("ctx->gpr[3] = 1z;");
    reject("/* never closed");
}

// whatever a condition does not need is read all the same
void discarded() {
    for (const char *condition : {"false && mystery()", "true || mystery()", "(r3 == 0u) && (false && mystery())",
                                  "!(false && mystery())", "(true ? 1u : mystery())", "(false ? mystery() : 1u)",
                                  "(false && mystery()) == false", "false && ctx->other", "false && r3 + 1.5",
                                  "false && (1u << 32)", "false && PPC_ReadSegment()", "(true ? 1u : f1.d) && mystery()"})
        reject(registers + "if (" + condition + ") {\n    r4 = 1u;\n}", 7);
    reject(registers + "r4 = ((false && mystery()) ? 1u : 2u);", 7);
    reject(registers + "r4 = PpcRotl32Inline(r3, (true ? 1u : mystery()));", 7);

    // reading it leaves nothing behind, and what was known still is
    for (const char *condition : {"false && (MemoryInline::FlatRead32(r3) != 0u)", "!(true || (PPC_ReadSegment(r3) == 1u))",
                                  "(r4 != 5u) && (MemoryInline::FlatRead32(r3) != 0u)",
                                  "(true ? 0u : MemoryInline::FlatRead32(r3))"}) {
        const auto code = with("r4 = 5u;\nif (" + std::string(condition) +
                               ") {\n    ctx->gpr[6] = 1u;\n}\nctx->gpr[7] = r4;");
        check(!code.count(O_LDG) && !code.count(O_HCALL) && !code.count(O_BR) && !code.count(O_JMP),
              std::string("left over from ") + condition);
        check(code.only(O_STCI).imm == 5 && code.only(O_STCI).lab == 28, std::string("known value after ") + condition);
    }
    const auto needed = with("if ((true && (MemoryInline::FlatRead32(r3) != 0u))) {\n    ctx->gpr[6] = 1u;\n}");
    check(needed.count(O_LDG) == 1, "the side that decides");
    // a range that was only looked at there can still be missing
    const auto range = with(openRange + "range = MemoryInline::ResolveRangeHost(r3, 0, 8u, true, true);\n"
                                        "if (false && range) {\n    r5 = 1u;\n}\n"
                                        "r4 = MemoryInline::ReadResolved32(range, 4u, (r3 + 4));\n");
    check(range.count(O_LDP) == 1 && range.calls("Memory::Read32(uint32_t,") == 1, "test of a range after a condition");
    // both sides of a choice give it its type
    const auto wide = accept("if ((true ? -1 : 0u) > 0) {\n    ctx->gpr[3] = 1u;\n} else {\n    ctx->gpr[3] = 2u;\n}");
    check(wide.only(O_STCI).imm == 1, "type of a choice that is known");

    // calls that never take their short way
    const auto resident = [](const std::string &arguments) {
        return registers + "if (!TryInvokeResidentNativeCpu<0x80200000u>(" + arguments +
               ")) {\n    InvokeDirectCpu<0x80200000u>(ctx);\n}";
    };
    for (const char *arguments : {"nullptr", "&r3, r3, r4"})
        check(accept(resident(arguments)).count(O_HCALL) == 1, "only the whole call");
    for (const char *arguments : {"nullptr, mystery()", "&r3, r3, f1.d", "nullptr, ctx"})
        reject(resident(arguments), 7);
    const auto guarded = [](const std::string &probe) {
        return registers + "if (const int32_t guard = KnownTranslatedCpuCall<0x80200000u>::kAvailable ? " + probe +
               " : 0) {\n    r3 = static_cast<uint32_t>(guard);\n} else {\n    r3 = 2u;\n}";
    };
    check(!accept(guarded("MemoryInline::ProbeStackGuard8(r3, r1 - 16u, 24u)")).count(O_HCALL), "a guard nobody asks for");
    for (const char *probe : {"mystery()", "MemoryInline::ProbeStackGuard8(r3, r1)",
                              "MemoryInline::ProbeStackGuard8<1u>(r3, r1, 8u)"})
        reject(guarded(probe), 7);
    accept("InvokeGuestLongjmp<0x80200000u>(ctx, nullptr);");
    for (const char *frame : {"mystery()", "0u", "ctx->gpr[3]", "&mystery()", "&ctx->gpr[3]"})
        reject("InvokeGuestLongjmp<0x80200000u>(ctx, " + std::string(frame) + ");", 1);
    reject("InvokeIndirectCpu<1u>(ctx->ctr, ctx);", 1);
}

// nothing may change what the c++ means without being read
void directives() {
    const auto refused = [](const std::string &source) {
        const std::string text = source + std::string(8, '\0');
        try {
            Lexer().run(text.data(), text.data() + source.size());
        } catch (const Bail &) {
            return true;
        }
        return false;
    };
    const std::string line = "#line 1 \"func_80004000.cpp\"\n",
                      includes = "#include <cstdint>\n#include \"guest_abi/guest_abi.h\"\n",
                      open = "#ifndef MkwStateFreeResult_80004000_38_0_0_DEFINED\n",
                      define = "#define MkwStateFreeResult_80004000_38_0_0_DEFINED 1\n",
                      result = "struct MkwStateFreeResult_80004000_38_0_0 {\n    uint32_t r3;\n    PPC_FPR f1;\n};\n",
                      close = "#endif\n", good = line + includes + "\n" + open + define + result + close;
    std::string windows;
    for (char c : good + good.substr(line.size()))
        windows += c == '\n' ? std::string("\r\n") : std::string(1, c);
    for (const std::string &text : {good, windows, includes, good.substr(0, good.size() - 1)})
        check(!refused(text), "refused:\n" + text);

    for (const char *text :
         {"#define r3 r4\n", "#define MKW_RESTRICT\n", "#undef r3\n", "#undef MKW_STATIC_TRANSLATED_CALL\n", "#if 0\n#endif\n",
          "#ifdef X\n#endif\n", "#include \"other.h\"\n", "#include <cstdint> // and more\n", "# include <cstdint>\n",
          "#include <cstdint>\\\n", " #include <cstdint>\n", "r3 #include <cstdint>\n", "#line 2 \"a.cpp\"\n", "#line 1\n",
          "#line 1 \"\"\n", "#endif\n", "#ifndef r3\n#define r3 1\nstruct r3 { uint32_t a; };\n#endif\n"})
        check(refused(text), std::string("accepted:\n") + text);
    for (const std::string &text :
         {includes + line, line + line, define, open, open + close, open + define, open + define + close, open + result + close,
          open + "r3\n" + define + result + close, open + includes + define + result + close, open + define + result,
          open + define + result + result + close, open + define + "ctx->gpr[3] = 1u;\n" + close,
          open + define + "struct Other { uint32_t r3; };\n" + close, open + define + "#define r3 r4\n" + result + close,
          open + "#define MkwStateFreeResult_80004000_38_0_0_DEFINED 2\n" + result + close,
          open + "#define MkwStateFreeResult_80004000_38_0_1_DEFINED 1\n" + result + close})
        check(refused(text), "accepted:\n" + text);
    reject("#define r3 r4\nctx->gpr[3] = 1u;");
}

// a function without a context can only leave it out where nothing looks at it
void missingContext() {
    const auto clone = [](const std::string &statement) {
        return read("return;\n}\nextern \"C\" void MKW_STATE_FREE_CALL func_80004000_statefree(uint32_t native_a, "
                    "uint32_t native_gqr1, PPC_FPR native_f1)\n{\n" +
                        statement,
                    1);
    };
    for (const char *statement : {"native_f1 = PPC_PsqLKnownInline<0u, 1u, 0x00000000u>(nullptr, native_a);",
                                  "native_f1 = PPC_PsqLKnownStackInline<1u, 1u, 0x00070007u>(nullptr, native_a);",
                                  "PPC_PsqStKnownInline<0u, 1u, 0x00040004u>(nullptr, native_a, native_f1);",
                                  "PPC_PsqStKnownStackScalarInline<1u, 1u, 0x00000000u>(nullptr, native_a, native_f1.d);",
                                  "native_f1 = PPC_PsqLStateInline<0u, 1u, false>(native_gqr1, native_a);"}) {
        const auto code = clone(statement);
        check(code.error.empty(), code.error + " in:\n" + statement);
        check(code.function.stateFree && !code.count(O_LDC), std::string("context in:\n") + statement);
    }
    for (const char *statement : {"native_f1 = PPC_PsqLInline<0u, 1u>(nullptr, native_a);",
                                  "native_f1 = PPC_PsqLStackInline<0u, 1u>(nullptr, native_a);",
                                  "native_f1 = PPC_PsqLGqrInline<0u, 1u>(nullptr, native_gqr1, native_a);",
                                  "PPC_PsqStInline<0u, 1u>(nullptr, native_a, native_f1);",
                                  "PPC_PsqStGqrInline<0u, 1u>(nullptr, native_gqr1, native_a, native_f1);",
                                  "native_f1 = PPC_PsqLKnownInline<0u, 1u, 0x00000000u>(0u, native_a);",
                                  "native_f1 = PPC_PsqLKnownInline<0u, 1u, 0x00000000u>(ctx, native_a);"})
        check(!clone(statement).error.empty(), std::string("accepted:\n") + statement);
    // everywhere else it has to be there
    reject("ctx->fpr[1].d = PPC_PsqLKnownInline<0u, 1u, 0x00000000u>(nullptr, 0x80001000u);", 1);
}

// on arm64 an access asks for its own page, whatever the c++ proved about it on x64. only ram stores stay as they are
void arm64Accesses() {
    const System system(false, true);
    const auto checks = [](const Lowered &code) { return (code.only(O_STG).fl & (F_CHK | F_HOST)) == F_CHK; };
    for (const std::string size : {"8", "16", "32", "Float32", "Float64"}) {
        const std::string value = size.starts_with("Float") ? "f1.d" : size == "32" ? "r4" : "static_cast<uint" + size + "_t>(r4)";
        const auto write = [&](const std::string &kind, const std::string &address) {
            return with("MemoryInline::FlatWrite" + kind + size + "(" + address + ", " + value + ");");
        };
        check(checks(write("", "(r3 + 2)")), "store of " + size);
        check(checks(write("AfterRead", "r3")), "store of " + size + " after a read");
        check(checks(write("", "0x80001000u")) && checks(write("AfterRead", "0x80001000u")), "fixed store of " + size);
        check(checks(write("", "0xCC008000u")), "device store of " + size);
        for (const char *address : {"r1", "(r1 + 8)", "0x80001000u"})
            check(!(write("Ram", address).only(O_STG).fl & (F_CHK | F_HOST)), "ram store of " + size + " is checked");
    }
    const auto known = with("MemoryInline::FlatReadWitness(MemoryInline::FlatRead32(r3));\n"
                            "MemoryInline::FlatWriteAfterRead32(r3, 7u);");
    check(known.only(O_WIT).a == known.only(O_LDG).d && checks(known), "store behind its witness");

    // a range without a pointer can be missing, like on linux. the store through it is checked, the other one refuses
    const std::string stack = openRange + "range = MemoryInline::ResolveStackRangeHost((r1 + 16), 112u);\n";
    const auto store = with(stack + "MemoryInline::WriteResolvedFloat64(range, 8u, (r3 + 4), f1.d);");
    endTest(store, 112);
    check(store.count(O_STG) == 2, "stores to a stack range");
    for (const Op &o : store.function.ops)
        if (o.code == O_STG && store.warm(o))
            check((o.fl & (F_CHK | F_HOST)) == F_CHK && o.imm == 8, "store through the range");
        else if (o.code == O_STG)
            check(refused(o) && o.imm == 4, "store to the other address");
    const auto halves = with(stack + "if (!MemoryInline::WriteResolvedPair16(range, 8u, ((static_cast<uint32_t>(r4) << 16) | "
                                     "static_cast<uint32_t>(static_cast<uint16_t>(r5))))) {\n    r3 = 1u;\n}\n");
    check(checks(halves) && halves.only(O_STG).sz == 4, "two halves in one store");

    // and one with a pointer keeps it, the backend takes the address out of that
    const std::string pointer = openRange + "range = MemoryInline::ResolveRangeHost(r3, 0, 112u, true, true);\n";
    const auto through = with(pointer + "MemoryInline::WriteResolved32(range, 4u, (r3 + 4), r4);");
    const Op &o = through.only(O_STG);
    check((o.fl & (F_CHK | F_HOST | F_PURE)) == F_HOST && o.c == through.only(O_RANGE).d && o.args == 4, "store through a pointer");
    check(through.function.vr.at(size_t(o.c)).sz == 8 && o.a >= 0 && o.imm == 4, "address of a store through a pointer");
    const auto read = with(pointer + "r4 = MemoryInline::ReadResolved32(range, 4u, (r3 + 4));");
    check(read.only(O_LDP).imm == 4 && read.calls("Memory::Read32(uint32_t,") == 1, "read through a pointer");
}
} // namespace

int main() {
    const std::pair<const char *, void (*)()> tests[] = {
        {"loads", loads},           {"stores", stores},         {"witness", witness},       {"numbers", numbers},
        {"floats", floats},         {"conditions", conditions}, {"ranges", ranges},         {"quantized", quantized},
        {"missing ranges", missingRanges}, {"quantized ranges", quantizedRanges},
        {"saved floats", savedFloats}, {"restored floats", restoredFloats}, {"resolved pairs", resolvedPairs},
        {"statements", statements}, {"arguments", arguments},   {"landing", landing},       {"unknown code", unknownCode},
        {"discarded", discarded},   {"directives", directives}, {"missing context", missingContext},
        {"arm64 accesses", arm64Accesses}};
    // these expect the same of every processor
    const std::pair<const char *, void (*)()> shared[] = {
        {"loads", loads},         {"numbers", numbers},     {"floats", floats},       {"conditions", conditions},
        {"statements", statements}, {"arguments", arguments}, {"landing", landing},   {"discarded", discarded},
        {"missing context", missingContext}};
    int failed = 0;
    const auto run = [&](const std::string &name, void (*test)()) {
        try {
            test();
        } catch (const std::exception &e) {
            std::fprintf(stderr, "%s: %s\n", name.c_str(), e.what());
            ++failed;
        }
    };
    for (auto [name, test] : tests)
        run(name, test);
    const System system(false, true);
    for (auto [name, test] : shared)
        run(name + std::string(" on arm64"), test);
    return failed != 0;
}
