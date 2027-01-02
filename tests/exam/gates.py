"""every gate of the exam: what it needs, how it is run, and the broken example it has to reject first."""
import copy
import hashlib
import json
import math
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path
from typing import NamedTuple

import binaries
import checks
import release
from common import EXE, JOBS, REPO, Failed, execute, files_sha256, generated_sha256, need, parallel, read_json, sha256, tool

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE / "functions"))
from image import OBJECT, WINDOWS  # noqa: E402

RID = "win-x64" if WINDOWS else "linux-x64"
PYTHON = [sys.executable, "-B"]


class Programs(NamedTuple):
    """made-up programs."""
    folder: str         # in a run
    test: str           # the one of the translator that writes them
    variable: str       # tells it where to
    functions: tuple    # only these programs have them


# the others are all of the first and many more, each for other kinds of code only games had
PROGRAMS = {
    "made-up": Programs("translator", "Translator.Tests.FastgenCoverageTests.SyntheticBroadwayProgramsReachTheShardWriter",
                        "WIICOMPILED_FASTGEN_CORPUS", ()),
    "pressure": Programs("translator/pressure", "Translator.Tests.FastgenPressureTests.ExportPressureCorpus",
                         "WIICOMPILED_FASTGEN_PRESSURE", ("func_80600000",)),
    "extra": Programs("translator/extra", "Translator.Tests.FastgenExtraTests.ExportExtraCorpus", "WIICOMPILED_FASTGEN_EXTRA",
                      ("func_80900000", "func_80A00000", "func_80B00000", "func_80C00000", "func_80D00000")),
    "detail": Programs("translator/detail", "Translator.Tests.FastgenDetailTests.ExportDetailCorpus", "WIICOMPILED_FASTGEN_DETAIL",
                       ("func_80E00000", "func_80F00000", "func_81000000", "func_81100000", "func_81200000"))}
# function test -> its folder in a run
MADE_UP = {f"{name} {profile}": f"{programs.folder}/{profile}" for name, programs in PROGRAMS.items() for profile in ("base", "mod")}
# the program a game starts with. the names of its other ones have no brackets
MAIN = "(game)"


def test_name(game, program):
    """of the function test of one program."""
    return game if program == MAIN else f"{game}/{program}"


def test_folder(game, program):
    return f"functions/{game}" if program == MAIN else f"programs/{game}/{program}"


def planned_profile(game, program):
    """a mod's own code is only in the main program. game: what the plan says about it."""
    return "mod" if program == MAIN and game["mod"] else "base"


class Missing(Exception):
    """the private config doesn't say what this gate needs."""


class Exam:
    """what the gates share, and what earlier gates leave for later ones."""

    def __init__(self, plan, config, sdk, candidate, cpu, out):
        self.plan, self.config, self.sdk, self.candidate, self.cpu, self.out = plan, config, sdk, candidate, cpu, out
        self.limits = plan["limits"]
        self.builds = {}    # game -> (work folder, build.json)
        self.tested = {}    # game -> output of the function test
        self.calls = {}     # game -> what the function test says about its calls
        self.scenes = {}    # game -> names of the scenes its replays showed
        # only to confirm a report
        self.rows = {}      # gate -> subject -> numbers
        self.sdk_files = {}     # path -> sha256 of the candidate's sdk

    def setting(self, name):
        value = self.config.get(name)
        if not value:
            raise Missing(f"the config has no {name}")
        return value

    def path(self, value):
        path = Path(value)
        need(path.is_absolute() and path.exists(), f"{value} is not an absolute path to something that exists")
        return path

    def game(self, name):
        value = self.config.get("games", {}).get(name)
        if not value:
            raise Missing(f"the config has no game {name}")
        return value

    @property
    def cxx(self):
        return self.path(self.setting("cxx"))

    @property
    def cache(self):
        return Path(self.config.get("cache") or self.out / "cache")

    def built(self, name):
        need(name in self.builds, f"there is no build of {name}")
        return self.builds[name]

    def programs(self, game):
        return programs_of(*self.built(game))

    def function_tests(self):
        """every name that has to be in tested."""
        return [*MADE_UP, *(test_name(game, program) for game in self.plan["games"] for program in self.programs(game))]

    def said(self, gate, subject):
        numbers = self.rows.get(gate, {}).get(subject)
        need(isinstance(numbers, dict), f"nothing about {gate} {subject}")
        return numbers

    def folder(self, *names):
        path = self.out.joinpath(*names)
        path.mkdir(parents=True)
        return path


def programs_of(work, record):
    """program -> the folder with what was translated and compiled for it. the builder puts all but the main one away."""
    folder, listed = work / "programs", sorted(program["name"] for program in record.get("programs", []))
    kept = sorted(path.name for path in folder.iterdir()) if folder.is_dir() else []
    if listed != kept:
        raise Failed(f"build.json has the programs {listed}, the work folder {kept}")
    return {MAIN: work, **{name: folder / name for name in listed}}


def executables(record):
    return {MAIN: record["exeSha256"], **{program["name"]: program["exeSha256"] for program in record.get("programs", [])}}


def code_objects(folder):
    return {p.name: sha256(p) for p in sorted((folder / "objects/code").iterdir()) if p.suffix == OBJECT}


class Gate:
    def __init__(self, exam):
        self.exam = exam

    def subjects(self):
        return [""]

    def broken(self):
        """has to raise Failed."""
        raise NotImplementedError

    def check(self, subject):
        """returns what the report should say about it, never nothing."""
        raise NotImplementedError

    def confirm(self, subject, numbers):
        """raises unless what check returned is enough, and about the same files as the rest of the report. knows nothing else."""
        raise NotImplementedError


def run_program(arguments, log, timeout=6 * 3600, env=None):
    """the exit code, whatever it is."""
    with open(log, "wb") as stream:
        try:
            return subprocess.run([str(a) for a in arguments], stdout=stream, stderr=subprocess.STDOUT,
                                  stdin=subprocess.DEVNULL, timeout=timeout, env={**os.environ, **(env or {})}).returncode
        except subprocess.TimeoutExpired:
            raise Failed(f"{Path(arguments[0]).name} didn't end, see {log}") from None


