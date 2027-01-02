"""decides whether one exact set of release files is as good as clang's builds.

run       every check in plan.json for one system and processor level, written down in <out>/report.json
verify    the files that are about to be published are the ones every required report passed
kinds     puts what the function tests of a run proved into kinds/<system>/<processor>.txt
evidence  writes down a check that only people can do"""
import argparse
import datetime
import hashlib
import shutil
import subprocess
import sys
import time
import traceback
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import release
from common import REPO, Failed, NotRun, need, new_folder, read_json, sha256, write_json
from gates import GATES, MADE_UP, RID, Exam, Missing, function_report, planned_profile, test_folder

HERE = Path(__file__).resolve().parent
PLAN = HERE / "plan.json"
CODES = {"pass": 0, "fail": 1, "not_run": 2}


def candidate_files(folder):
    """every file that would be published."""
    folder = Path(folder).resolve()
    need(folder.is_dir(), f"{folder} is not a folder")
    files = {p.relative_to(folder).as_posix(): sha256(p) for p in sorted(folder.rglob("*")) if p.is_file()}
    need(files, f"{folder} is empty")
    return files


def text_sha256(path):
    """git may give the same file other line endings on another system."""
    return hashlib.sha256(Path(path).read_bytes().replace(b"\r\n", b"\n")).hexdigest()


def exam_files():
    """the exam itself, so a report can't come from a weaker one."""
    return {p.relative_to(HERE).as_posix(): text_sha256(p) for p in sorted(HERE.rglob("*"))
            if p.is_file() and "__pycache__" not in p.parts and not p.is_relative_to(HERE / "kinds")}


def required(plan, cpu):
    """the names of the gates one target needs, in order."""
    return [gate["name"] for gate in plan["gates"] if cpu in gate.get("cpus", ["v2", "v3"])]


def attempt(work):
    """(status, reason, what work returned)"""
    try:
        return "pass", None, work()
    except Failed as error:
        return "fail", str(error), None
    except Missing as error:
        return "missing", str(error), None
    except NotRun as error:
        return "not_run", str(error), None
    except Exception as error:
        traceback.print_exc()
        return "not_run", f"{type(error).__name__}: {error}", None


def run_gate(name, gate, save):
    """one row per subject. the broken example comes first: a gate that lets it through judges nothing."""
    started = time.monotonic()
    status, reason, _ = attempt(gate.broken)
    if status == "pass":
        problem = ("fail", "the broken example passed this check")
    elif status != "fail":
        problem = (status, f"the broken example could not be tried: {reason}")
    else:
        problem = None
    subjects = gate.subjects()
    if not subjects:
        problem, subjects = ("not_run", "nothing to check"), [""]
    for subject in subjects:
        numbers = None
        if problem:
            status, reason = problem
        else:
            status, reason, numbers = attempt(lambda: gate.check(subject))
            if status == "pass" and not numbers:
                status, reason = "not_run", "it passed without saying what it saw"
        row = {"gate": name, "subject": subject, "status": status, "seconds": round(time.monotonic() - started, 1)}
        if reason:
            row["reason"] = reason
        if numbers:
            row["numbers"] = numbers
        started = time.monotonic()
        print(f"{status:8} {name} {subject}" + (f": {reason}" if reason else ""), flush=True)
        save(row)


def overall(rows, names):
    """pass only when every gate has rows, and all of them passed and say what they saw."""
    if any(row["status"] == "fail" for row in rows):
        return "fail"
    if not names or {row["gate"] for row in rows} != set(names) or \
            any(row["status"] != "pass" or not row.get("numbers") for row in rows):
        return "not_run"
    return "pass"


def commit():
    """the commit of this checkout, and whether anything in it or its submodules differs from that."""
    result = subprocess.run(["git", "-C", str(REPO), "rev-parse", "HEAD"], capture_output=True, text=True)
    changed = subprocess.run(["git", "-C", str(REPO), "status", "--porcelain", "--untracked-files=normal", "--ignore-submodules=none"],
                             capture_output=True, text=True)
    need(result.returncode == 0 and changed.returncode == 0, "cannot read the commit of this checkout")
    return result.stdout.strip(), bool(changed.stdout.strip())


