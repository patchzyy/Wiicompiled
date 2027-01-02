"""Run local accuracy fixtures on one CPU tier and generator, using a fresh output directory."""

import argparse
import hashlib
import json
import os
import re
import sys
import traceback
from pathlib import Path

from build import EXE, REPO, Build, BuildBlocked, SharedSteps, probe_translator
from oracles import POINT, UNSCORED, Wii, compare_bean, csv_rows, hardware, require, score


def bean_files(root):
    rows = csv_rows(root / "results.csv")
    require(len(rows) == 51 and {r["dol"] for r in rows} == {p.name for p in (root / "dols").glob("*.dol")}
            and len({r["dol"] for r in rows}) == 51, "expected the 51 original BeanWii DOLs")
    require({r["dol"][:-4] + ".golden" for r in rows} == {p.name for p in (root / "goldens").glob("*.golden")},
            f"expected all 51 verified traces in {root / 'goldens'} (restore with the saved fetch.py all)")
    for row in rows:
        name = Path(row["dol"]).stem
        require(re.fullmatch(r"[a-zA-Z0-9_]+", name), f"invalid DOL name {name}")
        for sub, ext, key in (("dols", ".dol", "dol_git_blob"), ("goldens", ".golden", "trace_git_blob")):
            path = root / sub / (name + ext)
            digest = hashlib.sha1(f"blob {path.stat().st_size}\0".encode())
            with path.open("rb") as f:
                while block := f.read(1024 * 1024):
                    digest.update(block)
            require(digest.hexdigest() == row[key], f"wrong reference blob {path}")
        yield name


def direct_wii(wii, result):
    require(len(result) == POINT.size * len(wii.cases), "incomplete Wii observations")
    for n, (case, actual) in enumerate(zip(wii.cases, POINT.iter_unpack(result), strict=True)):
        op, a, _, _, _, cr, xer, b = case
        regs = [0] * 32
        regs[21], regs[16] = a, b
        require(actual == (op, *regs, cr, 0, xer, 0),
                f"Wii observation {n} opcode {wii.words[op]:08x} expected CR/XER/r16 "
                f"{cr:08x}/{xer:08x}/{b:08x}, got {actual[33]:08x}/{actual[35]:08x}/{actual[17]:08x}")
    return dict(group="WiiBench3", program="physical Wii", checks=len(wii.cases), failures=0)