class Release(Gate):
    """the sdk that is tested is the one in the release file, sdk.json describes it, and this system's installer brings it."""

    def unpacked(self):
        return {p.relative_to(self.exam.sdk).as_posix(): sha256(p) for p in sorted(self.exam.sdk.rglob("*"))
                if p.is_file() and p != self.exam.sdk / release.MANIFEST}

    def broken(self):
        name = self.exam.plan["archives"][RID]
        need((self.exam.candidate / name).is_file(), f"{name} is not among the candidate's files")
        sdk = release.read_sdk(self.exam.candidate / name)
        # one byte more in one file of the release
        changed = min(sdk.files)
        wrong = {**sdk.files, changed: hashlib.sha256(sdk.files[changed].encode()).hexdigest()}
        checks.release_files(sdk.info["files"], wrong, sdk.files)

    def check(self, subject):
        candidate, files, plan = self.exam.candidate, self.exam.candidate_files, self.exam.plan
        _, sdks = release.check_files(candidate, files, plan)
        sdk = sdks[RID]
        if sdk.manifest != sha256(self.exam.sdk / release.MANIFEST):
            raise Failed("the tested sdk has another sdk.json than the release file")
        checks.release_files(sdk.info["files"], sdk.files, self.unpacked())
        need(self.exam.cpu in sdk.info.get("cpus", []), f"the sdk is not for {self.exam.cpu}")
        work = self.exam.folder(f"release-{len(list(self.exam.out.glob('release-*')))}")
        return {"files": len(sdk.files), "installer": release.check_installer(candidate, files, plan, RID, sdk, work)}

    def confirm(self, subject, numbers):
        # release.verify looks at the installer
        checks.counts(numbers["files"])
        need(numbers["files"] == len(self.exam.sdk_files), "another sdk was unpacked")


class SelfTests(Gate):
    """the exam's own tests, among them every gate's broken example that needs no candidate."""

    def subjects(self):
        return ["exam", "functions", "accuracy", "replay", "counted", "translator"]

    def broken(self):
        checks.unittests(0, "test_it ... skipped\n\nRan 3 tests in 0.1s\n\nFAILED (failures=1)\n")

    def check(self, subject):
        folder = {"exam": HERE, "translator": REPO / "translator/tests"}.get(subject, HERE / subject)
        log = self.exam.folder("self-tests", subject) / "log.txt"
        code = run_program([*PYTHON, "-m", "unittest", "discover", "-s", folder], log, 1800)
        return {"tests": checks.unittests(code, log.read_text(encoding="utf-8", errors="replace"))}

    def confirm(self, subject, numbers):
        checks.counts(numbers["tests"])


class NativeTests(Gate):
    """the runtime's and fastgen's own tests, built again from this checkout for this processor level."""

    def required(self):
        names = self.exam.plan["native_tests"]
        return names["all"] + names[self.exam.cpu]

    def broken(self):
        names = self.required()
        checks.junit("<testsuite>" + "".join(f'<testcase name="{n}" status="run"/>' for n in names[1:]) +
                     f'<testcase name="{names[0]}" status="fail"><failure/></testcase></testsuite>', names)

    def build(self, folder, sources, log, *targets):
        """returns what the build folder says about itself, and the environment its programs need."""
        need((folder / "CMakeCache.txt").is_file(), f"{folder} is not a build folder")
        text = (folder / "CMakeCache.txt").read_text(encoding="utf-8", errors="replace")
        cache = dict(re.findall(r"^([\w-]+):\w+=(.*)$", text, re.M))
        checks.native_build(cache, [REPO / source for source in sources], self.exam.cpu)
        env = {"PATH": str(Path(cache["CMAKE_CXX_COMPILER"]).parent) + os.pathsep + os.environ.get("PATH", "")}
        execute([cache["CMAKE_COMMAND"], "--build", folder, "--parallel", JOBS, *(["--target", *targets] if targets else [])],
                log, timeout=4 * 3600, env=env)
        return cache, env

    def check(self, subject):
        folder = self.exam.folder("native-tests")
        results = []
        for number, build in enumerate(map(self.exam.path, self.exam.setting("native_tests"))):
            result = folder / f"{number}.xml"
            cache, env = self.build(build, ["runtime"], folder / f"{number}-build.log")
            code = run_program([cache["CMAKE_CTEST_COMMAND"], "--test-dir", build, "--output-junit", result,
                                "--output-on-failure", "--no-tests=error", "-j", JOBS], folder / f"{number}.log", env=env)
            need(result.is_file(), f"ctest wrote no result for {build}")
            text = result.read_text(encoding="utf-8", errors="replace")
            checks.junit(text, [])
            need(code == 0, f"ctest ended with {code}")
            results += re.findall(r"<testcase\b.*?(?:/>|</testcase>)", text, re.S)
        count = checks.junit(f"<testsuite>{''.join(results)}</testsuite>", self.required())
        # fastgen's own tests are plain programs, ctest doesn't know them
        programs, names = self.exam.path(self.exam.setting("fastgen_tests")), self.exam.plan["fastgen_tests"]
        # fastgen is either a build of its own or a part of the sdk's
        build = programs if (programs / "CMakeCache.txt").is_file() else programs.parent
        _, env = self.build(build, ["fastgen", "runtime"], folder / "fastgen-build.log", *names)
        for name in names:
            need((programs / f"{name}{EXE}").is_file(), f"{name} was not built")
            execute([programs / f"{name}{EXE}"], folder / f"{name}.log", Failed, 1800, env=env)
        return {"tests": count + len(names)}

    def confirm(self, subject, numbers):
        checks.counts(numbers["tests"])
        need(numbers["tests"] >= len(self.required()) + len(self.exam.plan["fastgen_tests"]), "not every test ran")


