"""runs every function of a game in clang's and in the candidate's version and compares what they do.

needs the unpacked sdk, one translated game and the developer's clang. nothing else of the product runs.
with --complete, for the made-up programs, nothing at all may stay unproven."""
import argparse
import subprocess
import sys
import threading
import time
from collections import Counter
from itertools import count
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
sys.path.insert(0, str(Path(__file__).resolve().parent))

import calls
import complete
import diagnose
import jumps
import mutate
import places
from common import EXE, Failed, NotRun, execute, generated_sha256, need, new_folder, parallel, read_json, sha256, write_json
from compare import Results, exercised, judge, parse
from image import Builder, Setup, check_setup

FLAVOURS = ("cold", "published")
CHUNK = 160
FINISH = 0.99       # of all functions, for each game and cpu
NOTICED = 0.75      # of all mistakes, and at least one of every kind
SOUND_TRIALS = 16
EXPLAINED = 40      # trials that differ. the rest can be looked at later with diagnose.py
LONGER = (8, 128)   # the last one is enough to count through 32 bits, which clang often doesn't have to


class Runner:
    def __init__(self, folder, trials, milliseconds):
        self.folder, self.trials, self.milliseconds = folder, trials, milliseconds
        folder.mkdir()
        self.lock, self.count = threading.Lock(), 0

    def chunk(self, program, items, flavour, patience):
        """one process after another until every item has its results."""
        results = Results()
        while items:
            with self.lock:
                self.count += 1
                name = self.folder / f"{program.parent.name}-{self.count}"
            listed, output = name.with_suffix(".list"), name.with_suffix(".result")
            listed.write_text("\n".join(items) + "\n", encoding="ascii", newline="\n")
            limit = 60 + len(items) * self.trials * self.milliseconds * patience * 2 / 1000
            arguments = [program, "run", listed, output, self.trials, flavour, self.milliseconds, patience]
            with open(name.with_suffix(".log"), "wb") as log:
                try:
                    code = subprocess.run([str(a) for a in arguments], stdout=log, stderr=log,
                                          stdin=subprocess.DEVNULL, timeout=limit).returncode
                except subprocess.TimeoutExpired:
                    code = None
            need(code not in (3, 4), f"{program} could not start, see {name}.log")
            part = Results()
            text = output.read_text(encoding="ascii") if output.is_file() else ""
            last = parse(text, part, code == 0)
            if code != 0:
                # only what happens inside a function is a result of it. the rest is a mistake of the test
                how = f"{program} " + (f"had to be stopped after {limit:.0f} seconds" if code is None else f"ended with {code}")
                need(not text.endswith("end\n"), f"{how}, but all its results were there. it got stuck or broke on the way out, "
                                                 f"see {listed} and {output}")
                need(last is not None, f"{how} before its first function, see {name}.log")
                done = part.items[last]
                if not done or done[-1][0] != "crash":
                    need(len(done) < self.trials, f"{how} after the last trial of {last}, outside of any function, see {output}")
                    done.append(("hang" if code is None else "crash", 0, "0" * 16))
            need(set(part.items) <= set(items) and part.items, "results of something that was not asked for")
            overlap = part.items.keys() & results.items.keys()
            need(not overlap, f"{sorted(overlap)[:3]} ran twice")
            results.add(part)
            items = [item for item in items if item not in part.items]
            need(code != 0 or not items, f"{program} left out {items[:3]}")
            for file in (listed, output):
                file.unlink()
        return results

    def run(self, program, items, flavour, patience=1):
        size = max(1, CHUNK // patience)
        pieces = [items[i:i + size] for i in range(0, len(items), size)]
        everything = Results()
        for part in parallel(lambda piece: self.chunk(program, piece, flavour, patience), pieces):
            everything.add(part)
        need(set(everything.items) == set(items), "some functions have no result")
        return everything


def compare(runner, reference, candidate, items, flavour, enough=lambda item, verdict: True):
    """a verdict for every item. those that aren't enough get one more chance, a slow pc is no reason.
    a difference is never looked at again: it was there, whatever the next run does."""
    ours = runner.run(reference, items, flavour)
    theirs = runner.run(candidate, items, flavour)

    def verdict(item, first, second, final=False):
        result = judge(first.items[item], second.items[item], runner.trials, final)
        result.places, result.variants = (ran.get(item, {}) for ran in (second.places, second.variants))
        return result
    verdicts = {item: verdict(item, ours, theirs) for item in items}
    for patience in LONGER:
        # only one of them ran out of time or memory. both get a lot more before that means something
        again = [item for item in items if verdicts[item].state == "again" or
                 patience == LONGER[0] and verdicts[item].state != "different" and not enough(item, verdicts[item])]
        if not again:
            break
        ours_again = runner.run(reference, again, flavour, patience)
        theirs_again = runner.run(candidate, again, flavour, patience)
        for item in again:
            verdicts[item] = verdict(item, ours_again, theirs_again, patience == LONGER[-1])
    return verdicts, ours, theirs


def reached(variants, proof):
    """flavour -> names of the variants that ran in a trial that counts. proof: (flavour, verdict, stopped)."""
    result = {flavour: set() for flavour in FLAVOURS}
    for flavour, verdict, stopped in proof:
        for trial in exercised(verdict, stopped, "variants"):
            result[flavour] |= {variants[number] for number in trial}
    return result


def same_file(what, first, second):
    a, b = (path.read_bytes().split(b"\n") for path in (first, second))
    if a == b:
        return
    for number, (left, right) in enumerate(zip(a, b), 1):
        if left != right:
            raise Failed(f"{what} differ in line {number}: {left.decode(errors='replace')!r} became {right.decode(errors='replace')!r}")
    raise Failed(f"{what}: {len(a)} lines became {len(b)}")


def both(programs, name, arguments):
    files = []
    for program in programs:
        file = program.parent / f"{name}.txt"
        execute([program, name, *arguments[:1 if name == "dsp" else 0], file, *arguments[1:]],
                program.parent / f"{name}.log", NotRun if program is programs[0] else Failed)
        files.append(file)
    return files


def sound(path, programs):
    """every instruction of every sound program ran, and ran alone in its first trial."""
    lines = path.read_text(encoding="ascii").splitlines()
    need(lines[-1:] == ["end"] and len(lines) == programs * 4096 + 1, f"{path}: not every instruction has a result")
    for number, line in enumerate(lines[:-1]):
        index, pc, first = line.split()[:3]
        need((int(index), int(pc)) == divmod(number, 4096), f"{path}: {line!r} is in the wrong place")
        need(first == "1", f"instruction {pc} of sound program {index} never ran")


def test(setup, args, report):
    check_setup(setup)
    started = time.monotonic()
    builder = Builder(setup)
    entries, manifest = builder.entries, builder.manifest
    report["functions"] = {"total": len(manifest.functions), "variants": len(builder.variants)}
    reference = builder.reference()
    candidate, objects = builder.candidate()
    need(sha256(reference) != sha256(candidate), "both programs are the same, so nothing would be compared")
    report["build_seconds"] = round(time.monotonic() - started, 1)

    first, second = both((reference, candidate), "tables", [])
    same_file("the function tables", first, second)
    guards = [row[1] for row in (line.split("\t") for line in first.read_text().splitlines()) if row[0] == "dispatch" and row[6] == "1"]
    programs = builder.programs()
    first, second = both((reference, candidate), "dsp", [programs, SOUND_TRIALS])
    same_file("the sound programs", first, second)
    sound(first, manifest.programs)
    report["calls"] = calls.check(builder, objects)
    report["tables"] = {"entries": sum(n for _, n in manifest.tables.values()), "guarded": len(guards)}
    report["sound_programs"] = manifest.programs

    numbers = {name: f"f{i}" for i, (name, _, _) in enumerate(entries)}
    if args.only:
        unknown = [name for name in args.only if name not in numbers]
        need(not unknown, f"no function {unknown}")
        items = [numbers[name] for name in args.only]
    else:
        items = [*numbers.values(), *(f"g{i}" for i in range(len(guards)))]
    names = {item: name for name, item in numbers.items()} | {f"g{i}": f"guard {address}" for i, address in enumerate(guards)}
    hints = {name: builder.hints[function.name] for name, _, function in entries}
    expected = complete.read_expected(setup.generated / "expected_ends.tsv", set(names.values())) if args.complete else {}

    def enough(item, verdict):
        return not args.complete or complete.gap(verdict, args.trials, expected.get(names[item]), hints.get(names[item])) is None

    runner = Runner(setup.out / "runs", args.trials, args.milliseconds)
    verdicts = {}
    for flavour in FLAVOURS:
        found, ours, _ = compare(runner, reference, candidate, items, flavour, enough)
        # the same program in another order. what differs here says nothing about the candidate
        repeated = runner.run(reference, items[::-1], flavour)
        unstable = [item for item in items if judge(ours.items[item], repeated.items[item], args.trials).state == "different"]
        need(not unstable, f"clang's version doesn't repeat itself: {[names[i] for i in unstable[:5]]}")
        for item, verdict in found.items():
            verdicts.setdefault(item, {})[flavour] = verdict

    state = {}
    for item, found in verdicts.items():
        states = [v.state for v in found.values()]
        worst = "different" if "different" in states else "equal" if "equal" in states else "unfinished"
        reason = "; ".join(f"{flavour}: {v.reason}" for flavour, v in found.items() if v.reason and worst != "equal")
        state[item] = (worst, reason)
    lines = [f"{names[item]}\t{worst}\t{reason}" for item, (worst, reason) in state.items()]
    (setup.out / "functions.tsv").write_text("\n".join(sorted(lines)) + "\n", encoding="utf-8", newline="\n")
    counts = Counter(worst for item, (worst, _) in state.items() if item[0] == "f")
    report["functions"] |= {"tested": sum(counts.values()), **{k: counts[k] for k in ("equal", "different", "unfinished")}}
    report["guards"] = dict(Counter(worst for item, (worst, _) in state.items() if item[0] == "g"))
    report["different"] = [line for line in sorted(lines) if line.split("\t")[1] == "different"][:200]
    report["unfinished"] = [line for line in sorted(lines) if line.split("\t")[1] == "unfinished"]

    equal = {names[item] for item, (worst, _) in state.items() if worst == "equal" and item[0] == "f"}
    # a function that always ends in the same place on purpose is proven up to there
    stopped = {names[item] for item, found in verdicts.items() if names[item] in expected and
               all(enough(item, verdict) for verdict in found.values())}
    proof = [(flavour, verdict, names[item] in stopped) for item, found in verdicts.items() if state[item][0] != "different"
             for flavour, verdict in found.items()]
    variants = reached(builder.variants, proof)
    report["functions"]["variants_reached"] = len(set().union(*variants.values()))
    counted = (trial for _, verdict, stop in proof for trial in exercised(verdict, stop))
    kinds(objects, builder.places, places.credit(builder.places, counted), setup.out, report)
    problems = [f"clang decides {len(report['calls']['wrong'])} conditions of calls differently"] if report["calls"]["wrong"] else []
    if report["different"]:
        tell(setup.out, report)
        problems.append(f"{counts['different']} functions and {report['guards'].get('different', 0)} guards differ")
    if problems:
        raise Failed(", ".join(problems))
    if args.only:
        raise NotRun("only some functions were asked for")
    if args.complete:
        mod, unreachable = None, set()
        if setup.profile == "mod":
            mod = sum(1 for row in manifest.rows if row[0] == "mod" and row[1] == "function")
            unreachable = complete.unreachable(
                manifest.functions, {f.name: builder.address(f.name) for f in manifest.functions},
                calls.state_free_routes((objects / "calls.tsv").read_text(encoding="utf-8")),
                {row[3] for row in manifest.rows if row[:2] == ("shared", "variant")})
            report["functions"]["variants_unreachable"] = sorted(unreachable)
        report["gaps"] = complete.gaps(
            {names[item]: found for item, found in verdicts.items()}, args.trials, expected,
            [v for v in builder.variants if v not in unreachable], variants,
            report["kinds"]["unproven"], report["calls"]["forms"], mod, hints)
        report["gaps"] += complete.backend_gaps((setup.out / "proven_kinds.txt").read_text(encoding="utf-8").splitlines())
    mistakes(builder, runner, reference, numbers, equal, report)
    if args.complete:
        report["gaps"] += complete.untried(report["mistakes"])
        if not report["mistakes"][jumps.KIND]["made"]:
            report["gaps"].append(f"mistake {jumps.KIND}: no function to put it in")
        if report["gaps"]:
            raise Failed(f"{len(report['gaps'])} things are not proven, the first: {report['gaps'][0]}")
        # the share below is for games
        return
    share = counts["equal"] / sum(counts.values())
    if share < FINISH:
        raise Failed(f"only {share:.2%} of the functions ran to an end, {FINISH:.0%} are needed")
    if report["guards"].get("unfinished"):
        raise Failed("a guard in the function table never ran to an end")


def tell(out, report):
    """what differs and how to see it again. whatever goes wrong here, they stay different."""
    wanted, log = diagnose.reported(report["different"])[:EXPLAINED], out / "differences.log"
    try:
        report["repeated"] = {"looked": len(wanted), "different": diagnose.write(out, wanted, log)}
    except (NotRun, OSError, ValueError) as error:
        log.write_text(f"{type(error).__name__}: {error}\n", encoding="utf-8")


def kinds(objects, where, ran, out, report):
    """a kind of operation counts as proven when its own code ran in a trial that was equal. ran: what places.credit says."""
    every = set((objects / "kinds.txt").read_text(encoding="utf-8").splitlines())
    listed = {kind for _, kind, _ in places.rows(objects / "function-kinds.tsv")}
    need(listed == every, f"function-kinds.tsv and kinds.txt differ: {sorted(listed ^ every)[:3]}")
    proven = places.proven(objects / "function-kinds.tsv", where, ran)
    (out / "proven_kinds.txt").write_text("".join(f"{k}\n" for k in sorted(proven)), encoding="utf-8", newline="\n")
    report["kinds"] = {"used": len(every), "proven": len(proven), "unproven": sorted(every - proven),
                       "places": sum(len(own.offsets) for own in where.values()),
                       # both lists are only worth something together with this report
                       "used_sha256": sha256(objects / "kinds.txt"), "proven_sha256": sha256(out / "proven_kinds.txt")}


def altered(builder, runner, reference, numbers, name, wanted, changed):
    """the functions of wanted that do something else once fastgen gets the changed files."""
    shards = builder.setup.out / f"{name}-shards"
    mutate.write_shards(builder.shards, shards, changed)
    try:
        program, _ = builder.candidate(name, shards)
    except Failed as error:
        # it never got to the test, so the test proved nothing
        raise NotRun(f"cannot build the {name}: {error}") from error
    different = set()
    for flavour in FLAVOURS:
        verdicts, _, _ = compare(runner, reference, program, [numbers[n] for n in wanted], flavour)
        different |= {n for n in wanted if verdicts[numbers[n]].state == "different"}
    return different


def mistakes(builder, runner, reference, numbers, equal, report):
    """the same test on a candidate that is wrong on purpose."""
    rounds = count(1)
    # every function that can land again, in the same program as the rest. a function gets only one mistake
    owners, wrong = jumps.wrong_owners(builder.texts, builder.sources, equal)
    others = equal - owners

    def marked(names, changed):
        return altered(builder, runner, reference, numbers, f"marks-{next(rounds)}", names, changed)
    known = mutate.look(builder.texts, builder.sources, others, marked)
    planned, changed = mutate.plan(builder.texts | wrong, builder.sources, others, known=known)
    need(planned, "no function to put a mistake in")
    noticed = altered(builder, runner, reference, numbers, "mistakes", [*planned, *sorted(owners)], wrong | changed)
    unseen, noticed = sorted(owners - noticed), noticed - owners
    made, seen = Counter(planned.values()), Counter(planned[name] for name in noticed)
    ran = Counter(kind for name, kind in planned.items() if name in known[kind])
    result = {kind: {"made": made[kind], "ran": ran[kind], "noticed": seen[kind]} for kind in mutate.MISTAKES}
    result["not noticed"] = sorted(f"{name}: {kind}" + ("" if name in known[kind] else ", in a place that wasn't seen to matter")
                                   for name, kind in planned.items() if name not in noticed)
    result[jumps.KIND] = {"made": len(owners), "noticed": len(owners) - len(unseen)}
    # also when it isn't enough, the reason only has room for a few
    report["mistakes"] = result
    need(not unseen, f"the test misses a {jumps.KIND}: {unseen[:5]}")
    blind = [kind for kind in made if not seen[kind]]
    need(not blind and len(noticed) >= NOTICED * len(planned),
         f"the test misses {len(planned) - len(noticed)} of {len(planned)} mistakes: {blind or result['not noticed'][:5]}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sdk", type=Path, required=True, help="the candidate's sdk, unpacked")
    parser.add_argument("--generated", type=Path, required=True, help="the generated folder of a translated game")
    parser.add_argument("--cpu", choices=("v2", "v3"), required=True)
    parser.add_argument("--cxx", type=Path, required=True, help="developer clang++ for this system")
    parser.add_argument("--out", type=Path, required=True, help="new folder")
    parser.add_argument("--cache", type=Path, help="keeps clang's objects for the next run")
    parser.add_argument("--profile", choices=("base", "mod"), default="base")
    parser.add_argument("--complete", action="store_true", help="every function, variant, kind and form of a call has to be proven")
    parser.add_argument("--trials", type=int, help=f"default 8, with --complete {complete.TRIALS}")
    parser.add_argument("--milliseconds", type=int, default=60, help="time limit of one run of one function")
    parser.add_argument("--only", action="append", metavar="FUNCTION", help="look at one function, never a pass")
    args = parser.parse_args()
    least = complete.TRIALS if args.complete else 8
    args.trials = args.trials or least
    report = {"check": "functions", "status": "not_run", "cpu": args.cpu, "profile": args.profile, "complete": args.complete,
              "trials": args.trials, "flavours": FLAVOURS}
    code, out = 2, None
    try:
        out = new_folder(args.out)
        need(args.trials >= least, f"fewer than {least} trials leave out a way in, a memory profile or a rounding mode")
        sdk = args.sdk.resolve()
        report["sdk"] = {key: read_json(sdk / "sdk.json").get(key) for key in ("version", "buildId", "rid")}
        report["fastgen_sha256"] = None
        setup = Setup(sdk, args.generated.resolve(), args.cpu, args.cxx.absolute(), out,
                      (args.cache or out / "cache").resolve(), args.profile)
        check_setup(setup)
        report["fastgen_sha256"] = sha256(sdk / "tools" / f"fastgen{EXE}")
        report["support_sha256"] = sha256(sdk / "lib" / args.cpu / "libfastgen_support.a")
        report["generated_sha256"] = generated_sha256(setup.generated)
        test(setup, args, report)
        report["status"], code = "pass", 0
    except Failed as error:
        report["status"], report["reason"], code = "fail", str(error), 1
    except (NotRun, OSError, ValueError, KeyError) as error:
        report["reason"] = f"{type(error).__name__}: {error}"
    if out:
        write_json(out / "report.json", report)
        for line in report.get("gaps", []):
            print(line)
    print(f"functions {args.cpu}: {report['status']}" + (f": {report['reason']}" if "reason" in report else ""))
    return code


if __name__ == "__main__":
    sys.exit(main())
