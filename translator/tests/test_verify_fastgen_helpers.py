import tempfile
import unittest
from pathlib import Path

from verify_fastgen_helpers import (EXCEPTIONS, HOLE, INLINES, NO_NI, SHARDS, Inventory, argument, audit, declarations,
                                    exported, inventory, literals, parameters, template_gaps)


HEADER = """
#include "helpers.h"
#define MKW_TRANSLATED_ENTRY(symbol) void symbol()
struct CpuContext;
"""
HELPERS = """
// PpcCommented(1);
inline int PpcPlain(int a) { return a; }
inline int PpcFirst(int a) { return a; }
inline int PpcSecond(int a) { return a; }
inline int PPC_Lifted(int a) { return a; }
inline int PPC_PsAdd(int a) { return a; }
inline int PPC_PsAddInline(int a) { return a; }
inline int PpcUnused(int a) { return a; }
struct MemoryInline {
    static int ReadResolved8(int a);
    static int ReadResolved16(int a);
    static int ReadResolvedFallback(int a);
    static int ReadResolvedFloat32(int a);
    static int FlatRead8(int a);
    template<int D> static int FlatRead8D(int a);
};
template<bool Subtract, bool Negate> int PpcMadd(int a) { return a; }
"""
WRITER = r'''
// sb.Append("PpcUnused(1)");
sb.AppendLine($"{pad}PpcPlain({Convert(value)});");
sb.AppendLine($"{pad}{(rare ? "PpcFirst" : "PpcSecond")}({value});");
sb.AppendLine($"{pad}MemoryInline::ReadResolved{width}({value:X8});");
var helper = "FlatRead8";
var call = $"{helper}D<{offset}>({value})";
AddFusedSingle($"PpcMadd<{flags}>");
'''
EXPORT = """
MKW_TRANSLATED_ENTRY(func_1)
PpcPlain(1); PpcFirst(1); PpcSecond(1); PPC_Lifted(1); PPC_PsAddInline(1);
MemoryInline::ReadResolved8(1); MemoryInline::ReadResolved16(1);
MemoryInline::FlatRead8(1); MemoryInline::FlatRead8D<8>(1); MemoryInline::FlatRead8D<-8>(1);
PpcMadd<false, false>(1); PpcMadd<false, true>(1); PpcMadd<true, false>(1); PpcMadd<true, true>(1);
"""


class HelperInventoryTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.core = self.root / "core"
        self.include = self.root / "include"
        self.write("include/guest_abi/guest_abi.h", HEADER)
        self.write("include/guest_abi/helpers.h", HELPERS)
        self.write("include/dsp/execute.h", "")
        self.write("core/CodeGen/CxxLinearCodeGenerator.cs", WRITER)
        self.write(f"core/CodeGen/{INLINES}", 'AddArithmetic("PPC_PSADD", "PPC_PsAddInline");')
        self.write("core/Lifting/PpcLifter.cs", 'new IrCall(d, "PPC_Lifted"); new IrCall(d, "PPC_PsAdd");')
        self.write(f"core/Build/{SHARDS}", '$"MKW_TRANSLATED_ENTRY({name})"')

    def write(self, name, text):
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")

    def problems(self, export=EXPORT, exceptions=None, calls=()):
        kinds, templates = declarations(self.include)
        return audit(inventory(self.core, kinds), kinds, templates, export, exceptions or {}, calls)

    def test_complete_export_passes(self):
        self.assertEqual(self.problems(), [])

    def test_every_name_is_required(self):
        # a choice inside an interpolation, a width, a suffix and a lifted target among them.
        for name in ("PpcPlain", "PpcFirst", "PpcSecond", "PPC_Lifted", "PPC_PsAddInline", "ReadResolved16",
                     "FlatRead8", "FlatRead8D", "PpcMadd", "MKW_TRANSLATED_ENTRY"):
            with self.subTest(name):
                found = self.problems(EXPORT.replace(name + "(", "other(").replace(name + "<", "other<"))
                self.assertEqual(len([problem for problem in found if f" {name} is not in the export" in problem]), 1)

    def test_replaced_target_and_comment_are_not_required(self):
        kinds, _ = declarations(self.include)
        found = inventory(self.core, kinds)
        self.assertNotIn("PPC_PsAdd", found.expected)
        self.assertNotIn("PpcUnused", found.expected)
        self.assertNotIn("PpcCommented", kinds)

    def test_new_lifted_target_is_required(self):
        self.write("core/Lifting/PpcLifter.Floating.cs", 'new IrCall(d, "PpcUnused");')
        self.assertEqual(self.problems(), ["PpcLifter.Floating.cs:1: PpcUnused is not in the export"])

    def test_interpolated_name_needs_every_spelling(self):
        kinds, _ = declarations(self.include)
        self.assertNotIn("ReadResolvedFallback", inventory(self.core, kinds).expected)
        self.write("core/CodeGen/Width.cs", 'var width = single ? $"Float{bits}" : bits.ToString();')
        self.assertEqual(self.problems(),
                         ["CxxLinearCodeGenerator.cs:5: ReadResolvedFloat32 is not in the export"])
        self.write("core/CodeGen/Width.cs", 'var width = "Fallback";')
        self.assertEqual(self.problems(),
                         ["CxxLinearCodeGenerator.cs:5: ReadResolvedFallback is not in the export"])
        # a name nothing in the strings explains still fails once it is exported.
        self.write("core/CodeGen/Width.cs", "")
        self.assertIn("the inventory misses it", self.problems(EXPORT + "ReadResolvedFallback(1);")[0])

    def test_helper_missing_from_the_inventory_fails(self):
        self.assertIn("the inventory misses it", self.problems(EXPORT + "PpcUnused(1);")[0])

    def test_names_in_comments_and_strings_do_not_count(self):
        shards = self.root / "corpus" / "build_shards"
        self.write("corpus/build_shards/base/a.cpp",
                   EXPORT.replace("PpcPlain(1);", '// PpcPlain(1);\n/* PpcPlain(1); */ other("PpcPlain(1)");'))
        self.write("corpus/dsp_programs.cpp", "")
        self.write("corpus/guest_symbols_translated.inc", "")
        self.assertTrue(shards.is_dir())
        self.assertIn(" PpcPlain is not in the export", self.problems(exported(self.root / "corpus"))[0])

    def test_export_without_functions_is_an_error(self):
        self.write("corpus/build_shards/a.cpp", "PpcPlain(1);")
        self.write("corpus/dsp_programs.cpp", "")
        self.write("corpus/guest_symbols_translated.inc", "")
        with self.assertRaises(ValueError):
            exported(self.root / "corpus")

    def test_exceptions(self):
        export = EXPORT.replace("PpcPlain(1);", "")
        self.assertEqual(self.problems(export, {"PpcPlain": "reason"}), [])
        # a form another program does cover needs no change here.
        self.assertEqual(self.problems(EXPORT, {"PpcPlain": "reason"}), [])
        self.assertIn("stale", self.problems(export, {"PpcPlain": "reason", "PpcGone": "reason"})[0])

    def test_canonical_helpers_require_an_export_even_without_a_lifter_target(self):
        for name in ("CompareUnsigned", "Read64", "ReadResolved64", "WriteResolved64",
                     "PpcFaddInline", "PpcFsubInline", "PpcFmulsNoNiInline",
                     "PPC_PsAddNoNiInline", "PPC_PsFromScalarNoNiInline", "PPC_PsMaddNoNiInline",
                     "PPC_PsMsubNoNiInline", "PPC_PsMulNoNiInline", "PPC_PsNmsubNoNiInline", "PPC_PsSubNoNiInline"):
            self.assertNotIn(name, EXCEPTIONS)

    def test_noni_exceptions_end_when_a_target_is_lifted(self):
        export = EXPORT.replace("PpcPlain(1);", "")
        self.assertEqual(self.problems(export, {"PpcPlain": NO_NI}), [])
        self.write("core/Translation/Rewrite.cs", '"PPC_PsAddNoNi"')
        self.assertEqual(len(self.problems(export, {"PpcPlain": NO_NI})), 1)

    def test_required_call(self):
        call = "PPC_Lifted(-2147483648)"
        self.assertEqual(self.problems(calls=(call,)), [f"{call} is not in the export"])
        self.assertEqual(self.problems(EXPORT + call, calls=(call,)), [])

    def test_missing_library_call_fails(self):
        self.write("core/Lifting/Root.cs", '$"std::sqrt({value})"')
        self.assertEqual(self.problems(), ["Root.cs:1: std::sqrt is not in the export"])
        self.assertEqual(self.problems(EXPORT + "std::sqrt(1);"), [])

    def test_missing_tables_and_empty_inventory_are_errors(self):
        self.write(f"core/CodeGen/{INLINES}", "")
        with self.assertRaises(ValueError):
            self.problems()
        with self.assertRaises(ValueError):
            audit(Inventory({}, set(), {}, False), {}, {}, EXPORT, {}, ())

    def test_template_arguments(self):
        missing = self.problems(EXPORT.replace("PpcMadd<true, false>(1);", ""))
        self.assertEqual(missing, ["PpcMadd<Subtract=True, Negate=False> is not in the export"])
        missing = self.problems(EXPORT.replace("FlatRead8D<-8>", "FlatRead8D<8>"))
        self.assertEqual(missing, ["FlatRead8D with a second D is not in the export"])