def need_programs(generated, name):
    """only the made-up programs, and exactly the right ones of them, so no export counts for another."""
    need((generated / "expected_ends.tsv").is_file(), f"{generated} has no made-up programs")
    manifest = (generated / "build_shards/fastgen.tsv").read_text(encoding="utf-8")
    found, own = {row.split("\t")[-1] for row in manifest.splitlines()}, set(PROGRAMS[name].functions)
    need(own <= found, f"{generated} has no {name} programs, or not all of them: no {', '.join(sorted(own - found))}")
    other = found & {one for programs in PROGRAMS.values() for one in programs.functions} - own
    need(not other, f"{generated} has other programs than the {name} ones: {', '.join(sorted(other))}")


class Translator(Gate):
    """every place that writes c++ is reached by made-up programs, and both generators agree on all of those."""
    PROJECT = REPO / "translator/tests/Translator.Tests"

    def subjects(self):
        steps = ["programs", "base", "mod"]
        return ["tests", *steps, *(f"{name} {step}" for name in PROGRAMS if name != "made-up" for step in steps)]

    def broken(self):
        checks.trx('<TestRun xmlns="x"><Results><UnitTestResult outcome="Passed"/><UnitTestResult outcome="Failed"/>'
                   "</Results></TestRun>")

    def tests(self, folder, *arguments, **environment):
        # verify_fastgen_coverage.py looks for this name
        execute(["dotnet", "test", self.PROJECT, "-c", "Debug", "--logger", "trx;LogFileName=fastgen.trx",
                 "--results-directory", folder, *arguments], folder.with_suffix(".log"), Failed, env=environment)
        found = list(folder.rglob("fastgen.trx"))
        need(len(found) == 1, "dotnet wrote no result")
        return checks.trx(found[0].read_text(encoding="utf-8-sig"))

    def check(self, subject):
        name, _, step = subject.rpartition(" ")
        name = name or "made-up"
        programs = PROGRAMS[name]
        folder = self.exam.out / programs.folder
        folder.mkdir(parents=True, exist_ok=True)
        corpus = folder / "generated"
        if step == "tests":
            return {"tests": self.tests(folder / "tests")}
        if step == "programs":
            # alone: what only another test reaches was never compared with clang
            coverage = ["--collect:XPlat Code Coverage"] if name == "made-up" else []
            count = self.tests(folder / "programs", "--filter", f"FullyQualifiedName={programs.test}", *coverage,
                               **{programs.variable: str(corpus)})
            need(count == 1, f"{count} tests made the programs")
            need_programs(corpus, name)
            numbers = {"tests": count, "generated_sha256": generated_sha256(corpus)}
            if name != "made-up":
                return numbers
            scripts = REPO / "translator/tests"
            execute([*PYTHON, scripts / "verify_fastgen_coverage.py", folder / "programs", "--corpus", corpus],
                    folder / "coverage.log", Failed)
            execute([*PYTHON, scripts / "verify_fastgen_helpers.py", corpus], folder / "helpers.log", Failed)
            return numbers
        need(corpus.is_dir(), "there are no made-up programs")
        return function_test(self.exam, f"{name} {step}", corpus, step, folder / step, "--complete")

    def confirm(self, subject, numbers):
        name, _, step = subject.rpartition(" ")
        if step in ("tests", "programs"):
            checks.counts(numbers["tests"])
        if step == "tests":
            return
        exported = {one: self.exam.said("translator", f"{one} programs".removeprefix("made-up "))["generated_sha256"] for one in PROGRAMS}
        checks.checksums(*exported.values())
        if step == "programs":
            need(numbers["tests"] == 1, "more than the test that makes the programs ran")
            need(len(set(exported.values())) == len(exported), "two exports are the same")
            return
        confirm_functions(self.exam, numbers, step, True)
        need(numbers["generated_sha256"] == exported[name or "made-up"], "other programs than the exported ones were compared")


def same_fastgen(exam, report):
    """the code generator, and the library every game it makes is linked with. returns what the row says about them."""
    for key, name in (("fastgen_sha256", f"tools/fastgen{EXE}"), ("support_sha256", f"lib/{exam.cpu}/libfastgen_support.a")):
        if report.get(key) != sha256(exam.sdk / name):
            raise Failed(f"another {name} was tested")
    return {key: report[key] for key in ("fastgen_sha256", "support_sha256")}


def confirm_fastgen(exam, numbers):
    # the report can be from another system than this one
    fastgen = "tools/fastgen.exe" if "tools/fastgen.exe" in exam.sdk_files else "tools/fastgen"
    for key, name in (("fastgen_sha256", fastgen), ("support_sha256", f"lib/{exam.cpu}/libfastgen_support.a")):
        need(name in exam.sdk_files, f"the candidate has no {name}")
        if numbers[key] != exam.sdk_files[name]:
            raise Failed(f"another {name} than the candidate's was tested")


def confirm_programs(exam, game, numbers):
    """(program, its profile, its numbers), exactly the ones that were built."""
    built = exam.said("build", game)["programs"]
    need(numbers["programs"].keys() == built.keys(), f"the game has the programs {sorted(built)}")
    for program, own in numbers["programs"].items():
        yield program, planned_profile(exam.plan["games"][game], program), own


def profile_of(work):
    rows = (work / "objects/code/accounting.tsv").read_text(encoding="utf-8").splitlines()
    return "mod" if any(row.startswith("mod\t") for row in rows) else "base"


def function_report(out, code, cpu, profile, complete):
    """(report, kinds used, kinds proven) of a function test that passed. the lists next to the report have to be its own."""
    report = read_json(out / "report.json")
    checks.program_report(code, report)
    need(report.get("check") == "functions" and report.get("complete") is complete and report.get("cpu") == cpu and
         report.get("profile") == profile, "another kind of test ran")
    said, lists = report.get("kinds") or {}, []
    for name, path in (("used", out / "candidate/objects/kinds.txt"), ("proven", out / "proven_kinds.txt")):
        if said.get(f"{name}_sha256") != sha256(path):
            raise Failed(f"{path} isn't the list its report is about")
        lists.append(set(path.read_text(encoding="utf-8").splitlines()))
        need(said.get(name) == len(lists[-1]), f"{path} has {len(lists[-1])} kinds, its report {said.get(name)}")
    used, proven = lists
    need(used, "no kinds of code were used")
    if not proven <= used or said.get("unproven") != sorted(used - proven):
        raise Failed("the unproven kinds aren't the used ones without the proven ones")
    if complete and proven != used:
        raise Failed(f"{len(used - proven)} kinds are not proven")
    return report, used, proven


