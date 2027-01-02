"""counts every call of a game in clang's and in the candidate's version and compares who was reached and why.

needs a game the sdk built with --keep-work and its replay cases. the released fastgen makes the counted code,
no part of a player's build knows about it. everything in --out comes from a game, never upload it."""
import argparse
import json
import os
import subprocess
import sys
from contextlib import contextmanager
from pathlib import Path

HERE = Path(__file__).resolve().parent
# replay and functions both have a compare.py, replay's comes first like in replay/clang.py
sys.path[:0] = [str(path) for path in (HERE, HERE.parent / "replay", HERE.parent, HERE.parent / "functions")
                if str(path) not in sys.path]

import measure
from common import EXE, Failed, NotRun, need, new_folder, read_json, sha256, write_json
from compare import compare as compare_replay
from counts import Game, Totals, differences, hook_coverage, read_counts, read_routes, rules, site_routes
from instrument import TAKEN, instrument, read, refuse
from programs import Clang, Fastgen, same_as_kept
from session import GameFailure, Sessions

SHOWN = 100


@contextmanager
def counting_into(path):
    # the session hands the rest of the environment on
    os.environ["EXAM_CALL_COUNTS"] = str(path)
    try:
        yield
    finally:
        del os.environ["EXAM_CALL_COUNTS"]


class Recording:
    """one replay case, played by the counting programs."""

    def __init__(self, path, out, known):
        self.path, self.out, self.known = path, out, known
        self.case = json.loads(path.read_text(encoding="utf-8-sig"))
        self.case["recording"] = str((path.parent / self.case["recording"]).resolve())
        self.case["clang"], self.case["fastgen"] = ({"files": self.case[name].get("files", [])} for name in ("clang", "fastgen"))
        self.sessions = Sessions(self.case, lambda name: (path.parent / name).resolve(strict=True), out, {}, None)

    def play(self, name, program):
        self.case[name] = {**self.case[name], "exe": program["exe"]}
        counts = self.out / f"{self.sessions.counter + 1:03}-{name}.counts"
        with counting_into(counts):
            work, _ = self.sessions.run(name)
        need(counts.is_file(), f"{name} counted nothing")
        return work, read_counts(counts, self.known)


def play(recording, game, routes, programs, report, totals):
    """clang twice, then the candidate."""
    row = {"case": recording.path.name, "case_sha256": sha256(recording.path), "frames": recording.sessions.frames}
    report["recordings"].append(row)
    frames = recording.sessions.frames
    try:
        first_work, first = recording.play("clang", programs["clang"])
        second_work, second = recording.play("clang", programs["clang"])
        compare_replay(first_work, second_work, frames)
    except (ValueError, TimeoutError) as error:
        raise NotRun(f"clang doesn't repeat itself: {error}") from error
    unstable = differences(game, first, second)
    need(not unstable, f"clang counts other calls the second time: {[text for _, text in unstable[:5]]}")

    try:
        work, counts = recording.play("fastgen", programs["fastgen"])
    except (GameFailure, TimeoutError) as error:
        raise Failed(f"fastgen's counting program: {error}") from error
    found = [text for _, text in differences(game, first, counts)]
    broken = [f"clang: {text}" for text in rules(game, routes, first)] + [f"fastgen: {text}" for text in rules(game, routes, counts)]
    row.update(calls=sum(first.events.values()), different=len(found), rules=len(broken))
    report["different"] += found[:SHOWN]
    report["rules"] += broken[:SHOWN]
    totals.add(game, first)
    if found or broken:
        raise Failed(f"{len(found)} counts differ and {len(broken)} calls break a rule in {recording.path.name}")
    try:
        compare_replay(first_work, work, frames)
    except ValueError as error:
        raise Failed(f"the same calls, but another game: {error}") from error
    return first


def broken_example(setup, generated, files, out, recording, game, reference, report):
    """the candidate with one guard that always declines still plays the game. its counts have to show it."""
    taken = [(count, site) for (kind, site, _), count in reference.events.items()
             if kind == TAKEN and game.sites[site].construct == "statefree"]
    need(taken, "no state-free call to try a mistake with")
    count, number = max(taken)
    folder = out / "broken"
    # only the one file is written again, and it is put back
    path = files[number]
    file = generated / "build_shards" / path
    original = file.read_bytes()
    try:
        refuse(generated, number, path)
        program = Fastgen(setup, generated, folder).make()
    finally:
        file.write_bytes(original)
    _, changed = recording.play("fastgen", program)
    found = {site for site, _ in differences(game, reference, changed)}
    site = game.sites[number]
    need(number in found, "a guard that always declines was not noticed")
    report["broken_example"] = {"function": site.function, "call": site.number, "count": count, "noticed": len(found)}


