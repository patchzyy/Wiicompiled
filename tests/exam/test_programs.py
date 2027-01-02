"""every program of a game is compared, and a kind only counts as proven by the test its report is about."""
import shutil
import unittest
from pathlib import Path
from unittest import mock

import exam
import gates
from common import EXE, Failed, NotRun, generated_sha256, read_json, sha256, write_json
from test_exam import PLAN, Case

MAIN = gates.MAIN
GAME, OTHER = "black-ops", "zombies.dol"


class Tests(Case):
    def function_run(self, name, used, proven=None, profile="base", complete=True, **values):
        """what a function test leaves behind. returns what the exam's report says about it."""
        proven, kinds = used if proven is None else proven, {}
        for what, file, listed in (("used", "candidate/objects/kinds.txt", used), ("proven", "proven_kinds.txt", proven)):
            kinds[what] = len(listed)
            kinds[f"{what}_sha256"] = sha256(self.write(f"{name}/{file}", "".join(f"{kind}\n" for kind in sorted(listed))))
        report = {"check": "functions", "status": "pass", "cpu": "v3", "profile": profile, "complete": complete,
                  "sdk": {"rid": "win-x64", "buildId": "b"}, "fastgen_sha256": "1", "support_sha256": "2", "generated_sha256": "3",
                  "functions": {"total": 2, "tested": 2, "equal": 2, "different": 0}, "unfinished": [],
                  "mistakes": {"wrong add": {"made": 1, "noticed": 1}},
                  "calls": {"shards": 1, "sites": 2, "conditions": 3, "wrong": []},
                  "kinds": {**kinds, "unproven": sorted(set(used) - set(proven))}, **values}
        path = self.folder / name / "report.json"
        write_json(path, report)
        return {"tested": 2, "profile": profile, "complete": complete, "generated_sha256": report["generated_sha256"],
                "report_sha256": sha256(path)}


class FunctionReport(Tests):
    def read(self, code=0, cpu="v3", profile="base", complete=True):
        return gates.function_report(self.folder / "test", code, cpu, profile, complete)

    def test_what_was_proven(self):
        self.function_run("test", ["a", "b"])
        self.assertEqual(self.read()[1:], ({"a", "b"}, {"a", "b"}))
        # a game can need the made-up programs for some
        self.function_run("test", ["a", "b"], ["a"], complete=False)
        self.assertEqual(self.read(complete=False)[1:], ({"a", "b"}, {"a"}))
        self.function_run("test", ["a", "b"], ["a"])
        with self.assertRaisesRegex(Failed, "1 kinds are not proven"):
            self.read()

    def test_another_test(self):
        self.function_run("test", ["a"])
        for values in ({"code": 1}, {"cpu": "v2"}, {"profile": "mod"}, {"complete": False}):
            with self.subTest(values), self.assertRaises(NotRun):
                self.read(**values)
        for name, value in (("check", "memory-order"), ("complete", None), ("profile", None), ("status", "not_run"), ("status", None)):
            self.function_run("test", ["a"], **{name: value})
            with self.subTest(name, value=value), self.assertRaises(NotRun):
                self.read()
        self.function_run("test", ["a"], status="fail")
        with self.assertRaises(Failed):
            self.read()

    def test_lists_of_another_report(self):
        for file in ("proven_kinds.txt", "candidate/objects/kinds.txt"):
            for text in ("a\nb\nc\n", "a\n", ""):
                self.function_run("test", ["a", "b"])
                self.write(f"test/{file}", text)
                with self.subTest(file, text=text), self.assertRaisesRegex(Failed, "isn't the list"):
                    self.read()

    def test_numbers_that_contradict_the_lists(self):
        self.function_run("test", ["a", "b"], ["a"], complete=False)
        good = read_json(self.folder / "test/report.json")
        for change in ({"used": 3}, {"proven": 2}, {"unproven": []}, {"unproven": ["a"]}, {"unproven": None}, {"used_sha256": None},
                       {"proven_sha256": None}):
            write_json(self.folder / "test/report.json", {**good, "kinds": {**good["kinds"], **change}})
            with self.subTest(change), self.assertRaises((Failed, NotRun)):
                self.read(complete=False)
        for kinds in (None, {}):
            write_json(self.folder / "test/report.json", {**good, "kinds": kinds})
            with self.assertRaises((Failed, NotRun)):
                self.read(complete=False)
        # proven, but not by anything in this program
        self.function_run("test", ["a"], ["a", "b"], complete=False)
        with self.assertRaisesRegex(Failed, "unproven"):
            self.read(complete=False)
        self.function_run("test", [], complete=False)
        with self.assertRaisesRegex(NotRun, "no kinds"):
            self.read(complete=False)