def confirm_functions(exam, numbers, profile, complete):
    tested, equal = numbers["tested"], numbers["equal"]
    checks.counts(numbers["total"], tested, equal)
    need(tested >= numbers["total"], "not every function was looked at")
    if numbers["different"] or equal < exam.limits["functions_finished"] * tested:
        raise Failed(f"only {equal} of {tested} functions are equal")
    need(numbers["profile"] == profile and numbers["complete"] is complete, "another kind of test ran")
    checks.checksums(numbers["report_sha256"], numbers["generated_sha256"])
    confirm_fastgen(exam, numbers)


def function_test(exam, name, generated, profile, out, *more):
    code = run_program([*PYTHON, HERE / "functions/run.py", "--sdk", exam.sdk, "--generated", generated, "--cpu", exam.cpu,
                        "--cxx", exam.cxx, "--cache", exam.cache, "--profile", profile, "--out", out, *more],
                       out.with_name(out.name + ".log"))
    report, checksum = read_json(out / "report.json"), sha256(out / "report.json")
    # also when the rest fails
    exam.calls[name] = {**report["calls"], "report_sha256": checksum} if report.get("calls") else None
    function_report(out, code, exam.cpu, profile, "--complete" in more)
    need(report.get("generated_sha256") == generated_sha256(generated), "other functions were compared")
    need(any(kind.get("noticed") for kind in report["mistakes"].values() if isinstance(kind, dict)),
         "the function test noticed no mistakes")
    if report["functions"]["equal"] < exam.limits["functions_finished"] * report["functions"]["tested"]:
        raise Failed("too few functions ran to an end")
    generator = same_fastgen(exam, report)
    exam.tested[name] = out
    return {**report["functions"], "unfinished_functions": report["unfinished"], "profile": profile, "complete": report["complete"],
            "generated_sha256": report["generated_sha256"], **generator, "report_sha256": checksum}


class Build(Gate):
    """the shipped builder makes every game twice, on the target's resources."""

    def subjects(self):
        return list(self.exam.plan["games"])

    def broken(self):
        good = {"exeSha256": "1", "objects": {"a": "1"}, "fingerprint": "1", "gameId": "RMCP01", "mod": None,
                "unprovenKinds": [], "seconds": {"compile": 1, "link": 1, "total": 2}}
        game, limits = {"id": "RMC", "mod": False}, self.exam.limits
        slow = {"compile": limits["compile_seconds"] + 1, "link": 1, "total": 30}
        for change in ({"objects": {"a": "2"}}, {"unprovenKinds": ["add"]}, {"seconds": slow}):
            try:
                other = {**good, **change}
                checks.builds(other if "objects" not in change else good, other, limits, limits["target_ghz"], game)
            except Failed:
                continue
            return
        raise Failed("all rejected")

    def once(self, name, number):
        game = self.exam.game(name)
        folder = self.exam.out / "build" / name
        out, work = folder / f"out-{number}", folder / f"work-{number}"
        command = [self.exam.sdk / "tools" / f"wiicompiled-build{EXE}", "game", "--disc", self.exam.path(game["disc"]),
                   "--out", out, "--work", work, "--keep-work", "--sdk", self.exam.sdk, "--cpu", self.exam.cpu,
                   "--threads", self.exam.limits["target_threads"], "--progress", "json"]
        for option in ("mod", "payload", "project"):
            if game.get(option):
                command += [f"--{option}", self.exam.path(game[option])]
        log = folder / f"{number}.log"
        code = run_program([*PYTHON, HERE / "simulate.py", "--threads", self.exam.limits["target_threads"], "--memory-gb",
                            self.exam.limits["target_memory_gb"], "--", *command], log, 3600)
        need(code != 125, "cannot limit programs to what the target pc has, see " + str(log))
        last = next((line for line in reversed(log.read_text(encoding="utf-8", errors="replace").splitlines())
                     if line.startswith("{")), "{}")
        result = json.loads(last)
        if code or result.get("type") != "result":
            raise Failed(f"{result.get('code', code)}: {result.get('message', 'the builder gave no result')}")
        record = read_json(out / "build.json")
        for program in (record, *record.get("programs", [])):
            if sha256(out / program["executable"]) != program["exeSha256"]:
                raise Failed(f"build.json describes another {program['executable']}")
        objects = {program: code_objects(folder) for program, folder in programs_of(work, record).items()}
        need(all(objects.values()), "a program without objects")
        return work, {**record, "seconds": result["seconds"], "objects": objects}

    def check(self, subject):
        self.exam.game(subject)
        self.exam.folder("build", subject)
        work, first = self.once(subject, 1)
        # the later gates can use it even when this one doesn't pass
        self.exam.builds[subject] = (work, first)
        second_work, second = self.once(subject, 2)
        times = checks.builds(first, second, self.exam.limits, self.exam.config.get("host_ghz", 0),
                              self.exam.plan["games"][subject])
        shutil.rmtree(second_work)
        exes = executables(first)
        return {"programs": {program: {"exe_sha256": exes[program], "objects": len(own), "objects_sha256": files_sha256(own)}
                             for program, own in first["objects"].items()},
                "skipped_programs": first.get("skippedPrograms", []), "target_seconds": times}

    def confirm(self, subject, numbers):
        need(MAIN in numbers["programs"], "no build of the game itself")
        if numbers.get("skipped_programs") != []:
            raise Failed("the build must show that no programs were skipped")
        for own in numbers["programs"].values():
            checks.counts(own["objects"])
            checks.checksums(own["exe_sha256"], own["objects_sha256"])
        checks.build_times(numbers["target_seconds"], self.exam.limits)


