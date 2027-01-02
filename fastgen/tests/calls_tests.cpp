// lowers small pieces of translated code and checks how every call in them leaves the function
#include "calls_game.h"
#include "driver.h"
#include "reader.h"
#include "x64.h"
#include <bit>
#include <cstdio>
#include <functional>
#include <memory>

namespace {
void check(bool good, const std::string &why) {
    if (!good)
        throw std::runtime_error(why);
}

template <class F> void rejected(const std::string &what, F parse) {
    try {
        parse();
    } catch (const Bail &) {
        return;
    } catch (const std::runtime_error &) {
        return;
    }
    throw std::runtime_error("accepted " + what);
}

std::string replaced(std::string text, sv from, sv to) {
    for (size_t at = 0; (at = text.find(from, at)) != std::string::npos; at += to.size())
        text.replace(at, from.size(), to);
    return text;
}

constexpr u32 unknown = 0x80400000u;
constexpr u32 body = 0x80200000u, guardedBody = 0x80200010u, host = 0x80200020u;

const NativeCallInfo &pick(const std::string &what, const std::function<bool(const NativeCallInfo &)> &wanted) {
    for (const auto &info : native_call_table())
        if (wanted(info))
            return info;
    throw std::runtime_error("the sdk has no native that " + what);
}

const std::string traitsHeader = "#pragma once\n"
                                 "// two translated functions and one of the sdk\n"
                                 "MKW_TRANSLATED_BODY_TRAIT(80200000, func_80200000, 0x00000000u);\n"
                                 "MKW_TRANSLATED_BODY_TRAIT(80200010, func_80200010, 0xC0000000u);\n"
                                 "MKW_TRANSLATED_TRAIT(80200020, sdk_function, 0x00000000u);\n";

// everything fastgen made of one piece of code
struct Lowered {
    std::unique_ptr<std::string> text = std::make_unique<std::string>();
    Unit unit;
    std::vector<Func> functions;
    std::string sites, checks;