def still_the_same(exam, report):
    """hours later: the same files, exam and sources, the sdk still is the one of the release, and nothing isn't in git."""
    if candidate_files(exam.candidate) != exam.candidate_files or exam_files() != report["exam"]:
        raise Failed("the candidate or the exam changed while it ran")
    head, changed = commit()
    before = report["commit"], report["changed_checkout"]
    report["changed_checkout"] = changed or report["changed_checkout"]
    if (head, changed) != before:
        raise Failed("the checkout changed while it ran")
    need(not changed and report["sdk"]["commit"] == head, "the candidate has to be built from a clean checkout of this commit")
    # clang's side comes from the checkout, the other one from this folder
    GATES["release"](exam).check("")


def confirm(plan, report, sdk_files):
    """every row says enough, about the files of this candidate and the same things as the other rows.
    sdk_files: path -> sha256 in the candidate's sdk for the system of the report."""
    exam = Exam(plan, {}, None, None, report["cpu"], None)
    exam.sdk_files = sdk_files
    for row in report["gates"]:
        exam.rows.setdefault(row["gate"], {})[row["subject"]] = row.get("numbers")
    for row in report["gates"]:
        name = f"{report['rid']}/{report['cpu']} {row['gate']} {row['subject']}".strip()
        try:
            GATES[row["gate"]](exam).confirm(row["subject"], exam.said(row["gate"], row["subject"]))
        except (Failed, NotRun) as error:
            raise type(error)(f"{name}: {error}") from error
        except (AttributeError, IndexError, KeyError, TypeError, ValueError) as error:
            raise NotRun(f"{name} doesn't say enough: {type(error).__name__} {error}") from error


def finish(exam, report):
    still_the_same(exam, report)
    # what publishing asks for, so nobody finds out days later
    confirm(exam.plan, report, release.read_sdk(exam.candidate / exam.plan["archives"][RID]).files)


def run(args):
    plan, config = read_json(PLAN), read_json(args.config)
    names = required(plan, args.cpu)
    unknown = set(args.gate or []) - set(names)
    need(not unknown, f"no such gate for {args.cpu}: {sorted(unknown)}")
    need(f"{RID}/{args.cpu}" in plan["targets"], f"{RID}/{args.cpu} is not a target")
    exam = Exam(plan, config, args.sdk.resolve(), args.candidate.resolve(), args.cpu, new_folder(args.out))
    exam.candidate_files = candidate_files(args.candidate)
    need(not exam.out.is_relative_to(exam.candidate) and not exam.out.is_relative_to(exam.sdk),
         "the output can't be inside what is tested")
    head, changed = commit()
    sdk = read_json(exam.sdk / "sdk.json")
    report = {"schema": 1, "status": "not_run", "rid": RID, "cpu": args.cpu, "plan_sha256": text_sha256(PLAN),
              "exam": exam_files(), "commit": head, "changed_checkout": changed,
              "sdk": {key: sdk.get(key) for key in ("version", "commit", "buildId")},
              "date": datetime.datetime.now(datetime.timezone.utc).isoformat(timespec="seconds"),
              "candidate": exam.candidate_files, "gates": []}

    def save(row=None):
        if row:
            report["gates"].append(row)
        write_json(exam.out / "report.json", report)

    save()
    for name in names:
        if args.gate and name not in args.gate:
            save({"gate": name, "subject": "", "status": "not_run", "reason": "left out with --gate"})
            continue
        run_gate(name, GATES[name](exam), save)
    status = overall(report["gates"], names)
    if status == "pass":
        status, reason, _ = attempt(lambda: finish(exam, report))
        if reason:
            report["reason"] = reason
    report["status"] = status
    save()
    left = sum(row["status"] != "pass" for row in report["gates"])
    print(f"{RID}/{args.cpu}: {status}" + (f", {left} checks left" if left else "") +
          (f", {report['reason']}" if "reason" in report else "") + f"\n{exam.out / 'report.json'}")
    return CODES[status]