class Functions(Gate):
    """every function of every program of every game against clang, in the objects that are in the game."""

    def subjects(self):
        return list(self.exam.plan["games"])

    def broken(self):
        from compare import judge
        good = [("returned", 2, "0" * 16)] * 8
        if judge(good, good[:7] + [("returned", 2, "1" * 16)], 8).state == "different":
            raise Failed("one wrong run is noticed")

    def check(self, subject):
        self.exam.game(subject)
        _, record = self.exam.built(subject)
        numbers = {}
        for program, folder in self.exam.programs(subject).items():
            name, out = test_name(subject, program), self.exam.out / test_folder(subject, program)
            out.parent.mkdir(parents=True, exist_ok=True)
            numbers[program] = function_test(self.exam, name, folder / "generated", profile_of(folder), out)
            tested = {p.name: sha256(p) for p in (out / "candidate/objects").iterdir() if p.suffix == OBJECT}
            if tested != record["objects"][program]:
                raise Failed(f"{name} contains other objects than the tested ones")
            numbers[program]["objects_sha256"] = files_sha256(tested)
        return {"programs": numbers}

    def confirm(self, subject, numbers):
        for program, profile, own in confirm_programs(self.exam, subject, numbers):
            confirm_functions(self.exam, own, profile, False)
            if own["objects_sha256"] != self.exam.said("build", subject)["programs"][program]["objects_sha256"]:
                raise Failed(f"{test_name(subject, program)} contains other objects than the tested ones")


class Calls(Gate):
    """clang agrees with every condition fastgen decided a call by. the function test compiles them."""

    def subjects(self):
        return [*MADE_UP, *self.exam.plan["games"]]

    def broken(self):
        checks.calls({"shards": 1, "sites": 1, "conditions": 1, "wrong": ["checks_0.cpp: static assertion failed"]})

    def check(self, subject):
        if subject in MADE_UP:
            return self.one(subject)
        return {"programs": {program: self.one(test_name(subject, program)) for program in self.exam.programs(subject)}}

    def one(self, name):
        need(name in self.exam.calls, f"there is no function test of {name}")
        numbers = checks.calls(self.exam.calls[name])
        return {**numbers, "report_sha256": self.exam.calls[name].get("report_sha256")}

    def confirm(self, subject, numbers):
        if subject in MADE_UP:
            pairs = [(numbers, self.exam.said("translator", subject.removeprefix("made-up ")))]
        else:
            tested = self.exam.said("functions", subject)["programs"]
            pairs = [(own, tested[program]) for program, _, own in confirm_programs(self.exam, subject, numbers)]
        for own, test in pairs:
            checks.counts(own["shards"], own["sites"], own["conditions"])
            need(own["report_sha256"] == test["report_sha256"], "the calls of another function test")


class MemoryOrder(Gate):
    """guest memory is read and written in the order, width and number the c++ states."""
    MADE_UP = {"made-up base": "base", "made-up mod": "mod"}

    def subjects(self):
        return [*self.MADE_UP, *self.exam.plan["games"]]

    def broken(self):
        from order import WRITE, Access, Different, Trial, follow
        first, second = (Access(WRITE, 0x80001000 + offset, 4, 0, b"made") for offset in (0, 4))
        stated = Trial([first, second])
        try:
            follow(stated, Trial([second, first]), stated)
        except Different as error:
            raise Failed(str(error)) from error

    def check(self, subject):
        if subject in self.MADE_UP:
            generated = self.exam.out / "translator/generated"
            need(generated.is_dir(), "there are no made-up programs")
            return self.one(subject.replace(" ", "-"), generated, self.MADE_UP[subject], True)
        self.exam.game(subject)
        return {"programs": {program: self.one(test_folder(subject, program), folder / "generated", profile_of(folder), False)
                             for program, folder in self.exam.programs(subject).items()}}

    def one(self, name, generated, profile, complete):
        more = ["--complete"] if complete else ["--functions", self.exam.limits["memory_order_functions"]]
        folder = self.exam.folder("memory-order", name)
        out = folder / "run"
        code = run_program([*PYTHON, HERE / "functions/order.py", "--sdk", self.exam.sdk, "--generated", generated, "--cpu",
                            self.exam.cpu, "--cxx", self.exam.cxx, "--cache", self.exam.cache, "--profile", profile, "--out", out,
                            *more], folder / "log.txt", 24 * 3600)
        report = read_json(out / "report.json")
        checks.program_report(code, report)
        need(report.get("cpu") == self.exam.cpu and report.get("profile") == profile, "a report about something else")
        generator = same_fastgen(self.exam, report)
        return {**checks.memory_order(report, self.exam.limits, complete), "accesses": report.get("accesses"),
                "allowed": report.get("allowed"), "profile": profile, **generator, "report_sha256": sha256(out / "report.json")}

    def confirm(self, subject, numbers):
        complete = subject in self.MADE_UP
        for _, profile, own in ([("", self.MADE_UP[subject], numbers)] if complete else confirm_programs(self.exam, subject, numbers)):
            checks.order_functions(own, self.exam.limits, complete)
            need(own["profile"] == profile, "another kind of test ran")
            checks.checksums(own["report_sha256"])
            confirm_fastgen(self.exam, own)


class Kinds(Gate):
    """every kind of operation in any game was in a function that ran and was equal, there or in the made-up programs."""

    def sets(self):
        """kinds used and proven by all tests, and the checksum of each report they are from."""
        wanted = self.exam.function_tests()
        missing = set(wanted) - self.exam.tested.keys()
        need(not missing, f"no passed function test of {sorted(missing)}")
        used, proven, reports = set(), set(), {}
        for name in wanted:
            out = self.exam.tested[name]
            said = read_json(out / "report.json")
            _, own_used, own_proven = function_report(out, 0, self.exam.cpu, said.get("profile"), name in MADE_UP)
            used, proven, reports[name] = used | own_used, proven | own_proven, sha256(out / "report.json")
        return used, proven, reports

    def broken(self):
        kind = "made up for this check"
        checks.kinds({"add", kind}, {"add"}, {"add"})

    def check(self, subject):
        used, proven, reports = self.sets()
        path = self.exam.sdk / "lib" / self.exam.cpu / "kinds.txt"
        checks.kinds(used, proven, set(path.read_text(encoding="utf-8").splitlines()))
        return {"used": len(used), "proven": len(proven), "kinds_sha256": sha256(path), "reports": reports}

    def confirm(self, subject, numbers):
        checks.counts(numbers["used"], numbers["proven"])
        need(numbers["proven"] >= numbers["used"], "not every kind was proven")
        need(numbers["kinds_sha256"] == self.exam.sdk_files.get(f"lib/{self.exam.cpu}/kinds.txt"), "the candidate has another list")
        reports = {name: self.exam.said("translator", name.removeprefix("made-up "))["report_sha256"] for name in MADE_UP}
        for game in self.exam.plan["games"]:
            for program, own in self.exam.said("functions", game)["programs"].items():
                reports[test_name(game, program)] = own["report_sha256"]
        need(numbers["reports"] == reports, "the kinds of other function tests")


