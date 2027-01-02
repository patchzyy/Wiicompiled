import tempfile
import unittest
from pathlib import Path

from verify_fastgen_coverage import (
    CORE, CORPUS_TEST, SHARDS, audit, check_run, coverage_report, exported_forms, instruction_forms,
    inventory, probes, sites, table_forms,
)


class EmitterCoverageTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.writer = Path(temp.name) / "CxxLinearCodeGenerator.Example.cs"
        self.writer.write_text(
            '// sb.Append("comment");\n'
            'sb.AppendLine($"return {value};");\n'
            'if (rare) sb.AppendLine("trace();");\n'
            '"op" => $"PpcOp({arg})",\n',
            encoding="utf-8",
        )
        self.report = self.writer.with_suffix(".xml")
        self.inventory = {(self.writer.name, line): text for line, text in sites(self.writer)}

    def measured(self, lines):
        self.report.write_text(
            '<coverage><packages><package name="Translator.Core"><classes>'
            f'<class filename="CodeGen\\{self.writer.name}"><lines>{lines}</lines></class>'
            '</classes></package></packages></coverage>',
            encoding="utf-8",
        )
        return probes(self.report)

    def test_missing_zero_and_partially_covered_sites_fail(self):
        measured = self.measured(
            '<line number="2" hits="0"/>'
            '<line number="3" hits="10" condition-coverage="50% (1/2)"/>'
        )
        result = audit(self.inventory, measured)
        self.assertEqual(result["status"], "fail")
        self.assertEqual(result["missing"], 3)

    def test_coverage_requires_a_single_passing_export(self):
        root = self.writer.parent
        result = f'<UnitTestResult testName="{CORPUS_TEST}" outcome="Passed"/>'
        for tests in ("", result * 2, result.replace("Passed", "Failed"), result.replace(CORPUS_TEST, "Other")):
            (root / "fastgen.trx").write_text(f"<TestRun><Results>{tests}</Results></TestRun>", encoding="utf-8")
            with self.assertRaises(ValueError):
                check_run(root)
        (root / "fastgen.trx").write_text(
            f'<TestRun xmlns="urn:test"><Results>{result}</Results></TestRun>', encoding="utf-8")
        check_run(root)

    def test_only_an_identical_copy_of_the_test_attachment_is_allowed(self):
        root = self.writer.parent
        (root / "fastgen.trx").write_text(
            '<TestRun xmlns="urn:test"><Deployment runDeploymentRoot="run"/>'
            f'<UnitTestResult testName="{CORPUS_TEST}" outcome="Passed"/>'
            '<UriAttachment><A href="host\\coverage.cobertura.xml"/></UriAttachment></TestRun>', encoding="utf-8")
        run = check_run(root)
        original = root / "guid" / "coverage.cobertura.xml"
        original.parent.mkdir()
        original.write_bytes(b"collector")
        with self.assertRaises(ValueError):
            coverage_report(root, run)
        attachment = root / "run" / "In" / "host" / original.name
        attachment.parent.mkdir(parents=True)
        attachment.write_bytes(original.read_bytes())
        self.assertEqual(coverage_report(root, run), attachment)
        original.write_bytes(b"other run")
        with self.assertRaises(ValueError):
            coverage_report(root, run)

    def test_declarations_and_mod_only_calls_cannot_substitute_for_base_calls(self):
        root = self.writer.parent
        shards = root / "build_shards"
        shards.mkdir()
        (root / "guest_symbols_translated.inc").write_text("", encoding="utf-8")
        (shards / "fastgen.tsv").write_text(
            "fastgen\t1\nshared\tfunction\tbase.cpp\tincrement\nmod\tfunction\tmod.cpp\tcaller\n",
            encoding="utf-8")
        (shards / "base.cpp").write_text('extern "C" unsigned increment_statefree(unsigned);', encoding="utf-8")
        call = "const auto result = increment_statefree(r3);"
        (shards / "mod.cpp").write_text(call, encoding="utf-8")
        self.assertFalse(exported_forms(root)["state-free one-result call"])
        (shards / "base.cpp").write_text(call, encoding="utf-8")
        self.assertTrue(exported_forms(root)["state-free one-result call"])

    def test_embedded_cpp_ternary_does_not_need_a_csharp_branch(self):
        expected = {(self.writer.name, 1): 'sb.AppendLine($"unsigned carry = shift == 0 ? 0u : " +'}
        self.assertEqual(audit(expected, self.measured('<line number="1" hits="1"/>'))["status"], "pass")

    def test_instruction_forms_use_the_word_and_distinguish_spr_and_rotate_fields(self):
        root = self.writer.parent
        (root / "instructions.tsv").write_text(
            "80000100\t7C9A02A6\tmfspr\n80000104\t5483003E\trlwinm\n"
            "80000108\tE083F000\tpsq_l\n8000010C\t10832F8C\tpsq_lx\n", encoding="utf-8")
        forms = instruction_forms(root)
        self.assertTrue(forms["xo 339 spr 26"])
        self.assertFalse(forms["xo 467 spr 26"])
        self.assertTrue(forms["opcode 21 rotate (0, 0, 31, 0)"])
        self.assertFalse(forms["opcode 21 rotate (0, 31, 0, 0)"])
        self.assertFalse(forms["Integer 23"])
        self.assertTrue(forms["opcode 56 psq control 15"])
        self.assertTrue(forms["xo 6 indexed psq control 15"])
        self.assertFalse(forms["xo 38 indexed psq control 15"])

    def encoded_forms(self, words):
        root = self.writer.parent
        (root / "instructions.tsv").write_text(
            "".join(f"{0x80000100 + i * 4:08X}\t{word:08X}\tsame-label\n" for i, word in enumerate(words)),
            encoding="utf-8")
        return instruction_forms(root)

    def test_overflow_and_record_bits_require_all_four_add_forms(self):
        forms = {0x7C832A14: "Integer Rc (266, 0)", 0x7C832A15: "Integer Rc (266, 1)",
                 0x7C832E14: "overflow Rc (778, 0)", 0x7C832E15: "overflow Rc (778, 1)"}
        for omitted, key in forms.items():
            with self.subTest(word=hex(omitted)):
                found = self.encoded_forms(forms.keys() - {omitted})
                self.assertTrue(found["Integer 266"] and found["overflow 778"])
                self.assertEqual([name for name in forms.values() if not found[name]], [key])

    def test_record_variants_distinguish_arithmetic_and_extended_opcodes(self):
        for opcode, xo, table in ((4, 21, "PairedArithmetic"), (4, 528, "PairedExtended"),
                                  (59, 21, "Single"), (63, 21, "Double"), (63, 72, "DoubleExtended"),
                                  (31, 444, "Integer")):
            with self.subTest(table=table):
                found = self.encoded_forms([(opcode << 26) | (xo << 1) | 1])
                self.assertTrue(found[f"{table} Rc ({xo}, 1)"])
                self.assertFalse(found[f"{table} Rc ({xo}, 0)"])

    def test_link_reserved_and_mandatory_bits_are_distinct(self):
        found = self.encoded_forms([0x4E800421, 0x4800000A, 0x7C00012C, 0x7C00002F])
        self.assertTrue(found["Branch LK (528, 1)"])
        self.assertFalse(found["Branch LK (528, 0)"])
        self.assertTrue(found["opcode 18 AA/LK 2"])
        self.assertFalse(found["opcode 18 AA/LK 3"])
        self.assertFalse(found["Integer Rc (150, 1)"])
        self.assertNotIn("Integer Rc (150, 0)", found)
        self.assertFalse(found["Integer reserved zero 23"])
        valid = self.encoded_forms([0x7C00012D, 0x7C00002E])
        self.assertTrue(valid["Integer Rc (150, 1)"])
        self.assertTrue(valid["Integer reserved zero 23"])

    def test_new_site_has_to_run(self):
        measured = self.measured(
            '<line number="2" hits="1"/>'
            '<line number="3" hits="2" condition-coverage="100% (2/2)"/>'
            '<line number="4" hits="1"/>'
        )
        self.assertEqual(audit(self.inventory, measured)["status"], "pass")
        self.inventory[self.writer.name, 5] = 'body.Append("new();");'
        self.assertEqual(audit(self.inventory, measured)["status"], "fail")

    def test_assignments_and_helper_arguments_need_their_own_evidence(self):
        for source in ('x = $"PpcAdd({a}, {b})";', 'Emit($"Wrap({arg})");',
                       'parts[i] = $"Pair({arg})";', 'EmitPairedResult($"Pair({arg})");',
                       'x = "static_cast<float>";', 'Emit("trace();");', 'AddHelper(table, "PpcFoo");',
                       'x =\n    $"Wrap({value})";', 'Emit(\n    "trace();");'):
            with self.subTest(source=source):
                self.writer.write_text(source, encoding="utf-8")
                expected = {(self.writer.name, line): text for line, text in sites(self.writer)}
                self.assertEqual(set(expected), {(self.writer.name, len(source.splitlines()))})
                self.assertEqual(audit(expected, {})["missing"], 1)

    def test_conditional_assignment_and_call_need_both_branches(self):
        for source in ('if (useCast) x = $"cast({x})";', 'if (hasDest) Emit($"Pair({arg})");'):
            self.writer.write_text(source, encoding="utf-8")
            expected = {(self.writer.name, line): text for line, text in sites(self.writer)}
            measured = self.measured('<line number="1" hits="10" condition-coverage="50% (1/2)"/>')
            self.assertEqual(audit(expected, measured)["missing"], 1)
            self.assertEqual(audit(expected, {(self.writer.name, 1): (2, True)})["missing"], 0)

    def test_diagnostic_literals_do_not_describe_generated_code(self):
        self.writer.write_text(
            'throw new InvalidOperationException(\n    $"invalid {name}" +\n    $" at {address}");\n'
            'throw new ArgumentException($"unknown {value}");\n', encoding="utf-8")
        self.assertEqual(list(sites(self.writer)), [])

    def test_inline_condition_needs_branch_evidence(self):
        measured = self.measured('<line number="3" hits="1"/>')
        self.assertEqual(audit(self.inventory, measured)["missing"], 3)

    def test_single_line_alternatives_need_both_cases(self):
        measured = self.measured('<line number="1" hits="10" condition-coverage="50% (1/2)"/>')
        for source in ('return signed ? "int" : "unsigned";', 'return known ? value : $"wrap({value})";',
                       'return known ? $"wrap({value})" : value;', 'return known ? $"cast({value})" : null;'):
            with self.subTest(source=source):
                self.assertEqual(audit({(self.writer.name, 1): source}, measured)["status"], "fail")

    def test_empty_evidence_is_not_coverage(self):
        with self.assertRaises(ValueError):
            self.measured("")
        with self.assertRaises(ValueError):
            audit({}, {})

    def test_property_patterns_are_not_cxx_output(self):
        self.writer.write_text(
            'case IrBinary { Op: "add" or "sub" } bin:\n'
            'if (value is not { Kind: "register" }) continue;\n'
            'return test ? name : "fallback";\n', encoding="utf-8")
        self.assertEqual(list(sites(self.writer)), [(3, 'return test ? name : "fallback";')])

    def test_multiline_alternatives_need_complete_evidence_at_the_opening_statement(self):
        for opening, end in (("sb.AppendLine(toPaired", ");"), ("var conversion = toPaired", ";")):
            with self.subTest(opening=opening):
                self.writer.write_text(
                    f'{opening}\n    ? $"Pack({{value}})"\n    : $"Unpack({{value}})"{end}\n', encoding="utf-8")
                origins = {}
                expected = {(self.writer.name, line): text for line, text in sites(self.writer, origins)}
                measured = self.measured(
                    '<line number="1" hits="8" condition-coverage="50% (1/2)"/>'
                    '<line number="2" hits="8"/><line number="3" hits="8"/>')
                self.assertEqual(audit(expected, measured, origins)["missing"], len(expected))
                measured[self.writer.name, 1] = (8, None)
                self.assertEqual(audit(expected, measured, origins)["status"], "fail")
                measured[self.writer.name, 1] = (8, True)
                self.assertEqual(audit(expected, measured, origins)["status"], "pass")
                measured[self.writer.name, 2] = (8, False)
                self.assertEqual(audit(expected, measured, origins)["status"], "fail")

    def test_initializer_condition_uses_the_collection_sequence_point(self):
        self.writer.write_text('var args = new List<string>\n{\n    result ? "nullptr" : "&" + value\n};',
                               encoding="utf-8")
        origins = {}
        expected = {(self.writer.name, line): text for line, text in sites(self.writer, origins)}
        measured = {(self.writer.name, 1): (5, False), (self.writer.name, 3): (5, None)}
        self.assertEqual(audit(expected, measured, origins)["missing"], 1)
        measured[self.writer.name, 1] = (5, True)
        self.assertEqual(audit(expected, measured, origins)["status"], "pass")

    def test_multiline_literal_and_calculated_value_use_the_same_branch_evidence(self):
        for yes, no in (('$"ctx->fpr[{index}].d"', 'resident.FprScalar(index)'),
                        ('names[index]', '"r" + index.ToString()'), ('value', '$"({value})"')):
            with self.subTest(yes=yes, no=no):
                self.writer.write_text(f'var source = useFirst\n    ? {yes}\n    : {no};', encoding="utf-8")
                origins = {}
                expected = {(self.writer.name, line): text for line, text in sites(self.writer, origins)}
                self.assertTrue(expected)
                measured = self.measured(
                    '<line number="1" hits="8" condition-coverage="50% (1/2)"/>'
                    '<line number="2" hits="8"/><line number="3" hits="8"/>')
                self.assertEqual(audit(expected, measured, origins)["missing"], len(expected))
                measured[self.writer.name, 1] = (8, None)
                self.assertEqual(audit(expected, measured, origins)["status"], "fail")
                measured[self.writer.name, 1] = (8, True)
                self.assertEqual(audit(expected, measured, origins)["status"], "pass")

    def test_cached_context_name_is_an_emitted_alternative(self):
        self.writer.write_text(
            'return residency is null ? CtxFprScalarName(i) : residency.FprScalar(i);\n'
            'return resident ? residency.Gpr(i) : CtxGprName(i);\n'
            'return residency?.FprScalar(i) ?? CtxFprScalarName(i);\n', encoding="utf-8")
        expected = {(self.writer.name, line): text for line, text in sites(self.writer)}
        self.assertEqual(len(expected), 3)
        for branches in (False, None, True):
            measured = {key: (3, branches) for key in expected}
            self.assertEqual(audit(expected, measured)["status"], "pass" if branches else "fail")

    def test_only_real_manifest_records_prove_each_body_pointer_alternative(self):
        root = self.writer.parent
        for path, symbol, suffix in ((root / "build_shards", "func_80004000", ", MKW_TRANSLATED_BODY_POINTER(func_80004000)"),
                                     (root / "public_entry/shards", "func_80520400", "")):
            path.mkdir(parents=True)
            (path / "fastgen.tsv").write_text("fastgen\t1\nbase\tregistration\treg.cpp\t1\nbase\tdispatch\tind.cpp\t1\n",
                                             encoding="utf-8")
            for name in ("reg.cpp", "ind.cpp"):
                (path / name).write_text(f"    {{0x{symbol[5:]}u, &{symbol}, false{suffix}}},\n", encoding="utf-8")
        self.assertTrue(all(table_forms(root).values()))
        (root / "public_entry/shards/reg.cpp").write_text(
            "{0x80520400u, &func_80520400, false, MKW_TRANSLATED_BODY_POINTER(func_80520400)},\n", encoding="utf-8")
        (root / "build_shards/ind.cpp").write_text("// MKW_TRANSLATED_BODY_POINTER(func_80004000)", encoding="utf-8")
        self.assertEqual({key for key, value in table_forms(root).items() if not value},
                         {"public registration record", "body dispatch record"})

    def test_registration_and_dispatch_fragments_require_both_branches(self):
        shard = self.writer.with_name(SHARDS)
        shard.write_text(
            'source.AppendLine("records");\n'
            'var kind = mod ? "Mod" : "Base";\n'
            'var body = record.HasTranslatedBody ? $", MKW_TRANSLATED_BODY_POINTER({record.Symbol})" : string.Empty;\n'
            'var dispatch = hasBody\n'
            '    ? $", MKW_TRANSLATED_BODY_POINTER({symbol})"\n'
            '    : string.Empty;\n'
            'source.AppendLine($"{body}{dispatch}");\n'
            'WriteIfChanged(path, source.ToString());\n'
            'var file = $"{path}/unrelated.json";\n', encoding="utf-8")
        origins = {}
        expected = {(shard.name, line): text for line, text in sites(shard, origins)}
        self.assertEqual({n for _, n in expected}, {1, 2, 3, 5, 6, 7})
        measured = {(shard.name, n): (3, n in (2, 3, 4) or None) for n in range(1, 8)}
        self.assertEqual(audit(expected, measured, origins)["status"], "pass")
        for n in (2, 3, 4):
            for branch in (False, None):
                changed = measured | {(shard.name, n): (3, branch)}
                self.assertEqual(audit(expected, changed, origins)["status"], "fail")

    def test_real_inventory_includes_each_helper_rewrite_and_local_formatter_arm(self):
        expected = inventory(CORE)
        rewrites = [text for (name, _), text in expected.items() if name.endswith(".LeafRegisterCache.cs")]
        for helper in ("SetCR", "SetCRFloat", "GetCRBit"):
            self.assertTrue(any(f'.Replace("{helper}(ctx,' in text for text in rewrites), helper)
        locals_ = [text for (name, _), text in expected.items() if name == "RepresentationFormatter.cs"]
        for value in ('"void"', '"int32_t"', '"uint32_t"', '"int64_t"', '"uint64_t"', '"float"', '"double"',
                      'string.Empty', '"0.0f"', '"0.0"', '"0"'):
            self.assertTrue(any(f"return {value};" in text for text in locals_), value)
        self.assertEqual(sum("MKW_TRANSLATED_BODY_POINTER(" in text for (name, _), text in expected.items()
                             if name == SHARDS), 2)

    def test_recorded_partial_branch_always_fails(self):
        expected = {(self.writer.name, 1): "sb.Append(valid || ch == '_' ? ch : '_');"}
        measured = self.measured('<line number="1" hits="11" condition-coverage="75% (3/4)"/>')
        self.assertEqual(audit(expected, measured)["missing"], 1)

    def test_nested_ternary_requires_its_own_statement_to_have_full_branches(self):
        self.writer.write_text(
            'var s = hoisted\n'
            '    ? "hoisted"\n'
            '    : stack ? "stack" : "ordinary";\n', encoding="utf-8")
        origins = {}
        expected = {(self.writer.name, line): text for line, text in sites(self.writer, origins)}
        measured = self.measured(
            '<line number="1" hits="3" condition-coverage="75% (3/4)"/>'
            '<line number="2" hits="3"/><line number="3" hits="3"/>')
        self.assertEqual(audit(expected, measured, origins)["status"], "fail")
        measured[self.writer.name, 1] = (4, True)
        self.assertEqual(audit(expected, measured, origins)["status"], "pass")
        measured[self.writer.name, 3] = (0, None)
        self.assertEqual(audit(expected, measured, origins)["status"], "fail")

    def test_multiline_switch_arms_use_the_output_line(self):
        self.writer.write_text(
            '"add" or "add_fast" =>\n'
            '    $"Add({left}, {right})",\n'
            'return valid?name:"fallback";\n', encoding="utf-8")
        expected = {(self.writer.name, line): text for line, text in sites(self.writer)}
        self.assertEqual({line for _, line in expected}, {2, 3})
        measured = self.measured(
            '<line number="1" hits="1"/>'
            '<line number="3" hits="2" condition-coverage="100% (2/2)"/>')
        self.assertEqual(audit(expected, measured)["missing"], 1)


if __name__ == "__main__":
    unittest.main()
