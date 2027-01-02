"""the exam has to say no. needs nothing but python."""
import contextlib
import copy
import importlib.util
import io
import json
import re
import struct
import tempfile
import unittest
from pathlib import Path
from unittest import mock

import binaries
import checks
import exam
import gates
import synthetic
from common import EXE, REPO, Failed, NotRun, read_json, sha256, write_json

PLAN = json.loads(exam.PLAN.read_text(encoding="utf-8"))
# besides the normal programs
OTHERS = ("pressure", "extra", "detail")


class Case(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.folder = Path(folder.name).resolve()

    def write(self, name, text=""):
        path = self.folder / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(text.encode())
        return path

    def exam(self, cpu="v3", config=None):
        candidate = self.write("candidate/sdk.json", "{}").parent
        result = gates.Exam(PLAN, config or {}, self.folder / "sdk", candidate, cpu, self.folder / "out")
        result.candidate_files = exam.candidate_files(candidate)
        return result

    def programs(self, folder, *functions):
        """what every export of made-up programs has, with these functions."""
        rows = "".join(f"shared\tfunction\tbase_0.cpp\t{name}\n" for name in ("func_80004000", *functions))
        self.write(f"{folder}/build_shards/fastgen.tsv", "fastgen\t1\n" + rows)
        return self.write(f"{folder}/expected_ends.tsv", "a\n").parent

    def quiet(self, work, *arguments):
        with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
            return work(*arguments)


class Decisions(unittest.TestCase):
    def test_release_files(self):
        files = {"tools/fastgen": "1", "lib/v3/link.json": "2"}
        checks.release_files(files, dict(files), dict(files))
        for other in ({**files, "tools/fastgen": "3"}, {"tools/fastgen": "1"}, {**files, "more": "4"}):
            for archived, unpacked in ((other, files), (files, other)):
                with self.assertRaises(Failed):
                    checks.release_files(files, archived, unpacked)
        with self.assertRaises(NotRun):
            checks.release_files({}, {}, {})

    def build(self, **changes):
        return {"exeSha256": "1", "objects": {"fg_0.obj": "1"}, "fingerprint": "1", "gameId": "RMCP01", "mod": None,
                "unprovenKinds": [], "seconds": {"compile": 4, "link": 2, "total": 9}, **changes}

    def builds(self, first, second, ghz=3.0, game=None):
        return checks.builds(first, second, PLAN["limits"], ghz, game or PLAN["games"]["mario-kart"])

    def test_builds(self):
        good = self.build()
        self.assertEqual(self.builds(good, good, 6.0), {"compile": 8.0, "link": 4.0, "total": 18.0})
        for change in ({"exeSha256": "2"}, {"objects": {"fg_0.obj": "2"}}, {"fingerprint": "2"}, {"skippedPrograms": ["a"]},
                       {"programs": [{"name": "a", "exeSha256": "2"}]}):
            with self.assertRaises(Failed):
                self.builds(good, self.build(**change))
        for change in ({"unprovenKinds": ["add"]}, {"skippedPrograms": ["second.dol"]}, {"gameId": "SMNP01"}, {"mod": {"name": "a"}},
                       {"seconds": {"compile": 21, "link": 1, "total": 30}}, {"seconds": {"compile": 1, "link": 11, "total": 30}}):
            with self.assertRaises(Failed):
                self.builds(self.build(**change), self.build(**change))
        with self.assertRaises(Failed):
            self.builds(good, good, game=PLAN["games"]["retro-rewind"])
        for build, ghz in ((good, 0), (self.build(objects={}), 3.0),
                           (self.build(seconds={"compile": 0, "link": 0, "total": 0}), 3.0)):
            with self.assertRaises(NotRun):
                self.builds(build, build, ghz)

    def test_kinds(self):
        checks.kinds({"a"}, {"a", "b"}, {"a"})
        for used, proven, shipped in (({"a", "c"}, {"a"}, {"a", "c"}), ({"a"}, {"a"}, {"a", "c"}), ({"a"}, {"a"}, set())):
            with self.assertRaises(Failed):
                checks.kinds(used, proven, shipped)
        with self.assertRaises(NotRun):
            checks.kinds(set(), set(), set())

    def test_scenes(self):
        race, menus = ({"name": name, "expected": {"state": [n, n]}} for n, name in enumerate(("race", "menus")))
        self.assertEqual(checks.scenes([race, {}, menus], ["menus", "race"]), ["menus", "race"])
        self.assertEqual(checks.scenes([{}], []), [])
        for played, wanted in (([], ["race"]), ([race], ["race", "menus"]), ([{"expected": race["expected"]}], ["race"]),
                               ([race, {**race, "name": "menus"}], ["race", "menus"]), ([race, race], ["race"]),
                               ([{"name": "race"}], ["race"])):
            with self.assertRaises(NotRun):
                checks.scenes(played, wanted)

    def test_native_build(self):
        good = {"CMAKE_HOME_DIRECTORY": str(REPO / "runtime"), "MKW_X86_CPU_PROFILE": "v3", "FASTGEN_X86_PROFILE": "v3"}
        checks.native_build(good, [REPO / "runtime"], "v3")
        for change, sources, cpu in (({}, [REPO / "fastgen"], "v3"), ({}, [REPO / "runtime"], "v2"),
                                     ({"CMAKE_HOME_DIRECTORY": str(REPO.parent / "another/runtime")}, [REPO / "runtime"], "v3"),
                                     ({"FASTGEN_X86_PROFILE": "v2"}, [REPO / "runtime"], "v3")):
            with self.assertRaises(NotRun):
                checks.native_build({**good, **change}, sources, cpu)
        for cache in ({}, {"CMAKE_HOME_DIRECTORY": str(REPO / "runtime")}):
            with self.assertRaises(NotRun):
                checks.native_build(cache, [REPO / "runtime"], "v3")

    def test_calls(self):
        good = {"shards": 2, "sites": 5, "conditions": 9, "wrong": [], "forms": {}}
        self.assertEqual(checks.calls(good), {"shards": 2, "sites": 5, "conditions": 9})
        with self.assertRaises(Failed):
            checks.calls({**good, "wrong": ["checks_0.cpp: static assertion failed"]})
        for report in (None, {}, {**good, "shards": 0}, {**good, "sites": 0}, {**good, "conditions": 0}):
            with self.assertRaises(NotRun):
                checks.calls(report)

    def test_junit(self):
        def suite(inside):
            return f'<testsuite><testcase name="a" status="run"/><testcase name="b" {inside}</testsuite>'
        self.assertEqual(checks.junit(suite('status="run"/>'), ["a", "b"]), 2)
        for inside in ('status="fail"/>', 'status="run"><failure/></testcase>', 'status="run"><error/></testcase>'):
            with self.assertRaises(Failed):
                checks.junit(suite(inside), [])
        for inside in ('status="run"><skipped/></testcase>', 'status="disabled"/>', 'status="notrun"/>'):
            with self.assertRaises(NotRun):
                checks.junit(suite(inside), [])
        with self.assertRaises(NotRun):
            checks.junit(suite('status="run"/>'), ["c"])
        with self.assertRaises(NotRun):
            checks.junit("<testsuite/>", [])

    def test_trx(self):
        def results(*outcomes):
            return '<TestRun xmlns="urn:x">' + "".join(f'<UnitTestResult outcome="{o}"/>' for o in outcomes) + "</TestRun>"
        self.assertEqual(checks.trx(results("Passed", "Passed")), 2)
        with self.assertRaises(Failed):
            checks.trx(results("Passed", "Failed"))
        for outcomes in (("Passed", "NotExecuted"), ()):
            with self.assertRaises(NotRun):
                checks.trx(results(*outcomes))

    def test_unittests(self):
        self.assertEqual(checks.unittests(0, "...\nRan 3 tests in 0.1s\n\nOK\n"), 3)
        for code, text in ((1, "Ran 3 tests in 0.1s\n\nFAILED (errors=1)"), (0, "Ran 3 tests in 0.1s\n\nFAILED (failures=1)"),
                           (1, "Ran 3 tests in 0.1s\n\nOK")):
            with self.assertRaises(Failed):
                checks.unittests(code, text)
        for code, text in ((0, "Ran 3 tests in 0.1s\n\nOK (skipped=1)"), (5, "Ran 0 tests in 0.0s\n\nNO TESTS RAN"), (0, ""),
                           (1, "ImportError")):
            with self.assertRaises(NotRun):
                checks.unittests(code, text)

    def test_newer_instructions(self):
        listing = ["0000000000001000 <old>:", "    1000:       mulsd\t%xmm1, %xmm0", "    1004:       rep\t\tmovsb",
                   "    1006:       tzcntl\t%eax, %ecx", "    100a:       verr\t%ax", "    100d:       roll\t$3, %eax",
                   "0000000000001010 <newer>:", "    1010:       vmulsd\t%xmm1, %xmm0, %xmm0", "    1014:       lock\t\tandnl\t%eax, %ecx, %edx",
                   "    1019:       movbel\t(%rax), %ecx", "    101e:       rorxq\t$5, %rax, %rcx", "    1024:       kmovw\t%eax, %k1"]
        found, count = checks.newer_instructions(listing)
        self.assertEqual(count, 10)
        self.assertEqual(found, [("newer", 0x1010, "vmulsd"), ("newer", 0x1014, "andnl"), ("newer", 0x1019, "movbel"),
                                 ("newer", 0x101E, "rorxq"), ("newer", 0x1024, "kmovw")])

    NAMED = {"on": ["win-x64"], "files": ["lib/v2/a.a"], "functions": ["copy_avx2", "fill_avx2"],
             "source": {"file": "pins.txt", "text": "a-1.2.tar.gz"}, "reason": "only after a check of the processor"}
    PLACED = {"on": ["win-x64"], "files": ["tools/b.dll"], "code": "a" * 64, "ranges": ["1000-1010", "1020-1030"],
              "reason": "only after a check of the processor"}

    def exceptions(self, *rules, rid="win-x64", pins="url a-1.2.tar.gz"):
        with tempfile.TemporaryDirectory() as folder:
            (Path(folder) / "pins.txt").write_text(pins, encoding="utf-8")
            return checks.exceptions(rules, rid, Path(folder))

    def test_named_exceptions(self):
        rules = self.exceptions(self.NAMED)
        good = {"lib/v2/a.a": [("copy_avx2", 0, "vmovdqu"), ("copy_avx2", 4, "vpor"), ("fill_avx2", 0, "vmovdqu")], "tools/b.dll": []}
        checks.instructions(good, rules, None)
        checks.instructions({"tools/b.dll": []}, [], None)
        for name, found in {
                "another function": {"lib/v2/a.a": [*good["lib/v2/a.a"], ("copy", 0, "vmovdqu")]},
                "part of a name": {"lib/v2/a.a": [*good["lib/v2/a.a"], ("copy_avx2_end", 0, "vmovdqu")]},
                "another file": {**good, "lib/v2/c.a": [("copy_avx2", 0, "vmovdqu")]},
                "a function that is gone": {"lib/v2/a.a": good["lib/v2/a.a"][:2]},
                "a file that is gone": {"tools/b.dll": []}}.items():
            with self.subTest(name), self.assertRaises(Failed):
                checks.instructions(found, rules, None)
        with self.assertRaises(Failed):
            checks.instructions(good, [], None)

    def test_exceptions_by_address(self):
        rules = self.exceptions(self.PLACED)
        image = binaries.Code(0x180000000, "a" * 64)
        good = {"tools/b.dll": [("", 0x180001000, "vmovdqu"), ("near", 0x18000102F, "vmovdqu")]}
        checks.instructions(good, rules, lambda file: image)
        for name, found, code in (
                ("between the ranges", {"tools/b.dll": [*good["tools/b.dll"], ("", 0x180001010, "vpor")]}, image),
                ("behind them", {"tools/b.dll": [*good["tools/b.dll"], ("", 0x180001030, "vpor")]}, image),
                ("without the base", {"tools/b.dll": [("", 0x1000, "vpor"), ("", 0x1020, "vpor")]}, image),
                ("a range nothing uses", {"tools/b.dll": good["tools/b.dll"][:1]}, image),
                ("other code", good, binaries.Code(0x180000000, "b" * 64))):
            with self.subTest(name), self.assertRaises(Failed):
                checks.instructions(found, rules, lambda file: code)

    def test_exceptions_are_narrow(self):
        self.assertEqual(self.exceptions(self.NAMED, self.PLACED, rid="linux-x64"), [])
        # a new version has to be looked at again
        with self.assertRaises(Failed):
            self.exceptions(self.NAMED, pins="url a-1.3.tar.gz")
        for change in ({"reason": ""}, {"files": ["lib/v2/*.a"]}, {"files": []}, {"files": ["game/a.obj"]}, {"functions": [".*"]},
                       {"functions": []}, {"functions": ["copy_avx2", "copy_avx2"]}, {"on": []}, {"on": ["any"]}, {"symbol": "x"},
                       {"code": "a" * 64}):
            with self.subTest(change), self.assertRaises(NotRun):
                self.exceptions({**self.NAMED, **change})
        for change in ({"code": "a"}, {"ranges": []}, {"ranges": ["1000-1000"]}, {"ranges": ["1000-1020", "1010-1030"]},
                       {"ranges": ["1000"]}):
            with self.subTest(change), self.assertRaises(NotRun):
                self.exceptions({**self.PLACED, **change})
        for name in ("source", "code"):
            rule = {**self.NAMED} if name == "source" else {**self.PLACED}
            del rule[name]
            with self.subTest(name), self.assertRaises(NotRun):
                self.exceptions(rule)

    def test_the_real_exceptions(self):
        rules = json.loads((gates.HERE / "instructions.json").read_text(encoding="utf-8"))["allowed"]
        for rid in ("win-x64", "linux-x64"):
            places = [(file, place) for rule in checks.exceptions(rules, rid, REPO)
                      for file in rule["files"] for place in rule["places"]]
            self.assertTrue(places)
            self.assertEqual(len(places), len(set(places)))

    def test_linked_only(self):
        checks.linked_only(["-pie", "-dynamic-linker", "/lib64/ld-linux-x86-64.so.2", "-lc"])
        for argument in ("-rpath", "--rpath=$ORIGIN", "-rpath=$ORIGIN", "-R$ORIGIN", "-Wl,-rpath,$ORIGIN"):
            with self.subTest(argument), self.assertRaises(Failed):
                checks.linked_only(["-pie", argument])

    @staticmethod
    def windows_program(code, data=b"data", tail=b""):
        head = bytearray(0x200)
        head[:2], head[0x3C:0x40] = b"MZ", struct.pack("<I", 0x40)
        head[0x40:0x58] = struct.pack("<4sHHIIIHH", b"PE\0\0", 0x8664, 2, 0, 0, 0, 0x70, 0)
        head[0x58:0x5A], head[0x70:0x78] = struct.pack("<H", 0x20B), struct.pack("<Q", 0x140000000)
        for at, name, address, offset, flags in ((0xC8, b".text", 0x1000, 0x200, 0x60000020), (0xF0, b".data", 0x2000, 0x300, 0xC0000040)):
            head[at:at + 40] = struct.pack("<8sIIIIIIHHI", name, 0x10, address, 0x100, offset, 0, 0, 0, 0, flags)
        return bytes(head) + code.ljust(0x100, b"\0") + data.ljust(0x100, b"\0") + tail

    @staticmethod
    def linux_program(code, kind):
        head = struct.pack("<16sHHIQQQIHHHHHH", b"\x7fELF\x02\x01\x01", kind, 62, 1, 0, 0, 0x50, 0, 64, 0, 0, 64, 2, 0)
        sections = bytes(64) + struct.pack("<IIQQQQIIQQ", 0, 1, 6, 0x1000, 0xD0, len(code), 0, 0, 1, 0)
        return head.ljust(0x50, b"\0") + sections + code

    def test_code_of_programs(self):
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / "program"

            def code(data):
                path.write_bytes(data)
                return binaries.code(path)

            first = code(self.windows_program(b"\x90\xc3"))
            self.assertEqual(first.base, 0x140000000)
            # data and what stands behind the program may change, code may not
            self.assertEqual(first, code(self.windows_program(b"\x90\xc3", b"other", b"payload")))
            self.assertNotEqual(first, code(self.windows_program(b"\x91\xc3")))
            self.assertFalse(binaries.shared_library(path))
            library = code(self.linux_program(b"\x90\xc3", 3))
            self.assertEqual(library.base, 0)
            self.assertTrue(binaries.shared_library(path))
            self.assertNotEqual(library, code(self.linux_program(b"\x91\xc3", 3)))
            code(self.linux_program(b"\x90\xc3", 1))
            self.assertFalse(binaries.shared_library(path))

    def test_files_in_net_programs(self):
        def packed(*files):
            head = b"host" * 4
            at = len(head) + 8 + len(binaries.BUNDLE)
            listed = b"".join(struct.pack("<qqqB", 0, 0, 0, kind) + bytes([len(name)]) + name for name, kind in files)
            return head + struct.pack("<q", at) + binaries.BUNDLE + struct.pack("<IIi", 6, 0, len(files)) + b"\x02id" + bytes(40) + listed

        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / "program"
            for data, hidden in ((b"no payload", []), (packed((b"a.dll", 1), (b"a.deps.json", 3)), []),
                                 (packed((b"a.dll", 1), (b"native.dll", 2)), ["native.dll"]), (packed((b"odd", 0)), ["odd"])):
                path.write_bytes(data)
                self.assertEqual(binaries.native_files(path), hidden)

    def test_program_report(self):
        checks.program_report(0, {"status": "pass"})
        checks.program_report(0, {"passed": True, "skipped": 0})
        for code, report in ((0, {"passed": False}), (1, {"status": "fail", "reason": "a"}), (0, {"status": "fail"})):
            with self.assertRaises(Failed):
                checks.program_report(code, report)
        for code, report in ((0, {}), (2, {"status": "not_run"}), (1, {"status": "pass"}), (0, {"status": "pass", "skipped": 2}),
                             (0, {"status": "ok"})):
            with self.assertRaises(NotRun):
                checks.program_report(code, report)


class Gates(Case):
    def test_broken_examples_are_rejected(self):
        # the rest needs a compiler or an sdk and is tried in the exam itself
        for name in ("self-tests", "native-tests", "translator", "build", "functions", "calls", "memory-order", "kinds", "accuracy",
                     "replay", "counted-calls", "speed", "soak", "evidence"):
            with self.subTest(name), self.assertRaises(Failed):
                gates.GATES[name](self.exam()).broken()

    def test_plan_and_gates_agree(self):
        self.assertEqual({gate["name"] for gate in PLAN["gates"]}, set(gates.GATES))
        for cpu in ("v2", "v3"):
            for name, subjects in exam.expected_subjects(PLAN, cpu).items():
                self.assertTrue(subjects, name)
        self.assertNotIn("old-cpu", exam.required(PLAN, "v3"))
        self.assertIn("old-cpu", exam.required(PLAN, "v2"))
        # a program checks these now, a note from somebody doesn't count
        for name in ("memory-order", "counted-calls"):
            self.assertNotIn(name, PLAN["evidence"])
            for cpu in ("v2", "v3"):
                self.assertIn(name, exam.required(PLAN, cpu))
        for folder in gates.SelfTests(self.exam()).subjects():
            self.assertTrue(folder in ("exam", "translator") or list((gates.HERE / folder).glob("test_*.py")), folder)

    def rows(self, broken, check, subjects=("a", "b")):
        gate = mock.Mock()
        gate.subjects.return_value = list(subjects)
        gate.broken.side_effect, gate.check.side_effect = broken, check
        rows = []
        self.quiet(exam.run_gate, "gate", gate, rows.append)
        return [row["status"] for row in rows], gate

    def test_gate_rows(self):
        no = Failed("no")
        self.assertEqual(self.rows(no, lambda s: {"n": 1})[0], ["pass", "pass"])
        self.assertEqual(self.rows(no, [{"n": 1}, Failed("x")])[0], ["pass", "fail"])
        self.assertEqual(self.rows(no, [gates.Missing("x"), NotRun("x")])[0], ["missing", "not_run"])
        self.assertEqual(self.rows(no, [KeyError("x"), {"n": 1}])[0], ["not_run", "pass"])
        # nothing was measured, so nothing was passed
        self.assertEqual(self.rows(no, [None, {}])[0], ["not_run", "not_run"])
        self.assertEqual(self.rows(no, None, ())[0], ["not_run"])

    def test_gate_that_rejects_nothing(self):
        for broken, status in ((None, "fail"), (NotRun("x"), "not_run"), (OSError("x"), "not_run")):
            statuses, gate = self.rows(broken, lambda s: None)
            self.assertEqual(statuses, [status, status])
            gate.check.assert_not_called()

    def harness(self, gate, game, report, code=0, exe="game", scenes=({},), then=None):
        """one case for each scene, with a harness that says what it is told to."""
        out = self.folder / f"run-{len(list(self.folder.glob('run-*')))}"
        out.mkdir()
        self.write("case/game.exe", exe)
        cases = [str(self.write(f"case/{number}.json", json.dumps({"fastgen": {"exe": "game.exe"}, "scene": scene})))
                 for number, scene in enumerate(scenes)]
        state = self.exam(config={"games": {game: {gate.mode: cases}}})
        state.out = out
        state.builds[game] = (self.folder / "work", {"exeSha256": sha256(self.write("built", "game"))})

        def program(arguments, log, timeout=0):
            self.assertEqual(arguments[arguments.index("--candidate-project") + 1], self.folder / "work/projects/local")
            write_json(arguments[arguments.index("--report") + 1], {"mode": gate.mode, **report})
            return code
        with mock.patch.object(gates, "run_program", program):
            tried = gate(state)
            result = tried.check(game)
            return tried.check(then) if then else result

    @staticmethod
    def scenes(*names):
        return [{"name": name, "expected": {"state": [number, number]}} for number, name in enumerate(names)]

    def test_required_scenes(self):
        good = {"status": "pass", "frames": 36000, "equal_frames": 36000, "recording_sha256": "1"}
        names = ("menus", "race", "custom track")
        self.assertEqual(self.harness(gates.Replay, "retro-rewind", good, scenes=self.scenes(*names))["scenes"], sorted(names))
        # one long recording of the menus is not enough
        for game, played in (("retro-rewind", ("menus",)), ("retro-rewind", names[:2]), ("new-super-mario-bros", ("first level",)),
                             ("black-ops", ("menus",))):
            with self.subTest(game), self.assertRaisesRegex(NotRun, "no scene for"):
                self.harness(gates.Replay, game, good, scenes=self.scenes(*played))
        # three scenes of one recording are not three recordings
        with self.assertRaisesRegex(NotRun, "12000 of 36000"):
            self.harness(gates.Replay, "retro-rewind", {**good, "frames": 12000, "equal_frames": 12000}, scenes=self.scenes(*names))

    def tool(self, gate, subject, report, code=0, profile="base", config=None):
        """a gate that leaves the work to another program. returns its numbers and how the program was started."""
        out = self.folder / f"run-{len(list(self.folder.glob('run-*')))}"
        out.mkdir()
        state, started = self.exam(config={"cxx": str(self.write("clang++")), "games": {subject: config or {"disc": "a"}}}), []
        state.out = out
        fastgen = self.write(f"sdk/tools/fastgen{EXE}", "fastgen")
        support = self.write("sdk/lib/v3/libfastgen_support.a", "support")
        self.write("work/objects/code/accounting.tsv", f"base\tfunc_1\n{profile}\tfunc_2\n")
        (out / "translator/generated").mkdir(parents=True)
        state.builds[subject] = (self.folder / "work", {})

        def program(arguments, log, timeout=0):
            arguments = [str(a) for a in arguments]
            started.append(arguments)
            values = dict(zip(arguments, arguments[1:]))
            Path(values["--out"]).mkdir()
            write_json(Path(values["--out"]) / "report.json", {
                "status": "pass", "cpu": "v3", "fastgen_sha256": sha256(fastgen), "support_sha256": sha256(support),
                "profile": values.get("--profile"), **report})
            return code
        with mock.patch.object(gates, "run_program", program):
            return gate(state).check(subject), started

    def order(self, complete, functions=None, mistakes=None, **values):
        total = 5000
        tested = total if complete else PLAN["limits"]["memory_order_functions"]
        return {"check": "memory-order", "complete": complete,
                "functions": {"total": total, "tested": tested, "equal": tested, "different": 0, "unproven": 0, **(functions or {})},
                "mistakes": {"stores swapped": {"made": 4, "noticed": 4}, "store twice": {"made": 3, "noticed": 2},
                             "not noticed": ["a: store twice"], **(mistakes or {})}, **values}

    def test_memory_order(self):
        for subject, profile in (("made-up base", "base"), ("made-up mod", "mod")):
            numbers, started = self.tool(gates.MemoryOrder, subject, self.order(True))
            self.assertEqual(numbers["equal"], 5000)
            self.assertIn("--complete", started[0])
            self.assertEqual(started[0][started[0].index("--profile") + 1], profile)
        most = self.order(False, {"equal": 1990, "unproven": 10})
        numbers, started = self.tool(gates.MemoryOrder, "mario-kart", most, profile="mod")
        self.assertEqual(numbers["programs"][gates.MAIN]["tested"], 2000)
        self.assertEqual(started[0][started[0].index("--profile") + 1], "mod")
        self.assertEqual(started[0][-2:], ["--functions", "2000"])
        # a game with fewer functions than that
        self.tool(gates.MemoryOrder, "mario-kart", self.order(False, {"total": 50, "tested": 50, "equal": 50}))
        missed, untried = {"store twice": {"made": 3, "noticed": 0}}, {"read twice": {"made": 0, "noticed": 0}}
        for name, error, subject, report, code in (
                ("says fail", Failed, "mario-kart", self.order(False, status="fail"), 1),
                ("a difference", Failed, "mario-kart", self.order(False, {"equal": 1999, "different": 1}), 0),
                ("too few equal", Failed, "mario-kart", self.order(False, {"equal": 1979, "unproven": 21}), 0),
                ("another fastgen", Failed, "mario-kart", self.order(False, fastgen_sha256="0"), 0),
                ("another support library", Failed, "mario-kart", self.order(False, support_sha256="0"), 0),
                ("no support library", Failed, "mario-kart", self.order(False, support_sha256=None), 0),
                ("one unproven", Failed, "made-up base", self.order(True, {"equal": 4999, "unproven": 1}), 0),
                ("not all of them", NotRun, "made-up base", self.order(True, {"tested": 4999, "equal": 4999}), 0),
                ("a mistake nobody tried", NotRun, "made-up base", self.order(True, mistakes=untried), 0),
                ("a mistake nobody noticed", NotRun, "mario-kart", self.order(False, mistakes=missed), 0),
                ("no mistakes", NotRun, "mario-kart", {**self.order(False), "mistakes": {}}, 0),
                ("fewer functions", NotRun, "mario-kart", self.order(False, {"tested": 100, "equal": 100}), 0),
                ("nothing", NotRun, "mario-kart", self.order(False, {"total": 0, "tested": 0, "equal": 0}), 0),
                ("incomplete", NotRun, "made-up base", self.order(False), 0),
                ("another processor", NotRun, "mario-kart", self.order(False, cpu="v2"), 0),
                ("another profile", NotRun, "mario-kart", self.order(False, profile="mod"), 0),
                ("another check", NotRun, "mario-kart", self.order(False, check="functions"), 0),
                ("another exit code", NotRun, "mario-kart", self.order(False), 2)):
            with self.subTest(name), self.assertRaises(error):
                self.tool(gates.MemoryOrder, subject, report, code)
        with self.assertRaises(gates.Missing):
            gates.MemoryOrder(self.exam()).check("mario-kart")

    def counted(self, *cases, **values):
        return {"check": "counted-calls", "recordings": [{"case": case.name, "case_sha256": sha256(case), "frames": 600, "calls": 9}
                                                         for case in cases],
                "different": [], "rules": [], "broken_example": {"noticed": 1}, "sites": {"total": 5, "reached": 4}, "decisions": {"a": 1},
                "mod_hooks": {"total": 3, "replayed": 2, "direct": ["Mod_Hook"], "missing": []}, **values}

    def test_counted_calls(self):
        cases = [self.write(f"{name}.json", name) for name in ("menus", "race")]
        config = {"replay": [str(case) for case in cases]}

        def count(report, game="retro-rewind", code=0, config=config):
            return self.tool(gates.CountedCalls, game, report, code, config=config)
        numbers, started = count(self.counted(*cases))
        self.assertEqual(numbers["mod_hooks"], {"total": 3, "replayed": 2, "direct": 1, "missing": []})
        arguments = started[0]
        self.assertEqual([b for a, b in zip(arguments, arguments[1:]) if a == "--case"], config["replay"])
        self.assertEqual(Path(arguments[arguments.index("--game") + 1]).parts[-3:], ("build", "retro-rewind", "out-1"))
        self.assertEqual(Path(arguments[arguments.index("--work") + 1]), self.folder / "work")
        # a game without a mod has no hooks
        none = {"total": 0, "replayed": 0, "direct": [], "missing": []}
        count(self.counted(*cases, mod_hooks=none), "mario-kart")
        for name, error, report, code in (
                ("says fail", Failed, self.counted(*cases, status="fail"), 1),
                ("a count that differs", Failed, self.counted(*cases, different=["func_1"]), 0),
                ("a broken rule", Failed, self.counted(*cases, rules=["func_1"]), 0),
                ("a hook that never ran", Failed, self.counted(*cases, mod_hooks={**none, "total": 1, "missing": ["a"]}), 0),
                ("another fastgen", Failed, self.counted(*cases, fastgen_sha256="0"), 0),
                ("another support library", Failed, self.counted(*cases, support_sha256="0"), 0),
                ("one recording", NotRun, self.counted(cases[0]), 0),
                ("the same one twice", NotRun, self.counted(cases[0], cases[0]), 0),
                ("no hooks of the mod", NotRun, self.counted(*cases, mod_hooks=none), 0),
                ("no broken example", NotRun, self.counted(*cases, broken_example=None), 0),
                ("nothing reached", NotRun, self.counted(*cases, sites={"total": 5, "reached": 0}), 0),
                ("another processor", NotRun, self.counted(*cases, cpu="v2"), 0),
                ("another check", NotRun, self.counted(*cases, check="functions"), 0),
                ("not run", NotRun, self.counted(*cases, status="not_run"), 2)):
            with self.subTest(name), self.assertRaises(error):
                count(report, code=code)
        with self.assertRaises(gates.Missing):
            count(self.counted(), config={"disc": "a"})
        self.assertEqual(gates.CountedCalls(self.exam()).subjects(), gates.Replay(self.exam()).games())

    def test_scene_of_any_game(self):
        good = {"status": "pass", "frames": 36000, "equal_frames": 36000, "recording_sha256": "1"}
        jump = PLAN["scenes_of_any_game"][0]
        self.assertIn(jump, gates.Replay(self.exam()).subjects())
        self.assertEqual(self.harness(gates.Replay, "cars-2", good, scenes=self.scenes(jump), then=jump), {"games": ["cars-2"]})
        with self.assertRaises(NotRun):
            self.harness(gates.Replay, "cars-2", good, then=jump)

    def test_plan_scenes(self):
        for name, game in PLAN["games"].items():
            for mode in game.get("scenes", {}):
                self.assertTrue(game["replay_frames" if mode == "replay" else mode], f"{name} has scenes nobody asks for")
        # the us version only has to build and behave
        self.assertNotIn("scenes", PLAN["games"]["mario-kart-us"])
        self.assertNotIn("mario-kart-us", gates.Replay(self.exam()).subjects())

    def native(self, cpu="v3", home="runtime", level="v3", fastgen=None, build=None):
        """the gate with programs that only write down how they were started."""
        names = PLAN["native_tests"]["all"] + PLAN["native_tests"][cpu]
        for folder, source, found in (("runtime", home, level), ("sdk", "runtime", fastgen or level)):
            self.write(f"build/{folder}/CMakeCache.txt", "\n".join((
                f"CMAKE_HOME_DIRECTORY:INTERNAL={(REPO / source).as_posix()}", "CMAKE_COMMAND:INTERNAL=cmake", "CMAKE_CTEST_COMMAND:INTERNAL=ctest",
                "CMAKE_CXX_COMPILER:FILEPATH=/toolchain/clang++", f"MKW_X86_CPU_PROFILE:STRING={found}", "")))
        (self.folder / "build/sdk/fastgen").mkdir(exist_ok=True)
        state = self.exam(cpu, {"native_tests": [str(self.folder / "build/runtime")], "fastgen_tests": str(self.folder / "build/sdk/fastgen")})
        state.out = self.folder / f"native-{len(list(self.folder.glob('native-*')))}"
        self.started = []

        def execute(arguments, log, *more, **options):
            arguments = [str(a) for a in arguments]
            self.started.append(arguments)
            if "--build" in arguments:
                if build:
                    raise build
                for name in arguments[arguments.index("--target") + 1:] if "--target" in arguments else []:
                    self.write(f"build/sdk/fastgen/{name}{EXE}")

        def program(arguments, log, timeout=0, env=None):
            self.started.append([str(a) for a in arguments])
            arguments[arguments.index("--output-junit") + 1].write_text(
                "<testsuite>" + "".join(f'<testcase name="{n}" status="run"/>' for n in names) + "</testsuite>")
            return 0
        with mock.patch.object(gates, "execute", execute), mock.patch.object(gates, "run_program", program):
            return gates.NativeTests(state).check("")

    def test_native_tests_are_built_first(self):
        fastgen = PLAN["fastgen_tests"]
        self.assertEqual(self.native()["tests"], len(PLAN["native_tests"]["all"]) + len(fastgen))
        runtime, sdk = str(self.folder / "build/runtime"), str(self.folder / "build/sdk")
        self.assertEqual([call[:3] for call in self.started[:3]],
                         [["cmake", "--build", runtime], ["ctest", "--test-dir", runtime], ["cmake", "--build", sdk]])
        self.assertEqual(self.started[2][-len(fastgen):], fastgen)
        self.assertEqual(len(self.started), 3 + len(fastgen))

    def test_old_native_tests_are_refused(self):
        for values in ({"home": "another/runtime"}, {"level": "v2"}, {"cpu": "v2"}):
            with self.subTest(values), self.assertRaises(NotRun):
                self.native(**values)
            self.assertEqual(self.started, [])
        with self.assertRaises(NotRun):
            self.native(fastgen="v2")
        self.assertEqual(len(self.started), 2)
        with self.assertRaisesRegex(NotRun, "does not compile"):
            self.native(build=NotRun("does not compile"))
        self.assertEqual(len(self.started), 1)

    def translator(self, subjects, outcomes=("Passed",), functions=None):
        """(numbers of every subject, programs that were started, function tests), with a translator that makes two functions."""
        out = self.folder / f"run-{len(list(self.folder.glob('run-*')))}"
        out.mkdir()
        state, started, compared = self.exam(), [], []
        state.out = out

        def execute(arguments, log, error=NotRun, timeout=0, cwd=None, env=None):
            arguments = [str(a) for a in arguments]
            started.append((arguments, env))
            if arguments[0] != "dotnet":
                return
            values = dict(zip(arguments, arguments[1:]))
            test = values.get("--filter", "=every test").split("=", 1)[1]
            results = "".join(f'<UnitTestResult testName="{test}" outcome="{outcome}"/>' for outcome in outcomes)
            name = values["--logger"].split("LogFileName=")[1]
            path = Path(values["--results-directory"]) / name
            path.parent.mkdir(parents=True)
            path.write_text(f'<TestRun xmlns="x"><Results>{results}</Results></TestRun>', encoding="utf-8")
            for programs in gates.PROGRAMS.values():
                if programs.variable in (env or {}):
                    self.programs(Path(env[programs.variable]).relative_to(self.folder).as_posix(),
                                  *(programs.functions if functions is None else functions))

        def function_test(exam, name, generated, profile, folder, *more):
            compared.append((name, generated.relative_to(out).as_posix(), profile, folder.relative_to(out).as_posix(), *more))
            return {"tested": 2}
        gate = gates.Translator(state)
        with mock.patch.object(gates, "execute", execute), mock.patch.object(gates, "function_test", function_test):
            numbers = [gate.check(subject) for subject in subjects]
        return numbers, started, compared

    def test_translator(self):
        subjects = exam.expected_subjects(PLAN, "v3")["translator"]
        numbers, started, compared = self.translator(subjects)
        exported = [one.pop("generated_sha256") for one in numbers if "generated_sha256" in one]
        self.assertEqual(len(set(exported)), 4)
        self.assertEqual(numbers, [{"tests": 1}, *[{"tests": 1}, {"tested": 2}, {"tested": 2}] * 4])
        self.assertEqual(compared, [
            ("made-up base", "translator/generated", "base", "translator/base", "--complete"),
            ("made-up mod", "translator/generated", "mod", "translator/mod", "--complete"),
            *((f"{name} {profile}", f"translator/{name}/generated", profile, f"translator/{name}/{profile}", "--complete")
              for name in OTHERS for profile in ("base", "mod"))])
        every, normal, coverage, helpers, *others = started
        self.assertEqual(every[1], {})
        self.assertEqual([list(one[1]) for one in (normal, *others)],
                         [[f"WIICOMPILED_FASTGEN_{name}"] for name in ("CORPUS", "PRESSURE", "EXTRA", "DETAIL")])
        for (arguments, _), programs in zip((normal, *others), gates.PROGRAMS.values(), strict=True):
            self.assertEqual(arguments[arguments.index("--filter") + 1], f"FullyQualifiedName={programs.test}")
        # only the normal programs answer for what the translator can write
        self.assertIn("--collect:XPlat Code Coverage", normal[0])
        for other in others:
            self.assertNotIn("--collect:XPlat Code Coverage", other[0])
        for script in (coverage, helpers):
            self.assertEqual(Path(script[0][-1]).parts[-2:], ("translator", "generated"))
        # and the check of that finds the result where the gate puts it
        spec = importlib.util.spec_from_file_location("verify", REPO / "translator/tests/verify_fastgen_coverage.py")
        verify = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(verify)
        verify.check_run(Path(coverage[0][coverage[0].index("--corpus") - 1]))

    def test_translator_without_the_right_programs(self):
        for subject in ("base", "mod", *(f"{name} {profile}" for name in OTHERS for profile in ("base", "mod"))):
            with self.subTest(subject), self.assertRaisesRegex(NotRun, "no made-up programs"):
                self.translator([subject])
        # the normal ones don't stand in for the others
        for subjects in (["programs", "pressure base"], ["programs", "extra base"], ["pressure programs", "extra mod"],
                         ["extra programs", "detail base"], ["detail programs", "mod"]):
            with self.subTest(subjects), self.assertRaisesRegex(NotRun, "no made-up programs"):
                self.translator(subjects)
        for name in OTHERS:
            own = gates.PROGRAMS[name].functions
            for found in ((), *(own[:i] + own[i + 1:] for i in range(len(own))),
                          *(gates.PROGRAMS[other].functions for other in OTHERS if other != name)):
                with self.subTest(name, found=found), self.assertRaisesRegex(NotRun, f"no {name} programs"):
                    self.translator([f"{name} programs"], functions=found)
        # one export with the programs of two would count twice
        for name, programs in gates.PROGRAMS.items():
            for other in set(OTHERS) - {name}:
                with self.subTest(name, other=other), self.assertRaisesRegex(NotRun, f"other programs than the {name} ones"):
                    self.translator(["programs" if name == "made-up" else f"{name} programs"],
                                    functions=programs.functions + gates.PROGRAMS[other].functions[:1])
        for subject in ("programs", *(f"{name} programs" for name in OTHERS)):
            with self.subTest(subject), self.assertRaisesRegex(NotRun, "2 tests made"):
                self.translator([subject], outcomes=("Passed", "Passed"))
            with self.subTest(subject), self.assertRaises(Failed):
                self.translator([subject], outcomes=("Failed",))

    def test_names_of_the_translators_tests(self):
        folder = gates.Translator.PROJECT
        for programs in gates.PROGRAMS.values():
            name, method = programs.test.split(".")[-2:]
            text = (folder / f"{name}.cs").read_text(encoding="utf-8-sig")
            self.assertRegex(text, rf"public void {method}\(\)")
            self.assertIn(f'"{programs.variable}"', text)
        # where each of these starts to number its programs
        for name, files in (("pressure", ["PressureCorpus"]),
                            ("extra", ["TransferCases", "IntegerCases", "FloatCases", "RangeCases", "ExtraCallCases"]),
                            ("detail", ["CopyCases", "SelectCases", "SingleCases", "WindowCases", "LeafCases"])):
            for file, function in zip(files, gates.PROGRAMS[name].functions, strict=True):
                with self.subTest(file):
                    self.assertIn(f"= 0x{function.removeprefix('func_')};",
                                  (folder / f"Fastgen{file}.cs").read_text(encoding="utf-8-sig"))

    def test_public_ci_compares_all_programs(self):
        text = (REPO / ".github/workflows/sdk.yml").read_text(encoding="utf-8")
        command = next(line for line in text.splitlines() if "tests/exam/synthetic.py" in line)
        folders = set()
        for name, programs in gates.PROGRAMS.items():
            with self.subTest(name):
                self.assertEqual(text.count(f'"FullyQualifiedName={programs.test}"'), 1)
                folders |= set(re.findall(rf"^ +{programs.variable}: \$\{{\{{ runner\.temp \}}\}}/(\S+)$", text, re.M))
                self.assertRegex(command, rf" --{synthetic.option(name)} ")
        self.assertEqual(folders, {"corpus/generated", *(f"{name}/generated" for name in OTHERS)})
        for name in OTHERS:
            self.assertIn(f'--{name} "$env:RUNNER_TEMP/{name}/generated"', command)

    def test_calls_of_the_made_up_programs(self):
        good = {"shards": 1, "sites": 2, "conditions": 3, "wrong": []}
        state = self.exam()
        gate = gates.Calls(state)
        for name in (f"{name} {profile}" for name in ("made-up", *OTHERS) for profile in ("base", "mod")):
            self.assertIn(name, gate.subjects())
            with self.assertRaises(NotRun):
                gate.check(name)
            state.calls[name] = good
            self.assertEqual(gate.check(name)["conditions"], 3)
            state.calls[name] = {**good, "wrong": ["checks_0.cpp: static assertion failed"]}
            with self.assertRaises(Failed):
                gate.check(name)

    def test_harness(self):
        good = {"status": "pass", "frames": 36000, "equal_frames": 36000, "recording_sha256": "1"}
        self.harness(gates.Replay, "mario-kart", good)
        speed = {"status": "pass", "difference_percent": 4, "upper_percent": 5, "p95_percent": 6, "pairs": 10}
        self.harness(gates.Speed, "mario-kart", speed, scenes=self.scenes("12 karts with items"))
        with self.assertRaisesRegex(NotRun, "no scene for"):
            self.harness(gates.Speed, "mario-kart", speed)
        soak = {"status": "pass", "seconds": 7200, "crashes": 0}
        self.harness(gates.Soak, "mario-kart", soak)
        for gate, report in ((gates.Replay, {**good, "equal_frames": 35999}), (gates.Replay, {**good, "status": "fail"}),
                             (gates.Speed, {**speed, "upper_percent": 15.1}), (gates.Speed, {**speed, "p95_percent": 20.1}),
                             (gates.Soak, {**soak, "crashes": 1})):
            with self.assertRaises(Failed):
                self.harness(gate, "mario-kart", report)
        for gate, report in ((gates.Replay, {**good, "frames": 600, "equal_frames": 600}), (gates.Replay, {"status": "pass"}),
                             (gates.Replay, {**good, "recording_sha256": None}),
                             (gates.Speed, {"status": "pass"}), (gates.Soak, {**soak, "seconds": 7199}),
                             (gates.Soak, {"status": "pass", "seconds": 7200}), (gates.Replay, {**good, "mode": "speed"})):
            with self.assertRaises(NotRun):
                self.harness(gate, "mario-kart", report)
        with self.assertRaises(NotRun):
            self.harness(gates.Replay, "mario-kart", good, code=2)
        with self.assertRaisesRegex(Failed, "another program"):
            self.harness(gates.Replay, "mario-kart", good, exe="older game")
        with self.assertRaises(gates.Missing):
            gates.Replay(self.exam()).check("mario-kart")


class Reports(Case):
    files = {"sdk.json": "1", "WiiCompiled-SDK-win-x64.zip": "2"}

    def reports(self):
        result = []
        for target in PLAN["targets"]:
            rid, cpu = target.split("/")
            rows = [{"gate": gate, "subject": subject, "status": "pass", "numbers": {"n": 1}}
                    for gate, subjects in exam.expected_subjects(PLAN, cpu).items() for subject in subjects]
            result.append((f"{rid}-{cpu}.json", {
                "schema": 1, "status": "pass", "rid": rid, "cpu": cpu, "plan_sha256": "plan", "exam": {"a": "1"}, "commit": "c",
                "changed_checkout": False, "sdk": {"buildId": "b"}, "candidate": dict(self.files), "gates": rows}))
        return result

    def verify(self, reports, files=None):
        exam.verify_reports(PLAN, "plan", {"a": "1"}, files or self.files, reports)

    def test_complete(self):
        self.verify(self.reports())

    def test_refused(self):
        def change(**values):
            return lambda report: report.update(values)
        for name, edit in {
            "other file": change(candidate={**self.files, "sdk.json": "3"}), "fewer files": change(candidate={"sdk.json": "1"}),
            "failed": change(status="fail"), "no status": change(status=None), "other plan": change(plan_sha256="older"),
            "other exam": change(exam={"a": "2"}), "changed checkout": change(changed_checkout=True), "other commit": change(commit="d"),
            "other schema": change(schema=2), "other target": change(rid="osx-arm64"), "no rows": change(gates=[]),
            "failed row": lambda report: report["gates"][3].update(status="fail"),
            "skipped row": lambda report: report["gates"][3].update(status="not_run"),
            "missing row": lambda report: report["gates"][3].update(status="missing"),
            "row without numbers": lambda report: report["gates"][3].pop("numbers"),
            "row with empty numbers": lambda report: report["gates"][3].update(numbers={}),
            "row left out": lambda report: report["gates"].pop(),
            "subject twice": lambda report: report["gates"].append(copy.deepcopy(report["gates"][-1])),
        }.items():
            reports = self.reports()
            edit(reports[0][1])
            with self.subTest(name), self.assertRaises((Failed, NotRun)):
                self.verify(reports)

    def test_targets(self):
        reports = self.reports()
        for wrong in (reports[1:], [], [*reports, reports[0]]):
            with self.assertRaises(NotRun):
                self.verify(wrong)

    def test_candidate_with_another_file(self):
        with self.assertRaises(Failed):
            self.verify(self.reports(), {**self.files, "more": "1"})

    def test_overall(self):
        rows = [{"gate": gate, "status": "pass", "numbers": {"n": 1}} for gate in ("a", "b")]
        self.assertEqual(exam.overall(rows, ["a", "b"]), "pass")
        self.assertEqual(exam.overall(rows, ["a", "b", "c"]), "not_run")
        self.assertEqual(exam.overall([], []), "not_run")
        for status, expected in (("fail", "fail"), ("not_run", "not_run"), ("missing", "not_run"), ("", "not_run")):
            self.assertEqual(exam.overall([rows[0], {**rows[1], "status": status}], ["a", "b"]), expected)
        for numbers in (None, {}):
            self.assertEqual(exam.overall([rows[0], {**rows[1], "numbers": numbers}], ["a", "b"]), "not_run")


class Commands(Case):
    def test_usage(self):
        for arguments in ([], ["run"], ["verify", "--candidate", "a"], ["nothing"]):
            self.assertEqual(self.quiet(exam.main, arguments), 3)

    def test_unreadable_reports(self):
        candidate = self.write("candidate/a", "a").parent
        for text in ("", "[]", "{"):
            report = self.write("report.json", text)
            self.assertEqual(self.quiet(exam.main, ["verify", "--candidate", str(candidate), "--report", str(report)]), 2)
        self.assertEqual(self.quiet(exam.main, ["verify", "--candidate", str(candidate), "--report", str(self.folder / "b")]), 2)

    def test_evidence(self):
        config = self.write("config.json", json.dumps({"evidence": str(self.folder / "evidence")}))
        state = self.exam(config=json.loads(config.read_text()))
        gate = gates.Evidence(state)
        (self.folder / "evidence").mkdir()
        with self.assertRaises(gates.Missing):
            gate.check("races")
        log = self.write("log.txt", "ten races")

        def record(name, **values):
            arguments = {"config": config, "candidate": state.candidate, "cpu": "v3", "name": name, "result": "pass",
                         "count": 10, "by": "somebody", "notes": "fine", "file": log, **values}
            return self.quiet(exam.main, ["evidence", *(str(x) for k, v in arguments.items() for x in (f"--{k}", v))])

        self.assertEqual(record("races"), 0)
        self.assertEqual(gate.check("races")["count"], 10)
        self.assertEqual(record("races"), 2)    # never written over
        self.assertEqual(record("no such check"), 2)
        self.assertEqual(record("online", result="fail"), 0)
        with self.assertRaises(Failed):
            gate.check("online")
        folder = self.folder / "evidence" / f"races-{gates.RID}-v3"
        entry = read_json(folder / "evidence.json")
        write_json(folder / "evidence.json", {**entry, "count": 9})
        with self.assertRaises(NotRun):
            gate.check("races")
        write_json(folder / "evidence.json", entry)
        self.write(f"evidence/races-{gates.RID}-v3/log.txt", "nine races")
        with self.assertRaises(NotRun):
            gate.check("races")
        self.write(f"evidence/races-{gates.RID}-v3/log.txt", "ten races")
        gate.check("races")
        state.candidate_files = {"sdk.json": "0"}
        with self.assertRaises(Failed):
            gate.check("races")

    def test_kinds_are_not_part_of_the_exam(self):
        self.assertFalse([name for name in exam.exam_files() if name.startswith("kinds/")])
        for target in PLAN["targets"]:
            self.assertTrue((exam.HERE / "kinds" / f"{target}.txt").is_file(), target)

    def test_line_endings(self):
        self.assertEqual(exam.text_sha256(self.write("a", "1\r\n2\r\n")), exam.text_sha256(self.write("b", "1\n2\n")))


class Synthetic(Case):
    def compare(self, broken=(), corpora=("generated",), more=()):
        """returns the exit code, what was printed and the caches, with a function test that fails where it is told to."""
        out, caches = self.folder / f"out-{len(list(self.folder.glob('out-*')))}", []
        self.programs("generated")
        for name in OTHERS:
            self.programs(name, *gates.PROGRAMS[name].functions)
        self.compared = []

        def function_test(state, name, generated, profile, folder, *more):
            self.assertEqual(more, ("--complete",))
            self.compared.append((state.cpu, name, generated.name, profile))
            caches.append(state.cache)
            wrong = (state.cpu, folder.name) in broken
            folder.mkdir()
            write_json(folder / "report.json", {"status": "fail" if wrong else "pass",
                                                "different": [f"func_{i}\tdifferent\tcold: r3" for i in range(60)] if wrong else []})
            (folder / "candidate").mkdir()
            for file in ("functions.tsv", "candidate/fastgen.log", "candidate/program.exe", "candidate/guest.obj"):
                (folder / file).write_text("made up")
            (folder / "candidate/empty.log").touch()
            state.calls[name] = {"shards": 1, "sites": 1, "conditions": 7, "wrong": []}
            if wrong:
                raise Failed("60 functions differ")
            return {"tested": 3}
        printed = io.StringIO()
        with mock.patch.object(synthetic, "function_test", function_test), contextlib.redirect_stdout(printed), \
                contextlib.redirect_stderr(io.StringIO()):
            code = synthetic.main(["--sdk", str(self.folder), "--cxx", "clang++", "--out", str(out), *more,
                                   *(word for name in corpora for word in (f"--{name}", str(self.folder / name)))])
        return code, printed.getvalue(), caches, out

    def test_all_pass(self):
        code, printed, caches, _ = self.compare()
        self.assertEqual(code, 0)
        self.assertEqual(len(re.findall("^pass .* 7 call conditions$", printed, re.M)), 4)
        # base and mod share clang's objects, processor levels don't
        self.assertEqual(caches[0], caches[1])
        self.assertEqual(caches[2], caches[3])
        self.assertNotEqual(caches[0], caches[2])
        self.assertIn(gates.RID, caches[0].name)

    def test_failure_is_named_and_the_rest_still_runs(self):
        code, printed, caches, out = self.compare({("v2", "base")})
        self.assertEqual((code, len(caches), len(re.findall("^pass ", printed, re.M))), (1, 4, 3))
        self.assertIn("func_0\tdifferent\tcold: r3", printed)
        self.assertIn("and 10 more", printed)
        kept = {p.relative_to(out / "evidence").as_posix() for p in (out / "evidence").rglob("*") if p.is_file()}
        self.assertEqual(kept, {f"{cpu}-{profile}/{file}" for cpu in ("v2", "v3") for profile in ("base", "mod")
                                for file in ("report.json", "functions.tsv", "candidate/fastgen.log")})

    def test_all_programs(self):
        code, printed, caches, out = self.compare(corpora=("detail", "extra", "generated", "pressure"))
        self.assertEqual((code, len(re.findall("^pass ", printed, re.M))), (0, 16))
        self.assertEqual(self.compared, [(cpu, f"{name} {profile}", folder, profile) for cpu in ("v2", "v3")
                                         for name, folder in (("made-up", "generated"), *((name, name) for name in OTHERS))
                                         for profile in ("base", "mod")])
        self.assertEqual([len(set(caches[:8])), len(set(caches[8:])), len(set(caches))], [1, 1, 2])
        self.assertEqual({p.name for p in (out / "evidence").iterdir()},
                         {f"{cpu}-{name}{profile}" for cpu in ("v2", "v3") for name in ("", *(f"{name}-" for name in OTHERS))
                          for profile in ("base", "mod")})

    def test_failed_programs(self):
        for name in OTHERS:
            code, printed, caches, out = self.compare({("v3", f"{name}-mod")}, ("generated", *OTHERS))
            self.assertEqual((code, len(caches), len(re.findall("^pass ", printed, re.M))), (1, 16, 15))
            self.assertRegex(printed, f"(?m)^fail .*/v3 {name}-mod: 60 functions differ$")
            self.assertEqual(read_json(out / f"evidence/v3-{name}-mod/report.json")["status"], "fail")
            self.assertEqual(read_json(out / "evidence/v3-mod/report.json")["status"], "pass")

    def test_only_some_programs(self):
        for name in OTHERS:
            code, _, _, out = self.compare(corpora=(name,), more=("--cpu", "v2"))
            self.assertEqual(code, 0)
            self.assertEqual(self.compared, [("v2", f"{name} {profile}", name, profile) for profile in ("base", "mod")])
            self.assertEqual({p.name for p in (out / "evidence").iterdir()}, {f"v2-{name}-base", f"v2-{name}-mod"})

    def test_other_programs_are_refused(self):
        self.write("game/base_translation_output.json")
        game, normal, pressure, extra = (str(self.folder / name) for name in ("game", "generated", "pressure", "extra"))
        for corpora, more in (((), ()), ((), ("--generated", game)), *(((), (f"--{name}", game)) for name in OTHERS),
                              # one bad folder stops it before the good one
                              *((("generated",), (f"--{name}", normal)) for name in OTHERS),
                              (("pressure",), ("--generated", game)), ((), ("--pressure", extra, "--extra", pressure)),
                              # nothing is compared twice under two names
                              (("extra",), ("--detail", extra)), (("pressure",), ("--generated", pressure))):
            code, _, caches, out = self.compare(corpora=corpora, more=more)
            with self.subTest(corpora=corpora, more=more):
                self.assertEqual((code, caches, out.exists()), (2, [], False))


if __name__ == "__main__":
    unittest.main()
