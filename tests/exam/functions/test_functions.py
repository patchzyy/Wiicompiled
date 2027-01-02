"""what the function test concludes from results, without a compiler or a game."""
import errno
import os
import re
import struct
import sys
import tempfile
import unittest
from collections import Counter
from pathlib import Path
from types import SimpleNamespace
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
sys.path.insert(0, str(Path(__file__).resolve().parent))

import calls
import complete
import diagnose
import image
import mutate
import places
import registry
import run
from common import Failed, NotRun, sha256
from compare import Results, Verdict, exercised, judge, parse
from hints import Hints, read_hints
from manifest import chunks, read_manifest

ROWS = ["shared\tfunction\ta.cpp\tfunc_80001000", "shared\talias\ta.cpp\tStart", "shared\tvariant\ta.cpp\tfunc_80001000__v",
        "base\tfunction\tb.cpp\tfunc_80002000", "mod\tfunction\tc.cpp\tfunc_80002000", "shared\tregistration\tr.cpp\t2",
        "shared\tdispatch\td.cpp\t2", "shared\tdsp\tdsp_programs.cpp\t0", "shared\tdsp\tdsp_programs.cpp\t1"]


class ObjectCacheTests(unittest.TestCase):
    def test_cross_volume_copy_only_publishes_a_complete_object(self):
        with tempfile.TemporaryDirectory() as folder:
            made, cache = Path(folder) / "result.o", Path(folder) / "cache"
            cache.mkdir()
            stored = cache / "hash.o"
            made.write_bytes(b"new")
            stored.write_bytes(b"prior")
            replace = os.replace

            def separate_volumes(src, dst):
                if src == made:
                    raise OSError(errno.EXDEV, "different volumes")
                self.assertTrue(src.is_relative_to(cache))
                self.assertEqual(stored.read_bytes(), b"prior")
                self.assertEqual(src.read_bytes(), b"new")
                replace(src, dst)

            with mock.patch.object(image.os, "replace", side_effect=separate_volumes):
                with mock.patch.object(image.shutil, "copyfile", side_effect=OSError(errno.ENOSPC, "full")):
                    with self.assertRaises(OSError):
                        image.cache_object(made, stored)
                self.assertEqual(stored.read_bytes(), b"prior")
                self.assertEqual(made.read_bytes(), b"new")
                image.cache_object(made, stored)
            self.assertFalse(made.exists())
            self.assertEqual(stored.read_bytes(), b"new")
            self.assertEqual(list(cache.iterdir()), [stored])


def trial(outcome="returned", events=2, digest="0" * 16):
    return outcome, events, digest


class TranslationSymbols(unittest.TestCase):
    def test_disabled_native_keeps_registry_address_but_not_a_direct_binding(self):
        with tempfile.TemporaryDirectory() as tmp:
            generated = Path(tmp)
            target = generated / "out"
            target.mkdir()
            name = "guest_symbols_translated.inc"
            symbols = "GUEST_SYMBOL(GXBegin, 0x80001000u)\nGUEST_SYMBOL(GXEnd, 0x80002000u)\n"
            for header in (name, "guest_symbols.inc"):
                (generated / header).write_text(symbols, encoding="utf-8")
            (generated / "disabled_natives.txt").write_text("0x80001000\n", encoding="utf-8")
            image.prepare_symbols(generated, target)
            translated = (target / name).read_text(encoding="utf-8")
            self.assertNotIn("0x80001000", translated)
            self.assertIn("GUEST_SYMBOL(GXEnd, 0x80002000u)", translated)
            self.assertEqual(symbols, (target / "guest_symbols.inc").read_text(encoding="utf-8"))


    def test_missing_symbols_have_one_address(self):
        """a seeded call to 0xF0000000 was CreatePath for clang's version and something else for the runtime."""
        runtime = "GUEST_SYMBOL(AIGet, 0xF0000000u)\nGUEST_SYMBOL(A::Path, 0xF00E0000u)\nGUEST_SYMBOL(GXEnd, 0x80002000u)\n"
        text = "// list\nGUEST_SYMBOL(A::Path, 0xF0000000u)\nGUEST_SYMBOL(GXEnd, 0x80002000u)\n"
        self.assertEqual(image.one_missing_address(text, runtime), text.replace("0xF0000000", "0xF00E0000"))
        for wrong in ("", runtime.replace("0xF00E0000", "0x80003000")):
            with self.assertRaises(NotRun):
                image.one_missing_address(text, wrong)


class Judge(unittest.TestCase):
    good = [trial()] * 8

    def state(self, reference, candidate, final=False):
        return judge(reference, candidate, 8, final).state

    def test_equal(self):
        self.assertEqual(self.state(self.good, self.good), "equal")
        some = [trial()] * 3 + [trial("timeout")] * 5
        self.assertEqual(self.state(some, some), "equal")

    def test_different(self):
        for wrong in (trial(digest="1" * 16), trial(events=3), trial("unwound"), trial("crash"), trial("host-state")):
            for at in (0, 7):
                other = [*self.good[:at], wrong] + ([] if wrong[0] == "crash" else self.good[at + 1:])
                self.assertEqual(self.state(self.good, other), "different", wrong)
        # one difference outweighs everything that couldn't be compared
        slow = [trial("timeout")] * 7
        self.assertEqual(self.state([*slow, trial()], [*slow, trial(digest="1" * 16)]), "different")
        both = [trial("host-state")] * 8
        self.assertEqual(self.state(both, both), "different")

    def test_unfinished(self):
        for outcome in ("timeout", "pages", "limit", "fatal"):
            results = [trial()] * 2 + [trial(outcome)] * 6
            self.assertEqual(self.state(results, results), "unfinished")
        crashed = [trial(), trial("crash")]
        self.assertEqual(self.state(crashed, crashed), "unfinished")

    def test_only_one_ran_out_of_time(self):
        slow = [*self.good[:7], trial("timeout")]
        self.assertEqual(self.state(self.good, slow), "again")
        self.assertEqual(self.state(slow, self.good), "again")
        self.assertEqual(self.state(self.good, slow, True), "different")

    def test_missing_trials(self):
        for reference, candidate in ((self.good, self.good[:7]), (self.good[:7], self.good), ([], [])):
            with self.assertRaises(NotRun):
                self.state(reference, candidate)


    def test_ways(self):
        self.assertEqual(judge(self.good, self.good, 8).ways, {0, 1, 2, 3})
        # the public entry never got to an end
        some = [trial("timeout") if number % 4 == 3 else trial() for number in range(8)]
        verdict = judge(some, some, 8)
        self.assertEqual((verdict.state, verdict.ways, verdict.ends), ("equal", {0, 1, 2}, {"returned": 6, "timeout": 2}))
        self.assertEqual(verdict.finished, {0, 1, 2, 4, 5, 6})


