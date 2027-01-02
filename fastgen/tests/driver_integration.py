"""Compare one-worker and parallel builds of the translator's synthetic corpus."""

import argparse
import hashlib
from pathlib import Path
import subprocess
import tempfile


def check(condition, message):
    if not condition:
        raise RuntimeError(message)


# what an object starts with, the processor included
MAGIC = {
    ("windows", "x64"): {0: b"\x64\x86"},
    ("linux", "x64"): {0: b"\x7fELF", 18: b"\x3e\0"},
    ("linux", "arm64"): {0: b"\x7fELF", 18: b"\xb7\0"},
    ("macos", "arm64"): {0: b"\xcf\xfa\xed\xfe\x0c\0\0\x01"},
}


def run(args, out, target, cpu, threads, manifest=None):
    source = args.corpus
    command = [args.fastgen, "--shards", source / "build_shards", "--dsp", source / "dsp_programs.cpp",
               "--natives", source / "guest_symbols_translated.inc", "--helpers", args.helpers, "--out", out,
               "--profile", args.profile, "--cpu", cpu, "--target", target, "--threads", str(threads)]
    if manifest:
        command.extend(["--manifest", manifest])
    return subprocess.run(command, capture_output=True, text=True, encoding="utf-8")


def refused(args, out, target, cpu, threads, message, manifest=None):
    result = run(args, out, target, cpu, threads, manifest)
    check(result.returncode == 2 and message in result.stderr, f"wrong failure for {target} {cpu}: {result.stderr}")
    check(not out.exists() or not any(out.iterdir()), "failed compile left partial output")


def compile_corpus(args, out, target, cpu, threads):
    result = run(args, out, target, cpu, threads)
    check(result.returncode == 0, result.stderr)
    return {p.name: hashlib.sha256(p.read_bytes()).digest() for p in out.iterdir()}


def inventory(out, target, cpu, rows):
    def lines(name):
        return (out / name).read_text(encoding="utf-8").splitlines()

    objects = lines("objects.txt")
    check(objects and len(set(objects)) == len(objects), "duplicate or missing objects")
    magic = MAGIC[target, "arm64" if cpu == "arm64" else "x64"]
    for name in objects:
        with (out / name).open("rb") as file:
            start = file.read(20)
        check(all(start[at:at + len(part)] == part for at, part in magic.items()), f"wrong object format: {name}")

    report = lines("accounting.tsv")
    check(report[0] == "fastgen\t1", "wrong accounting version")
    actual = [line.rsplit("\t", 1) for line in report[1:]]
    check(sorted(row for row, _ in actual) == sorted(rows), "missing or unexpected accounting rows")
    check({name for _, name in actual} == set(objects), "unaccounted objects")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("fastgen", type=Path)
    parser.add_argument("helpers", type=Path)
    parser.add_argument("corpus", type=Path)
    parser.add_argument("--profile", choices=["base", "mod"], default="base")
    args = parser.parse_args()
    args.fastgen = args.fastgen.resolve()
    # only the helpers of arm64 read memory for the code. they decide what it can be compiled for
    arm64 = "fgc_r8" in args.helpers.read_text(encoding="utf-8").split()
    targets = [("linux", "arm64"), ("macos", "arm64")] if arm64 else [
        (target, cpu) for target in ("windows", "linux") for cpu in ("v2", "v3")]
    manifest = args.corpus / "build_shards/fastgen.tsv"
    lines = manifest.read_text(encoding="utf-8").splitlines()
    rows = [row for row in lines[1:] if row.split("\t")[0] in {"shared", args.profile}]
    with tempfile.TemporaryDirectory(prefix="fastgen \u03b4 ") as directory:
        root = Path(directory)
        for target, cpu in targets:
            single = root / f"{target}-{cpu}-single"
            parallel = root / f"{target}-{cpu}-parallel"
            first = compile_corpus(args, single, target, cpu, 1)
            inventory(single, target, cpu, rows)
            second = compile_corpus(args, parallel, target, cpu, 4)
            check(first == second, f"nondeterministic output for {target} {cpu}")
        for target, cpu in (("windows", "arm64"), ("macos", "v2"), ("macos", "v3")):
            refused(args, root / f"{target}-{cpu}", target, cpu, 1, "not supported")
        bad = root / "bad.tsv"
        index = next(i for i, line in enumerate(lines) if line in rows and "\tfunction\t" in line)
        lines[index] += "_wrong_symbol"
        bad.write_text("\n".join(lines), encoding="utf-8")
        refused(args, root / "invalid", *targets[-1], 4, "manifest", bad)


if __name__ == "__main__":
    main()