class SecondPrograms(Tests):
    """a game with one more program, both with an object of the same name."""

    def setUp(self):
        super().setUp()
        self.state = self.exam(config={"cxx": str(self.write("clang++")), "games": {GAME: {"disc": "a"}}})
        self.state.plan = {**PLAN, "games": {GAME: PLAN["games"][GAME]}}
        self.state.out.mkdir()
        self.fastgen = self.write(f"sdk/tools/fastgen{EXE}", "fastgen")
        self.support = self.write("sdk/lib/v3/libfastgen_support.a", "support")
        self.folders = {MAIN: "work", OTHER: f"work/programs/{OTHER}"}
        for name, folder in self.folders.items():
            self.write(f"{folder}/generated/build_shards/fastgen.tsv", name)
            self.write(f"{folder}/objects/code/accounting.tsv", "base\tfunc_1\n")
            for place in ("code", "game"):
                self.write(f"{folder}/objects/{place}/same{gates.OBJECT}", f"{place} of {name}")
        self.record = {"exeSha256": "1", "programs": [{"name": OTHER, "exeSha256": "2"}],
                       "objects": {name: gates.code_objects(self.folder / folder) for name, folder in self.folders.items()}}
        self.state.builds[GAME] = (self.folder / "work", self.record)

    def compare(self, changes=None, files=None):
        """the function gate. changes: program -> what its report says instead, files: program -> text of the object it tested."""
        started = {}
        shutil.rmtree(self.state.out)
        self.state.out.mkdir()

        def program(arguments, log, timeout=0):
            values = dict(zip(map(str, arguments), map(str, arguments[1:])))
            generated, out = Path(values["--generated"]), Path(values["--out"])
            name = next(name for name, folder in self.folders.items() if generated == self.folder / folder / "generated")
            started[name] = out.relative_to(self.state.out).as_posix()
            file = f"same{gates.OBJECT}"
            text = (files or {}).get(name) or (generated.parent / "objects/code" / file).read_text()
            inside = out.relative_to(self.folder).as_posix()
            self.write(f"{inside}/candidate/objects/{file}", text)
            report = {"fastgen_sha256": sha256(self.fastgen), "support_sha256": sha256(self.support),
                      "generated_sha256": generated_sha256(generated), **(changes or {}).get(name, {})}
            self.function_run(inside, ["a", f"only in {name}"], ["a"], values["--profile"], "--complete" in values, **report)
            return 0
        with mock.patch.object(gates, "run_program", program):
            return gates.Functions(self.state).check(GAME)["programs"], started

    def test_functions_of_both(self):
        numbers, started = self.compare()
        self.assertEqual(started, {MAIN: f"functions/{GAME}", OTHER: f"programs/{GAME}/{OTHER}"})
        self.assertEqual(numbers.keys(), started.keys())
        self.assertEqual(self.state.tested.keys(), {GAME, f"{GAME}/{OTHER}"})
        self.assertEqual(len({own["objects_sha256"] for own in numbers.values()}), 2)
        for name, own in numbers.items():
            self.assertEqual(own["report_sha256"], sha256(self.state.out / started[name] / "report.json"))

    def test_wrong_only_in_the_second(self):
        few = {"total": 200, "tested": 200, "equal": 190, "different": 0}
        for name, error, change in (("a difference", Failed, {"status": "fail", "reason": "1 function differs"}),
                                    ("too few ended", Failed, {"functions": few}), ("another fastgen", Failed, {"fastgen_sha256": "0"}),
                                    ("other functions", NotRun, {"generated_sha256": "0"}),
                                    ("mistakes missed", NotRun, {"mistakes": {"wrong add": {"made": 1, "noticed": 0}}})):
            with self.subTest(name), self.assertRaises(error):
                self.compare({OTHER: change})
        with self.assertRaisesRegex(Failed, "other objects"):
            self.compare(files={OTHER: f"code of {MAIN}"})

    def test_programs_nobody_looked_at(self):
        for change in ([], [{"name": "another", "exeSha256": "2"}], [*self.record["programs"], {"name": "another", "exeSha256": "3"}]):
            with self.subTest(change), self.assertRaisesRegex(Failed, "the work folder"):
                gates.programs_of(self.folder / "work", {**self.record, "programs": change})

    def test_calls_of_both(self):
        self.compare()
        gate = gates.Calls(self.state)
        self.assertEqual(gate.check(GAME)["programs"].keys(), {MAIN, OTHER})
        self.compare({OTHER: {"calls": {"shards": 1, "sites": 1, "conditions": 1, "wrong": ["checks_0.cpp: static assertion failed"]}}})
        with self.assertRaisesRegex(Failed, "1 differently"):
            gate.check(GAME)
        del self.state.calls[f"{GAME}/{OTHER}"]
        with self.assertRaisesRegex(NotRun, OTHER):
            gate.check(GAME)

    def test_memory_order_of_both(self):
        started = []

        def program(arguments, log, timeout=0):
            values = dict(zip(map(str, arguments), map(str, arguments[1:])))
            started.append(Path(values["--generated"]).relative_to(self.folder).as_posix())
            wrong = len(started) == 4
            Path(values["--out"]).mkdir()
            write_json(Path(values["--out"]) / "report.json", {
                "check": "memory-order", "status": "pass", "cpu": "v3", "profile": "base", "complete": False,
                "fastgen_sha256": sha256(self.fastgen), "support_sha256": sha256(self.support),
                "functions": {"total": 9, "tested": 9, "equal": 8 if wrong else 9, "different": int(wrong)},
                "mistakes": {"store twice": {"made": 1, "noticed": 1}}})
            return 0
        with mock.patch.object(gates, "run_program", program):
            self.assertEqual(gates.MemoryOrder(self.state).check(GAME)["programs"].keys(), {MAIN, OTHER})
            self.assertEqual(started, [f"{folder}/generated" for folder in self.folders.values()])
            shutil.rmtree(self.state.out)
            # the fourth is the second program again
            with self.assertRaisesRegex(Failed, "8 of 9"):
                gates.MemoryOrder(self.state).check(GAME)

    def test_instructions_of_every_object(self):
        gate, seen = gates.Instructions(self.state), {}

        def judge(files):
            seen.update({name: path.read_text() for name, path in files.items()})
            return {"files": len(files), "instructions": 1, "exceptions": 0}
        with mock.patch.object(gate, "shipped", lambda: ({}, [])), mock.patch.object(gate, "judge", judge):
            numbers = gate.check("")
        file = f"same{gates.OBJECT}"
        self.assertEqual(seen, {f"{prefix}/{place}/{file}": f"{place} of {name}" for name, prefix in
                                ((MAIN, GAME), (OTHER, f"{GAME}/{OTHER}")) for place in ("code", "game")})
        self.assertEqual(numbers["files"], 4)
        self.assertEqual(numbers["objects"][GAME].keys(), {MAIN, OTHER})

    def test_kinds_of_both(self):
        self.compare()
        every = ["a", f"only in {MAIN}", f"only in {OTHER}"]
        for name, folder in gates.MADE_UP.items():
            self.function_run(f"out/{folder}", every, profile=name.rpartition(" ")[2])
            self.state.tested[name] = self.state.out / folder
        listed = self.write("sdk/lib/v3/kinds.txt", "".join(f"{kind}\n" for kind in every))
        gate = gates.Kinds(self.state)
        numbers = gate.check("")
        self.assertEqual((numbers["used"], numbers["proven"], numbers["kinds_sha256"]), (3, 3, sha256(listed)))
        self.assertEqual(numbers["reports"].keys(), {*gates.MADE_UP, GAME, f"{GAME}/{OTHER}"})
        # what only the second program uses has to be proven as well
        for name, folder in gates.MADE_UP.items():
            self.function_run(f"out/{folder}", every[:2], profile=name.rpartition(" ")[2])
        self.write("sdk/lib/v3/kinds.txt", "".join(f"{kind}\n" for kind in every[:2]))
        with self.assertRaisesRegex(Failed, f"never proven: .*only in {OTHER}"):
            gate.check("")
        del self.state.tested[f"{GAME}/{OTHER}"]
        with self.assertRaisesRegex(NotRun, OTHER):
            gate.check("")