class TemplateFormTests(unittest.TestCase):
    def test_parameters(self):
        declared = parameters("uint32_t W, uint32_t I = 0u, bool Stack, typename Source = Pair<int, int>")
        self.assertEqual([tuple(parameter) for parameter in declared],
                         [("uint32_t", "W", None), ("uint32_t", "I", 0), ("bool", "Stack", None)])
        self.assertEqual(parameters("typename T, typename... Args"), ())

    def test_arguments(self):
        self.assertEqual([argument(text) for text in ("0x00040004u", "-8", "true", "op")], [0x40004, -8, True, "op"])

    def test_default_and_explicit_forms(self):
        declared = parameters("size_t Count = 4")
        self.assertEqual(template_gaps("Read", declared, {None, (8,)}), [])
        self.assertIn("Read with template arguments", template_gaps("Read", declared, {None}))
        self.assertIn("Read without template arguments", template_gaps("Read", declared, {(8,)}))

    def test_deduced_and_identity_arguments(self):
        self.assertEqual(template_gaps("Save", parameters("size_t Count"), {None}), [])
        self.assertEqual(template_gaps("Call", parameters("uint32_t Target"), {(1,)}), [])

    def test_quantized_formats(self):
        declared = parameters("uint32_t W, uint32_t I, uint32_t GQR")
        loads = {(w, i, kind << 16) for w in (0, 1) for i in (2, 3) for kind in (0, 4, 5, 6, 7)}
        self.assertEqual(template_gaps("PPC_PsqLKnownInline", declared, loads), [])
        # a store reads the lower half, so these all look like floats to it.
        self.assertEqual(len(template_gaps("PPC_PsqStKnownInline", declared, loads)), 8)
        self.assertEqual(template_gaps("PPC_PsqLKnownInline", declared, loads - {(1, 2, 5 << 16), (1, 3, 5 << 16)}),
                         ["PPC_PsqLKnownInline<W=1, GQR=5>"])


class CSharpStringTests(unittest.TestCase):
    def texts(self, source):
        return [text for _, text in literals(source)]

    def test_string_kinds(self):
        self.assertEqual(self.texts(r'"a\"b" @"c\d""e" ' + '"""f "g" h"""'), ['a"b', 'c\\d"e', 'f "g" h'])
        self.assertEqual(self.texts("'\"' '\\'' \"a\" // \"b\"\n /* \"c\" */ \"d\""), ["a", "d"])

    def test_interpolation(self):
        self.assertEqual(self.texts('$"a{{{x:X8}}}b"'), ["a{" + HOLE + "}b"])
        self.assertEqual(self.texts('$"{pad}a({(x ? "b" : $"c{y}")})"'), ["b", "c" + HOLE, " a(" + HOLE + ")"])
        self.assertEqual(self.texts('$$"""{a} {{b}}"""'), ["{a} " + HOLE])

    def test_lines(self):
        self.assertEqual(literals('\n"a"\n\n"b"'), [(2, "a"), (4, "b")])


if __name__ == "__main__":
    unittest.main()