    const Func &operator[](sv name) const {
        for (const auto &function : functions)
            if (function.name == name)
                return function;
        throw std::runtime_error("missing function " + std::string(name));
    }
    const Func &first() const { return functions.at(0); }
};

// the operations of both targets have to be usable, the bytes are the x64 tests' business
void assemble(const Func &function) {
    const bool before = g_windows;
    for (bool windows : {true, false}) {
        g_windows = windows;
        Func copy = function;
        Obj object;
        Back back(copy, object);
        back.run();
        bool found = false;
        for (auto [symbol, offset] : object.defs)
            found |= object.names.at(symbol) == std::string(function.name) + "_fast";
        check(found && !object.text.empty(), "no code for " + std::string(function.name));
    }
    g_windows = before;
}

Lowered lower(const std::string &source, const CallTable &table = game::table(),
              const std::string &header = traitsHeader) {
    Lowered out;
    *out.text = source + std::string(8, '\0');
    Lexer lexer;
    lexer.run(out.text->data(), out.text->data() + source.size());
    out.unit = read_unit(lexer.t);
    CallTraits traits(table, header);
    for (const auto &definition : out.unit.definitions) {
        Func function;
        function.name = definition.name;
        Front(function, lexer.t, out.unit, traits).function(definition);
        assemble(function);
        out.functions.push_back(std::move(function));
    }
    out.sites = traits.calls_tsv();
    out.checks = traits.static_checks();
    return out;
}

std::string function(const std::string &statements, const std::string &before = "") {
    return before +
           "MKW_TRANSLATED_ENTRY(func_80004000)\n"
           "extern \"C\" void MKW_TRANSLATED_BODY_CALL MKW_TRANSLATED_BODY(func_80004000)"
           "(CpuContext* MKW_RESTRICT ctx)\n{\n" +
           statements + "}\n";
}

// "construct route" of every call, in order
std::string routes(const Lowered &lowered) {
    std::string out;
    calls::lines(lowered.sites, [&](sv line) {
        std::vector<sv> cells;
        for (size_t tab; (tab = line.find('\t')) != sv::npos; line.remove_prefix(tab + 1))
            cells.push_back(line.substr(0, tab));
        check(cells.size() == 4, "cells of a call site");
        out += (out.empty() ? "" : ", ") + std::string(cells[2]) + " " + std::string(line);
    });
    return out;
}
void expectRoutes(const Lowered &lowered, const std::string &expected) {
    auto found = routes(lowered);
    check(found == expected, "expected \"" + expected + "\", found \"" + found + "\"");
}

std::vector<size_t> positions(const Func &function, u8 code) {
    std::vector<size_t> found;
    for (size_t i = 0; i < function.ops.size(); ++i)
        if (function.ops[i].code == code)
            found.push_back(i);
    return found;
}
// the calls of one symbol
std::vector<size_t> callsOf(const Func &function, const std::string &symbol) {
    std::vector<size_t> found;
    for (size_t i = 0; i < function.ops.size(); ++i)
        if (Back::isCall(function.ops[i]) && function.syms.at(function.ops[i].imm) == symbol)
            found.push_back(i);
    return found;
}
const Op &onlyCall(const Func &function, const std::string &symbol) {
    auto found = callsOf(function, symbol);
    check(found.size() == 1, std::to_string(found.size()) + " calls of " + symbol);
    return function.ops[found[0]];
}
int argument(const Func &function, const Op &op, int index) {
    check(index < op.nargs, "call argument");
    return function.args.at(op.args + index);
}

std::string type(u32 address) {
    return "<" + calls::hex(address) + "u>";
}
std::string direct(u32 address) {
    return "InvokeDirectCpu" + type(address) + "(ctx);\n";
}

void table() {
    const auto &cpu = pick("takes the context", [](auto &n) { return n.kind == NativeKind::Cpu; });
    const auto &typed = pick("has typed arguments", [](auto &n) { return n.kind == NativeKind::Typed && !n.pure; });
    const auto &pure = pick("is pure", [](auto &n) { return n.pure; });
    const auto &options = pick("has call options", [](auto &n) { return n.options; });

    CallTraits traits(game::table(), traitsHeader);
    check(traits.direct(game::address(cpu)) == CALL_NATIVE &&
              traits.direct(game::address(typed)) == CALL_NATIVE_TYPED &&
              traits.direct(game::address(pure)) == CALL_NATIVE_PURE,
          "native routes");
    check(traits.direct(body) == CALL_BODY && traits.direct(guardedBody) == CALL_BODY_GUARDED &&
              traits.direct(unknown) == CALL_REGISTRY,
          "translated routes");
    check(traits.options(game::address(options)) && !traits.options(body), "call options");

    // a pack replaced this native, its own function answers
    const CallTable changed(game::symbols(), {game::address(cpu)}, game::helpers());
    CallTraits replacedTraits(changed, traitsHeader);
    check(replacedTraits.direct(game::address(cpu)) == CALL_REGISTRY, "disabled native");
    check(replacedTraits.direct(game::address(pure)) == CALL_NATIVE_PURE, "other native");

    // a game without the function has an address nothing can call
    const auto line = calls::hex(game::address(cpu)) + "u";
    const CallTable smaller(replaced(game::symbols(), line, "0xF0000000u"), {}, game::helpers());
    check(!smaller.native(game::address(cpu)) && !smaller.native(0xF0000000u), "missing native");

    for (const char *bad : {"GUEST_SYMBOL(one, 80000000)\n", "OTHER(one, 0x80000000u)\n", "GUEST_SYMBOL(one)\n"})
        rejected("bad guest symbols", [&] { CallTable(game::symbols() + bad, {}, game::helpers()); });
    rejected("repeated guest symbols", [&] { CallTable(game::symbols() + game::symbols(), {}, game::helpers()); });
    rejected("missing guest symbols", [&] { CallTable("", {}, game::helpers()); });
    for (auto missing : {std::string("fgc_known"), "fgn_" + game::helper_name(cpu), "fgr_" + game::helper_name(pure)}) {
        auto fewer = game::helpers();
        fewer.erase(missing);
        rejected("an sdk without " + missing, [&] { CallTable(game::symbols(), {}, fewer); });
    }

    for (const char *bad : {"MKW_TRANSLATED_TRAIT(80200030, name);\n", "MKW_TRANSLATED_TRAIT(80200030, name, 1);\n",
                            "MKW_TRANSLATED_TRAIT(8020003, name, 0x00000000u);\n", "int surprise;\n",
                            "MKW_TRANSLATED_TRAIT(80200000, again, 0x00000000u);\n"})
        rejected("bad traits", [&] { CallTraits(game::table(), traitsHeader + bad); });
    check(CallTraits::header_name("#include \"a.h\"\n#include \"shard_1_traits.h\"\n\n#line 1 \"x\"\n"
                                  "#include \"shard_2_traits.h\"\n") == "shard_1_traits.h",
          "traits header");
    check(CallTraits::header_name("#include \"a.h\"\n").empty(), "no traits header");
}

void directCalls() {
    const auto &cpu = pick("takes the context", [](auto &n) { return n.kind == NativeKind::Cpu; });
    auto lowered = lower(function(direct(game::address(cpu)) + direct(guardedBody) + direct(host) + direct(unknown)));
    expectRoutes(lowered, "direct native, direct body_guarded, direct body, direct registry");
    const auto &f = lowered.first();
    check(onlyCall(f, "fgn_" + game::helper_name(cpu)).nargs == 1, "native arguments");
    const auto known = callsOf(f, "fgc_known");
    check(known.size() == 2, "known calls");
    std::vector<std::string> entries;
    for (size_t i : positions(f, O_SYM))
        entries.push_back(f.syms.at(f.ops[i].imm));
    check(entries == std::vector<std::string>{"func_80200010", "sdk_function"}, "entries of known calls");
    const auto &registry = onlyCall(f, "fgc_direct");
    check(registry.nargs == 3 && argument(f, registry, 2) <= -10 && f.sites == 1, "slot of a registry call");

    rejected("another context", [] { lower(function("InvokeDirectCpu<0x80200000u>(other);\n")); });
    rejected("a call without target", [] { lower(function("InvokeDirectCpu(ctx);\n")); });
}

void staticCalls() {
    const auto &options = pick("has call options", [](auto &n) { return n.options; });
    auto lowered = lower(
        function("MKW_STATIC_TRANSLATED_CALL(0x80200000u, MKW_TRANSLATED_BODY(func_80200000), ctx);\n"
                 "MKW_STATIC_TRANSLATED_CALL(0x80200020u, sdk_function, ctx);\n"
                 "MKW_STATIC_TRANSLATED_GUARDED_CALL(0x80200010u, MKW_TRANSLATED_BODY(func_80200010), ctx, "
                 "0xC0000000u);\n"
                 "MKW_STATIC_TRANSLATED_GUARDED_CALL(0x80200030u, MKW_TRANSLATED_BODY(func_80200030), ctx, "
                 "0xF0000000u);\n"
                 "MKW_STATIC_TRANSLATED_CALL(" +
                 calls::hex(game::address(options)) + "u, MKW_TRANSLATED_BODY(func_options), ctx);\n"));
    expectRoutes(lowered, "static body, static body, static_guarded body_guarded, static_guarded body_guarded, "
                          "static body");
    const auto &f = lowered.first();
    check(onlyCall(f, "func_80200000").code == O_CALLG, "call of a body");
    check(onlyCall(f, "sdk_function").code == O_WCALL, "call of a host function");

    const auto guards = positions(f, O_GUARD), ends = positions(f, O_UNGUARD);
    check(guards.size() == 2 && ends.size() == 2, "guards");
    for (size_t i = 0; i < 2; ++i) {
        const Op &begin = f.ops[guards[i]], &end = f.ops[ends[i]];
        check(ends[i] == guards[i] + 2 && f.ops[guards[i] + 1].code == O_CALLG, "only the call is guarded");
        check(begin.imm == end.imm && begin.args == end.args && begin.args % 16 == 0, "place of a guard");
        check(begin.args + 8 * std::popcount(u32(begin.imm)) <= f.arrBytes, "room for a guard");
    }
    check(f.arrBytes == 4 * 8, "guards share their room");

    const auto filter = callsOf(f, "fgc_options");
    check(filter.size() == 1 && filter[0] < callsOf(f, "func_options").at(0), "options come before the call");

    const std::string declared = "extern \"C\" void func_named_leaf(CpuContext* ctx);\n";
    auto named = lower(function("func_named_leaf(ctx);\n", declared));
    expectRoutes(named, "named body");
    check(onlyCall(named.first(), "func_named_leaf").code == O_WCALL && named.unit.aliases.empty(), "call by name");
    rejected("a name without declaration", [] { lower(function("func_named_leaf(ctx);\n")); });
    rejected("a named call without context", [&] { lower(function("func_named_leaf(1u);\n", declared)); });

    rejected("an empty guard", [] {
        lower(function("MKW_STATIC_TRANSLATED_GUARDED_CALL(0x80200010u, MKW_TRANSLATED_BODY(func_80200010), ctx, "
                       "0x00003fffu);\n"));
    });
}

std::string available(u32 address, bool active) {
    const auto known = "KnownTranslatedCpuCall" + type(address);
    return known + "::kAvailable && " + known + "::kNonvolatileFprWriteMask == 0 && !" + known +
           "::kMustRemainDynamicallyDispatchable" +
           (active ? " && IsBaseTranslatedCpuTargetActive" + type(address) + "()" : "");
}
std::string stateFree(u32 address, bool active, const std::string &fast, const std::string &slow) {
    return "if (MkwStateFreeAbiEnabled(" + calls::hex(address) + "u) && " + available(address, active) + ") {\n" +
           fast + "} else {\n" + slow + "}\n";
}

void checkClone(const Func &f, size_t call, int arguments, int words) {
    const Op &op = f.ops[call];
    check(op.code == O_CALLS && op.sub == CALL_STATE_FREE && op.nargs == arguments, "state-free call");
    for (int i = 0; i < op.nargs; ++i)
        check(!f.vr.at(argument(f, op, i)).fp, "state-free arguments are integers");
    check((op.d >= 0) == (words > 0), "first state-free result");
    for (int i = 1; i <= 2; ++i) {
        const bool result = call + i < f.ops.size() && f.ops[call + i].code == O_RES;
        check(result == (i < words), "number of state-free results");
        check(!result || (f.ops[call + i].sub == i && !f.vr.at(f.ops[call + i].d).fp), "state-free result order");
    }
}

void stateFreeCalls() {
    const std::string declaration = "extern \"C\" uint64_t MKW_STATE_FREE_CALL func_80200000_statefree(uint32_t, "
                                    "uint32_t);\n";
    const std::string fast = "const auto state_free_result_1 = func_80200000_statefree(r3, r4);\n"
                             "r3 = static_cast<uint32_t>(state_free_result_1);\n";
    const std::string slow = "ctx->gpr[3] = r3;\n" + direct(body) + "r3 = ctx->gpr[3];\n";
    auto around = [&](const std::string &call) {
        return function("uint32_t r3 = ctx->gpr[3];\nuint32_t r4 = ctx->gpr[4];\n" + call + "ctx->gpr[3] = r3;\n",
                        declaration);
    };

    // a pack may have replaced the function: the other call waits behind the function
    auto lowered = lower(around(stateFree(body, true, fast, slow)));
    expectRoutes(lowered, "statefree runtime, direct body");
    const auto *f = &lowered.first();
    checkClone(*f, callsOf(*f, "func_80200000_statefree").at(0), 2, 1);
    check(callsOf(*f, "func_80200000_statefree").at(0) < size_t(f->warmEnd), "the clone is the hot path");
    check(callsOf(*f, "fgc_known").at(0) >= size_t(f->warmEnd), "the full call is cold");
    check(callsOf(*f, "fgc_active").at(0) >= size_t(f->warmEnd), "the lookup is cold");
    const auto tests = positions(*f, O_BSLOT);
    check(tests.size() == 2 && tests[0] < size_t(f->warmEnd) && tests[1] >= size_t(f->warmEnd) &&
              f->ops[tests[0]].imm == 3 && f->ops[tests[0]].sub == C_NE && f->ops[tests[1]].imm == 2 &&
              f->ops[tests[1]].sub == C_E && f->ops[tests[0]].args == f->ops[tests[1]].args,
          "tests of the verdict");
    check(f->ops.at(f->warmEnd - 1).code == O_RET, "hot code does not run into the cold part");

    // two calls of one function ask for the same verdict
    auto twice = lower(around(stateFree(body, true, fast, slow) + stateFree(body, true, fast, slow)));
    check(twice.first().sites == 1, "one slot per target");

    auto always = lower(around(stateFree(body, false, fast, slow)));
    expectRoutes(always, "statefree statefree, direct body");
    check(positions(always.first(), O_BSLOT).empty(), "nothing to test");

    for (u32 target : {guardedBody, unknown}) {
        auto never = lower(around(stateFree(target, true, fast, slow)));
        expectRoutes(never, "statefree never, direct body");
        check(positions(never.first(), O_BSLOT).empty(), "nothing to ask");
    }
    rejected("a clone nobody declared", [&] {
        lower(function("uint32_t r3 = ctx->gpr[3];\nuint32_t r4 = ctx->gpr[4];\n" + fast));
    });
    rejected("a clone with missing arguments",
             [&] { lower(around(replaced(stateFree(body, true, fast, slow), "(r3, r4)", "(r3)"))); });
}

// every way a clone can hand back its values, seen from both sides
void stateFreeResults() {
    struct Shape {
        std::vector<std::string> fields; // empty = nothing
        int words;
    };
    const std::vector<Shape> shapes = {
        {{"f1"}, 1}, {{"r3", "f1"}, 2}, {{"r3", "r4", "cr"}, 3}, {{"r0", "r1", "r31", "lr"}, 3}};
    for (const auto &[fields, words] : shapes) {
        std::string members, values, uses;
        for (const auto &field : fields) {
            const bool isFloat = field[0] == 'f';
            members += std::string(isFloat ? "PPC_FPR " : "uint32_t ") + field + "; ";
            values += (values.empty() ? "" : ", ") + std::string(isFloat ? "native_f2" : "native_a");
            uses += isFloat ? "f1.raw = static_cast<uint64_t>(state_free_result_1." + field + ".raw);\n"
                            : "r3 = static_cast<uint32_t>(state_free_result_1." + field + ");\n";
        }
        const std::string before =
            "struct Result_1 { " + members +
            "};\n"
            "extern \"C\" MKW_PPC_NO_INLINE Result_1 MKW_STATE_FREE_CALL func_80200000_statefree(uint32_t native_a, "
            "PPC_FPR native_f2)\n{\n    return {" +
            values + "};\n}\n";
        auto lowered = lower(function("uint32_t r3 = ctx->gpr[3];\nPPC_FPR f1 = ctx->fpr[1];\n"
                                      "const auto state_free_result_1 = func_80200000_statefree(r3, f1);\n" +
                                          uses + "ctx->gpr[3] = r3;\nctx->fpr[1] = f1;\n",
                                      before));
        const auto &caller = lowered.first();
        checkClone(caller, callsOf(caller, "func_80200000_statefree").at(0), 2, words);

        const auto &clone = lowered["func_80200000_statefree"];
        check(clone.stateFree && !caller.stateFree, "which one is state-free");
        const auto parameters = positions(clone, O_PARAM);
        check(parameters == std::vector<size_t>{0, 1}, "parameters come first");
        check(clone.ops[0].imm == 0 && clone.ops[1].imm == 1 && clone.ops[0].sz == 4 && clone.ops[1].sz == 8,
              "parameter places");
        const Op &ret = clone.ops.at(positions(clone, O_RET).at(0));
        check((ret.a >= 0) + (ret.b >= 0) + (ret.c >= 0) == words, "returned words");
        for (int v : {ret.a, ret.b, ret.c})
            check(v < 0 || !clone.vr.at(v).fp, "returned words are integers");
    }

    // two plain 64-bit values, and more arguments than registers
    std::string parameters, arguments, sum = "native_0";
    for (int i = 0; i < 12; ++i) {
        parameters += (i ? ", " : "") + ("uint32_t native_" + std::to_string(i));
        arguments += i ? ", r3" : "r3";
        if (i)
            sum = "(" + sum + " + native_" + std::to_string(i) + ")";
    }
    auto pair = lower(function("uint32_t r3 = ctx->gpr[3];\n"
                               "const auto state_free_result_1 = func_80200000_statefree(" +
                                   arguments +
                                   ");\n"
                                   "r3 = static_cast<uint32_t>(state_free_result_1[1]);\nctx->gpr[3] = r3;\n",
                               "extern \"C\" MKW_PPC_NO_INLINE MkwStateFreeResult2 MKW_STATE_FREE_CALL "
                               "func_80200000_statefree(" +
                                   parameters + ")\n{\n    return {static_cast<uint64_t>(native_0), "
                                   "static_cast<uint64_t>(" + sum + ")};\n}\n"));
    checkClone(pair.first(), callsOf(pair.first(), "func_80200000_statefree").at(0), 12, 2);
    check(positions(pair["func_80200000_statefree"], O_PARAM).size() == 12, "parameters on the stack");

    // nothing to return
    auto none = lower(function("uint32_t r3 = ctx->gpr[3];\nfunc_80200000_statefree(r3);\n",
                               "extern \"C\" void MKW_STATE_FREE_CALL func_80200000_statefree(uint32_t);\n"));
    checkClone(none.first(), callsOf(none.first(), "func_80200000_statefree").at(0), 1, 0);

    rejected("a result that does not fit", [] {
        lower(function("", "struct Result_1 { uint32_t r3; uint32_t r4; uint32_t r5; PPC_FPR f1; };\n"
                           "extern \"C\" Result_1 MKW_STATE_FREE_CALL func_1_statefree(uint32_t native_a, PPC_FPR b)\n"
                           "{\n    return {native_a, native_a, native_a, b};\n}\n"));
    });
    rejected("a clone that uses the context", [] {
        lower(function("", "extern \"C\" void MKW_STATE_FREE_CALL func_1_statefree(uint32_t native_a)\n"
                           "{\n    InvokeDirectCpu<0x80200000u>(ctx);\n}\n"));
    });
    rejected("two meanings of one clone", [] {
        lower(function("", "extern \"C\" uint64_t MKW_STATE_FREE_CALL func_1_statefree(uint32_t);\n"
                           "extern \"C\" void MKW_STATE_FREE_CALL func_1_statefree(uint32_t);\n"));
    });
}

// a clone gets the gqr as a value, and a second lane that kept its double is not rounded on the way
void stateFreeQuantized() {
    auto lowered = lower(function("", "extern \"C\" void MKW_STATE_FREE_CALL func_1_statefree(uint32_t native_a, "
                                      "uint32_t native_gqr1, PPC_FPR native_f1)\n{\n"
                                      "    PpcExtendedPs1 f1_ps1{};\n    f1_ps1 = PpcExtendedPs1{native_f1};\n"
                                      "    native_f1 = PPC_PsqLStateInline<0u, 1u, true>(native_gqr1, native_a);\n"
                                      "    PPC_PsqStStateInline<0u, 1u, false>(native_gqr1, native_a, native_f1);\n"
                                      "    uint8_t* range = nullptr;\n"
                                      "    range = MemoryInline::ResolveRangeHost(native_a, 0, 8u, false, true);\n"
                                      "    PPC_PsqStResolvedStateInline<0u, 1u>(native_gqr1, range, 0u, native_a, "
                                      "PpcPsqStoreSource{native_f1, f1_ps1});\n}\n"));
    const auto &clone = lowered["func_1_statefree"];
    auto calls = [&](const std::string &signature) { return callsOf(clone, Front::symbolOf(signature)).size(); };
    check(calls("PPC_PsqLStateInline<0u, 1u, true>(uint32_t,uint32_t,") == 1, "quantized load");
    check(calls("PPC_PsqStStateInline<0u, 1u, false>(uint32_t,uint32_t,double,") == 2, "quantized stores");
    check(calls("FgPsqStoreValue(uint32_t,double,double,") == 1, "stored doubles");
    check(calls("FgPs1Value(double,") == 0, "the second lane is not rounded");
}

// a register plus a distance, for every way a value is made
using Target = std::pair<int, i64>;
std::vector<Target> targets(const Func &function, int value) {
    std::vector<Target> out;
    for (const Op &o : function.ops) {
        if (o.d != value)
            continue;
        if (o.code == O_ALU && o.sub == A_ADD && o.fl & F_IMMB)
            out.push_back({o.a, o.imm});
        else if (o.code == O_MOV)
            out.push_back({o.a, 0});
    }
    return out;
}

// with a pointer a clone uses the place it points to, and the address only without one
void stateFreeResolved() {
    auto clone = [](const std::string &statements) {
        return lower(function("", "extern \"C\" void MKW_STATE_FREE_CALL func_1_statefree(uint32_t native_a, "
                                  "uint32_t native_b, uint32_t native_gqr1, PPC_FPR native_f1)\n{\n"
                                  "uint8_t* range = nullptr;\n" +
                                      statements + "}\n"));
    };
    auto branches = [](const Func &f) { return positions(f, O_BR).size() + positions(f, O_BT).size(); };
    for (bool load : {true, false})
        for (const std::string w : {"0", "1"}) {
            auto access = [&](const std::string &pointer, const std::string &distance) {
                const std::string arguments =
                    "<" + w + "u, 1u>(native_gqr1, " + pointer + ", " + distance + ", (native_b + 4)";
                return load ? "native_f1 = PPC_PsqLResolvedStateInline" + arguments + ");\n"
                            : "PPC_PsqStResolvedStateInline" + arguments + ", native_f1);\n";
            };
            const std::string symbol =
                Front::symbolOf((load ? "PPC_PsqLStateInline<" : "PPC_PsqStStateInline<") + w +
                                "u, 1u, false>(uint32_t,uint32_t," + (load ? "" : "double,"));

            for (const std::string use : {"true, false", "false, true", "true, true"}) {
                const std::string resolve = "range = MemoryInline::ResolveRangeHost(native_a, 0, 64u, " + use + ");\n";
                // the first register of the range, which is a pointer when it can be written
                auto start = [&](const Func &f, int from) {
                    const int native_a = f.ops.at(0).d;
                    if (use == "true, false")
                        return targets(f, from) == std::vector<Target>{{native_a, 0}};
                    const Op &range = f.ops.at(positions(f, O_RANGE).at(0));
                    for (size_t i : positions(f, O_EXT))
                        if (f.ops[i].d == from && f.ops[i].sub == E_MOV32 && f.ops[i].a == range.d)
                            return range.a == native_a;
                    return false;
                };

                auto either = clone(resolve + access("range", "8u"));
                const Func &f = either["func_1_statefree"];
                const Op &call = onlyCall(f, symbol);
                check(argument(f, call, 0) == f.ops.at(2).d, "gqr of a resolved access");
                const auto both = targets(f, argument(f, call, 1));
                check(both.size() == 2 && both[0].second == 8 && start(f, both[0].first), "address of a real pointer");
                check(both[1] == Target{f.ops.at(1).d, 4}, "address without a pointer");
                check(branches(f) == 1, "one test of the pointer");

                // where it was tested before, each side only has its own address
                auto tested = clone(resolve + "if (range) [[likely]] {\n" + access("range", "8u") + "} else {\n" +
                                    access("range", "8u") + "}\n");
                const Func &g = tested["func_1_statefree"];
                const auto calls = callsOf(g, symbol);
                check(calls.size() == 2 && branches(g) == 1, "a pointer that was tested");
                const auto real = targets(g, argument(g, g.ops[calls[0]], 1));
                check(real.size() == 1 && real[0].second == 8 && start(g, real[0].first), "address of a tested pointer");
                check(targets(g, argument(g, g.ops[calls[1]], 1)) == std::vector<Target>{{g.ops.at(1).d, 4}},
                      "address of a missing pointer");

                rejected("a distance that is not fixed", [&] { clone(resolve + access("range", "native_b")); });
                rejected("a distance no range has", [&] { clone(resolve + access("range", "0xFFFFFFF8u")); });
            }

            for (bool windows : {true, false}) {
                const bool before = g_windows;
                g_windows = windows;
                auto stack = clone("range = MemoryInline::ResolveStackRangeHost(native_a, 64u);\n" +
                                   access("range", "8u"));
                g_windows = before;
                const Func &f = stack["func_1_statefree"];
                const std::string resolved = Front::symbolOf(
                    (load ? "FgPsqLResolved<" : "FgPsqStResolved<") + w + "u>(uint32_t,uint32_t," +
                    (load ? "" : "double,"));
                const Op &call = onlyCall(f, windows ? resolved : symbol);
                check(argument(f, call, 0) == f.ops.at(2).d, "gqr of a resolved stack access");
                const auto paths = targets(f, argument(f, call, 1));
                check(paths.size() == (windows ? 1u : 2u) && paths.front().second == 8,
                      "a resolved stack access uses the alias only on windows");
            }
            auto none = clone(access("nullptr", "8u"));
            const Func &f = none["func_1_statefree"];
            check(targets(f, argument(f, onlyCall(f, symbol), 1)) == std::vector<Target>{{f.ops.at(1).d, 4}} &&
                      !branches(f),
                  "address of no pointer");

            rejected("a guest address as a pointer", [&] { clone(access("native_a", "8u")); });
            rejected("a number as a pointer", [&] { clone(access("0x80001000u", "8u")); });
            rejected("a range that was never resolved", [&] { clone(access("range", "8u")); });
            rejected("an unread distance that is not fixed", [&] { clone(access("nullptr", "native_b")); });
        }
}

void residentCalls() {
    const auto &silent = pick("is pure and returns nothing",
                              [](auto &n) { return n.pure && !n.interrupts && !n.result && n.arguments; });
    const auto &asking = pick("returns a value and touches interrupts",
                              [](auto &n) { return n.pure && n.interrupts && n.result; });

    auto call = [](const NativeCallInfo &info, bool result, int arguments) {
        std::string text = "if (!TryInvokeResidentNativeCpu" + type(game::address(info)) + "(" +
                           (result ? "&r3" : "nullptr");
        for (int i = 0; i < arguments; ++i)
            text += ", r3";
        return function("uint32_t r3 = ctx->gpr[3];\n" + text + ")) {\n    ctx->gpr[3] = r3;\n    " +
                        direct(game::address(info)) + "    r3 = ctx->gpr[3];\n}\nctx->gpr[3] = r3;\n");
    };
    auto lowered = lower(call(silent, false, silent.arguments));
    expectRoutes(lowered, "resident native_pure, direct native_pure");
    check(onlyCall(lowered.first(), "fgr_" + game::helper_name(silent)).nargs == silent.arguments,
          "resident arguments");

    auto asks = lower(call(asking, true, asking.arguments));
    expectRoutes(asks, "resident runtime, direct native_pure");
    const auto &f = asks.first();
    check(onlyCall(f, "fgr_" + game::helper_name(asking)).sz == 8, "resident result");
    check(callsOf(f, "fgr_" + game::helper_name(asking)).at(0) < size_t(f.warmEnd) &&
              callsOf(f, "fgn_" + game::helper_name(asking)).at(0) >= size_t(f.warmEnd),
          "the whole call is cold");

    // a caller that expects something else makes the whole call
    for (const auto &source : {call(silent, true, silent.arguments), call(asking, false, asking.arguments),
                               call(silent, false, silent.arguments + 1)}) {
        auto whole = lower(source);
        expectRoutes(whole, "resident never, direct native_pure");
        check(callsOf(whole.first(), "fgr_" + game::helper_name(silent)).empty() &&
                  callsOf(whole.first(), "fgr_" + game::helper_name(asking)).empty(),
              "no resident call");
    }

    const CallTable changed(game::symbols(), {game::address(silent)}, game::helpers());
    expectRoutes(lower(call(silent, false, silent.arguments), changed), "resident never, direct registry");
}

std::string returnGuard(u32 address) {
    const auto argument = type(address);
    return "if (const int32_t guard = " + available(address, false) + " && !KnownNativeCpuCall" + argument +
           "::kAvailable && !KnownTypedNativeCpuCall" + argument + "::kAvailable && !HasRuntimeCallOptions(" +
           calls::hex(address) + "u) && IsBaseTranslatedCpuTargetActive" + argument +
           "() ? MemoryInline::ProbeStackGuard8(r13 + -18868, r1 - 16u, 24u) : 0) [[likely]] {\n"
           "    r3 = static_cast<uint32_t>(guard);\n} else {\n    " +
           direct(address) + "    r3 = ctx->gpr[3];\n}\n";
}

void returnGuards() {
    const std::string registers = "uint32_t r1 = ctx->gpr[1];\nuint32_t r3 = ctx->gpr[3];\nuint32_t r13 = "
                                  "ctx->gpr[13];\n";
    auto lowered = lower(function(registers + returnGuard(body) + returnGuard(body) + "ctx->gpr[3] = r3;\n"));
    expectRoutes(lowered, "return_guard runtime, direct body, return_guard runtime, direct body");
    for (size_t i : callsOf(lowered.first(), "fgc_known"))
        check(i >= size_t(lowered.first().warmEnd), "the whole call is cold");

    const auto &cpu = pick("takes the context", [](auto &n) { return n.kind == NativeKind::Cpu; });
    expectRoutes(lower(function(registers + returnGuard(guardedBody) + returnGuard(game::address(cpu)) +
                                "ctx->gpr[3] = r3;\n")),
                 "return_guard never, direct body_guarded, return_guard never, direct native");
    rejected("a condition nobody knows", [&] {
        lower(function(registers + replaced(returnGuard(body), "::kNonvolatileFprWriteMask", "::kSomethingElse")));
    });
}

void dispatchedCalls() {
    auto lowered = lower(function("uint32_t ctr = ctx->ctr;\n{\n    static IndirectDispatchSite indirect_site;\n"
                                  "    InvokeIndirectCpu(ctr & ~3u, ctx, &indirect_site);\n}\n"
                                  "InvokeIndirectCpu(ctr, ctx);\nInvokeIndirectJump(ctr, ctx);\n"
                                  "InvokeGuestLongjmp<0x80400000u>(ctx, nullptr);\n"));
    expectRoutes(lowered, "indirect dispatched, indirect dispatched, jump dispatched, longjmp registry");
    const auto &f = lowered.first();
    check(onlyCall(f, "fgc_indirect_cpu_site").nargs == 3 && onlyCall(f, "fgc_indirect_cpu").nargs == 2 &&
              onlyCall(f, "fgc_indirect_jump").nargs == 2 && onlyCall(f, "fgc_longjmp").nargs == 4,
          "arguments of dispatched calls");
    check(f.sites == 2, "slots of dispatched calls");

    auto jump = lower(function("GuestJumpFrame jump_frame;\nguest_jump_entry:\ntry {\n"
                               "    InvokeGuestLongjmp<0x80400000u>(ctx, &jump_frame);\n    return;\n"
                               "} catch (const GuestJump& jump) {\n    jump_frame.Land(jump, ctx);\n}\n"
                               "goto guest_jump_entry;\n"));
    const auto &landing = jump.first();
    const auto frames = positions(landing, O_PARAM);
    check(landing.jump && frames.size() == 1 &&
              argument(landing, onlyCall(landing, "fgc_longjmp"), 3) == landing.ops[frames[0]].d,
          "a jump lands in its own frame");
    rejected("a frame that does not exist",
             [] { lower(function("InvokeGuestLongjmp<0x80400000u>(ctx, &jump_frame);\n")); });
}

void units() {
    const std::string profiled =
        "template <bool gqr_entry_profile>\n"
        "MKW_PPC_NO_INLINE static void MKW_TRANSLATED_BODY_CALL func_80004000_gqr_impl(CpuContext* MKW_RESTRICT ctx)\n"
        "{\n    if constexpr (gqr_entry_profile) {\n        ctx->gpr[3] = 1;\n    } else {\n        " +
        direct(unknown) + "    }\n}\n";
    auto lowered = lower(function("if (ctx->gqr[0] == 0u) {\n    func_80004000_gqr_impl<true>(ctx);\n} else {\n"
                                  "    func_80004000_gqr_impl<false>(ctx);\n}\n",
                                  profiled) +
                         "extern \"C\" void func_80004004(CpuContext* MKW_RESTRICT ctx) { func_80004000(ctx); }\n");
    check(lowered.unit.aliases == std::vector<sv>{"func_80004004"}, "alias");
    std::string names;
    for (const auto &definition : lowered.unit.definitions)
        names += std::string(definition.name) + " ";
    check(names == "func_80004000 func_80004000_gqr_impl_true func_80004000_gqr_impl_false ", "order of definitions");
    onlyCall(lowered.first(), "func_80004000_gqr_impl_true");
    onlyCall(lowered.first(), "func_80004000_gqr_impl_false");
    check(callsOf(lowered["func_80004000_gqr_impl_false"], "fgc_direct").size() == 1, "the general copy");

    for (const char *extra : {"int surprise;\n", "extern \"C\" void other(CpuContext* MKW_RESTRICT ctx) { }\n",
                              "struct Broken { float x; };\n", "MKW_TRANSLATED_ENTRY(func_80004008)\n"})
        rejected("an unknown declaration", [&] { lower(function("") + extra); });
    rejected("nothing at all", [] { lower(""); });
}

void audit() {
    const auto &options = pick("has call options", [](auto &n) { return n.options; });
    const auto &cpu = pick("takes the context", [](auto &n) { return n.kind == NativeKind::Cpu; });
    const auto source =
        function(direct(body) + direct(game::address(cpu)) + direct(game::address(options)) + direct(unknown));
    auto lowered = lower(source);
    check(lowered.sites.starts_with("func_80004000\t0\tdirect\t0x80200000\tbody\n"), "first call site");
    auto has = [&](const std::string &text, const std::string &line) { return text.find(line) != std::string::npos; };
    check(has(lowered.checks, "MKW_TRANSLATED_BODY_TRAIT(80200000, func_80200000, 0x00000000u);\n") &&
              !has(lowered.checks, "#pragma once"),
          "traits of the checks");
    check(has(lowered.checks, "static_assert((KnownTranslatedCpuCall<0x80200000u>::kAvailable) == true);"), "known");
    check(has(lowered.checks, "static_assert((KnownTranslatedCpuCall<0x80400000u>::kAvailable) == false);"),
          "not known");
    const auto native = "static_assert((KnownNativeCpuCall" + type(game::address(cpu)) + "::kAvailable)";
    check(has(lowered.checks, native + " == true);"), "native");
    // clang's headers do not know what a pack replaced
    const CallTable changed(game::symbols(), {game::address(cpu)}, game::helpers());
    check(!has(lower(source, changed).checks, native), "disabled native");
}
} // namespace

int main() {
    const std::pair<const char *, void (*)()> tests[] = {{"table", table},
                                                         {"direct calls", directCalls},
                                                         {"static calls", staticCalls},
                                                         {"state-free calls", stateFreeCalls},
                                                         {"state-free results", stateFreeResults},
                                                         {"state-free quantized values", stateFreeQuantized},
                                                         {"state-free resolved values", stateFreeResolved},
                                                         {"resident calls", residentCalls},
                                                         {"return guards", returnGuards},
                                                         {"dispatched calls", dispatchedCalls},
                                                         {"units", units},
                                                         {"audit", audit}};
    int failed = 0;
    for (auto [name, run] : tests) {
        try {
            run();
        } catch (const Bail &e) {
            std::fprintf(stderr, "%s: %s\n", name, e.why.c_str());
            ++failed;
        } catch (const std::exception &e) {
            std::fprintf(stderr, "%s: %s\n", name, e.what());
            ++failed;
        }
    }
    return failed != 0;
}