class KindsGate(Tests):
    def setUp(self):
        super().setUp()
        self.state = self.exam()
        self.state.plan = {**PLAN, "games": {}}
        self.gate = gates.Kinds(self.state)

    def made_up(self, name, *used, **values):
        self.function_run(name, used, profile=name.rpartition(" ")[2], **values)
        self.state.tested[name] = self.folder / name

    def test_every_made_up_program_is_needed(self):
        self.write("sdk/lib/v3/kinds.txt", "a\n")
        for name in gates.MADE_UP:
            with self.subTest(name), self.assertRaisesRegex(NotRun, name):
                self.gate.check("")
            self.made_up(name, "a")
        self.assertEqual(self.gate.check("")["proven"], 1)
        # each has to prove all of its own
        for name in gates.MADE_UP:
            self.made_up(name, "a", "b", proven=["a"])
            with self.subTest(name), self.assertRaisesRegex(Failed, "1 kinds are not proven"):
                self.gate.check("")
            self.made_up(name, "a")

    def test_two_systems(self):
        common = {"add r64 reg"}
        systems = {"win-x64": common | {"fill r8 guest base"}, "linux-x64": common | {"fill r8 host base"}}
        for system, kinds in systems.items():
            for name in gates.MADE_UP:
                self.made_up(name, *kinds)
            other = next(listed for name, listed in systems.items() if name != system)
            self.write("sdk/lib/v3/kinds.txt", "".join(f"{kind}\n" for kind in kinds))
            self.assertEqual(self.gate.check("")["used"], 2)
            for listed in (other, kinds | other, set()):
                self.write("sdk/lib/v3/kinds.txt", "".join(f"{kind}\n" for kind in listed))
                with self.subTest(system, listed=sorted(listed)), self.assertRaises(Failed):
                    self.gate.check("")