def verify_reports(plan, plan_hash, exam, files, reports):
    """reports: (name, content). raises unless these files passed everything on every target."""
    need(reports, "no reports")
    found = {}
    for name, report in reports:
        target = f"{report.get('rid')}/{report.get('cpu')}"
        need(report.get("schema") == 1 and target in plan["targets"], f"{name} is not a report of a target")
        need(target not in found, f"two reports for {target}")
        found[target] = report
        if report.get("candidate") != files:
            raise Failed(f"{name} is about other files")
        need(report.get("plan_sha256") == plan_hash and report.get("exam") == exam, f"{name} is from another version of the exam")
        need(not report.get("changed_checkout"), f"{name} is from a checkout with changes")
        names, rows = required(plan, report["cpu"]), report.get("gates", [])
        # the rows count, not what the report says about itself
        if report.get("status") != "pass" or overall(rows, names) != "pass":
            raise Failed(f"{name} didn't pass")
        for gate, subjects in expected_subjects(plan, report["cpu"]).items():
            rows_of = [row["subject"] for row in rows if row["gate"] == gate]
            need(sorted(rows_of) == sorted(subjects), f"{name}: {gate} didn't look at everything")
    missing = set(plan["targets"]) - found.keys()
    need(not missing, f"no report for {sorted(missing)}")
    need(len({(r["commit"], r["sdk"]["buildId"]) for r in found.values()}) == 1, "the reports are about different commits")


def expected_subjects(plan, cpu):
    """what every gate has to have looked at, from the plan alone."""
    exam = Exam(plan, {}, None, None, cpu, None)
    return {name: GATES[name](exam).subjects() for name in required(plan, cpu)}


def verify(args):
    plan, files = read_json(PLAN), candidate_files(args.candidate)
    reports = [(path.name, read_json(path)) for path in args.report]
    verify_reports(plan, text_sha256(PLAN), exam_files(), files, reports)
    sdks = release.verify(args.candidate.resolve(), files, plan, reports)
    for _, report in reports:
        confirm(plan, report, sdks[report["rid"]].files)
    print("these files passed on " + ", ".join(sorted(f"{r['rid']}/{r['cpu']}" for _, r in reports)))
    return 0


def function_tests(run, plan, report):
    """folder -> (what its row says, profile, complete). every made-up one, and every program of each game that was tested."""
    rows = {(row["gate"], row["subject"]): row for row in report.get("gates", [])}

    def passed(gate, subject):
        row = rows.get((gate, subject)) or {}
        if row.get("status") == "fail":
            raise Failed(f"{gate} {subject} didn't pass")
        need(row.get("status") == "pass" and row.get("numbers"), f"no result of {gate} {subject}")
        return row["numbers"]
    tests = {folder: (passed("translator", name.removeprefix("made-up ")), name.rpartition(" ")[2], True)
             for name, folder in MADE_UP.items()}
    for game, planned in plan["games"].items():
        # a game nobody has here can't prove anything, one that was tried has to have passed
        if (rows.get(("functions", game)) or {}).get("status") in ("pass", "fail"):
            tests |= {test_folder(game, program): (own, planned_profile(planned, program), False)
                      for program, own in passed("functions", game)["programs"].items()}
    found = {path.relative_to(run).as_posix() for place in ("functions/*/", "programs/*/*/") for path in run.glob(place)}
    need(found <= tests.keys(), f"nothing in the report about {sorted(found - tests.keys())}")
    return tests