class Complete(unittest.TestCase):
    """one thing wrong at a time."""
    every = frozenset(range(4))

    def gaps(self, profile_mod=None, **changes):
        good = Verdict("equal", "", self.every, Counter(returned=32))
        forms = calls.FORMS if profile_mod is None else calls.MOD_FORMS
        arguments = {"verdicts": {"a": {"cold": good, "published": good}}, "trials": 32, "expected": {}, "variants": ["v"],
                     "reached": {"cold": {"v": "f0"}, "published": {"v": "f0"}}, "unproven": [],
                     "forms": {" ".join(form): 1 for form in forms},
                     "mod_functions": profile_mod, "hints": {}}
        return complete.gaps(**{**arguments, **changes})

    def test_nothing_open(self):
        self.assertEqual(self.gaps(), [])
        self.assertEqual(self.gaps(1), [])

    def test_functions(self):
        good = Verdict("equal", "", self.every, Counter(returned=32))
        for verdict in (Verdict("equal", "", frozenset({0, 1, 2}), Counter(returned=24, timeout=8)), Verdict("different", "x"),
                        Verdict("unfinished", "", frozenset({0}), Counter(returned=1, fatal=31)),
                        Verdict("unfinished", "", frozenset(), Counter(fatal=32))):
            # one of the two flavours is enough
            self.assertEqual(len(self.gaps(verdicts={"a": {"cold": good, "published": verdict}})), 1)

    def test_expected_ends(self):
        stopped = Verdict("unfinished", "", frozenset(), Counter(fatal=32))
        sometimes = Verdict("equal", "", self.every, Counter(fatal=8, returned=24))
        wrong = Verdict("different", "x")
        for verdict, count in ((stopped, 0), (sometimes, 1), (wrong, 1)):
            self.assertEqual(len(self.gaps(verdicts={"a": {"cold": verdict}}, expected={"a": "fatal"})), count)
        self.assertEqual(len(self.gaps(verdicts={"a": {"cold": stopped}}, expected={"a": "limit"})), 1)

    def test_everything_else(self):
        self.assertEqual(len(self.gaps(reached={"cold": {"v": "f0"}, "published": {}})), 1)
        self.assertEqual(len(self.gaps(unproven=["add"])), 1)
        self.assertEqual(len(self.gaps(0)), 1)
        for form in calls.MOD_FORMS:
            forms = {" ".join(other): 1 for other in calls.MOD_FORMS if other != form}
            self.assertEqual(len(self.gaps(1, forms=forms)), 1)
        self.assertEqual(len(complete.untried({})), len(mutate.MISTAKES))
        for kind in mutate.MISTAKES:
            made = {other: {"made": int(other != kind)} for other in mutate.MISTAKES}
            self.assertEqual(len(complete.untried(made)), 1)

    def test_guards(self):
        hints = {"a": Hints({2: [0x40004]})}
        for finished, count in ((range(32), 0), (range(4), 1), (range(4, 8), 1), ((), 1)):
            verdict = Verdict("equal", "", self.every, Counter(returned=32), frozenset(finished))
            self.assertEqual(len(self.gaps(verdicts={"a": {"cold": verdict}}, hints=hints)), count)

    def test_unreachable_variants(self):
        functions = [SimpleNamespace(name=name, variants=[f"{name}_statefree", f"{name}_gqr_impl_true"]) for name in "ab"]
        rows = ["x\t0\tstatefree\t0x80001000\tnever", "x\t1\tstatefree\t0x80002000\tnever",
                "y\t0\tstatefree\t0x80002000\truntime", "y\t1\tstatic\t0x80001000\tbody"]
        routes = calls.state_free_routes("\n".join(rows) + "\n")
        addresses = {"a": 0x80001000, "b": 0x80002000}
        self.assertEqual(complete.unreachable(functions, addresses, routes, {"a_statefree", "b_statefree"}), {"a_statefree"})
        # one that only the mod has never runs anywhere, and without a call nobody knows why it doesn't
        self.assertEqual(complete.unreachable(functions, addresses, routes, set()), set())
        self.assertEqual(complete.unreachable(functions, addresses, {}, {"a_statefree"}), set())

    def test_forms_are_fastgens(self):
        # a new one has to be added to the exam too
        source = (image.REPO / "fastgen/src/calls_reader.h").read_text(encoding="utf-8")
        found = re.findall(r'site\((?:\w+ \? )?"(\w+)"(?: : "(\w+)")?,', source)
        self.assertEqual({name for names in found for name in names if name}, calls.CONSTRUCTS)
        table = re.search(r"names\[\] = \{(.*?)\};", (image.REPO / "fastgen/src/calls.h").read_text(encoding="utf-8"), re.S)
        self.assertEqual(set(re.findall(r'"(\w+)"', table[1])) - {"helper"}, calls.ROUTES)
        self.assertLessEqual(calls.MOD_FORMS, {(a, b) for a in calls.CONSTRUCTS for b in calls.ROUTES})


class HintsOfFunctions(unittest.TestCase):
    def test_read(self):
        text = """    const bool gqr_entry_2_00040004 = ctx->gqr[2u] == 0x00040004u;
    if (ctx->gqr[2u] == 0x00050005u && ctx->gqr[0u] == 0x00000000u)
    if ((static_cast<int32_t>(r0) == static_cast<int32_t>(4660))) {
        SetCRResident(cr, xer, 0, static_cast<int32_t>(r0), static_cast<int32_t>(-4660));
    if ((static_cast<uint32_t>(r3) < static_cast<uint32_t>(0x1000u))) {
    if ((static_cast<int32_t>(r0) != static_cast<int32_t>(5))) {
    r4 = PpcRotl32Inline(static_cast<uint32_t>(r3), static_cast<uint32_t>(29));
"""
        functions = [SimpleNamespace(name="a", variants=[]), SimpleNamespace(name="b", variants=["b_statefree"])]
        hints = read_hints(functions, [text, ""])
        self.assertEqual(hints["a"].guards, {2: [0x40004, 0x50005], 0: [0]})
        self.assertEqual(hints["a"].words, [4660, 0xFFFFEDCC, 0x1000])
        self.assertEqual((hints["b"], hints["b"].table()), (Hints(), [0, 0]))
        # what runs inside its caller counts there too
        hints = read_hints(functions, ["    b_statefree(ctx->gqr[2]);", "    const bool x = native_gqr2 == 0x00040004u;"])
        self.assertEqual(hints["a"].guards, {2: [0x40004]})

    def test_rounds(self):
        for guards in ({0: [0]}, {2: [0x40004]}, {0: [0], 6: [0x3D043D04]}, {3: [0, 0x50007]}, {5: [1, 2, 3, 4]}):
            hints = Hints(guards, [7])
            rounds = hints.rounds()
            self.assertEqual((len(rounds), hints.untried(range(32))), (8, []))
            right = [all(row[i] in guards[i] for i in guards) for row in rounds]
            # the eight trials of a game have both, and so has each way main.cpp fills ctr
            self.assertEqual(right[:2], [True, False])
            self.assertEqual([sum(right[odd::2]) for odd in (0, 1)], [2, 2])
            self.assertEqual(len(hints.table()), 2 + 8 * len(guards) + 1)
        self.assertEqual(Hints({5: [1, 2, 3, 4, 5]}).untried(range(32)), [(5, 5)])
        self.assertEqual(Hints({2: [4]}).untried(()), [(2, 4), (2, None)])
        self.assertEqual((Hints().rounds(), Hints().untried(())), ([], []))

    def test_main_reads_the_same_table(self):
        source = (image.HERE / "main.cpp").read_text(encoding="utf-8")
        self.assertIn("hints->data + trial / 4 % 8 * count", source)
        self.assertIn("hints->data + __builtin_popcount(hints->quantized) * 8", source)


class Registry(unittest.TestCase):
    source = """// PPC_NATIVE_OVERRIDE(Commented, out, void, (), ());
PPC_NATIVE_OVERRIDE(OSGet, OS__Get, int32_t, (), ());
PPC_NATIVE_OVERRIDE_VOID(GXSet, GX__Set,
    (uint32_t a, float b), (a, b));
static void Run_HLE(CpuContext* ctx)
{
}
REGISTER_NATIVE_WRAPPER_AS(EGG::Run+0x4, Run_HLE);
REGISTER_TRANSLATED_FUNCTION(PPCRun, Run_HLE);
"""

    def test_read(self):
        read = [(r.symbol, r.name, r.translated, r.result, r.parameters) for r in registry.read_registrations(self.source)]
        self.assertEqual(read, [
            ("OSGet", "OS__Get", False, "int32_t", ()), ("GXSet", "GX__Set", False, "void", ("uint32_t", "float")),
            ("EGG::Run+0x4", "Run_HLE", False, "void", ("CpuContext*",)), ("PPCRun", "Run_HLE", True, "void", ("CpuContext*",))])

    def test_refused(self):
        for text in ("PPC_NATIVE_OVERRIDE(A, b, void);", "REGISTER_NATIVE_FUNCTION(A, b);",
                     "PPC_NATIVE_OVERRIDE(A, b, void, (CpuContext* c, int d), (c, d));"):
            with self.subTest(text=text), self.assertRaises(NotRun):
                registry.read_registrations(text)
        with self.assertRaises(NotRun):
            registry.stand_ins(registry.read_registrations(self.source), {"OSGet"}, [], [])

    def test_stand_ins(self):
        text = registry.stand_ins(registry.read_registrations(self.source), {"OSGet", "GXSet", "EGG::Run+0x4", "PPCRun"},
                                  [("GXSet", 0x80001000)], [0x80002000])
        for line in ('int32_t native0() { return Exam::Native<int32_t>("OS__Get"); }', "REGISTER_NATIVE_FUNCTION(OSGet, native0);",
                     'void native1(uint32_t a0, float a1) { return Exam::Native<void>("GX__Set", a0, a1); }',
                     'void native2(CpuContext* context) { Exam::NativeContext("Run_HLE", context); }',
                     "REGISTER_TRANSLATED_FUNCTION(PPCRun, native3);", '        {"GXSet", 0x80001000u},', "    case 0x80002000u:"):
            self.assertIn(line, text.split("\n"))

    def test_every_registration_of_the_runtime(self):
        macro = re.compile(r"^\s*(?:PPC_NATIVE_OVERRIDE(?:_VOID)?|REGISTER_\w+)\s*\(", re.M)
        files = [path.read_text(encoding="utf-8") for path in registry.sources(image.RUNTIME, "RMC")]
        self.assertEqual(sum(len(registry.read_registrations(text)) for text in files),
                         sum(len(macro.findall(text)) for text in files))

    def test_game_data(self):
        def data(copies, disabled, form=1):
            tables = struct.pack("<2I", 96, 0x80001000)[:8 * copies] + struct.pack("<2I", 0x80002000, 0)[:8]
            words = [0, 0, 0, 0, form, 100] + [0] * 6 + [80, copies, 0, 0, 80 + 8 * copies, disabled]
            return b"TESP01\0\0" + struct.pack("<18I", *words) + tables.ljust(16, b"\0") + b"GX\0\0"
        self.assertEqual(registry.read_game(data(1, 1)), ("TESP01", [("GX", 0x80001000)], [0x80002000]))
        self.assertEqual(registry.read_game(data(0, 0)), ("TESP01", [], []))
        for wrong in (data(1, 1)[:-1], data(1, 1, 2), data(1, 50), b""):
            with self.assertRaises(NotRun):
                registry.read_game(wrong)