class Instructions(Gate):
    """nothing that ships for older processors needs a newer one."""

    def scan(self, files):
        objdump = tool(self.exam.cxx, "llvm-objdump")
        logs = self.exam.folder(f"instructions-{len(list(self.exam.out.glob('instructions-*')))}")

        def one(item):
            number, (name, path) = item
            with open(logs / f"{number}.log", "wb") as errors, subprocess.Popen(
                    [str(objdump), "-d", "--no-show-raw-insn", "--x86-asm-syntax=att", str(path)],
                    stdout=subprocess.PIPE, stderr=errors, text=True, encoding="utf-8", errors="replace") as process:
                found, count = checks.newer_instructions(process.stdout)
            need(process.returncode == 0, f"cannot read {name}")
            return name, found, count

        results = parallel(one, list(enumerate(files.items())))
        found = {name: places for name, places, _ in results}
        (logs / "found.json").write_text(json.dumps({name: places for name, places in found.items() if places}), encoding="utf-8")
        return found, sum(count for *_, count in results)

    def broken(self):
        folder = self.exam.folder("instructions-broken")
        source = folder / "newer.S"
        source.write_text(".text\n.globl newer\nnewer:\n    vpaddd %ymm0, %ymm1, %ymm2\n    ret\n", encoding="ascii")
        execute([self.exam.cxx, "-c", source, "-o", folder / "newer.o"], folder / "compile.log")
        found, _ = self.scan({"newer.o": folder / "newer.o"})
        checks.instructions(found, [], None)

    def shipped(self):
        """the files of the sdk with code for this processor level, and the libraries it only links against."""
        sdk, files, linked = self.exam.sdk, {}, []
        places = [sdk / "tools", sdk / "assets/common", sdk / f"assets/{self.exam.cpu}", sdk / f"lib/{self.exam.cpu}"]
        for path in sorted(p for place in places if place.is_dir() for p in place.rglob("*") if p.is_file()):
            with open(path, "rb") as stream:
                start = stream.read(8)
            need(start[:2] != b"BC", f"{path.name} is not machine code yet")
            code = start[:2] == b"MZ" or start[:4] == b"\x7fELF" or start == b"!<arch>\n" or start[:2] == b"\x64\x86"
            name = path.relative_to(sdk).as_posix()
            if code and name.startswith("lib/") and binaries.shared_library(path):
                linked.append(name)
            elif code:
                files[name] = path
                if name.startswith("tools/"):
                    hidden = binaries.native_files(path)
                    need(not hidden, f"{name} carries files with code of their own: {hidden[:5]}")
        if linked:
            checks.linked_only(read_json(sdk / f"lib/{self.exam.cpu}/link.json")["arguments"])
        return files, linked

    def judge(self, files):
        found, count = self.scan(files)
        need(count > 0, "nothing was disassembled")
        rules = checks.exceptions(read_json(HERE / "instructions.json")["allowed"], RID, REPO)
        checks.instructions(found, rules, lambda name: binaries.code(files[name]))
        return {"files": len(files), "instructions": count, "exceptions": sum(len(rule["places"]) for rule in rules)}

    def check(self, subject):
        files, linked = self.shipped()
        objects = {}
        for game in self.exam.plan["games"]:
            for program, folder in self.exam.programs(game).items():
                found = sorted((folder / "objects").rglob(f"*{OBJECT}"))
                files |= {f"{test_name(game, program)}/{path.relative_to(folder / 'objects').as_posix()}": path for path in found}
                objects.setdefault(game, {})[program] = files_sha256(code_objects(folder))
        return {**self.judge(files), "linked_only": linked, "objects": objects}

    def confirm(self, subject, numbers):
        checks.counts(numbers["files"], numbers["instructions"])
        built = {game: {program: own["objects_sha256"] for program, own in self.exam.said("build", game)["programs"].items()}
                 for game in self.exam.plan["games"]}
        need(numbers["objects"] == built, "the objects of other games were looked at")


class OldCpu(Gate):
    """start, detection and one whole build on an emulated processor that has nothing after v2."""

    def probe(self, prefix, name):
        folder = self.exam.folder(f"old-cpu-{name}")
        program = folder / f"probe{EXE}"
        execute([self.exam.cxx, "-O2", "-march=x86-64-v2", HERE / "probe.cpp", "-o", program, *(["-static"] if WINDOWS else [])],
                folder / "compile.log")
        execute([*prefix, program], folder / "probe.log", Failed, 600)

    def broken(self):
        # this pc itself is a newer one
        self.probe([], "here")

    def check(self, subject):
        prefix = self.exam.setting("emulator")
        need(isinstance(prefix, list), "emulator has to be a list of arguments")
        self.probe(prefix, "emulated")
        folder = self.exam.folder("old-cpu")
        builder = self.exam.sdk / "tools" / f"wiicompiled-build{EXE}"

        def last(log):
            lines = [line for line in log.read_text(encoding="utf-8", errors="replace").splitlines() if line.startswith("{")]
            return json.loads(lines[-1]) if lines else {}

        log = folder / "check-sdk.log"
        code = run_program([*prefix, builder, "check-sdk", "--sdk", self.exam.sdk, "--progress", "json"], log, 3600)
        if code or last(log).get("cpu") != "x86-64-v2":
            raise Failed(f"the builder ended with {code} and chose {last(log).get('cpu')}")
        name = "mario-kart"
        log = folder / "build.log"
        code = run_program([*prefix, builder, "game", "--disc", self.exam.path(self.exam.game(name)["disc"]), "--out", folder / "out",
                            "--work", folder / "work", "--sdk", self.exam.sdk, "--cpu", "auto", "--progress", "json"], log)
        if code or last(log).get("type") != "result":
            raise Failed(f"no build: {last(log).get('message', code)}")
        need(name in self.exam.builds, f"there is no build of {name} to compare with")
        exes = executables(read_json(folder / "out/build.json"))
        if exes != executables(self.exam.builds[name][1]):
            raise Failed("an older processor builds another program")
        return {"cpu": "x86-64-v2", "exe_sha256": exes}

    def confirm(self, subject, numbers):
        need(numbers["cpu"] == "x86-64-v2", "another processor was emulated")
        built = {program: own["exe_sha256"] for program, own in self.exam.said("build", "mario-kart")["programs"].items()}
        need(numbers["exe_sha256"] == built, "an older processor builds another program")


