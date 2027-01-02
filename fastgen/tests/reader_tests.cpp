// lowers small made up pieces of translated code and checks the operations they become
#include "lowering.h"

namespace {
const std::string opening =
    "MKW_TRANSLATED_ENTRY(func_80004000)\n"
    "extern \"C\" void MKW_TRANSLATED_BODY_CALL MKW_TRANSLATED_BODY(func_80004000)(CpuContext* MKW_RESTRICT ctx)\n"
    "{\n";

// with is for the code of a clone, whose definition comes second
Lowered accept(const std::string &statements, size_t which = 0) {
    try {
        const Piece piece = lower(opening + statements + "\n}\n", game::table(), "#pragma once\n");
        Lowered code = piece.functions.at(which);
        code.name = "func_80004000"; // the source goes away
        assemble(code);
        return code;
    } catch (const Bail &bail) {
        throw std::runtime_error(bail.why + " in:\n" + statements);
    }
}
void reject(const std::string &statements, size_t line = 0) {
    const std::string source = opening + statements + "\n}\n";
    size_t at = 0;
    const std::string why = rejected(source, [&] { assemble(lower(source, game::table(), "#pragma once\n", &at).first()); });
    const size_t found = at ? 1 + size_t(std::count(source.begin() + i64(opening.size()),
                                                    source.begin() + i64(std::max(at, opening.size())), '\n'))
                            : 0;
    check(!line || found == line, "error \"" + why + "\" on line " + std::to_string(found) + " of:\n" + statements);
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

void accesses() {
    const auto single = with("f1.d = MemoryInline::FlatReadFloat32D<-16>(r1);");
    check(single.only(O_LDG).sz == 4 && single.only(O_LDG).imm == -16 && single.count(O_WIDEN) == 1, "displaced read of a single");
    const auto wide = with("const uint64_t x = MemoryInline::FlatRead64(r3);\nMemoryInline::FlatWrite64(r4, x);");
    check(wide.only(O_LDG).sz == 8 && wide.only(O_STG).sz == 8, "both words in one access");
    check(with("r4 = MemoryInline::FlatRead32((r3 + 32768));").only(O_LDG).imm == 0, "displacement that does not fit");

    check(with("MemoryInline::FlatWrite16((r3 + 2), static_cast<uint16_t>(r4));").only(O_STG).fl & F_CHK, "checked store");
    check(!(with("MemoryInline::FlatWriteRam32(r1, r4);").only(O_STG).fl & F_CHK), "store to the stack is checked");
    check(with("MemoryInline::FlatWriteFloat32(r3, f1.d);").count(O_CVS) == 1, "store of a single rounds");
    // a fixed address is known to be a device or not
    check(!(with("MemoryInline::FlatWrite32(0x80001000u, r4);").only(O_STG).fl & F_CHK), "fixed ram store is checked");
    check(with("MemoryInline::FlatWrite32(0xCC008000u, r4);").only(O_STG).fl & F_CHK, "device store is not checked");

    // the read before a store that skips its own check has to happen
    const auto witness = with("MemoryInline::FlatReadWitness(MemoryInline::FlatRead32(r3));\n"
                              "MemoryInline::FlatWriteAfterRead32(r3, 7u);");
    check(witness.only(O_WIT).a == witness.only(O_LDG).d, "witness of another value");
    check(!(witness.only(O_STG).fl & F_CHK), "store after a read is checked again");
}

void numbers() {
    const auto sum = accept("uint32_t a = 0xFFFFFFF0u;\nctx->gpr[3] = (a + 0x20u);");
    check(sum.only(O_STCI).imm == 0x10 && sum.only(O_STCI).lab == 12, "constant sum");
    check(with("r4 = (static_cast<int32_t>(r3) >> 16);").only(O_SH).sub == S_SAR, "signed shift");
    check(with("r4 = PPC_Slw(r3, r5);").only(O_SHV).fl & F_CHK, "shift by more than 31");
    check(with("r4 = ((static_cast<int32_t>(r3) < 5) ? r3 : 7u);").count(O_SEL) == 1, "choice without a branch");
    reject("ctx->gpr[3] = (1u << 32);", 1);
    check(with("f1.d = (f1.d + f2.d);").only(O_FBIN).fl & F_PURE, "host addition");
    check(!(with("f1.d = PpcFaddInline(f1.d, f2.d);").only(O_FBIN).fl & F_PURE), "guest addition");
}

void conditions() {
    const std::string end = "ctx->gpr[3] = 1u;\nloc_end:\n{\n    return;\n}";
    for (bool set : {true, false}) {
        const auto code = accept("uint32_t cr = ctx->cr;\nif (((true) && ((GetCRBitResident(cr, 0, 2) == " +
                                 std::string(set ? "true" : "false") + ")))) {\n    goto loc_end;\n}\n" + end);
        const Op &test = code.only(O_BT);
        check(test.imm == 0x20000000 && test.sub == (set ? C_NE : C_E), "condition register bit");
        check(!code.count(O_SETT) && !code.count(O_BR), "condition register bit goes through a flag");
    }
    const auto counter = with("uint32_t ctr = ctx->ctr;\nif ((((ctr != 0) ^ true))) goto loc_end;\n" + end);
    check(counter.only(O_BR).sub == C_E && !counter.count(O_SET) && !counter.count(O_ALU), "branch on a counter");
    const auto both = with("if (((r3 != 0u) && (MemoryInline::FlatRead32(r3) != 0u))) goto loc_end;\n" + end);
    check(&both.only(O_BR, 2) < &both.only(O_LDG), "right side runs before the left side decided");

    const auto any = with("uint32_t cr = ctx->cr;\nSetCRFloatResident(cr, static_cast<uint32_t>(r3) & 7u, f1.d, f2.d);\n"
                          "ctx->cr = cr;");
    check(any.only(O_CRF).lab == 0 && any.count(O_SHV) == 2 && any.count(O_NOT) == 1,
          "comparison into a field that is known later");
    check(with("r3 = 6u;\nSetCRFloat(ctx, static_cast<uint32_t>(r3) & 7u, f1.d, f2.d);").only(O_CRF).lab == 4,
          "field from a register that is known");
    reject("SetCRFloat(ctx, ctx->gpr[3] & 15u, ctx->fpr[1].d, ctx->fpr[2].d);", 1);
    reject("uint32_t r3 = ctx->gpr[3];\nctx->gpr[4] = GetCRBitResident(ctx->cr, r3, 1);", 2);
    reject("ctx->gpr[4] = GetCRBitResident(ctx->cr, 8, 1);", 1);
}

const std::string openRange = "uint8_t* range = nullptr;\n";
// where the calls of the slow path read, in order
Targets fallbacks(const Lowered &code) {
    Targets out;
    for (size_t i : code.positions(O_HCALL)) {
        const Op &o = code.ops[i];
        check(!code.warm(o), "fallback on the usual path");
        const int value = code.argument(o, 0);
        const auto known = code.targets(value);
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
    for (size_t i : code.positions(O_LDC))
        if (code.ops[i].imm == gpr * 4)
            return code.ops[i].d;
    throw std::runtime_error("r" + std::to_string(gpr) + " is not loaded");
}
// the only test of a range that is kept as an address
const Op &endTest(const Lowered &code, i64 length) {
    const Op &test = code.only(O_BR);
    check(test.sub == C_A && test.imm == -length && test.sz == 4 && test.fl & F_IMMB && test.fl & F_COLDBR && code.warm(test),
          "test for the end of the address space");
    return test;
}

// ranges that are written have a pointer, which can be missing when they are read as well
void pointers() {
    const auto store = with(openRange +
                            "range = MemoryInline::ResolveRangeHost(r3, 0, 112u, false, true);\n"
                            "if (!MemoryInline::WriteResolvedPair32(range, 0u, ((static_cast<uint64_t>(static_cast<uint32_t>("
                            "r4)) << 32) | static_cast<uint32_t>(r5)))) {\n"
                            "    MemoryInline::WriteResolved32(range, 0u, r3, r4);\n"
                            "    MemoryInline::WriteResolved32(range, 4u, (r3 + 4), r5);\n"
                            "}\n");
    const Op &both = store.only(O_STW);
    check(store.count(O_RANGE) == 1 && both.sz == 8 && both.nargs == 2 && both.fl & F_HOST && store.warm(both), "pair in one store");
    check(store.count(O_STG) == 2, "stores without a pointer");
    for (size_t i : store.positions(O_STG)) {
        const Op &o = store.ops[i];
        check(!store.warm(o) && o.fl & F_HOST && !(o.fl & F_PURE), "store without a pointer");
    }

    const auto mixed = with(openRange + "range = MemoryInline::ResolveRangeHost(r3, 0, 8u, true, true);\n"
                                        "r4 = MemoryInline::ReadResolved16(range, 4u, (r3 + 4));\n");
    check(mixed.only(O_LDP).sz == 2 && mixed.only(O_LDP).imm == 4 && mixed.warm(mixed.only(O_LDP)), "read through a pointer");
    check(mixed.calls("Memory::Read16(uint32_t,") == 1 && !mixed.warm(mixed.only(O_HCALL)), "read without a pointer");
    const auto single = with(openRange + "range = MemoryInline::ResolveRangeHost(r3, 0, 8u, true, true);\n"
                                         "f1.d = MemoryInline::ReadResolvedFloat32(range, 0u, r3);\n");
    check(single.calls("Memory::Read32(uint32_t,") == 1 && single.count(O_WIDEN) == 2, "both paths preserve signalling nans");

    // the body of a loop can come before the block that enters it
    for (bool written : {false, true}) {
        const auto loop = with(openRange + "goto loc_enter;\n"
                                           "loc_body:\n{\n    r4 = MemoryInline::ReadResolved32(range, 4u, (r3 + 4));\n"
                                           "    if ((r4 != 0u)) goto loc_body;\n    return;\n}\n"
                                           "loc_enter:\n{\n    range = MemoryInline::ResolveRangeHost(r3, 0, 24u, true, " +
                               (written ? "true" : "false") + ");\n    goto loc_body;\n}\n");
        check(loop.count(O_RANGE) == written && loop.count(O_LDP) == written && loop.count(O_LDG) == !written,
              "range that is resolved further down");
        check(std::count_if(loop.ops.begin(), loop.ops.end(),
                            [](const Op &o) { return o.code == O_BR && o.sub == C_A && o.imm == -24; }) == !written,
              "length of a range that is resolved further down");
    }
    reject(openRange + "ctx->gpr[3] = MemoryInline::ReadResolved32(range, 0u, 0x80001000u);", 2);
    reject(registers + openRange + "range = MemoryInline::ResolveRangeHost(r3, 0, r4, true, false);", 8);
    const std::string again = registers + openRange + "range = MemoryInline::ResolveRangeHost(r3, 0, 8u, true, true);\n";
    reject(again + "range = MemoryInline::ResolveRangeHost(r3, 0, 8u, true, false);", 7);
    reject(registers + openRange + "range = MemoryInline::ResolveRangeHost(r3, 0, 8u, true, false);\n"
                                   "range = MemoryInline::ResolveRangeHost(r3, 0, 16u, true, false);", 7);
    reject(again + "const auto pair = MemoryInline::ReadResolvedPair32(range, 0u);\nctx->gpr[3] = pair.first;", 9);

    // the translator gives every range its own name, so one that is read and one that is written are apart
    const auto apart = with(openRange + "uint8_t* other = nullptr;\n"
                                        "range = MemoryInline::ResolveRangeHost(r4, 0, 196u, true, false);\n"
                                        "r5 = MemoryInline::ReadResolved32(range, 192u, (r4 + 192));\n"
                                        "other = MemoryInline::ResolveRangeHost((r3 + 16), 0, 4u, false, true);\n"
                                        "MemoryInline::WriteResolved32(other, 0u, (r3 + 16), r5);");
    const Op &load = apart.only(O_LDG), &write = apart.only(O_STG), &pointer = apart.only(O_RANGE);
    check(load.imm == 192 && apart.targets(load.a).back() == Target{loadedFrom(apart, 4), 0}, "read of the first range");
    check(pointer.a == loadedFrom(apart, 3) && pointer.imm == 16 && pointer.lab == 4, "second range");
    check(write.c == pointer.d && write.a == pointer.a && write.imm == 16 && !write.args && write.fl & F_HOST &&
              !(write.fl & F_PURE),
          "write to the second range");
}

// ranges that run past the end of the address space have no pointer
void missingRanges() {
    const std::string read = openRange + "range = MemoryInline::ResolveRangeHost(r5, 0, 112u, true, false);\n",
                      stack = openRange + "range = MemoryInline::ResolveStackRangeHost((r1 + 16), 112u);\n";
    for (bool windows : {true, false}) {
        const System system(windows);
        for (const std::string size : {"32", "16"}) {
            const int half = size == "32" ? 4 : 2;
            const std::string second = std::to_string(8 + half);
            const auto pair = with(read + "const auto both = MemoryInline::ReadResolvedPair" + size +
                                   "(range, 8u);\nif (both.valid) {\n    r4 = both.first;\n    ctx->gpr[7] = both.second;\n} else {\n"
                                   "    r4 = MemoryInline::ReadResolved" + size + "(range, " + second + "u, (r3 + " + second + "));\n"
                                   "    ctx->gpr[7] = MemoryInline::ReadResolved" + size + "(range, 8u, (r3 + 8));\n}\n");
            const Op &test = endTest(pair, 112), &wide = pair.only(half == 4 ? u8(O_LDW) : u8(O_LDG));
            check(pair.warm(wide) && wide.sz == half * 2 && wide.a == test.a && wide.imm == 8 && &test < &wide,
                  "pair in one read");
            check(half == 2 || !pair.count(O_LDG), "halves are read from a range without a pointer");
            const int r3 = loadedFrom(pair, 3);
            check(fallbacks(pair) == Targets{{r3, 8 + half}, {r3, 8}}, "halves without a pointer, in their order");
        }

        // the address is only used without a pointer
        const auto single = with(read + "r4 = MemoryInline::ReadResolved32(range, 8u, (r3 + 4));");
        const Op &load = single.only(O_LDG);
        check(load.a == endTest(single, 112).a && load.imm == 8 && single.warm(load), "read through the range");
        check(single.targets(load.a).back() == Target{loadedFrom(single, 5), 0}, "start of the range");
        check(fallbacks(single) == Targets{{loadedFrom(single, 3), 4}}, "address without a pointer");

        // after one read nothing is known about the next, but variables keep their values
        const auto twice = with(read + "r3 = 7u;\nr4 = MemoryInline::ReadResolved8(range, 8u, r1);\n"
                                       "f1.d = MemoryInline::ReadResolvedFloat64(range, 16u, r1);\nctx->gpr[6] = r3;");
        check(twice.count(O_BR) == 2 && twice.count(O_HCALL) == 2, "second read of a range");
        check(twice.only(O_STCI).imm == 7, "value from before a read");

        // a range that is known to fit or not to
        for (bool fits : {true, false}) {
            const auto last = with(openRange + "range = MemoryInline::ResolveRangeHost(" + (fits ? "0xFFFFFFC0u" : "0xFFFFFFC1u") +
                                   ", 0, 64u, true, false);\nr4 = MemoryInline::ReadResolved32(range, 0u, r3);");
            check(last.count(O_BR) == !fits && last.count(O_HCALL) == !fits, "range at the end of the address space");
        }

        // one wide access for the saved registers, or one for each without a pointer
        const auto restore = with(stack + "if (range) [[likely]] {\n"
                                          "    const auto saved = MemoryInline::ReadStackGprs(range + 40u);\n"
                                          "    r3 = saved.words[0];\n    r4 = saved.words[3];\n} else {\n"
                                          "    r3 = MemoryInline::ReadResolved32(range, 40u, (r1 + 60));\n"
                                          "    r4 = MemoryInline::ReadResolved32(range, 52u, (r1 + 72));\n}\n");
        const Op &words = restore.only(O_LDW);
        check(restore.warm(words) && words.sz == 16 && words.nargs == 4 && words.imm == 40 && !restore.count(O_LDG), "restored registers");
        check(restore.count(O_BR) == !windows && restore.count(O_HCALL) == (windows ? 0 : 2), "stack range without a pointer");
        if (!windows) {
            const int r1 = loadedFrom(restore, 1);
            check(endTest(restore, 112).a == words.a, "test of a stack range");
            check(fallbacks(restore) == Targets{{r1, 60}, {r1, 72}}, "registers without a pointer");
        }
        const auto save = with(stack + "if (range) [[likely]] {\n"
                                       "    MemoryInline::WriteStackGprs(range + 8u, {{static_cast<uint32_t>(r3), "
                                       "static_cast<uint32_t>(r4), static_cast<uint32_t>(r5), static_cast<uint32_t>(r3)}});\n}\n");
        check(save.only(O_STW).sz == 16 && save.only(O_STW).nargs == 4 && save.only(O_STW).imm == 8 && !save.count(O_STG),
              "saved registers");

        const auto store = with(stack + "MemoryInline::WriteResolvedFloat64(range, 8u, (r3 + 4), f1.d);");
        check(store.count(O_STG) == (windows ? 1 : 2) && store.count(O_BR) == !windows, "stores to a stack range");
        for (size_t i : store.positions(O_STG)) {
            const Op &o = store.ops[i];
            if (store.warm(o))
                check(!(o.fl & (F_CHK | F_HOST)) && o.imm == 8 && store.targets(o.a).back() == Target{loadedFrom(store, 1), 16},
                      "store through the range");
            else
                check(refused(o) && o.imm == 4 && o.a == loadedFrom(store, 3), "store to the other address");
        }
        const auto never = with("MemoryInline::WriteResolved32(nullptr, 0u, (r3 + 4), r4);");
        check(refused(never.only(O_STG)) && never.only(O_STG).imm == 4, "store of no range");

        const auto floats = with(stack + "if (auto* pairs = MemoryInline::ResolvePsqPairHostD<24>((r1 + 24)); pairs && range) {\n"
                                         "    PpcSaveStackFprsInline(range + 0u, pairs, {f1.d, f2.d});\n} else {\n"
                                         "    MemoryInline::WriteResolvedFloat64(range, 0u, (r1 + 16), f1.d);\n}\n");
        check(floats.count(O_BR) == (windows ? 1 : 3), "saved floats only need the range where it can be missing");
    }
}

// helpers that get an address follow the same rule
void quantizedRanges() {
    for (const std::string known : {"0x00000000u", "0x04040404u"}) {
        const bool floats = known == "0x00000000u";
        const auto load = with(openRange + "range = MemoryInline::ResolveRangeHost(r5, 0, 64u, true, false);\n"
                                           "f1.d = PPC_PsqLKnownResolvedInline<0u, 0u, " + known + ">(ctx, range, 8u, (r3 + 4));");
        const Op &access = load.only(floats ? O_LDPAIR : O_HCALL);
        check(load.warm(access) && load.targets(floats ? access.a : load.argument(access, 0)) ==
                                       Targets{{endTest(load, 64).a, 8}, {loadedFrom(load, 3), 4}},
              "address of a paired load");
    }
    const auto store = with(openRange + "range = MemoryInline::ResolveRangeHost(r5, 0, 64u, false, true);\n"
                                        "PPC_PsqStKnownResolvedInline<0u, 0u, 0x00000000u>(ctx, range, 8u, (r3 + 4), f1.d);");
    const Op &low = store.only(O_EXT);
    check(low.sub == E_MOV32 && low.a == store.only(O_RANGE).d && store.only(O_BT).sub == C_E, "address of a pointer");
    check(store.targets(store.only(O_STPAIR).a) == Targets{{low.d, 8}, {loadedFrom(store, 3), 4}}, "address of a paired store");
}

// the test covers all a displacement can reach from the base, and the accesses still start at the first pair
void savedFloats() {
    const auto save = [](int displacement, const std::string &address) {
        return registers + "if (auto* pairs = MemoryInline::ResolvePsqPairHostD<" + std::to_string(displacement) + ">(" + address +
               "); pairs) [[likely]] {\n    PpcSaveStackFprsInline(pairs - 8, pairs, {f1.d, f2.d});\n} else {\n"
               "    MemoryInline::FlatWriteRamFloat64(r1, f1.d);\n}\n";
    };
    const auto pairsAt = [](const Lowered &code) {
        Targets out;
        for (size_t i : code.positions(O_STSCP)) {
            check(code.warm(code.ops[i]) && !(code.ops[i].fl & F_CHK), "saved pair is checked again");
            out.push_back({code.ops[i].a, code.ops[i].imm});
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
        const auto code = accept(save(40, "(r1 + 24)"));
        const int r1 = loadedFrom(code, 1);
        check(test(code).a == r1 && test(code).imm == -16, "displacement that is not part of the address");
        check(pairsAt(code) == Targets{{r1, 40}, {r1, 24}}, "pairs from the last one down");
        // its base no longer fits in an access
        const auto far = accept(save(-32768, "r1"));
        check(test(far).imm == 0 && far.targets(test(far).a) == Targets{{loadedFrom(far, 1), 32768}},
              "base that needs a sum of its own");
        check(pairsAt(far).back() == Target{loadedFrom(far, 1), 0}, "pairs of a far base");
        const auto wrapped = accept(save(24, "0x00000010u"));
        check(test(wrapped).a == -1 && test(wrapped).imm == 0xfffffff8, "fixed base below zero");
    }
    for (int displacement : {-32769, 32761})
        reject(save(displacement, "r1"), 7);
}

// every read happens, of two the high one first, no matter which results are used
void restoredFloats() {
    for (bool written : {false, true}) // through an address or a pointer
        for (const std::string used : {"", "ctx->fpr[1] = f1;\n", "ctx->fpr[2] = f2;\n"}) {
            const auto code = with(openRange + "range = MemoryInline::ResolveRangeHost(r3, 0, 64u, true, " +
                                   (written ? "true" : "false") +
                                   ");\nif (range) [[likely]] {\n    PpcRestoreStackFprsInline(range + 8u, f1.d, f2.d);\n}\n" + used);
            std::vector<i64> places;
            std::vector<int> values, seen;
            for (const Op &o : code.ops)
                if (o.code == (written ? O_LDP : O_LDG)) {
                    places.push_back(o.imm);
                    values.push_back(o.d);
                } else if (o.code == O_WIT)
                    seen.push_back(o.a);
            check(places == std::vector<i64>{24, 8} && seen == values, "restored floats are not all read, used:\n" + used);
        }
}

void quantized() {
    const auto quiet = with("PpcStoreQuietPairPsqFloatInline(r3, PpcPsToM128Inline(f1.d));\n"
                            "PpcStoreQuietPairPsqFloatInline<8>((r3 + 8), PpcPsToM128Inline(f2.d));");
    check(quiet.count(O_STPAIR) == 2 && !quiet.count(O_HCALL), "pairs that need no check for nans");
    const auto later = with("uint32_t gqr = ctx->gqr[3];\nf1.d = PPC_PsqLGqrInline<1u, 3u>(ctx, gqr, r3);\n"
                            "PPC_PsqStGqrInline<0u, 3u>(ctx, gqr, r4, PpcPsqStoreSource{f1.d});");
    check(later.calls("PPC_PsqLStateInline<1u, 3u, false>(uint32_t,uint32_t,") == 1, "load with a type of the game");
    check(later.calls("PPC_PsqStStateInline<0u, 3u, false>(uint32_t,uint32_t,double,") == 1, "store with a type of the game");
    check(later.calls("FgPsqStoreValue(uint32_t,double,") == 1, "value of a paired store");
    const auto known = with("f1.d = PPC_PsqLKnownInline<0u, 2u, 0x05040000u>(ctx, r3);");
    check(known.calls("FgPsqL<0u, 4u>(uint32_t,uint32_t,") == 1, "load of a known type");
    const auto reserved = with("f1.d = PPC_PsqLKnownInline<0u, 2u, 0x00010000u>(ctx, r3);");
    check(reserved.calls("PPC_PsqLStateInline<0u, 2u, false>(uint32_t,uint32_t,") == 1, "load of a type that does not exist");
    reject("ctx->fpr[1].d = PPC_PsqLKnownInline<0u, 8u, 0u>(ctx, 0x80001000u);", 1);
}

// a resolved pointer is used as it is. only a stack range of windows can run through the alias behind the address
// space, so only there a second test of the address would refuse what the pointer allows
void resolvedPairs() {
    const auto tested = [](const Lowered &code, const std::string &type) {
        const std::string fast = "<1u, " + type + "u>(", full = "<1u, 3u, false>(";
        int count = code.calls("FgPsqL" + fast + "uint32_t,uint32_t,") + code.calls("FgPsqSt" + fast + "uint32_t,double,uint32_t,") +
                    code.calls("PPC_PsqLStateInline" + full + "uint32_t,uint32_t,") +
                    code.calls("PPC_PsqStStateInline" + full + "uint32_t,uint32_t,double,");
        for (const Op &o : code.ops)
            count += (o.code == O_LDPAIR || o.code == O_STPAIR) && o.fl & F_CHK;
        return count;
    };
    for (bool windows : {true, false}) {
        const System system(windows);
        for (const std::string type : {"0", "4"})
            for (const std::string form : {"Known", "Gqr", ""})
                for (bool load : {true, false}) {
                    const std::string call =
                        std::string(load ? "f1.d = PPC_PsqL" : "PPC_PsqSt") + (form == "Known" ? "KnownResolvedInline<" : "Resolved" + form + "Inline<") +
                        "1u, 3u" + (form == "Known" ? ", 0x000" + type + "000" + type + "u" : "") + ">(ctx, " +
                        (form == "Gqr" ? "gqr, " : "") + "range, 8u, (r3 + 4)" + (load ? "" : ", f1.d") + ");\nctx->fpr[1] = f1;";
                    const std::string before = openRange + "uint32_t gqr = ctx->gqr[3];\nrange = MemoryInline::";
                    const std::string signature = load ? "FgPsqLResolved<1u>(uint32_t,uint32_t,"
                                                       : "FgPsqStResolved<1u>(uint32_t,uint32_t,double,";
                    const auto pair = with(before + "ResolveStackRangeHost((r1 + 16), 64u);\n" + call);
                    check(tested(pair, type) == !windows && pair.calls(signature) == windows, "stack pair:\n" + call);
                    if (windows) {
                        const Op &helper = pair.only(O_HCALL);
                        const Targets at = pair.targets(pair.argument(helper, 1)), gqr = pair.targets(pair.argument(helper, 0));
                        check(at.size() == 1 && at[0].second == 8 &&
                                  pair.targets(at[0].first).back() == Target{loadedFrom(pair, 1), 16},
                              "address of a stack pair:\n" + call);
                        check(form != "Known" || gqr == Targets{{-1, std::stoi(type) * 0x10001}}, "type of a stack pair:\n" + call);
                    }
                    const auto other = with(before + "ResolveRangeHost(r5, 0, 64u, " + (load ? "true, false" : "false, true") + ");\n" + call);
                    check(tested(other, type) == 1 && !other.calls(signature), "pair of another range:\n" + call);
                }
    }
}

void statements() {
    const auto link = accept("volatile uint32_t abi_saved_lr_copy_0 = 0;\nuint32_t r3 = ctx->gpr[3];\n"
                             "goto loc_entry;\nloc_entry:\n{\n    abi_saved_lr_copy_0 = ctx->lr;\n    ctx->lr = r3;\n"
                             "    r3 = abi_saved_lr_copy_0;\n    ctx->gpr[3] = r3;\n    return;\n}");
    check(link.count(O_LDC) == 2 && link.count(O_STC) == 2 && !link.count(O_STCI), "saved link register");
    for (const char *other : {"volatile uint32_t x;", "volatile uint32_t* x = nullptr;", "volatile double x = 0.0;",
                              "const volatile uint32_t x = 0;"})
        reject("ctx->gpr[3] = 1u;\n" + std::string(other), 2);
    const auto names = with("{\n    const uint32_t r3 = 5u;\n    ctx->gpr[6] = r3;\n}\nctx->gpr[7] = r3;");
    check(names.only(O_STCI).imm == 5 && names.only(O_STC).imm == 28, "name of an inner block");
    reject("uint32_t a = 1u;\nuint32_t a = 2u;", 2);
    const auto rare = with("if ((r3 == 0u)) [[unlikely]] {\n    ctx->gpr[4] = 1u;\n}\nctx->gpr[5] = 2u;");
    for (size_t i : rare.positions(O_STCI))
        check(rare.warm(rare.ops[i]) == (rare.ops[i].lab == 20), "place of rare code");
    const auto cases = with("switch (r3) {\ncase 1u:\n    ctx->gpr[4] = 1u;\n    break;\ncase 2u:\n    ctx->gpr[4] = 2u;\n"
                            "    break;\ndefault:\n    ctx->gpr[4] = 3u;\n}");
    check(cases.count(O_BR) == 2 && cases.count(O_STCI) == 3, "switch");
    reject("switch (ctx->gpr[3]) {\ncase 1u:\ncase 1u:\n    break;\n}", 1);
    const auto burst = with("uint8_t bytes[5];\nbytes[0] = static_cast<uint8_t>(r3);\nGX_HLE_FIFO_WriteBurst(bytes, 5u);\n"
                            "OSSystemCall();");
    check(burst.only(O_STS).sz == 1 && burst.count(O_WCALL) == 2, "bytes for the fifo");
    reject("uint8_t bytes[5];\nbytes[5] = 0u;", 2);
    reject("uint8_t bytes[5];\nGX_HLE_FIFO_WriteBurst(bytes, 6u);", 2);
    const auto unknown = accept("UNDEFINED(0x80004000u, 0x00000001u, \"what the translator knows\");");
    check(unknown.calls("FgUndefined(uint32_t,uint32_t,uint8_t*,") == 1 && unknown.count(O_STS) == 4, "unknown instruction");
}

// arguments have the types of the runtime's own declaration
void arguments() {
    const auto wide = with("r4 = PPC_ReadSegment(-2147483648);");
    check(wide.calls("PPC_ReadSegment(uint32_t,") == 1 && wide.only(O_MOVI).imm == 0x80000000, "address that is written as a wide number");
    const auto single = with("float single = static_cast<float>(f1.d);\nf2.d = PPC_Fctiwz(single);");
    check(single.calls("PPC_Fctiwz(double,") == 1 && single.count(O_SS2SD) == 1, "single for a double");
    // the translator writes 0 for an operand that is missing
    const auto missing = with("f1.d = PPC_PsAddInline(PPC_PsFromScalarInline(1), 0);\nf2.d = std::sqrt(0);");
    check(missing.calls("PPC_PsAddInline(double,double,") == 1 && missing.calls("std::sqrt(double,") == 1,
          "whole numbers for doubles");
    for (const char *wrong : {"ctx->fpr[1].d = PpcFaddInline(ctx->fpr[1].d, ctx->gpr[3]);", "ctx->gpr[3] = PPC_ReadSegment();",
                              "ctx->gpr[3] = PPC_ReadSegment(ctx);", "ctx->gpr[3] = PPC_ReadSegment(ctx->fpr[1].d);",
                              "ctx->fpr[1].d = PPC_Fctiwz(ctx->gpr[3]);", "ReportMissingCpuTarget(ctx->lr, 0u);",
                              "ctx->fpr[1].d = std::sqrt(static_cast<float>(ctx->fpr[1].d));"})
        reject(wrong, 1);
}

void landing() {
    const std::string begin = "GuestJumpFrame jump_frame;\nguest_jump_entry:\ntry {\n",
                      end = "} catch (const GuestJump& jump) {\n    jump_frame.Land(jump, ctx);\n}\ngoto guest_jump_entry;";
    const auto code = accept(begin + "if (jump_frame.TakeLanding(ctx, 0x80004000u)) {\n"
                                     "    switch (ctx->lr) {\n"
                                     "    case 0x80004004u: goto guest_jump_80004004;\n"
                                     "    default: ReportMissingCpuTarget(ctx->lr, ctx);\n"
                                     "    }\n"
                                     "}\n"
                                     "jump_frame.Mark(ctx);\n"
                                     "guest_jump_80004004: ;\n"
                                     "return;\n" + end);
    check(code.jump && code.count(O_PARAM) == 1, "landing frame");
    check(code.calls("fgc_landing(uint8_t*,CpuContext*,uint32_t,") == 1 &&
              code.calls("fgc_mark(uint8_t*,CpuContext*,") == 1, "landing calls");
    // a longjmp into its own frame starts over by itself
    const auto own = accept(begin + "InvokeGuestLongjmp<0x80004000u>(ctx, &jump_frame);\ngoto guest_jump_entry;\n" + end);
    check(own.count(O_JMP) == 2, "jumps to the start of the frame");
    for (size_t i : own.positions(O_JMP))
        check(own.ops[i].lab == own.only(O_LABEL).lab, "jump to another place than the start of the frame");
    reject("jump_frame.Mark(ctx);", 1);
}

void unknownCode() {
    reject("ctx->gpr[3] = 1u;\nmystery(2u);", 2);
    reject("if (false) {\n    mystery(1u);\n}", 2);
    reject("ctx->gpr[3] = 1u;\ngoto nowhere;", 2);
    reject("loc_a: ;\nloc_a: ;", 2);
    for (const char *line : {"for (;;) { }", "ctx->gpr[3] = nobody;", "ctx->gpr[32] = 1u;", "ctx->other = 1u;",
                             "if (ctx->gpr[3]) [[fallthrough]] {\n}", "ctx->gpr[3] = PPC_Slw(ctx->gpr[4]);",
                             "ctx->gpr[3] = MemoryInline::FlatRead24(0x80001000u);", "ctx->gpr[3] = (ctx->gpr[4] / 2u);",
                             "ctx->gpr[3] = ctx->gpr[4] + ;"})
        reject(line, 1);
    reject("ctx->gpr[3] = 1z;");
    reject("/* never closed");
}

// whatever a condition does not need is read all the same
void discarded() {
    for (const char *condition : {"false && mystery()", "true || mystery()", "(true ? 1u : mystery())", "false && ctx->other",
                                  "false && r3 + 1.5", "false && (1u << 32)", "false && PPC_ReadSegment()"})
        reject(registers + "if (" + condition + ") {\n    r4 = 1u;\n}", 7);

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
    check(accept(resident("&r3, r3, r4")).count(O_HCALL) == 1, "only the whole call");
    reject(resident("nullptr, mystery()"), 7);
    const auto guarded = [](const std::string &probe) {
        return registers + "if (const int32_t guard = KnownTranslatedCpuCall<0x80200000u>::kAvailable ? " + probe +
               " : 0) {\n    r3 = static_cast<uint32_t>(guard);\n} else {\n    r3 = 2u;\n}";
    };
    check(!accept(guarded("MemoryInline::ProbeStackGuard8(r3, r1 - 16u, 24u)")).count(O_HCALL), "a guard nobody asks for");
    reject(guarded("mystery()"), 7);
    for (const char *frame : {"mystery()", "0u", "&ctx->gpr[3]"})
        reject("InvokeGuestLongjmp<0x80200000u>(ctx, " + std::string(frame) + ");", 1);
}

// nothing may change what the c++ means without being read
void directives() {
    const auto refuses = [](const std::string &source) {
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
    for (char c : good)
        windows += c == '\n' ? std::string("\r\n") : std::string(1, c);
    for (const std::string &text : {good, windows, good.substr(0, good.size() - 1)})
        check(!refuses(text), "refused:\n" + text);
    for (const std::string &text :
         {std::string("#define r3 r4\n"), std::string("#undef r3\n"), std::string("#if 0\n#endif\n"),
          std::string("#include \"other.h\"\n"), std::string("#include <cstdint>\\\n"), std::string("r3 #include <cstdint>\n"),
          std::string("#line 2 \"a.cpp\"\n"), close, includes + line, define, open, open + close, open + define + close,
          open + result + close, open + define + result, open + define + result + result + close,
          open + define + "struct Other { uint32_t r3; };\n" + close, open + define + "#define r3 r4\n" + result + close,
          open + "#define MkwStateFreeResult_80004000_38_0_0_DEFINED 2\n" + result + close})
        check(refuses(text), "accepted:\n" + text);
}

// a function without a context can only leave it out where nothing looks at it
void missingContext() {
    const auto clone = [](const std::string &statement) {
        return "return;\n}\nextern \"C\" void MKW_STATE_FREE_CALL func_80004000_statefree(uint32_t native_a, "
               "uint32_t native_gqr1, PPC_FPR native_f1)\n{\n" + statement;
    };
    for (const char *statement : {"native_f1 = PPC_PsqLKnownInline<0u, 1u, 0x00000000u>(nullptr, native_a);",
                                  "PPC_PsqStKnownStackScalarInline<1u, 1u, 0x00000000u>(nullptr, native_a, native_f1.d);",
                                  "native_f1 = PPC_PsqLStateInline<0u, 1u, false>(native_gqr1, native_a);"}) {
        const auto code = accept(clone(statement), 1);
        check(code.stateFree && !code.count(O_LDC), std::string("context in:\n") + statement);
    }
    for (const char *statement : {"native_f1 = PPC_PsqLInline<0u, 1u>(nullptr, native_a);",
                                  "native_f1 = PPC_PsqLGqrInline<0u, 1u>(nullptr, native_gqr1, native_a);",
                                  "PPC_PsqStInline<0u, 1u>(nullptr, native_a, native_f1);",
                                  "native_f1 = PPC_PsqLKnownInline<0u, 1u, 0x00000000u>(ctx, native_a);"})
        reject(clone(statement));
    // everywhere else it has to be there
    reject("ctx->fpr[1].d = PPC_PsqLKnownInline<0u, 1u, 0x00000000u>(nullptr, 0x80001000u);", 1);
}

// on arm64 an access asks for its own page, whatever the c++ proved about it on x64. only ram stores stay as they are
void arm64Accesses() {
    const System system(false, true);
    const auto checks = [](const Lowered &code) { return (code.only(O_STG).fl & (F_CHK | F_HOST)) == F_CHK; };
    check(checks(with("MemoryInline::FlatWrite32((r3 + 2), r4);")), "store");
    check(checks(with("MemoryInline::FlatWriteFloat64(0x80001000u, f1.d);")), "fixed store");
    check(checks(with("MemoryInline::FlatReadWitness(MemoryInline::FlatRead32(r3));\n"
                      "MemoryInline::FlatWriteAfterRead32(r3, 7u);")), "store after a read");
    check(!(with("MemoryInline::FlatWriteRam32((r1 + 8), r4);").only(O_STG).fl & (F_CHK | F_HOST)), "ram store is checked");

    // a range without a pointer can be missing, like on linux. the store through it is checked, the other one refuses
    const std::string stack = openRange + "range = MemoryInline::ResolveStackRangeHost((r1 + 16), 112u);\n";
    const auto store = with(stack + "MemoryInline::WriteResolvedFloat64(range, 8u, (r3 + 4), f1.d);");
    endTest(store, 112);
    check(store.count(O_STG) == 2, "stores to a stack range");
    for (size_t i : store.positions(O_STG)) {
        const Op &o = store.ops[i];
        check(store.warm(o) ? (o.fl & (F_CHK | F_HOST)) == F_CHK && o.imm == 8 : refused(o) && o.imm == 4, "store to a stack range");
    }

    // and one with a pointer keeps it, the backend takes the address out of that
    const auto through = with(openRange + "range = MemoryInline::ResolveRangeHost(r3, 0, 112u, true, true);\n"
                                          "MemoryInline::WriteResolved32(range, 4u, (r3 + 4), r4);");
    const Op &o = through.only(O_STG);
    check((o.fl & (F_CHK | F_HOST | F_PURE)) == F_HOST && o.c == through.only(O_RANGE).d && o.args == 4, "store through a pointer");
    check(through.vr.at(size_t(o.c)).sz == 8 && o.a >= 0 && o.imm == 4, "address of a store through a pointer");
}
} // namespace

int main() {
    int failed = runTests({{"accesses", accesses},
                           {"numbers", numbers},
                           {"conditions", conditions},
                           {"pointers", pointers},
                           {"missing ranges", missingRanges},
                           {"quantized", quantized},
                           {"quantized ranges", quantizedRanges},
                           {"saved floats", savedFloats},
                           {"restored floats", restoredFloats},
                           {"resolved pairs", resolvedPairs},
                           {"statements", statements},
                           {"arguments", arguments},
                           {"landing", landing},
                           {"unknown code", unknownCode},
                           {"discarded", discarded},
                           {"directives", directives},
                           {"missing context", missingContext},
                           {"arm64 accesses", arm64Accesses}});
    // these expect the same of every processor
    const System system(false, true);
    failed += runTests({{"numbers on arm64", numbers},
                        {"conditions on arm64", conditions},
                        {"statements on arm64", statements},
                        {"arguments on arm64", arguments},
                        {"landing on arm64", landing},
                        {"discarded on arm64", discarded},
                        {"missing context on arm64", missingContext}});
    return failed != 0;
}