def run(args, report):
    hw = hardware(args.data / "hwtests-1231")
    steps = SharedSteps()
    blocked = report["blocked"] = {}
    images = {"full.dol": "full", "gx.dol": "gx", "poke5-files/sys/main.dol": "poke5"}

    def build(image):
        def prepare():
            row = next(r for r in hw if images.get(r["tested_dol"]) == image)
            return Build(args, image, row)
        return steps.get(f"{image} build", prepare)

    def attempt(label, fn, section="results"):
        print(label, flush=True)
        skipped = False
        try:
            result = fn()
            report[section].append(result)
            print(json.dumps(result), flush=True)
        except BuildBlocked as error:
            if error.step not in blocked:
                traceback.print_exc()
                report["errors"].append(str(error))
                blocked[error.step] = []
            blocked[error.step].append(label)
            print(f"{label} blocked by {error.step}", flush=True)
            skipped = True
        except Exception as error:
            traceback.print_exc()
            report["errors"].append(f"{label}: {error}")
        if section == "results" and not skipped:
            report["skipped"] -= 1
        (args.out / "report.json").write_text(json.dumps(report, indent=2), encoding="utf-8")

    if args.suite in ("all", "hwtests"):
        for row in hw:
            name = row["program"]
            if name in UNSCORED:
                def run_direct():
                    target = Build(args, "visual" if row["group"] == "Visual" else name, row)
                    exe = (target.seed / ("WiiCompiled" + EXE)
                           if args.mode == "fastgen" else target.link(target.folder, "direct"))
                    log = target.run(exe, target.folder / "run")
                    return dict(program=name, name=name, group=row["group"], sha256=row["sha256"],
                                reason=row["method"], startup="blocked at 0xCC003004" if "Runtime error:" in log else "returned")

                attempt(name, run_direct, "unscored")
                continue

            def run_hw():
                image = images[row["tested_dol"]]
                target = build(image)
                exe = steps.get(f"{image} hardware link", lambda: target.link(target.folder, "hw"))
                folder = target.folder / name
                log = target.run(exe, folder, row["index"])
                if row["group"] == "GX":
                    backend = "d3d12" if os.name == "nt" else "vulkan"
                    require("graphics backend: " + backend in log.lower(), f"expected GX backend {backend}")
                return score(row, (folder / "assertions.bin").read_bytes())

            attempt(name, run_hw)

    if args.suite == "hwtests":
        return
    wii = Wii(args.data / "wiibench3-cmp-1231")

    def translator(trace=False):
        name = "trace" if trace else "stock"
        return steps.get(f"{name} probe translator", lambda: probe_translator(args.out / name, trace))

    if args.suite in ("all", "wiibench3"):
        def run_wii():
            target = build("full")
            tools = {"wii": translator()}
            folder = args.out / "wiibench3"
            folder.mkdir()
            exe = target.link(folder, "wii", wii.inputs, tools)
            target.run(exe, folder / "run", cases=wii.cases)
            return direct_wii(wii, (folder / "run/wii.bin").read_bytes())

        attempt("WiiBench3", run_wii)

    if args.suite in ("all", "beanwii"):
        root = args.data / "beanwii-1231"
        names = list(bean_files(root))
        for name in names:
            def run_bean():
                target = build("full")
                tools = {"stock": translator(), "trace": translator(True)}
                folder = args.out / "beanwii" / name
                folder.mkdir(parents=True)
                dol = root / "dols" / (name + ".dol")
                exe = target.link(folder, "bean", dol, tools)
                target.run(exe, folder / "run")
                with (root / "goldens" / (name + ".golden")).open("rb") as golden:
                    return compare_bean(name, dol.read_bytes(), golden, (folder / "run/trace.bin").read_bytes(),
                                        (folder / "run/stock.bin").read_bytes(), wii)

            attempt("BeanWii " + name, run_bean)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for option in ("sdk", "data", "out"):
        parser.add_argument("--" + option, type=lambda p: Path(p).resolve(), required=True)
    parser.add_argument("--cxx", required=True, help="developer clang++ matching the SDK target")
    parser.add_argument("--cpu", required=True, choices=["v2", "v3"])
    parser.add_argument("--mode", required=True, choices=["fastgen", "clang"])
    counts = {"hwtests": 20, "beanwii": 51, "wiibench3": 1}
    counts["all"] = sum(counts.values())
    parser.add_argument("--suite", choices=counts, default="all")
    parser.add_argument("--timeout", type=int, default=3600, help="seconds per executable")
    args = parser.parse_args()
    if args.out.is_relative_to(REPO):
        parser.error("choose an external build directory for private fixture outputs")
    if Path(args.cxx).is_file():
        args.cxx = str(Path(args.cxx).absolute())
    args.out.mkdir(parents=True)
    report = dict(passed=False, mode=args.mode, cpu=args.cpu, suite=args.suite,
                  results=[], unscored=[], errors=[], skipped=counts[args.suite])
    try:
        run(args, report)
    except Exception as error:
        traceback.print_exc()
        report["errors"].append(str(error))
    if args.suite in ("all", "hwtests") and len(report["unscored"]) != len(UNSCORED):
        report["errors"].append("incomplete unscored inventory")
    report["passed"] = not report["errors"] and report["skipped"] == 0 and len(report["results"]) == counts[args.suite]
    (args.out / "report.json").write_text(json.dumps(report, indent=2), encoding="utf-8")
    return 0 if report["passed"] else 1


if __name__ == "__main__":
    sys.exit(main())
