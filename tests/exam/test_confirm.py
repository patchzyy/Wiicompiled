"""every row of a report has to say what was seen, about this candidate and the same things as the other rows."""
import copy
import hashlib
import json
import unittest
from unittest import mock

import exam
import gates
from common import Failed, NotRun
from test_exam import PLAN

MAIN = gates.MAIN
# games with more than one program
MORE = {"black-ops": ("zombies.dol",), "wii-sports": ("menu.dol", "training.dol")}
JUMP = PLAN["scenes_of_any_game"][0]


def digest(*words):
    return hashlib.sha256(" ".join(words).encode()).hexdigest()


def sdk_files(rid, cpu):
    names = ("tools/fastgen" + (".exe" if rid == "win-x64" else ""), f"lib/{cpu}/libfastgen_support.a", f"lib/{cpu}/kinds.txt")
    return {name: digest(rid, name) for name in names}


def good_report(rid, cpu):
    """what a complete run writes, with a made-up checksum for everything it looked at."""
    files, games = sdk_files(rid, cpu), PLAN["games"]
    fastgen, support, kinds = files.values()
    generator = {"fastgen_sha256": fastgen, "support_sha256": support}
    programs = {game: (MAIN, *MORE.get(game, ())) for game in games}
    exported = {name: digest("generated", name) for name in gates.PROGRAMS}

    def test(name, profile, complete, generated):
        return {"total": 5000, "tested": 5000, "equal": 5000, "different": 0, "unfinished_functions": [], "profile": profile,
                "complete": complete, "generated_sha256": generated, **generator, "report_sha256": digest("functions", name)}

    def both(make):
        """the same for every program of every game."""
        return {game: {"programs": {program: make(game, program, gates.planned_profile(games[game], program)) for program in own}}
                for game, own in programs.items()}

    def objects(game, program):
        return digest("objects", game, program)
    translator = {"tests": {"tests": 900}}
    for name in gates.PROGRAMS:
        before = "" if name == "made-up" else f"{name} "
        translator[f"{before}programs"] = {"tests": 1, "generated_sha256": exported[name]}
        for profile in ("base", "mod"):
            translator[f"{before}{profile}"] = test(f"{name} {profile}", profile, True, exported[name])
    functions = both(lambda game, program, profile: {**test(gates.test_name(game, program), profile, False, digest("code", game, program)),
                                                     "objects_sha256": objects(game, program)})
    tested = {name: translator[name.removeprefix("made-up ")] for name in gates.MADE_UP}
    tested |= {gates.test_name(game, program): own for game, row in functions.items() for program, own in row["programs"].items()}

    def calls(name):
        return {"shards": 1, "sites": 2, "conditions": 3, "report_sha256": tested[name]["report_sha256"]}

    def order(name, profile, complete):
        count = 5000 if complete else PLAN["limits"]["memory_order_functions"]
        return {"total": 5000, "tested": count, "equal": count, "different": 0, "accesses": 9, "allowed": 0, "profile": profile,
                **generator, "report_sha256": digest("order", name)}

    def cases(mode, game, **numbers):
        return [{"case": "one.json", "case_sha256": digest(mode, game), "exe_sha256": digest("exe", game, MAIN), **numbers,
                 "report_sha256": digest("report", mode, game)}]

    def scenes(mode, game):
        return sorted([*games[game].get("scenes", {}).get(mode, []), *([JUMP] if (mode, game) == ("replay", "cars-2") else [])])
    played = [game for game in games if games[game]["replay_frames"]]
    numbers = {
        "release": {"": {"files": len(files), "installer": None}},
        "self-tests": {name: {"tests": 5} for name in gates.SelfTests(None).subjects()},
        "native-tests": {"": {"tests": 100}},
        "translator": translator,
        "build": {game: {"programs": {program: {"exe_sha256": digest("exe", game, program), "objects": 9,
                                                "objects_sha256": objects(game, program)} for program in own},
                         "skipped_programs": [], "target_seconds": {"compile": 9.5, "link": 4.0, "total": 30.0}}
                  for game, own in programs.items()},
        "functions": functions,
        "calls": {**{name: calls(name) for name in gates.MADE_UP},
                  **both(lambda game, program, _: calls(gates.test_name(game, program)))},
        "memory-order": {**{name: order(name, profile, True) for name, profile in gates.MemoryOrder.MADE_UP.items()},
                         **both(lambda game, program, profile: order(gates.test_name(game, program), profile, False))},
        "kinds": {"": {"used": 300, "proven": 310, "kinds_sha256": kinds,
                       "reports": {name: own["report_sha256"] for name, own in tested.items()}}},
        "instructions": {"": {"files": 90, "instructions": 10000, "exceptions": 3, "linked_only": [],
                              "objects": {game: {program: objects(game, program) for program in own} for game, own in programs.items()}}},
        "old-cpu": {"": {"cpu": "x86-64-v2", "exe_sha256": {program: digest("exe", "mario-kart", program)
                                                            for program in programs["mario-kart"]}}},
        "accuracy": {mode: {"results": 50, "unscored": [], "report_sha256": digest("accuracy", mode)} for mode in ("fastgen", "clang")},
        "replay": {JUMP: {"games": ["cars-2"]}, **{game: {
            "cases": cases("replay", game, frames=36000, equal_frames=36000, recording_sha256=digest("recording", game)),
            "scenes": scenes("replay", game)} for game in played}},
        "counted-calls": {game: {
            "sites": {"total": 9, "reached": 8}, "decisions": {"a": 1},
            "recordings": [{"case": "one.json", "case_sha256": digest("replay", game), "frames": 36000, "calls": 9}],
            "mod_hooks": {"total": 3 if games[game]["mod"] else 0, "replayed": 0, "direct": 0, "missing": []}, **generator,
            "report_sha256": digest("counted", game)} for game in played},
        "speed": {game: {"cases": cases("speed", game, difference_percent=4, upper_percent=5.5, p95_percent=6, pairs=10),
                         "scenes": scenes("speed", game)} for game in games if games[game]["speed"]},
        "soak": {game: {"cases": cases("soak", game, seconds=7200, crashes=0), "scenes": []} for game in games if games[game]["soak"]},
        "evidence": {name: {"by": "somebody", "date": "2027-01-02", "notes": "fine", "count": item["count"],
                            "files": {"log.txt": digest("evidence", name)}} for name, item in PLAN["evidence"].items()}}
    rows = [{"gate": gate, "subject": subject, "status": "pass", "numbers": numbers[gate][subject]}
            for gate, subjects in exam.expected_subjects(PLAN, cpu).items() for subject in subjects]
    return json.loads(json.dumps({"rid": rid, "cpu": cpu, "status": "pass", "gates": rows}))


