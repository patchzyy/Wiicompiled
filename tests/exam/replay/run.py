"""Local replay exam. See --help for input files. Never upload the output folder."""

import argparse
import hashlib
import json
import sys
import tempfile
from pathlib import Path

from compare import digest, equality, provenance, tree
from measure import Match, NotRun, Scene, measure, paired, require
from session import GameFailure, Sessions, inputs


def recording_hash(sessions):
    recording = sessions.recording
    inputs(recording / "inputs.bin", sessions.frames)
    require((recording / "nand").is_dir() and (recording / "recording.toml").is_file(),
            "missing initial NAND or recording metadata")
    return hashlib.sha256(json.dumps(tree(recording), sort_keys=True).encode()).hexdigest()


def speed(sessions, report):
    scene = sessions.scene

    def sample(build):
        path, values = sessions.run(build, "player")
        metrics = measure(path / "timing.frames.csv", scene)
        values[scene.start, "presents"] = metrics["presents"]
        return values, metrics

    report.update(reference_speed={}, fastgen_speed={})
    counters = paired(scene, sample, "reference", "clang", 1, report["reference_speed"])
    result = report["fastgen_speed"]
    try:
        counters &= paired(scene, sample, "clang", "fastgen", 15, result)
    finally:
        if "intervals" in result:
            mean = result["intervals"]["mean_ms"]
            p95 = result["intervals"]["p95_ms"]
            report.update(difference_percent=mean["percent"], upper_percent=mean["high"],
                          p95_percent=p95["percent"], p95_upper_percent=p95["high"], pairs=result["pairs"])
    report["instructions_available"] = counters
    if not counters:
        raise NotRun("missing retired-instruction counts, see CPU measurements in report")


def soak(sessions, report):
    scene = sessions.scene
    require(scene.checkpoints, "soak needs expected race or level results")
    elapsed = {"clang": 0., "fastgen": 0.}
    report.update(seconds=0., crashes=0, worker_seconds=elapsed)
    match = Match(scene.margins)
    repeats = 0
    while min(elapsed.values()) < 7200 or (scene.margins and repeats < 30):
        for build in elapsed:
            try:
                path, values = sessions.run(build, "player")
            except (TimeoutError, GameFailure):
                report["crashes"] += 1
                raise
            metrics = measure(path / "timing.frames.csv", scene)
            values[scene.start, "presents"] = metrics["presents"]
            match.add(build, values)
            # bill only time inside the verified scene, excluding setup and shutdown.
            elapsed[build] += metrics["presents"] * metrics["interval_ms"] / 1000
            report["seconds"] = min(elapsed.values())
        repeats += 1
    match.compare("clang", "fastgen")


def execute(args, out, report):
    case = json.loads(args.case.read_text(encoding="utf-8-sig"))
    mode = args.mode

    def resolve(path):
        return (args.case.parent / path).resolve(strict=True)

    recording = (args.case.parent / case["recording"]).resolve()
    require(not out.is_relative_to(recording), "output must be outside recording")
    scene = Scene(case["scene"], case["frames"]) if "scene" in case else None
    if mode in ("all", "speed", "soak"):
        require(scene is not None and case["cores"], "worker runs need a scene and fixed cores")
        require(scene.end < case["frames"], "leave cooldown after the measured scene")
        report.update(cores=case["cores"], scene_start=scene.start, scene_end=scene.end)
    case["recording"] = str(recording)
    sessions = Sessions(case, resolve, out, report, scene)
    report.update(case_sha256=digest(args.case), frames=sessions.frames)
    if mode == "record":
        sessions.run("clang", mode="record")
        report["recording_sha256"] = recording_hash(sessions)
        return

    report["recording_sha256"] = recording_hash(sessions)
    builds = {name: case[name] for name in ("reference", "clang", "fastgen")}

    def build_evidence():
        return provenance(builds, resolve, disc=resolve(case["disc"]), candidate_project=args.candidate_project)

    report["builds"] = build_evidence()
    if mode in ("all", "replay"):
        equality(lambda build: sessions.run(build)[0], sessions.frames,
                 case.get("reference_differences", []), report)
    if mode in ("all", "speed"):
        speed(sessions, report)
    if mode == "soak" or (mode == "all" and case.get("soak")):
        soak(sessions, report)
    require(report["recording_sha256"] == recording_hash(sessions), "recording changed during exam")
    require(report["builds"] == build_evidence(), "builds changed during exam")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter,
                                     epilog="""Case JSON paths resolve next to the case file. Required keys:
  disc, recording, frames, timeout (seconds per process), clang, reference, fastgen.
  Each build contains exe, map, objects (translated names or a list file) and
  project (its original folder or recomp.yml, with MAP.txt and Assets/main.dol
  plus all modules). Fastgen defaults to projects/local beside the linker map.
  Optional args, overlays, retro_rewind_root and build.files are shared with the runtime.
  Record needs only clang.exe, disc, frames, timeout, a fresh recording directory,
  prepared nand, optional save, and inputs (WCINPUT1). Uses no live network.
  Speed/soak require cores and scene. Windows needs instruction_counter (PMC slot).
  scene = {"start":600,"end":3000,"every":60,"watch":[{"name":"state","size":4,
           "path":[2147483648,4]}],"expected":{"state":[1,99]},"changing":["state"],
           "checkpoints":{"2940":{"state":42}}}
  Scene frames are zero-based, end exclusive. Use real probes for the game's
  track or level, actors, items and hooks. Optional margins map names (or draws)
  to predeclared distribution tolerances. All other values must match exactly.
  Set soak=true to include two hours per build in all. Keep all artifacts local.""")
    parser.add_argument("--case", required=True, type=Path)
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--report", type=Path)
    parser.add_argument("--candidate-project", type=Path, help="also compare the exam build's kept project")
    parser.add_argument("--mode", choices=("all", "record", "replay", "speed", "soak"), default="all")
    args = parser.parse_args()
    report = {"status": "fail", "mode": args.mode}
    destination = args.report or args.out / "report.json"
    try:
        args.out.mkdir(parents=True, exist_ok=True)
        out = Path(tempfile.mkdtemp(prefix="replay-", dir=args.out.resolve()))
        report["artifacts"] = str(out)
        execute(args, out, report)
        report["status"] = "pass"
    except (NotRun, FileNotFoundError) as error:
        report.update(status="not_run", reason=str(error))
    except Exception as error:
        report["reason"] = f"{type(error).__name__}: {error}"
    destination.parent.mkdir(parents=True, exist_ok=True)
    destination.write_text(json.dumps(report, indent=2, allow_nan=False) + "\n", encoding="utf-8")
    print(report["status"], destination, report.get("reason", ""), flush=True)
    return {"pass": 0, "fail": 1, "not_run": 2}[report["status"]]


if __name__ == "__main__":
    sys.exit(main())