class Accuracy(Gate):
    """the accuracy tests made for the console, through both generators."""

    def subjects(self):
        return ["fastgen", "clang"]

    def broken(self):
        checks.program_report(0, {"passed": False, "errors": ["one wrong result"]})

    def check(self, subject):
        self.exam.out.joinpath("accuracy").mkdir(exist_ok=True)
        out = self.exam.out / "accuracy" / subject
        code = run_program([*PYTHON, HERE / "accuracy/run.py", "--sdk", self.exam.sdk, "--data",
                            self.exam.path(self.exam.setting("accuracy_data")), "--out", out, "--cpu", self.exam.cpu,
                            "--mode", subject, "--cxx", self.exam.cxx, "--suite", "all"], self.exam.out / f"accuracy/{subject}.log")
        report = read_json(out / "report.json")
        checks.program_report(code, report)
        need(report.get("results"), "no results")
        need(report.get("mode") == subject and report.get("cpu") == self.exam.cpu, "a report about something else")
        need(report.get("suite") == "all", "only a part of the accuracy tests")
        return {"results": len(report["results"]), "unscored": report.get("unscored", []),
                "report_sha256": sha256(out / "report.json")}

    def confirm(self, subject, numbers):
        checks.counts(numbers["results"])
        checks.checksums(numbers["report_sha256"])


class Harness(Gate):
    """recorded play. the game in the case has to be the one that was built here."""
    mode = ""

    def games(self):
        raise NotImplementedError

    def subjects(self):
        return self.games()

    def judge(self, report, game):
        raise NotImplementedError

    def broken(self):
        name = self.games()[0]
        self.judge(self.wrong, self.exam.plan["games"][name])

    def check(self, subject):
        cases = self.exam.game(subject).get(self.mode)
        if not cases:
            raise Missing(f"the config has no {self.mode} for {subject}")
        work, record = self.exam.built(subject)
        game, numbers, scenes = self.exam.plan["games"][subject], [], []
        for number, case in enumerate(map(self.exam.path, cases)):
            played = read_json(case)
            exe = (case.parent / played["fastgen"]["exe"]).resolve()
            need(exe.is_file(), f"{exe} is missing")
            if sha256(exe) != record["exeSha256"]:
                raise Failed(f"{case.name} plays another program than the candidate builds")
            folder = self.exam.folder(self.mode, subject, str(number))
            code = run_program([*PYTHON, HERE / "replay/run.py", "--case", case, "--out", folder, "--mode", self.mode,
                                "--candidate-project", work / "projects/local",
                                "--report", folder / "report.json"], folder / "log.txt", 48 * 3600)
            report = read_json(folder / "report.json")
            checks.program_report(code, report)
            need(report.get("mode") == self.mode, "a report about something else")
            numbers.append({"case": case.name, "case_sha256": sha256(case), "exe_sha256": sha256(exe), **self.judge(report, game),
                            "report_sha256": sha256(folder / "report.json")})
            scenes.append(played.get("scene") or {})
        self.enough(numbers, game)
        return {"cases": numbers, "scenes": checks.scenes(scenes, game.get("scenes", {}).get(self.mode, []))}

    def enough(self, numbers, game):
        need(len(numbers) >= game[self.mode], "too few scenes")

    def confirm(self, subject, numbers):
        game, built = self.exam.plan["games"][subject], self.exam.said("build", subject)["programs"][MAIN]
        need(numbers["cases"], "nothing was played")
        for case in numbers["cases"]:
            if case["exe_sha256"] != built["exe_sha256"]:
                raise Failed(f"{case['case']} plays another program than the candidate builds")
            checks.checksums(case["case_sha256"], case["report_sha256"])
            self.judge(case, game)
        self.enough(numbers["cases"], game)
        missing = set(game.get("scenes", {}).get(self.mode, [])) - set(numbers["scenes"])
        need(not missing, f"no scene for {sorted(missing)}")


class Replay(Harness):
    mode = "replay"
    wrong = {"frames": 100, "equal_frames": 99}

    def games(self):
        return [name for name, game in self.exam.plan["games"].items() if game["replay_frames"]]

    def subjects(self):
        return [*self.games(), *self.exam.plan["scenes_of_any_game"]]

    def check(self, subject):
        if subject in self.exam.plan["scenes_of_any_game"]:
            games = [game for game, scenes in self.exam.scenes.items() if subject in scenes]
            need(games, "no replay that passed shows it")
            return {"games": games}
        numbers = super().check(subject)
        self.exam.scenes[subject] = numbers["scenes"]
        return numbers

    def judge(self, report, game):
        frames, equal = report.get("frames", 0), report.get("equal_frames", 0)
        need(frames > 0, "no frames")
        if equal != frames:
            raise Failed(f"{frames - equal} of {frames} frames differ")
        need(report.get("recording_sha256"), "which recording was it?")
        return {"frames": frames, "equal_frames": equal, "recording_sha256": report["recording_sha256"]}

    def confirm(self, subject, numbers):
        if subject not in self.exam.plan["scenes_of_any_game"]:
            return super().confirm(subject, numbers)
        need(numbers["games"] and all(subject in self.exam.said("replay", game)["scenes"] for game in numbers["games"]),
             "no replay that passed shows it")

    def enough(self, numbers, game):
        # several scenes can be in one recording, its frames count once
        longest = {}
        for case in numbers:
            longest[case["recording_sha256"]] = max(case["frames"], longest.get(case["recording_sha256"], 0))
        frames = sum(longest.values())
        need(frames >= game["replay_frames"], f"{frames} of {game['replay_frames']} frames")