class Confirm(unittest.TestCase):
    def confirm(self, report, files=None):
        exam.confirm(PLAN, report, files or sdk_files(report["rid"], report["cpu"]))

    def refused(self, gate, subject, edit, error=(Failed, NotRun)):
        """edit changes the numbers of one row, or returns other ones."""
        report = copy.deepcopy(self.good["v2"])
        row = next(row for row in report["gates"] if (row["gate"], row["subject"]) == (gate, subject))
        other = edit(row["numbers"])
        if other is not None:
            row["numbers"] = other
        self.assertNotEqual(report, self.good["v2"])
        with self.assertRaises(error):
            self.confirm(report)

    @classmethod
    def setUpClass(cls):
        cls.good = {cpu: good_report("win-x64", cpu) for cpu in ("v2", "v3")}

    def test_complete(self):
        for target in PLAN["targets"]:
            with self.subTest(target):
                self.confirm(good_report(*target.split("/")))

    def test_rows_without_measurements(self):
        # v2 has every gate
        for row in self.good["v2"]["gates"]:
            for numbers in ({}, {"n": 1}, "pass"):
                with self.subTest(f"{row['gate']} {row['subject']}", numbers=numbers):
                    self.refused(row["gate"], row["subject"], lambda _: numbers)
        report = copy.deepcopy(self.good["v3"])
        del report["gates"][0]["numbers"]
        with self.assertRaisesRegex(NotRun, "nothing about release"):
            self.confirm(report)

    def test_counts_of_nothing(self):
        for gate, subject, *names in (
                ("release", "", "files"), ("self-tests", "exam", "tests"), ("native-tests", "", "tests"), ("translator", "tests", "tests"),
                ("translator", "programs", "tests"), ("translator", "extra base", "total", "tested", "equal"),
                ("calls", "made-up mod", "shards", "sites", "conditions"), ("memory-order", "made-up base", "total", "tested", "equal"),
                ("kinds", "", "used", "proven"), ("instructions", "", "files", "instructions"), ("accuracy", "clang", "results"),
                ("evidence", "races", "count")):
            for name in names:
                for value in (0, None):
                    with self.subTest(gate, subject=subject, name=name, value=value):
                        self.refused(gate, subject, lambda numbers: numbers.update({name: value}))

    def test_another_candidate(self):
        for cpu, report in self.good.items():
            files = sdk_files("win-x64", cpu)
            for name in files:
                for other in ({**files, name: "0" * 64}, {one: value for one, value in files.items() if one != name}):
                    with self.subTest(cpu, name=name, files=len(other)), self.assertRaises((Failed, NotRun)):
                        self.confirm(report, other)
            with self.assertRaises((Failed, NotRun)):
                self.confirm(report, {**files, "more": "0" * 64})
            # the same report for the other system
            with self.assertRaises((Failed, NotRun)):
                self.confirm(report, sdk_files("linux-x64", cpu))

    def test_every_program_of_a_game(self):
        for game, others in MORE.items():
            for gate in ("functions", "calls", "memory-order"):
                for program in (MAIN, *others):
                    with self.subTest(gate, program=program):
                        self.refused(gate, game, lambda numbers: numbers["programs"].pop(program) and None, NotRun)
                with self.subTest(gate):
                    self.refused(gate, game, lambda numbers: numbers["programs"].update(more=numbers["programs"][MAIN]), NotRun)
            for program in others:
                name = f"{game}/{program}"
                self.refused("functions", game, lambda numbers: numbers["programs"][program].update(different=1), Failed)
                self.refused("functions", game, lambda numbers: numbers["programs"][program].update(equal=4949), Failed)
                self.refused("functions", game, lambda numbers: numbers["programs"][program].update(objects_sha256=digest("x")), Failed)
                self.refused("functions", game, lambda numbers: numbers["programs"][program].update(fastgen_sha256=digest("x")), Failed)
                self.refused("functions", game, lambda numbers: numbers["programs"][program].update(profile="mod"), NotRun)
                self.refused("calls", game, lambda numbers: numbers["programs"][program].update(conditions=0), NotRun)
                self.refused("memory-order", game, lambda numbers: numbers["programs"][program].update(tested=10, equal=10), NotRun)
                self.refused("memory-order", game, lambda numbers: numbers["programs"][program].update(support_sha256=digest("x")), Failed)
                self.refused("kinds", "", lambda numbers: numbers["reports"].pop(name) and None, NotRun)
                self.refused("instructions", "", lambda numbers: numbers["objects"][game].pop(program) and None, NotRun)

    def test_builds(self):
        self.refused("build", "mario-kart", lambda numbers: numbers.update(skipped_programs=["second.dol"]))
        self.refused("build", "mario-kart", lambda numbers: numbers.pop("skipped_programs"))
        self.refused("build", "mario-kart", lambda numbers: numbers["target_seconds"].update(compile=20.1), Failed)
        self.refused("build", "mario-kart", lambda numbers: numbers["target_seconds"].update(link=0), NotRun)
        for name, value in (("objects", 0), ("exe_sha256", "1"), ("objects_sha256", None)):
            with self.subTest(name):
                self.refused("build", "black-ops", lambda numbers: numbers["programs"]["zombies.dol"].update({name: value}), NotRun)
        # other rows are about the program this one describes
        for name in ("exe_sha256", "objects_sha256"):
            with self.subTest(name):
                self.refused("build", "mario-kart", lambda numbers: numbers["programs"][MAIN].update({name: digest("x")}))
        self.refused("old-cpu", "", lambda numbers: numbers["exe_sha256"].update({MAIN: digest("x")}), NotRun)
        self.refused("old-cpu", "", lambda numbers: numbers.update(cpu="x86-64-v3"), NotRun)

    def test_function_tests(self):
        for subject in (name.removeprefix("made-up ") for name in gates.MADE_UP):
            other = "mod" if subject.endswith("base") else "base"
            for error, change in ((Failed, {"different": 1}), (Failed, {"equal": 4949}), (Failed, {"support_sha256": digest("x")}),
                                  (NotRun, {"complete": False}), (NotRun, {"profile": other}), (NotRun, {"report_sha256": None}),
                                  (NotRun, {"tested": 4999, "equal": 4999}), (NotRun, {"generated_sha256": digest("x")})):
                with self.subTest(subject, **change):
                    self.refused("translator", subject, lambda numbers: numbers.update(change), error)
            # the calls, and the list of proven kinds, are from this test and no other
            self.refused("translator", subject, lambda numbers: numbers.update(report_sha256=digest("x")), NotRun)
        exported = digest("generated", "made-up")
        self.refused("translator", "detail programs", lambda numbers: numbers.update(generated_sha256=exported), NotRun)
        self.refused("translator", "detail programs", lambda numbers: numbers.update(tests=2), NotRun)
        self.refused("memory-order", "made-up mod", lambda numbers: numbers.update(equal=4999), Failed)
        self.refused("memory-order", "made-up mod", lambda numbers: numbers.update(profile="base"), NotRun)
        self.refused("kinds", "", lambda numbers: numbers.update(used=311), NotRun)
        self.refused("native-tests", "", lambda numbers: numbers.update(tests=3), NotRun)

    def test_played_games(self):
        def case(**values):
            return lambda numbers: numbers["cases"][0].update(values)
        for gate in ("replay", "speed", "soak"):
            with self.subTest(gate):
                self.refused(gate, "black-ops", case(exe_sha256=digest("x")), Failed)
                self.refused(gate, "black-ops", case(report_sha256=None), NotRun)
                self.refused(gate, "black-ops", lambda numbers: numbers.update(cases=[]), NotRun)
        self.refused("replay", "mario-kart", case(equal_frames=35999), Failed)
        self.refused("replay", "mario-kart", case(frames=35999, equal_frames=35999), NotRun)
        self.refused("replay", "mario-kart", case(recording_sha256=None), NotRun)
        self.refused("replay", "retro-rewind", lambda numbers: numbers["scenes"].remove("menus"), NotRun)
        self.refused("replay", "cars-2", lambda numbers: numbers["scenes"].clear(), NotRun)
        self.refused("replay", JUMP, lambda numbers: numbers.update(games=["mario-kart"]), NotRun)
        self.refused("replay", JUMP, lambda numbers: numbers.update(games=[]), NotRun)
        self.refused("speed", "mario-kart", case(upper_percent=15.1), Failed)
        self.refused("speed", "mario-kart", case(p95_percent=20.1), Failed)
        for value in (None, float("nan"), float("inf")):
            self.refused("speed", "mario-kart", case(upper_percent=value), NotRun)
        self.refused("soak", "mario-kart", case(crashes=1), Failed)
        self.refused("soak", "mario-kart", case(seconds=7199), NotRun)

    def test_counted_calls(self):
        for name, edit in {
                "other recordings": lambda numbers: numbers["recordings"][0].update(case_sha256=digest("x")),
                "no recordings": lambda numbers: numbers["recordings"].clear(),
                "no calls": lambda numbers: numbers["recordings"][0].update(calls=0),
                "nothing reached": lambda numbers: numbers["sites"].update(reached=0),
                "a hook that never ran": lambda numbers: numbers["mod_hooks"].update(missing=["a"]),
                "no hooks": lambda numbers: numbers["mod_hooks"].update(total=0),
                "another fastgen": lambda numbers: numbers.update(fastgen_sha256=digest("x"))}.items():
            with self.subTest(name):
                self.refused("counted-calls", "retro-rewind", edit)

    def test_evidence(self):
        for change in ({"count": 9}, {"by": ""}, {"notes": None}, {"files": {}}, {"files": {"log.txt": "1"}}):
            with self.subTest(change):
                self.refused("evidence", "races", lambda numbers: numbers.update(change), NotRun)

    def test_a_run_says_it_first(self):
        """not only the one who publishes finds out."""
        state = gates.Exam(PLAN, {}, None, mock.MagicMock(), "v3", None)
        report = copy.deepcopy(self.good["v3"])
        with mock.patch.object(exam, "still_the_same"), mock.patch.object(exam.release, "read_sdk") as sdk, \
                mock.patch.object(exam, "RID", "win-x64"):
            sdk.return_value.files = sdk_files("win-x64", "v3")
            exam.finish(state, report)
            report["gates"][-1]["numbers"]["files"] = {}
            with self.assertRaisesRegex(NotRun, "^win-x64/v3 evidence .*nothing shows it"):
                exam.finish(state, report)


if __name__ == "__main__":
    unittest.main()