class KindsCommand(Tests):
    """a run with the made-up programs, and a game with two programs."""

    def setUp(self):
        super().setUp()
        self.listed, self.linux = self.write("kinds/win-x64/v3.txt", "gone\n"), self.write("kinds/linux-x64/v3.txt", "old\n")
        self.rows, self.report = {}, {"rid": "win-x64", "cpu": "v3", "sdk": {"buildId": "b"}}
        for name in gates.MADE_UP:
            self.made_up(name)
        self.game()

    def made_up(self, name, *kinds, **values):
        numbers = self.function_run(f"run/{gates.MADE_UP[name]}", kinds or ["b"],
                                    **{"profile": name.rpartition(" ")[2], **values})
        self.row("translator", name.removeprefix("made-up "), numbers=numbers)

    def game(self, **values):
        """values: of the second program."""
        self.row("functions", GAME, numbers={"programs": {
            MAIN: self.function_run(f"run/functions/{GAME}", ["a", "b"], ["a"], complete=False),
            OTHER: self.function_run(f"run/programs/{GAME}/{OTHER}", ["b", "c"], ["c"], **{"complete": False, **values})}})

    def row(self, gate, subject, status="pass", numbers=None):
        self.rows[gate, subject] = {"gate": gate, "subject": subject, "status": status, **({"numbers": numbers} if numbers else {})}

    def kinds(self, code):
        write_json(self.write("run/report.json"), {**self.report, "gates": list(self.rows.values())})
        before = self.listed.read_bytes()
        with mock.patch.object(exam, "HERE", self.folder):
            self.assertEqual(self.quiet(exam.main, ["kinds", "--run", str(self.folder / "run")]), code)
        if code:
            self.assertEqual(self.listed.read_bytes(), before)

    def test_what_all_of_them_proved(self):
        for name in gates.MADE_UP:
            self.made_up(name, "b", f"only in {name}")
        self.kinds(0)
        self.assertEqual(self.listed.read_text().splitlines(), sorted(["a", "b", "c", *(f"only in {name}" for name in gates.MADE_UP)]))
        self.assertEqual(self.linux.read_bytes(), b"old\n")

    def test_every_made_up_program_has_to_pass(self):
        for name in gates.MADE_UP:
            subject = name.removeprefix("made-up ")
            good = self.rows["translator", subject]
            for status, code in (("fail", 1), ("not_run", 2), ("missing", 2), ("pass", 2)):
                self.row("translator", subject, status)
                with self.subTest(name, status=status):
                    self.kinds(code)
            del self.rows["translator", subject]
            with self.subTest(name):
                self.kinds(2)
            self.rows["translator", subject] = good
        self.kinds(0)

    def test_report_of_another_subject(self):
        """a test that passed, in the folder of another one."""
        folders = [*gates.MADE_UP.values(), f"functions/{GAME}", f"programs/{GAME}/{OTHER}"]
        for name in gates.MADE_UP:
            self.made_up(name, "b", f"only in {name}")
        for folder, other in zip(folders, [*folders[1:], folders[0]]):
            kept = self.folder / "kept"
            shutil.copytree(self.folder / "run" / folder, kept)
            shutil.copytree(self.folder / "run" / other, self.folder / "run" / folder, dirs_exist_ok=True)
            with self.subTest(folder, other=other):
                self.kinds(1)
            shutil.copytree(kept, self.folder / "run" / folder, dirs_exist_ok=True)
            shutil.rmtree(kept)
        self.kinds(0)

    def test_edited_lists(self):
        for folder in (*gates.MADE_UP.values(), f"functions/{GAME}", f"programs/{GAME}/{OTHER}"):
            for file in ("proven_kinds.txt", "candidate/objects/kinds.txt"):
                path = self.folder / "run" / folder / file
                before = path.read_bytes()
                path.write_bytes(before + b"never proven\n")
                with self.subTest(folder, file=file):
                    self.kinds(1)
                path.write_bytes(before)
        self.kinds(0)

    def test_tests_that_do_not_count(self):
        """the report and its row agree here, what was tested is wrong."""
        other_sdk = {"rid": "win-x64", "buildId": "older"}
        for values, code in (({"status": "fail"}, 1), ({"status": "not_run"}, 2), ({"cpu": "v2"}, 2), ({"check": "memory-order"}, 2),
                             ({"sdk": {"rid": "linux-x64", "buildId": "b"}}, 2), ({"sdk": other_sdk}, 2), ({"fastgen_sha256": "0"}, 2),
                             ({"support_sha256": "0"}, 2), ({"kinds": {"used": 1, "proven": 1, "unproven": []}}, 1)):
            for name in gates.MADE_UP:
                self.made_up(name, **values)
                with self.subTest(name, **values):
                    self.kinds(code)
                self.made_up(name)
            self.game(**values)
            with self.subTest(OTHER, **values):
                self.kinds(code)
            self.game()
        for name in gates.MADE_UP:
            other = "mod" if name.endswith("base") else "base"
            for values, code in (({"profile": other}, 2), ({"complete": False}, 2), ({"proven": []}, 1)):
                self.made_up(name, **values)
                with self.subTest(name, **values):
                    self.kinds(code)
            self.made_up(name)
        # a game never answers for all kinds, and only its main program can have code of a mod
        for values in ({"complete": True}, {"profile": "mod"}):
            self.game(**values)
            with self.subTest(OTHER, **values):
                self.kinds(2)
        self.game()
        self.kinds(0)

    def test_games(self):
        good = self.rows["functions", GAME]
        # a folder the report says nothing about
        for rows in ({}, {"status": "not_run"}):
            self.rows.pop(("functions", GAME), None)
            if rows:
                self.row("functions", GAME, **rows)
            self.kinds(2)
        self.row("functions", GAME, "fail")
        self.kinds(1)
        self.rows["functions", GAME] = {**good, "numbers": {"programs": {MAIN: good["numbers"]["programs"][MAIN]}}}
        self.kinds(2)
        # numbers of before there were programs
        self.rows["functions", GAME] = {**good, "numbers": good["numbers"]["programs"][MAIN]}
        self.kinds(2)
        # a game nobody has here
        self.rows["functions", GAME] = good
        self.row("functions", "mario-kart", "missing")
        self.kinds(0)
        # a program the report names and nobody can look at
        shutil.rmtree(self.folder / f"run/programs/{GAME}")
        self.kinds(2)
        shutil.rmtree(self.folder / "run/functions")
        shutil.rmtree(self.folder / "run/programs")
        del self.rows["functions", GAME]
        self.kinds(0)
        self.assertEqual(self.listed.read_bytes(), b"b\n")

    def test_each_system_has_its_own(self):
        self.report["rid"] = "linux-x64"
        self.kinds(2)
        sdk = {"sdk": {"rid": "linux-x64", "buildId": "b"}}
        for name in gates.MADE_UP:
            self.made_up(name, **sdk)
        self.game(**sdk)
        self.kinds(2)
        self.row("functions", GAME, numbers={"programs": {
            MAIN: self.function_run(f"run/functions/{GAME}", ["a"], complete=False, **sdk),
            OTHER: self.function_run(f"run/programs/{GAME}/{OTHER}", ["c"], complete=False, **sdk)}})
        self.kinds(0)
        self.assertEqual((self.listed.read_bytes(), self.linux.read_bytes()), (b"gone\n", b"a\nb\nc\n"))
        self.report["rid"] = "../elsewhere"
        self.kinds(2)


if __name__ == "__main__":
    unittest.main()