def function_test(args, build, generated, out, report):
    """every function of the instrumented game, also those no recording reaches, with the calls it makes."""
    arguments = [sys.executable, "-B", HERE.parent / "functions/run.py", "--sdk", args.sdk, "--generated", generated,
                 "--cpu", build.cpu, "--cxx", build.cxx, "--profile", build.profile, "--out", out]
    if args.cache:
        arguments += ["--cache", Path(args.cache) / "functions"]
    with open(out.with_suffix(".log"), "wb") as log:
        code = subprocess.run([str(a) for a in arguments], stdout=log, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL).returncode
    result = read_json(out / "report.json")
    report["functions"] = {"status": result.get("status"), **(result.get("functions") or {})}
    need(result.get("status") == {0: "pass", 1: "fail", 2: "not_run"}.get(code, ""), "the function test ended in a strange way")
    if code == 1:
        raise Failed(f"the function test: {result.get('reason')}")
    need(code == 0, f"the function test: {result.get('reason')}")
    rows = [line.split("\t") for line in (out / "functions.tsv").read_text(encoding="utf-8").splitlines()]
    return {row[0] for row in rows if row[1] == "equal"}


def write_sites(path, game, routes, totals):
    lines = ["function\tcall\tconstruct\ttarget\troute\treached"]
    for number, (site, route) in enumerate(zip(game.sites[1:], routes[1:]), 1):
        target = f"0x{site.target:08X}" if site.target else "-"
        lines.append(f"{site.function}\t{site.number}\t{site.construct}\t{target}\t{route}\t{int(number in totals.sites)}")
    path.write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")


def test(args, out, report):
    setup = {name: getattr(args, name) for name in ("work", "game", "sdk", "cxx", "cache", "changed_runtime")}
    generated = out / "generated"
    candidate = Fastgen(setup, generated, out / "fastgen")
    report.update(cpu=candidate.cpu, profile=candidate.profile, game=candidate.record["gameId"],
                  fastgen_sha256=sha256(candidate.sdk / "tools" / f"fastgen{EXE}"),
                  support_sha256=sha256(candidate.sdk / "lib" / candidate.cpu / "libfastgen_support.a"), sdk=candidate.info["buildId"])
    instrument(candidate.generated, generated, candidate.profile)
    functions, sites, files = read(generated)
    game = Game(generated, candidate.profile, functions, sites, candidate.hosts)
    report["sites"] = {"total": len(sites) - 1}

    real = same_as_kept(candidate, out / "kept", out / "kept.log")
    programs = {"fastgen": candidate.make()}
    counted = (candidate.out / "code/calls.tsv").read_text(encoding="utf-8")
    need(sorted(real.splitlines()) == sorted(counted.splitlines()), "the counted code takes other routes than the real one")
    routes = site_routes(sites, read_routes(counted))
    programs["clang"] = Clang(setup, generated, out / "clang").make()
    need(programs["clang"]["sha256"] != programs["fastgen"]["sha256"], "both programs are the same")
    report["programs"] = {name: program["sha256"] for name, program in programs.items()}

    totals, shortest = Totals(), None
    for number, path in enumerate(args.case):
        folder = out / f"replay-{number}"
        folder.mkdir()
        recording = Recording(path.resolve(), folder, candidate.natives)
        played = play(recording, game, routes, programs, report, totals)
        if shortest is None or recording.sessions.frames < shortest[0].sessions.frames:
            shortest = recording, played
    recording, reference = shortest
    broken_example(setup, generated, files, out, recording, game, reference, report)

    report["sites"]["reached"] = len(totals.sites)
    report["decisions"] = dict(sorted(totals.decisions.items()))
    write_sites(out / "sites.tsv", game, routes, totals)
    equal = function_test(args, candidate, generated, out / "functions", report)
    report["mod_hooks"] = hook_coverage(game.hooks(), totals.functions, equal)
    if report["mod_hooks"]["missing"]:
        raise Failed(f"{len(report['mod_hooks']['missing'])} mod hooks were never reached and have no direct test")


def main(arguments=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--work", required=True, help="work folder of wiicompiled-build game --keep-work")
    parser.add_argument("--game", required=True, help="the --out folder of the same build")
    parser.add_argument("--sdk", required=True, help="the unpacked sdk that made it")
    parser.add_argument("--cxx", required=True, help="the developer's clang++")
    parser.add_argument("--case", required=True, type=Path, action="append", help="a case of replay/run.py, again for more")
    parser.add_argument("--out", required=True, help="new folder")
    parser.add_argument("--cache", help="keeps clang's objects for the next time")
    parser.add_argument("--changed-runtime", action="store_true", help="see replay/clang.py")
    args = parser.parse_args(arguments)
    report = {"check": "counted-calls", "status": "not_run", "recordings": [], "different": [], "rules": []}
    code, out = 2, None
    try:
        out = new_folder(args.out)
        test(args, out, report)
        report["status"], code = "pass", 0
    except (Failed, GameFailure, TimeoutError) as error:
        report["status"], report["reason"], code = "fail", str(error), 1
    except (NotRun, measure.NotRun, OSError, ValueError, KeyError) as error:
        report["reason"] = f"{type(error).__name__}: {error}"
    if out:
        write_json(out / "report.json", report)
    print(f"counted calls: {report['status']}" + (f": {report['reason']}" if "reason" in report else ""))
    return code


if __name__ == "__main__":
    sys.exit(main())