class CountedCalls(Gate):
    """in every recording both generators reach the same targets with the same decisions, and every hook of a mod was run."""

    def subjects(self):
        return Replay(self.exam).games()

    def broken(self):
        # one guard of a real game that always declines is tried by the program itself
        checks.program_report(1, {"status": "fail", "reason": "1 counts differ and 0 calls break a rule"})

    def check(self, subject):
        cases = self.exam.game(subject).get(Replay.mode)
        if not cases:
            raise Missing(f"the config has no {Replay.mode} for {subject}")
        cases = [self.exam.path(case) for case in cases]
        work, _ = self.exam.built(subject)
        folder = self.exam.folder("counted-calls", subject)
        out = folder / "run"
        code = run_program([*PYTHON, HERE / "counted/run.py", "--work", work, "--game", self.exam.out / "build" / subject / "out-1",
                            "--sdk", self.exam.sdk, "--cxx", self.exam.cxx, "--cache", self.exam.cache / "counted",
                            *(part for case in cases for part in ("--case", case)), "--out", out], folder / "log.txt", 48 * 3600)
        report = read_json(out / "report.json")
        checks.program_report(code, report)
        need(report.get("cpu") == self.exam.cpu, "a report about something else")
        generator = same_fastgen(self.exam, report)
        return {**checks.counted_calls(report, [sha256(case) for case in cases], self.exam.plan["games"][subject]["mod"]),
                **generator, "report_sha256": sha256(out / "report.json")}

    def confirm(self, subject, numbers):
        played = [case["case_sha256"] for case in self.exam.said("replay", subject)["cases"]]
        need(sorted(row["case_sha256"] for row in numbers["recordings"]) == sorted(played), "other recordings were counted")
        for row in numbers["recordings"]:
            checks.counts(row["frames"], row["calls"])
        checks.counts(numbers["sites"]["reached"])
        hooks = numbers["mod_hooks"]
        need(not hooks["missing"] and (hooks["total"] or not self.exam.plan["games"][subject]["mod"]), "not every hook was run")
        checks.checksums(numbers["report_sha256"])
        confirm_fastgen(self.exam, numbers)


class Speed(Harness):
    mode = "speed"
    wrong = {"difference_percent": 30, "upper_percent": 31, "p95_percent": 30, "pairs": 10}

    def games(self):
        return [name for name, game in self.exam.plan["games"].items() if game["speed"]]

    def judge(self, report, game):
        names = ("difference_percent", "upper_percent", "p95_percent", "pairs")
        need(all(isinstance(report.get(n), (int, float)) and math.isfinite(report[n]) for n in names) and report["pairs"] > 1,
             "no measurements")
        if report["upper_percent"] > self.exam.limits["speed_mean_percent"] or \
                report["p95_percent"] > self.exam.limits["speed_p95_percent"]:
            raise Failed(f"{report['upper_percent']:.1f}% more time per frame, {report['p95_percent']:.1f}% in the slowest")
        return {n: report[n] for n in names}


class Soak(Harness):
    mode = "soak"
    wrong = {"seconds": 7200, "crashes": 1}

    def games(self):
        return [name for name, game in self.exam.plan["games"].items() if game["soak"]]

    def judge(self, report, game):
        need(isinstance(report.get("crashes"), int), "no count of crashes")
        if report["crashes"]:
            raise Failed(f"{report['crashes']} crashes")
        need(report.get("seconds", 0) >= self.exam.limits["soak_seconds"], f"only {report.get('seconds', 0)} seconds")
        return {"seconds": report["seconds"], "crashes": 0}


class Evidence(Gate):
    """what only people can test, tied to exactly these files."""

    def subjects(self):
        return [name for name, item in self.exam.plan["evidence"].items() if self.exam.cpu in item.get("cpus", ["v2", "v3"])]

    def broken(self):
        candidate = copy.deepcopy(self.exam.candidate_files)
        name = next(iter(candidate))
        entry = {"schema": 1, "gate": "races", "candidate": {**candidate, name: "0" * 64}, "rid": RID, "cpu": self.exam.cpu,
                 "result": "pass", "by": "a", "date": "b", "notes": "c", "count": 10, "files": {"d": "e"}}
        checks.evidence(entry, entry["files"], "races", candidate, RID, self.exam.cpu, 10)

    def check(self, subject):
        folder = self.exam.path(self.exam.setting("evidence")) / f"{subject}-{RID}-{self.exam.cpu}"
        if not (folder / "evidence.json").is_file():
            raise Missing(f"nobody has written down {subject}")
        entry = read_json(folder / "evidence.json")
        files = {p.name: sha256(p) for p in sorted(folder.iterdir()) if p.is_file() and p.name != "evidence.json"}
        checks.evidence(entry, files, subject, self.exam.candidate_files, RID, self.exam.cpu,
                        self.exam.plan["evidence"][subject]["count"])
        return {name: entry[name] for name in ("by", "date", "notes", "count", "files")}

    def confirm(self, subject, numbers):
        need(all(isinstance(numbers[name], str) and numbers[name] for name in ("by", "date", "notes")), "who did what, and when?")
        checks.counts(numbers["count"])
        need(numbers["count"] >= self.exam.plan["evidence"][subject]["count"], f"only {numbers['count']} times")
        need(numbers["files"], "nothing shows it")
        checks.checksums(*numbers["files"].values())


GATES = {"release": Release, "self-tests": SelfTests, "native-tests": NativeTests, "translator": Translator, "build": Build,
         "functions": Functions, "calls": Calls, "memory-order": MemoryOrder, "kinds": Kinds, "instructions": Instructions,
         "old-cpu": OldCpu, "accuracy": Accuracy, "replay": Replay, "counted-calls": CountedCalls, "speed": Speed, "soak": Soak,
         "evidence": Evidence}
