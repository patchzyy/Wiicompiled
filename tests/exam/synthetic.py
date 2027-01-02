"""the function test of the made-up programs for both processor levels, as public ci runs it.

everything runs, whatever happens to the others. <out>/evidence has what is worth keeping. no game can get
into it, because only the made-up programs are accepted."""
import argparse
import itertools
import shutil
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

from common import Failed, NotRun, need, new_folder, read_json
from exam import CODES, PLAN, attempt
from gates import PROGRAMS, RID, Calls, Exam, function_test, need_programs

SHOWN = 50


def option(name):
    return "generated" if name == "made-up" else name


def compare(exam, programs, generated, profile, out):
    name = f"{programs} {profile}"
    numbers = function_test(exam, name, generated, profile, out, "--complete")
    return {**numbers, **Calls(exam).check(name)}


def explain(folder):
    """what differs, by name. the last words of the log when there is no report."""
    try:
        report = read_json(folder / "report.json")
    except NotRun:
        log = folder.with_name(folder.name + ".log")
        return log.read_text(encoding="utf-8", errors="replace").splitlines()[-SHOWN:] if log.is_file() else []
    lines = []
    for what, found in (("functions and guards that differ", report.get("different")),
                        ("call conditions clang decides differently", (report.get("calls") or {}).get("wrong")),
                        ("not proven", report.get("gaps")), ("unfinished", report.get("unfinished"))):
        if found:
            lines += [f"{what}:", *(f"  {line}" for line in found[:SHOWN])]
            lines += [f"  and {len(found) - SHOWN} more, see report.json"] if len(found) > SHOWN else []
    return lines


def keep(folder, evidence):
    """the reports and every log that says something."""
    evidence.mkdir(parents=True)
    log = folder.with_name(folder.name + ".log")
    files = [(log, log.name)] + [(path, path.relative_to(folder)) for path in sorted(folder.rglob("*.log"))]
    files += [(folder / name, name) for name in ("report.json", "functions.tsv", "proven_kinds.txt")]
    for path, name in files:
        if path.is_file() and path.stat().st_size:
            (evidence / name).parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(path, evidence / name)


def run(args):
    corpora = {name: path.resolve() for name in PROGRAMS if (path := getattr(args, option(name)))}
    need(corpora, "no programs, one of these is needed: " + ", ".join(f"--{option(name)}" for name in PROGRAMS))
    for programs, generated in corpora.items():
        need_programs(generated, programs)
    out, results = new_folder(args.out), []
    for cpu in args.cpu or ("v2", "v3"):
        # all of these share most of clang's objects, another system or processor level shares none
        config = {"cxx": str(args.cxx.absolute()), "cache": str(out / f"cache-{RID}-{cpu}")}
        exam = Exam(read_json(PLAN), config, args.sdk.resolve(), None, cpu, out / cpu)
        exam.out.mkdir()
        for programs, profile in itertools.product(corpora, ("base", "mod")):
            name = profile if programs == "made-up" else f"{programs}-{profile}"
            status, reason, numbers = attempt(lambda: compare(exam, programs, corpora[programs], profile, exam.out / name))
            results.append(status)
            print(f"{status:8} {RID}/{cpu} {name}" + (f": {reason}" if reason else f": {numbers['tested']} functions, "
                  f"{numbers['conditions']} call conditions"), flush=True)
            if status != "pass":
                print("\n".join(explain(exam.out / name)), flush=True)
            keep(exam.out / name, out / "evidence" / f"{cpu}-{name}")
    return CODES["fail" if "fail" in results else "pass" if set(results) == {"pass"} else "not_run"]


def main(arguments=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--sdk", type=Path, required=True, help="unpacked")
    for name, programs in PROGRAMS.items():
        parser.add_argument(f"--{option(name)}", type=Path, metavar="FOLDER",
                            help=f"what {programs.test.split('.')[-1]} wrote, next to the others or alone")
    parser.add_argument("--cxx", type=Path, required=True, help="developer clang++ for this system")
    parser.add_argument("--out", type=Path, required=True, help="new folder")
    parser.add_argument("--cpu", choices=("v2", "v3"), action="append", help="only this one")
    args = parser.parse_args(arguments)
    try:
        return run(args)
    except (Failed, NotRun, OSError) as error:
        print(f"not run: {error}", file=sys.stderr)
        return CODES["not_run"]


if __name__ == "__main__":
    sys.exit(main())