def kinds(args):
    """only from function tests that passed, each the one its row in the report is about, all of the same sdk."""
    plan, report = read_json(PLAN), read_json(args.run / "report.json")
    rid, cpu, proven, generators = report["rid"], report["cpu"], set(), set()
    need(f"{rid}/{cpu}" in plan["targets"], f"{rid}/{cpu} is not a target")
    for name, (numbers, profile, complete) in function_tests(args.run, plan, report).items():
        folder = args.run / name
        if sha256(folder / "report.json") != numbers["report_sha256"]:
            raise Failed(f"{folder} isn't the test the report of the run is about")
        result, _, own = function_report(folder, 0, cpu, profile, complete)
        need(result["sdk"]["rid"] == rid and result["sdk"]["buildId"] == report["sdk"]["buildId"], f"{folder} is about another sdk")
        need(result["generated_sha256"] == numbers["generated_sha256"], f"{folder} compared other functions")
        generators.add((result["fastgen_sha256"], result["support_sha256"]))
        proven |= own
    need(len(generators) == 1, "the runs tested different generators")
    need(proven, "nothing was proven")
    path = HERE / "kinds" / rid / f"{cpu}.txt"
    before = set(path.read_text(encoding="utf-8").splitlines())
    path.write_text("".join(f"{kind}\n" for kind in sorted(proven)), encoding="utf-8", newline="\n")
    print(f"{path}: {len(proven)} kinds, {len(proven - before)} new, {len(before - proven)} gone. package the sdk again")
    return 0


def evidence(args):
    plan, config = read_json(PLAN), read_json(args.config)
    need(args.name in plan["evidence"], f"no such check, these exist: {', '.join(plan['evidence'])}")
    need(config.get("evidence"), "the config has no evidence folder")
    names = [path.name for path in args.file]
    need(len(set(names)) == len(names) and "evidence.json" not in names, "every file needs its own name")
    files = candidate_files(args.candidate)
    folder = new_folder(Path(config["evidence"]) / f"{args.name}-{RID}-{args.cpu}")
    for path in args.file:
        shutil.copyfile(path, folder / path.name)
    write_json(folder / "evidence.json", {
        "schema": 1, "gate": args.name, "rid": RID, "cpu": args.cpu, "result": args.result, "count": args.count,
        "by": args.by, "date": datetime.date.today().isoformat(), "notes": args.notes, "candidate": files,
        "files": {name: sha256(folder / name) for name in names}})
    print(f"{folder}: {plan['evidence'][args.name]['what']}")
    return 0


def main(arguments=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = parser.add_subparsers(dest="command", required=True)
    one = commands.add_parser("run")
    one.add_argument("--config", type=Path, required=True, help="see exam.example.json, keep yours outside the repository")
    one.add_argument("--candidate", type=Path, required=True, help="folder with exactly the files to publish")
    one.add_argument("--sdk", type=Path, required=True, help="this system's sdk from the candidate, unpacked")
    one.add_argument("--cpu", choices=("v2", "v3"), required=True)
    one.add_argument("--out", type=Path, required=True, help="new folder")
    one.add_argument("--gate", action="append", metavar="NAME", help="only this one, never a pass")
    two = commands.add_parser("verify")
    two.add_argument("--candidate", type=Path, required=True)
    two.add_argument("--report", type=Path, action="append", required=True)
    three = commands.add_parser("kinds")
    three.add_argument("--run", type=Path, required=True, help="the --out of a run")
    four = commands.add_parser("evidence")
    four.add_argument("--config", type=Path, required=True)
    four.add_argument("--candidate", type=Path, required=True)
    four.add_argument("--cpu", choices=("v2", "v3"), required=True)
    four.add_argument("--name", required=True, help="one of the names in plan.json")
    four.add_argument("--result", choices=("pass", "fail"), required=True)
    four.add_argument("--count", type=int, default=1)
    four.add_argument("--by", required=True)
    four.add_argument("--notes", required=True)
    four.add_argument("--file", type=Path, action="append", required=True, help="a log, report or video that shows it")
    try:
        args = parser.parse_args(arguments)
    except SystemExit as stop:
        # argparse says 2 for a wrong command line, which would mean "not run" here
        return 3 if stop.code else 0
    try:
        return {"run": run, "verify": verify, "kinds": kinds, "evidence": evidence}[args.command](args)
    except Failed as error:
        print(f"fail: {error}", file=sys.stderr)
        return 1
    except (NotRun, OSError, KeyError, TypeError) as error:
        print(f"not run: {type(error).__name__}: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