class Parse(unittest.TestCase):
    text = f"> f1\n0 returned 2 {'0' * 16}\nv 7\n> f2\n0 limit 48 {'1' * 16}\nend\n"

    def test_complete(self):
        results = Results()
        self.assertIsNone(parse(self.text, results, True))
        self.assertEqual(results.items, {"f1": [trial()], "f2": [trial("limit", 48, "1" * 16)]})
        self.assertEqual(results.variants, {"f1": {0: [7]}})

    def test_cut_off(self):
        for text in ("", self.text[:-1], self.text[:-4], self.text[:30]):
            with self.assertRaises(NotRun):
                parse(text, Results(), True)
        # after a crash that is expected, and says where it was
        results = Results()
        self.assertEqual(parse(self.text[:-6], results, False), "f2")
        self.assertEqual(results.items["f2"], [])

    def test_nonsense(self):
        for text in (self.text + "more\n", self.text.replace("returned", "passed"), self.text.replace("> f2", "> f1"),
                     self.text.replace("0 limit", "1 limit"), f"0 returned 2 {'0' * 16}\nend\n"):
            with self.assertRaises(NotRun):
                parse(text, Results(), True)


class Folder(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.folder = Path(folder.name)


class Manifests(Folder):
    def read(self, rows, profile="base", header="fastgen\t1"):
        path = self.folder / "fastgen.tsv"
        path.write_text("\n".join([header, *rows]) + "\n", encoding="utf-8")
        return read_manifest(path, profile)

    def test_profiles(self):
        base, mod = self.read(ROWS), self.read(ROWS, "mod")
        self.assertEqual([f.path for f in base.functions], ["a.cpp", "b.cpp"])
        self.assertEqual([f.path for f in mod.functions], ["a.cpp", "c.cpp"])
        self.assertEqual((base.functions[0].aliases, base.functions[0].variants), (["Start"], ["func_80001000__v"]))
        self.assertEqual((base.programs, len(base.rows)), (2, 8))

    def test_refused(self):
        for rows in ([], ROWS[2:], ROWS[:5] + ROWS[6:], ROWS[:-2], [*ROWS[:-1], ROWS[-1][:-1] + "2"], [*ROWS, ROWS[3]],
                     [*ROWS, ROWS[5]], [*ROWS, "shared\tother\ta.cpp\tb"], [*ROWS, "shared\tfunction\ta.cpp"]):
            with self.subTest(rows=rows), self.assertRaises(NotRun):
                self.read(rows)
        with self.assertRaises(NotRun):
            self.read(ROWS, header="fastgen\t2")

    def test_accounting(self):
        manifest = self.read(ROWS)
        builder = SimpleNamespace(manifest=manifest)
        rows = ["\t".join((*row, "fg_0.obj")) for row in manifest.rows]

        def account(lines, objects=frozenset({"fg_0.obj"})):
            path = self.folder / "accounting.tsv"
            path.write_text("\n".join(["fastgen\t1", *lines]) + "\n", encoding="utf-8")
            image.Builder.account(builder, path, set(objects))

        account(rows)
        for lines, objects in ((rows[1:], {"fg_0.obj"}), ([*rows, rows[0]], {"fg_0.obj"}), (rows, {"fg_0.obj", "fg_1.obj"}),
                               ([row.rsplit("\t", 1)[0] for row in rows], {"fg_0.obj"}), ([], set())):
            with self.assertRaises(Failed):
                account(lines, objects)


SHARD = '''#include "a.h"
#line 1 "func_80001000"
extern "C" void MKW_TRANSLATED_BODY_CALL MKW_TRANSLATED_BODY(func_80001000)(CpuContext* MKW_RESTRICT ctx)
{
    r1 = (r1 + -16);
    r3 = (r4 + 8);
    MemoryInline::FlatWrite32D<12>(r1, r3);
    ctx->gpr[3] = r3;
}
#line 1 "func_80002000"
extern "C" void MKW_TRANSLATED_BODY_CALL MKW_TRANSLATED_BODY(func_80002000)(CpuContext* MKW_RESTRICT ctx)
{
    r5 = MemoryInline::FlatRead32D<4>(r3);
}
'''
NAMES = ["func_80001000", "func_80002000"]


class Sources(Folder):
    def test_chunks(self):
        before, bodies = chunks(SHARD)
        self.assertEqual(before + "".join(bodies), SHARD)
        self.assertEqual(len(bodies), 2)
        with self.assertRaises(NotRun):
            chunks("no functions")

    def test_weak_bodies(self):
        self.assertEqual(image.weaken(SHARD, NAMES).count('extern "C" __attribute__((weak)) void'), 2)
        for names in (NAMES[:1], [*NAMES, "func_80003000"]):
            with self.assertRaises(NotRun):
                image.weaken(SHARD, names)

    def test_name_hash(self):
        # the same numbers as NameHash in exam.h
        self.assertEqual(image.name_hash(""), 0xCBF29CE484222325)
        self.assertEqual(image.name_hash("a"), 0xAF63DC4C8601EC8C)

    def test_reference_flags(self):
        setup = image.Setup(*[self.folder] * 2, "v2", *[self.folder] * 3)
        flags = image.reference_flags(setup)
        self.assertIn("-march=x86-64-v2", flags)
        self.assertIn("-DMKW_X86_CPU_PROFILE_V2=1", flags)
        self.assertIn("-ffp-contract=off", flags)

    def test_mistakes(self):
        for kind, line, wrong in (
            ("wrong constant", "    r3 = (r4 + 8);", "    r3 = (r4 + 12);"),
            ("wrong store address", "    MemoryInline::FlatWrite32D<12>(r1, r3);", "    MemoryInline::FlatWrite32D<20>(r1, r3);"),
            ("lost store", "    MemoryInline::FlatWrite32D<12>(r1, r3);", ""),
            ("wrong load width", "    r5 = MemoryInline::FlatRead32D<4>(r3);", "    r5 = MemoryInline::FlatRead16D<4>(r3);"),
            ("lost register", "    ctx->gpr[3] = r3;", "")):
            self.assertEqual(mutate.apply(line, *mutate.MISTAKES[kind]), wrong)
            self.assertIsNone(mutate.apply("    return;", *mutate.MISTAKES[kind]))

    def test_plan(self):
        functions = [SimpleNamespace(name=name) for name in NAMES]
        planned, changed = mutate.plan({"a.cpp": SHARD}, {"a.cpp": functions}, set(NAMES))
        self.assertEqual(set(planned), set(NAMES))
        before, after = chunks(SHARD)[1], chunks(changed["a.cpp"])[1]
        self.assertTrue(all(a != b for a, b in zip(before, after, strict=True)))
        self.assertEqual(mutate.plan({"a.cpp": SHARD}, {"a.cpp": functions}, set()), ({}, {}))

    def test_rare_mistakes_come_first(self):
        # only one function has a guarded call, and every other kind would take it too
        head = SHARD[:SHARD.index("#line")]
        call = "    MKW_STATIC_TRANSLATED_GUARDED_CALL(0x80001000u, a, ctx, 0xC0000000u);\n"
        texts = {"a.cpp": head + "".join(f'#line 1 "f{i}"\n    r3 = (r4 + 8);\n' + (call if i == 7 else "") for i in range(40))}
        sources = {"a.cpp": [SimpleNamespace(name=f"f{i}") for i in range(40)]}
        planned, _ = mutate.plan(texts, sources, {f"f{i}" for i in range(40)})
        self.assertIn(planned["f7"], ("lost guard", "lost call"))
        self.assertEqual(sum(kind == "wrong constant" for kind in planned.values()), mutate.PER_KIND)

    def marked(self, kind, line, after="    return;"):
        """what a marker adds to a small function, and on which side of the line."""
        start, end = f"void f()\n{{\n{line}\n", f"{after}\n}}\n"
        pattern, change = mutate.MISTAKES[kind]
        result = mutate.mark(start + end, mutate.places(start + end, pattern, change)[0], kind, change)
        if result is None:
            return None
        side = "after" if result.startswith(start) else "before"
        if side == "before":
            start, end = "void f()\n{\n", f"{line}\n{end}"
        self.assertTrue(result.startswith(start) and result.endswith(end))
        return " ".join([side, *result[len(start):len(result) - len(end)].split()])

    def test_marker(self):
        for kind, line in (("wrong constant", "    r3 = (r4 + 8);"), ("lost store", "    MemoryInline::FlatWrite32D<12>(r1, r3);"),
                           ("lost call", "    MKW_STATIC_TRANSLATED_CALL(0x80001000u, a, ctx);"),
                           ("flipped branch", "    if ((static_cast<int32_t>(r3) == static_cast<int32_t>(0))) {")):
            self.assertEqual(self.marked(kind, line), f"before {mutate.MARK}")
        # with some values these do the same as the right ones
        for kind, line, side, when in (
                ("lost register", "    ctx->gpr[3] = r3;", "before", "ctx->gpr[3] != r3"),
                ("wrong load width", "    r5 = MemoryInline::FlatRead32D<4>(r5);", "after", "r5 != 0"),
                ("signed for unsigned", "    if ((static_cast<uint32_t>(r3) < static_cast<uint32_t>(170))) {", "before",
                 "(static_cast<uint32_t>(r3) >> 31) != (static_cast<uint32_t>(170) >> 31)"),
                ("wrong float operation", "    f1 = PpcFaddsSingleInline(f2, PpcLoadedSingle{f3});", "before",
                 "PpcBitCastToU32Inline(PpcFaddsSingleInline(f2, PpcLoadedSingle{f3})) != "
                 "PpcBitCastToU32Inline(PpcFsubsSingleInline(f2, PpcLoadedSingle{f3}))")):
            self.assertEqual(self.marked(kind, line), f"{side} if ({when}) {{ {mutate.MARK} }}")

    def test_marker_of_a_shift(self):
        line = "    r0_rot_1 = PpcRotl32Inline(static_cast<uint32_t>(r0), static_cast<uint32_t>(31));"
        before, now = (f"PpcRotl32Inline(static_cast<uint32_t>(r0), static_cast<uint32_t>({n}))" for n in (31, 0))
        # only the bits that are kept count
        for after, when in (("    return;", f"{before} != {now}"), ("    r0 = (r0_rot_2 & -4);", f"{before} != {now}"),
                            ("    r0 = (r0_rot_1 & -4);", f"({before} & -4) != ({now} & -4)")):
            self.assertEqual(self.marked("wrong shift", line, after), f"before if ({when}) {{ {mutate.MARK} }}")

    def test_no_marker(self):
        # an unknown shape, half a statement, and a function that uses the register itself
        self.assertIsNone(self.marked("wrong load width", "    call(r4 = MemoryInline::FlatRead32D<4>(r3));"))
        self.assertIsNone(self.marked("wrong constant", "    if (a)\n    r3 = (r4 + 8);"))
        self.assertIsNone(self.marked("wrong constant", "    r3 = (r4 + 8);", "    ctx->hid1 = r3;"))

    def test_marker_is_compared(self):
        text = (Path(run.__file__).parent / "main.cpp").read_text(encoding="utf-8")
        self.assertNotIn(re.search(rf"context\.{mutate.MARKED} = (0x\w+);", text)[1], mutate.MARK)
        self.assertIn("result.Add(&context, sizeof(context));", text)

    @staticmethod
    def many(body, number):
        """texts, sources and names of functions with the same lines."""
        names = [f"f{i}" for i in range(number)]
        text = SHARD[:SHARD.index("#line")] + "".join(f'#line 1 "{name}"\n{{\n{body}}}\n' for name in names)
        return {"a.cpp": text}, {"a.cpp": [SimpleNamespace(name=name) for name in names]}, set(names)

    def test_mistakes_go_where_they_matter(self):
        texts, sources, names = self.many("    r1 = (r1 + 8);\n    r3 = (r4 + 16);\n    r5 = (r4 + 32);\n", 40)
        rounds = []

        def reached(wanted, changed):
            # the last place never runs, the one before it does in every other function
            rounds.append(wanted)
            bodies = {f"f{i}": body for i, body in enumerate(chunks(changed["a.cpp"])[1])}
            self.assertEqual({name for name in names if mutate.MARK in bodies[name]}, set(wanted))
            return [name for name in wanted if int(name[1:]) % 2 == 0 and f"{mutate.MARK}\n    r3 =" in bodies[name]]
        known = mutate.look(texts, sources, names, reached)
        self.assertEqual(known["wrong constant"], {f"f{i}": 1 for i in range(0, 40, 2)})
        self.assertEqual(len(rounds), 2)
        planned, changed = mutate.plan(texts, sources, names, known=known)
        self.assertEqual(len(planned), mutate.PER_KIND)
        self.assertLessEqual(set(planned), set(known["wrong constant"]))
        for name in planned:
            self.assertIn("    r3 = (r4 + 20);\n    r5 = (r4 + 32);\n", chunks(changed["a.cpp"])[1][int(name[1:])])

    def test_as_many_mistakes_as_without_looking(self):
        texts, sources, names = self.many("    r1 = (r1 + 8);\n    ctx->gpr[3] = r3;\n"
                                          "    MKW_STATIC_TRANSLATED_GUARDED_CALL(0x80001000u, a, ctx, 0xC0000000u);\n", 30)
        before = Counter(mutate.plan(texts, sources, names)[0].values())
        for share in (0, 3, 100):
            known = mutate.look(texts, sources, names, lambda wanted, _: wanted[:share])
            planned, _ = mutate.plan(texts, sources, names, known=known)
            self.assertEqual(Counter(planned.values()), before)
            for kind, found in known.items():
                # another place is only taken when there are no more of these
                free = [name for name in found if planned.get(name, kind) == kind]
                self.assertGreaterEqual(sum(planned.get(name) == kind for name in found), min(mutate.PER_KIND, len(free)))

    def test_looking_ends(self):
        for body, rounds in (("    r3 = (r4 + 8);\n" * 9, mutate.ROUNDS), ("    r3 = (r4 + 8);\n", 1), ("    return;\n", 0)):
            reached = mock.Mock(return_value=[])
            self.assertEqual(mutate.look(*self.many(body, 2), reached), {kind: {} for kind in mutate.MISTAKES})
            self.assertEqual(reached.call_count, rounds)

    def test_state_free_versions_are_left_alone(self):
        other = 'extern "C" MKW_PPC_NO_INLINE Result MKW_STATE_FREE_CALL f0_statefree(uint32_t r4)\n{\n    r5 = (r4 + 32);\n'
        texts, sources, names = self.many("    r3 = (r4 + 16);\n}\n" + other, 1)
        known = mutate.look(texts, sources, names, lambda wanted, _: wanted)
        self.assertEqual(known["wrong constant"], {"f0": 0})
        _, changed = mutate.plan(texts, sources, names, known=known)
        self.assertEqual(changed["a.cpp"], texts["a.cpp"].replace("(r4 + 16)", "(r4 + 20)"))

    def test_mistakes_in_the_report(self):
        texts, sources, names = self.many("    r3 = (r4 + 8);\n", 20)
        builder, numbers = SimpleNamespace(texts=texts, sources=sources), {name: name for name in names}
        for seen, error in ((9, None), (8, "the test misses 4 of 12 mistakes"), (0, "wrong constant")):
            report, built = {}, []

            def altered(_builder, _runner, _reference, _numbers, name, wanted, _changed):
                built.append(name)
                return set(wanted[:seen] if name == "mistakes" else wanted)
            with mock.patch.object(run, "altered", altered):
                if error:
                    with self.assertRaisesRegex(NotRun, error):
                        run.mistakes(builder, None, None, numbers, names, report)
                else:
                    run.mistakes(builder, None, None, numbers, names, report)
            self.assertEqual(built, ["marks-1", "mistakes"])
            self.assertEqual(report["mistakes"]["wrong constant"], {"made": 12, "ran": 12, "noticed": seen})
            self.assertEqual(len(report["mistakes"]["not noticed"]), 12 - seen)

    def test_write_shards(self):
        source, target = self.folder / "source", self.folder / "target"
        source.mkdir()
        (source / "a.cpp").write_text("a")
        (source / "b.cpp").write_text("b")
        mutate.write_shards(source, target, {"a.cpp": "wrong"})
        self.assertEqual([(target / n).read_text() for n in ("a.cpp", "b.cpp")], ["wrong", "b"])
        self.assertEqual((source / "a.cpp").read_text(), "a")


class Runs(Folder):
    """a program that is told what to write."""

    def chunk(self, *answers):
        answers = iter(answers)

        def program(arguments, **_):
            code, text = next(answers)
            Path(arguments[3]).write_text(text, encoding="ascii")
            if code is None:
                raise run.subprocess.TimeoutExpired(arguments, 1)
            return SimpleNamespace(returncode=code)
        runner = run.Runner(Path(tempfile.mkdtemp(dir=self.folder)) / "runs", 1, 10)
        with mock.patch.object(run.subprocess, "run", program):
            return runner.chunk(self.folder / "program", ["f1", "f2"], "cold", 1)

    one, two = (f"> {name}\n0 returned 2 {'0' * 16}\n" for name in ("f1", "f2"))

    def test_complete(self):
        self.assertEqual(self.chunk((0, self.one + self.two + "end\n")).items, {"f1": [trial()], "f2": [trial()]})

    def test_goes_on_after_a_crash(self):
        results = self.chunk((1, "> f1\n"), (0, self.two + "end\n"))
        self.assertEqual(results.items["f1"][-1][0], "crash")
        self.assertEqual(results.items["f2"], [trial()])

    def test_goes_on_after_a_hang(self):
        results = self.chunk((None, "> f1\n"), (0, self.two + "end\n"))
        self.assertEqual(results.items["f1"][-1][0], "hang")
        self.assertEqual(results.items["f2"], [trial()])

    def test_trouble_outside_of_functions(self):
        """no function gets the blame, and none gets a result out of it."""
        for code in (None, 5):
            for text, said in ((self.one + self.two + "end\n", "all its results were there"), ("", "before its first function"),
                               (self.one, "after the last trial of f1")):
                with self.subTest(code=code, text=text), self.assertRaisesRegex(NotRun, said) as caught:
                    self.chunk((code, text))
                self.assertIn("had to be stopped after" if code is None else "ended with 5", str(caught.exception))

    def test_crash_in_the_last_trial(self):
        """the program names it itself, so it is the function's."""
        results = self.chunk((5, f"> f1\n0 crash 0 {'0' * 16}\n"), (0, self.two + "end\n"))
        self.assertEqual([t[0] for t in results.items["f1"]], ["crash"])

    def test_nobody_leaves_while_suspended(self):
        """windows ends the watchdog first. a thread it has suspended just then would stay forever."""
        traps, memory = ((image.HERE / name).read_text(encoding="utf-8") for name in ("traps.cpp", "memory.cpp"))
        watch = traps[traps.index("void Watch("):traps.index("void Unwatch(")]
        self.assertEqual(traps.count("Interrupt();"), 1)
        self.assertLess(watch.index("lock_guard lock(g_interrupting)"), watch.index("g_deadline.load()"))
        self.assertLess(watch.index("g_deadline.load()"), watch.index("Interrupt();"))
        unwatch = traps[traps.index("void Unwatch("):traps.index("Outcome Run(")]
        self.assertLess(unwatch.index("lock_guard lock(g_interrupting)"), unwatch.index("g_deadline = 0;"))
        after = traps[traps.index("exam_enter(context, address, &after)"):]
        self.assertLess(after.index("Unwatch();"), after.index("CollectPlaces("))
        # the only way out in the middle of a run
        self.assertRegex(memory, r"Traps::Unwatch\(\);\n    std::_Exit\(4\);")
        self.assertEqual(memory.count("_Exit("), 1)

    def test_edges_of_guest_memory(self):
        """trials have pointers like -7. an access there goes on at address 0 in both programs, as in the game, and nothing else may."""
        memory, order = ((image.HERE / name).read_text(encoding="utf-8") for name in ("memory.cpp", "order_memory.cpp"))
        self.assertIn("kAbove = GuestFlat::kFlatWrapsAccess ? kEdge : 0;", memory)
        self.assertIn("kBelow = GuestFlat::kFlatFoldsDisplacement ? kEdge : 0;", memory)
        self.assertIn("return address >= kBase - kBelow && address < kBase + kSize + kAbove;", memory)
        # both look at the same range, and neither asks for the system itself
        self.assertIn('#include "memory.cpp"', order)
        for text in (order, memory[memory.index("uint8_t* Alias("):memory.index("#if defined(_WIN32)\nvoid MapTwice(")]):
            self.assertNotRegex(text, r"kFlat\w+|kAliases|margin|bool InGuest\(uint64_t address\) \{\n")
        # a page is opened and closed in both places, on windows and elsewhere
        for text, name in ((memory, "void SetPresent("), (order, "void SetOpen(")):
            parts = re.findall(rf"{re.escape(name)}.+?\n\}}", text, re.S)
            branches = [branch for part in parts for branch in part.split("#else")]
            self.assertEqual(len(branches), 2)
            for branch, call in zip(branches, ("VirtualProtect(alias, kPageBytes, protection", "mprotect(alias, kPageBytes, protection")):
                self.assertIn(call, branch)
        # every program tries it before its first function
        reserve = memory[memory.index("void Reserve() {"):memory.index("void Begin(")]
        self.assertIn("CheckEdges();", reserve)

    def test_trials_reach_over_the_end(self):
        """these inputs stay, a pointer just below the end is worth trying."""
        memory = (image.HERE / "memory.cpp").read_text(encoding="utf-8")
        for value in ("0u - (value & 7)", "0u - (value & 0x3F)"):
            self.assertIn(value, memory)
        self.assertRegex(memory, r"uint32_t edges\[\] = \{[^}]*\b0xFFFFFFFF\b")

    def test_refused(self):
        for answer in ((0, self.one + "end\n"), (0, self.one), (1, ""), (4, ""), (0, "> f3\nend\n")):
            with self.subTest(answer=answer), self.assertRaises(NotRun):
                self.chunk(answer)

    def test_tables(self):
        first, second = self.folder / "first", self.folder / "second"
        first.write_bytes(b"a\nb\n")
        second.write_bytes(b"a\nb\n")
        run.same_file("tables", first, second)
        for text in (b"a\nc\n", b"a\nb\nc\n", b"a\n"):
            second.write_bytes(text)
            with self.assertRaises(Failed):
                run.same_file("tables", first, second)

    def test_sound(self):
        path = self.folder / "dsp.txt"
        lines = [f"{index} {pc} 1 20 {'0' * 16}" for index in range(2) for pc in range(4096)]

        def check(lines, end="end\n"):
            path.write_text("\n".join(lines) + "\n" + end, encoding="ascii")
            run.sound(path, 2)
        check(lines)
        for wrong in (lines[:-1], lines[:4096], lines[1:] + lines[:1], [*lines[:-1], lines[-1].replace(" 1 20 ", " 0 20 ")]):
            with self.assertRaises(NotRun):
                check(wrong)
        with self.assertRaises(NotRun):
            check(lines, "")

    def test_longer_looks(self):
        """a run that is only slow in one program gets more time, then it counts."""
        slow = [trial("timeout")] * 8
        for ends_at, state, looks in ((8, "equal", [1, 8]), (128, "equal", [1, 8, 128]), (None, "different", [1, 8, 128])):
            seen = []

            def results(program, items, flavour, patience=1):
                if program == "candidate":
                    seen.append(patience)
                    return Results({"f0": [trial()] * 8 if ends_at and patience >= ends_at else slow})
                return Results({"f0": [trial()] * 8})
            runner = SimpleNamespace(trials=8, run=results)
            verdicts, _, _ = run.compare(runner, "reference", "candidate", ["f0"], "cold")
            self.assertEqual((verdicts["f0"].state, seen), (state, looks))

    def test_not_enough_gets_one_more_look(self):
        seen = []

        def results(program, items, flavour, patience=1):
            seen.append(patience)
            return Results({"f0": [trial()] * 4 + [trial("timeout")] * 4})
        run.compare(SimpleNamespace(trials=8, run=results), "a", "b", ["f0"], "cold", lambda item, verdict: False)
        self.assertEqual(seen, [1, 1, 8, 8])

    def test_expected_ends(self):
        path = self.folder / "expected_ends.tsv"
        self.assertEqual(complete.read_expected(path, {"a"}), {})
        path.write_text("a\tfatal\tno function to jump to\n")
        self.assertEqual(complete.read_expected(path, {"a"}), {"a": "fatal"})
        for text in ("b\tfatal\twhy\n", "a\ttimeout\twhy\n", "a\tfatal\n", "a\tfatal\t \n", "a\tfatal\twhy\n" * 2):
            path.write_text(text)
            with self.assertRaises(NotRun):
                complete.read_expected(path, {"a"})

    def check_calls(self, rejects, rows="a\t0\tstatic\t0x1\tbody\n", files=1, said="error: static assertion failed due to x"):
        folder = Path(tempfile.mkdtemp(dir=self.folder))
        for number in range(files):
            (folder / f"checks_{number}.cpp").write_text("static_assert((a) == true);\n")
        (folder / "calls.tsv").write_text(rows)

        def precompile(into, arguments):
            (into / "precompiled.pch").write_bytes(b"")
            return into / "precompiled.pch"
        builder = SimpleNamespace(sources={"a.cpp": []}, include=list, setup=SimpleNamespace(cxx="clang++", out=folder),
                                  precompile=precompile)

        def compiler(command, log, error):
            if rejects(command[-1]):
                log.write_text(said)
                raise error("exited 1")
        with mock.patch.object(calls, "execute", compiler), mock.patch.object(calls, "reference_flags", lambda setup: []):
            return calls.check(builder, folder)

    def test_calls(self):
        def broken(path):
            return path.name == "broken.cpp"
        result = self.check_calls(broken)
        self.assertEqual((result["shards"], result["sites"], result["conditions"], result["wrong"]), (1, 1, 1, []))
        self.assertEqual(result["forms"], {"static body": 1})
        self.assertEqual(len(self.check_calls(lambda path: True)["wrong"]), 1)
        for arguments in ({"rejects": lambda path: False}, {"rejects": broken, "files": 0}, {"rejects": broken, "files": 2},
                          {"rejects": broken, "rows": "a\t0\tnew\t0x1\tbody\n"}, {"rejects": broken, "rows": "a\t0\tstatic\n"},
                          {"rejects": lambda path: True, "said": "error: no such header"}):
            with self.assertRaises(NotRun):
                self.check_calls(**arguments)

    def test_reference_header_is_scoped_to_eligible_shards(self):
        setup = image.Setup(Path("sdk"), self.folder, "v3", Path("clang++"), self.folder, self.folder / "cache")
        setup.cache.mkdir()
        builder = object.__new__(image.Builder)
        builder.setup = setup
        builder.shards = self.folder
        builder.common = self.folder
        symbols = self.folder / "generated"
        symbols.mkdir()
        (symbols / "guest_symbols_translated.inc").touch()
        (self.folder / "dsp_programs.cpp").write_text(image.HEADER + "int dsp;\n")
        builder.texts = {"first.cpp": image.HEADER, "real.cpp": image.SHARD_HEADER,
                         "other.cpp": "#define A 1\n" + image.HEADER}
        builder.sources = dict.fromkeys(builder.texts, ())
        builder.manifest = SimpleNamespace(tables=[])
        commands = {}

        def compile_shard(source, output, arguments):
            commands[source.name] = "-include-pch" in arguments
            output.touch()
            return output

        builder.compile = compile_shard
        builder.link = mock.Mock()
        for use_pch in (True, False):
            with self.subTest(pch=use_pch):
                setup.out = Path(tempfile.mkdtemp(dir=self.folder))
                setup.cache = setup.out
                commands.clear()
                with mock.patch.object(image, "execute", side_effect=lambda cmd, log: log.touch()):
                    builder.reference(use_pch=use_pch)
                self.assertEqual(commands, {"first.cpp": use_pch, "real.cpp": use_pch,
                                            "other.cpp": False, "dsp_programs.cpp": False})

    def precompiled_commands(self, cpu, texts, fails=()):
        """every command of a check, by the name of the file it compiles."""
        out = Path(tempfile.mkdtemp(dir=self.folder))
        objects, commands = out / "objects", {}
        objects.mkdir()
        for name, text in texts.items():
            (objects / name).write_text(text, encoding="utf-8", newline="\n")
        (objects / "calls.tsv").write_text("a\t0\tstatic\t0x1\tbody\n")
        builder = object.__new__(image.Builder)
        builder.setup = image.Setup(Path("sdk"), Path("generated"), cpu, Path("clang++"), out, out / "cache")
        builder.common, builder.sources = out / "common", dict.fromkeys(texts, ())

        def compiler(command, log, error=NotRun):
            command = [Path(part).as_posix() if isinstance(part, Path) else part for part in command]
            source = command[command.index("-x") + 2] if "-x" in command else command[-1]
            name = Path(source).name
            commands[name] = command
            if name in fails:
                log.write_text("error: a header changed")
                raise error("exited 1")
            if name == "broken.cpp":
                log.write_text("error: static assertion failed due to x")
                raise error("exited 1")
            if "-o" in command:
                self.assertEqual(Path(source).read_text(encoding="utf-8"), image.HEADER)
                Path(command[-1]).write_bytes(b"")
            elif "-include-pch" in command:
                self.assertTrue(Path(command[command.index("-include-pch") + 1]).is_file())
        with mock.patch.object(calls, "execute", compiler), mock.patch.object(image, "execute", compiler):
            result = calls.check(builder, objects)
        self.assertEqual(list(out.rglob("*.pch")), [])
        return result, commands

    def test_precompiled_header(self):
        """made with the same flags, and every file that starts with the header uses it, the wrong example too."""
        good = image.HEADER + "static_assert((a) == true);\n"
        for cpu in ("v2", "v3"):
            result, commands = self.precompiled_commands(cpu, {"checks_0.cpp": good, "checks_1.cpp": good})
            self.assertEqual((result["shards"], result["conditions"], result["wrong"]), (2, 2, []))
            self.assertEqual(set(commands), {"precompiled.h", "broken.cpp", "checks_0.cpp", "checks_1.cpp"})
            made = commands.pop("precompiled.h")
            shared = made[:made.index("-x")]
            self.assertIn(f"-march=x86-64-{cpu}", shared)
            self.assertNotIn("-fpch-instantiate-templates", made)
            for command in commands.values():
                self.assertEqual(command[:-4], shared)
                self.assertEqual(command[-4:-1], ["-include-pch", made[-1], "-fsyntax-only"])

    def test_precompiled_header_only_where_it_comes_first(self):
        good = image.HEADER + "static_assert((a) == true);\n"
        _, commands = self.precompiled_commands("v3", {"checks_0.cpp": good, "checks_1.cpp": "#define A 1\n" + good})
        self.assertIn("-include-pch", commands["checks_0.cpp"])
        self.assertNotIn("-include-pch", commands["checks_1.cpp"])

    def test_precompiled_header_that_does_not_fit(self):
        """clang refuses it. that is no opinion about the calls."""
        good = image.HEADER + "static_assert((a) == true);\n"
        for name in ("precompiled.h", "broken.cpp", "checks_0.cpp"):
            with self.subTest(name=name), self.assertRaises(NotRun):
                self.precompiled_commands("v3", {"checks_0.cpp": good}, fails={name})


class Exercised(Folder):
    """kinds only count where their own code ran in a trial that counts."""
    # clz is behind a branch. fadd has a slow path at 96. the return of f became part of a jump
    listed = ("f\tadd\t0 16\nf\tclz\t48\nf\tfadd\t16-96\nf\tret\t\n"
              "f_statefree\tadd\t0\nf_statefree\tmove\t8\n")
    kinds = "add\nclz\nfadd\nmove\nret\n"

    def setUp(self):
        super().setUp()
        self.path = self.folder / "function-kinds.tsv"
        self.path.write_text(self.listed)
        (self.folder / "kinds.txt").write_text(self.kinds)
        self.places = places.read_places(self.path, ["f", "f_statefree"])

    def proven(self, *trials):
        report = {}
        run.kinds(self.folder, self.places, places.credit(self.places, trials), self.folder, report)
        proven = (self.folder / "proven_kinds.txt").read_text().split()
        self.assertEqual(sorted(proven + report["kinds"]["unproven"]), self.kinds.split())
        self.assertEqual((report["kinds"]["used"], report["kinds"]["proven"]), (5, len(proven)))
        for name, file in (("used", "kinds.txt"), ("proven", "proven_kinds.txt")):
            self.assertEqual(report["kinds"][f"{name}_sha256"], sha256(self.folder / file))
        return proven

    def verdict(self, text, reference=None, trials=4):
        results = Results()
        parse(f"> f0\n{text}end\n", results, True)
        found = judge(reference or results.items["f0"], results.items["f0"], trials)
        found.places = results.places.get("f0", {})
        return found

    def test_numbers(self):
        self.assertEqual((self.places["f"].first, self.places["f"].offsets, self.places["f"].slow), (0, [0, 16, 48, 96], {1: [3]}))
        self.assertEqual((self.places["f_statefree"].first, self.places["f_statefree"].offsets), (4, [0, 8]))
        text = "\n".join(places.assembly(self.places))
        again = places.EVERY_RUN
        self.assertIn(f"f_exam_places: .quad f_fast\n    .long 0, 4, 0, {16 | again}, 48, {96 | again}\n", text)
        self.assertIn("f_statefree_exam_places: .quad f_statefree_fast\n    .long 4, 2, 0, 8\n", text)
        self.assertIn("exam_place_count: .quad 6", text)
        self.assertIn("exam_place_count: .quad 0", "\n".join(places.assembly({})))

    def test_branch_never_taken(self):
        """the function ran and was equal, but the only clz is in a part of it that didn't run."""
        line = f"returned 2 {'0' * 16}\n"
        idle = self.verdict(f"0 {line}c 0 1 4 5\n1 {line}2 {line}3 {line}")
        self.assertEqual(idle.state, "equal")
        self.assertEqual(self.proven(*exercised(idle)), ["add", "fadd", "move"])
        taken = self.verdict(f"0 {line}c 0 1 4 5\n1 {line}2 {line}c 2\n3 {line}")
        self.assertEqual(self.proven(*exercised(taken)), ["add", "clz", "fadd", "move"])

    def test_nothing_ran(self):
        self.assertEqual(self.proven(), [])
        line = f"returned 2 {'0' * 16}\n"
        self.assertEqual(exercised(self.verdict("".join(f"{i} {line}" for i in range(4)))), [])

    def test_only_the_slow_path(self):
        self.assertEqual(self.proven([0, 1, 3]), ["add"])
        # in one trial without the slow path the fast result was kept
        self.assertEqual(self.proven([0, 1, 3], [1]), ["add", "fadd"])
        self.assertEqual(self.proven([3]), [])

    def test_variant_proves_only_itself(self):
        self.assertEqual(self.proven([5]), ["move"])

    def test_trials_that_count(self):
        line = f"returned 2 {'0' * 16}\n"
        late = f"0 {line}1 {line}2 {line}3 timeout 2 {'0' * 16}\nc 2\n"
        self.assertEqual(self.verdict(late).state, "equal")
        self.assertEqual(exercised(self.verdict(late)), [])
        # different in the last trial: nothing in this function counts
        other = [trial()] * 3 + [trial(digest="1" * 16)]
        wrong = self.verdict(f"0 {line}c 2\n1 {line}2 {line}3 {line}", other)
        self.assertEqual((wrong.state, exercised(wrong)), ("different", []))
        few = self.verdict(f"0 {line}c 2\n" + "".join(f"{i} limit 2 {'0' * 16}\n" for i in (1, 2, 3)))
        self.assertEqual((few.state, exercised(few)), ("unfinished", []))

    def test_expected_end(self):
        end = self.verdict("".join(f"{i} fatal 1 {'0' * 16}\nc 0 {i}\n" for i in range(4)))
        self.assertEqual(exercised(end), [])
        self.assertEqual(exercised(end, stopped=True), [[0, i] for i in range(4)])

    def test_longer_look_brings_its_own_places(self):
        def results(program, items, flavour, patience=1):
            found = Results({"f0": [trial("timeout" if patience == 1 and program == "b" else "returned")] * 8})
            found.places = {"f0": {0: [patience]}} if program == "b" else {}
            return found
        verdicts, _, _ = run.compare(SimpleNamespace(trials=8, run=results), "a", "b", ["f0"], "cold")
        self.assertEqual(exercised(verdicts["f0"]), [[8]])

    def test_result_files(self):
        line = f"returned 2 {'0' * 16}\n"
        for text in ("c 1\n", f"0 {line}c\n", f"0 {line}c x\n", f"0 {line}c 1\nc 2\n"):
            with self.subTest(text=text), self.assertRaises((NotRun, ValueError)):
                parse(f"> f0\n{text}end\n", Results(), True)

    def test_refused(self):
        for text in ("f\tadd\n", "f\tadd\t-1\n", "f\tadd\t1-\n", "f\tadd\tx\n", "\tadd\t1\n", "g\tadd\t1\n", ""):
            self.path.write_text(text)
            with self.subTest(text=text), self.assertRaises(NotRun):
                places.read_places(self.path, ["f"])
        self.path.write_text(self.listed.replace("fadd", "other"))
        with self.assertRaises(NotRun):
            self.proven([0])


class Diagnose(Folder):
    """two dumps in, the first thing that isn't the same out."""
    call = f"{image.name_hash('func_80001000'):x}"
    names = {call: "func_80001000", ("lookup", "80002000"): "func_80002000"}

    def context(self, **values):
        """the registers as a dump has them, the low half of a float first."""
        words = ["00000000"] * diagnose.CONTEXT_WORDS
        for name, value in values.items():
            if name[0] == "f" and name[1:].isdigit():
                at = 38 + 2 * int(name[1:])
                words[at], words[at + 1] = value[8:], value[:8]
            else:
                words[int(name[1:]) if name[0] == "r" else 32 + diagnose.SPECIAL.index(name)] = value
        return "".join("\n    " + " ".join(words[i:i + 12]) for i in range(0, len(words), 12)) + "\n"

    def dump(self, first="", second="", end="", outcome="returned", digests="111", events=2, memory="", state=""):
        digests = [digit * 16 for digit in digests]
        steps = [f"  call {self.call} -> {digests[0]}\n{first or self.context()}",
                 f"  lookup 80002000 -> {digests[1]}\n{second or self.context()}"]
        return "".join(steps[:events]) + f"end {outcome}, mxcsr 0{end or self.context()}{state}{memory}{digests[2]}\n"

    def explain(self, a, b):
        return diagnose.explain(diagnose.read(a), diagnose.read(b), self.names)

    def test_the_same(self):
        self.assertEqual(self.explain(self.dump(), self.dump()), [])

    def test_registers(self):
        # the order of the words, and only the earliest event
        lines = self.explain(self.dump(digests="122"), self.dump(
            second=self.context(r20="0000001e", cr="20000000", f3="7ff8000000000000"), end=self.context(r1="00000001"), digests="133"))
        self.assertEqual(lines, ["  event 1, lookup func_80002000: registers", "    r20: expected 00000000, actual 0000001e",
                                 "    cr: expected 00000000, actual 20000000",
                                 "    f3: expected 0000000000000000, actual 7ff8000000000000"])
        lines = self.explain(self.dump(digests="112"), self.dump(end=self.context(f31="7ff8000000000000"), digests="113"))
        self.assertEqual(lines, ["  end: registers", "    f31: expected 0000000000000000, actual 7ff8000000000000"])

    def test_two_nans_are_still_different(self):
        lines = self.explain(self.dump(end=self.context(f1="fffffffa0000006d")), self.dump(end=self.context(f1="fffffff90000000b")))
        self.assertEqual(lines[1], "    f1: expected fffffffa0000006d, actual fffffff90000000b (both nan)")
        self.assertFalse(diagnose.nan("7ff0000000000000"))

    def test_memory(self):
        changed = "   @80000004 {} (was 00000000)\n"
        lines = self.explain(self.dump(first=self.context() + changed.format("00000001"), digests="122"),
                             self.dump(first=self.context() + changed.format("00000002"), digests="133"))
        self.assertEqual(lines, ["  event 0, call func_80001000: memory", "    80000004: expected 00000001, actual 00000002"])
        lines = self.explain(self.dump(first=self.context() + changed.format("00000001"), digests="122"), self.dump(digests="133"))
        self.assertEqual(lines[1], "    80000004: expected 00000001, actual not written")
        end = "  memory 80000008 00000005 (first 00000003)\n"
        lines = self.explain(self.dump(memory=end, digests="112"), self.dump(digests="113"))
        self.assertEqual(lines, ["  end: memory", "    80000008: expected 00000005, actual 00000003 as at the start"])

    def test_older_programs(self):
        """they only have the digest of memory at an event. what shows up later is still told."""
        memory = "  memory 80000008 0000000{} (first 00000003)\n"
        lines = self.explain(self.dump(digests="122", memory=memory.format(5)), self.dump(digests="133", memory=memory.format(6)))
        self.assertIn("event 1, lookup func_80002000: memory differs", lines[0])
        self.assertEqual(lines[1:], ["  end: memory", "    80000008: expected 00000005, actual 00000006"])

    def test_events(self):
        other = self.dump().replace("lookup 80002000", "option 0 0000000000000000")
        self.assertEqual(self.explain(other, self.dump()),
                         ["  event 1: expected option 0 (0000000000000000), actual lookup func_80002000"])
        self.assertEqual(self.explain(self.dump(), self.dump(events=1)), ["  event 1: only in expected: lookup func_80002000"])

    def test_ends(self):
        self.assertEqual(self.explain(self.dump(), self.dump(outcome="crash")), ["  end: expected returned, actual crash"])
        cut = self.dump().split("end ")[0]
        self.assertEqual(self.explain(self.dump(), cut), ["  end: expected returned, actual cut off"])
        states = (self.dump(state=f"  state 0 {number}\n", digests=f"11{number}") for number in (1, 2))
        self.assertEqual(self.explain(*states), ["  end: host", "    interrupts: expected 1, actual 2"])
        self.assertEqual(len(self.explain(self.dump(digests="112"), self.dump(digests="113"))), 1)

    def test_refused(self):
        for text in ("nonsense\n", self.dump() + self.dump(), self.dump().replace("00000000 ", "", 1)):
            with self.assertRaises(NotRun):
                diagnose.read(text)

    def test_same_words_as_the_program(self):
        source = (image.HERE / "standins.cpp").read_text(encoding="utf-8")
        listed = re.search(r"kEventNames\[\] = \{([^}]+)\}", source)[1]
        self.assertEqual(re.findall(r'"(\w+)"', listed), diagnose.EVENT.pattern.split("(")[1].split(")")[0].split("|"))
        text = (image.RUNTIME / "include/guest_abi/cpu_context.h").read_text(encoding="utf-8")
        body = re.search(r"^struct CpuContext \{(.+?)^\};", text, re.M | re.S)[1]
        fields = re.findall(r"^\s*(uint32_t|PPC_FPR)\s+(\w+)(?:\[(\d+)\])?;", body, re.M)
        names = [f"{name}{i}" if count else name for _, name, count in fields for i in range(int(count or 1))]
        ours = [*(f"gpr{i}" for i in range(32)), *diagnose.SPECIAL, *(f"fpr{i}" for i in range(32)), *diagnose.LATE]
        self.assertEqual(names, ours)

    def finished(self):
        """what run.py leaves that matters here."""
        for name in ("candidate", "reference"):
            (self.folder / name).mkdir()
        (self.folder / "candidate/table.S").write_text(
            f".data\nexam_functions:\n    .quad 0x{self.call}, 0x80001000, func_80001000, 0, 0, 0\n"
            f"    .quad {image.name_hash('Start'):#x}, 0x80001000, Start, 0, 0, 0\n.globl exam_function_count\n", encoding="utf-8")
        (self.folder / "reference/tables.txt").write_text(
            "dispatch\t80001000\t#0\t#0\t0\t0\t0\t1\ndispatch\t80003000\t#0\t#0\t0\t0\t1\t1\n", encoding="utf-8")
        return diagnose.Programs(self.folder)

    def test_finished_folder(self):
        programs = self.finished()
        self.assertEqual(programs.names[self.call], "func_80001000")
        self.assertEqual(programs.names["lookup", "80001000"], "func_80001000")
        self.assertTrue(programs.command("candidate", "Start", "cold", 4).endswith(f'/candidate/exam{image.EXE}" dump f 1 4 cold'))
        self.assertEqual(programs.arguments("guard 80003000", "published", 0), ["dump", "g", "0", "0", "published"])
        with self.assertRaises(NotRun):
            programs.arguments("func_80009999", "cold", 0)

    def test_reported(self):
        line = "func_80001000\tdifferent\tcold: trial 0: other registers, memory or calls; published: trial 5: returned became crash"
        self.assertEqual(diagnose.reported([line]), [("func_80001000", "cold", 0), ("func_80001000", "published", 5)])

    def look(self, *texts):
        texts = iter(texts)
        answer = lambda *_, **__: SimpleNamespace(stdout=next(texts).encode())
        with mock.patch.object(diagnose.subprocess, "run", answer):
            return diagnose.look(self.finished(), "func_80001000", "cold", 2, self.folder)

    def test_look(self):
        good, bad = self.dump(), self.dump(end=self.context(r3="00000001"), digests="112")
        same, lines = self.look(good, bad, good, bad)
        self.assertFalse(same)
        self.assertIn("another rounding mode", lines[0])
        self.assertTrue(all("dump f 0 2 cold" in line for line in lines[1:3]))
        self.assertEqual(lines[3:], ["  end: registers", "    r3: expected 00000000, actual 00000001"])

    def test_look_finds_nothing(self):
        same, lines = self.look(self.dump(), self.dump())
        self.assertTrue(same)
        self.assertEqual(len(lines), 1)

    def test_look_says_who_was_stopped(self):
        """an answer that ends in the middle of a line, and two that are the same."""
        def stopped(arguments, **_):
            raise diagnose.subprocess.TimeoutExpired(arguments, 1, output=self.dump().encode() + b"  call 12")
        with mock.patch.object(diagnose.subprocess, "run", stopped):
            same, lines = diagnose.look(self.finished(), "func_80001000", "cold", 2, self.folder)
        self.assertTrue(same)
        self.assertEqual(lines[1:], [f"  {side}: had to be stopped after {diagnose.SECONDS} seconds" for side in ("expected", "actual")])
        text = (self.folder / "func_80001000-cold-2-reference.txt").read_text(encoding="ascii")
        self.assertEqual(diagnose.read(text).outcome, "returned")

    def test_look_at_something_that_changes(self):
        good, bad = self.dump(), self.dump(end=self.context(r3="00000001"), digests="112")
        _, lines = self.look(good, bad, good, good)
        self.assertIn("  not repeatable: actual does something else every time", lines)

    def test_trouble_changes_nothing(self):
        """the folder is empty, so there is nothing to look with. it stays different."""
        report = {"different": ["func_80001000\tdifferent\tcold: trial 0: other registers, memory or calls"]}
        run.tell(self.folder, report)
        self.assertEqual(len(report["different"]), 1)
        self.assertIn("is missing", (self.folder / "differences.log").read_text(encoding="utf-8"))


if __name__ == "__main__":
    unittest.main()
