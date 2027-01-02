"""Compare one-worker and parallel builds of the translator's synthetic corpus."""

import argparse
import hashlib
from pathlib import Path
import subprocess
import tempfile


def check(condition, message):
    if not condition:
        raise RuntimeError(message)


def compile_corpus(args, out, target, cpu, threads, *, bad_manifest=None):
    source = args.corpus
    command = [args.fastgen, "--shards", source / "build_shards", "--dsp", source / "dsp_programs.cpp",
               "--natives", source / "guest_symbols_translated.inc", "--helpers", args.helpers, "--out", out,
               "--profile", args.profile, "--cpu", cpu, "--target", target, "--threads", str(threads), "--audit", "1"]
    if bad_manifest:
        command.extend(["--manifest", bad_manifest])
    result = subprocess.run(command, capture_output=True, text=True, encoding="utf-8")
    if bad_manifest:
        check(result.returncode == 2 and "manifest" in result.stderr, f"wrong manifest failure: {result.stderr}")
        check(not out.exists() or not any(out.iterdir()), "failed compile left partial output")
        return
    check(result.returncode == 0, result.stderr)
    return {p.name: hashlib.sha256(p.read_bytes()).digest() for p in out.iterdir()}


def inventory(out, target, rows):
    def lines(name):
        return (out / name).read_text(encoding="utf-8").splitlines()

    objects = lines("objects.txt")
    check(objects and len(set(objects)) == len(objects), "duplicate or missing objects")
    magic = b"\x64\x86" if target == "windows" else b"\x7fELF"
    for name in objects:
        with (out / name).open("rb") as file:
            check(file.read(len(magic)) == magic, f"wrong object format: {name}")

    report = lines("accounting.tsv")
    check(report[0] == "fastgen\t1", "wrong accounting version")
    actual = [line.rsplit("\t", 1) for line in report[1:]]
    check(sorted(row for row, _ in actual) == sorted(rows), "missing or unexpected accounting rows")
    check({name for _, name in actual} == set(objects), "unaccounted objects")
    kinds = lines("kinds.txt")
    by_function = lines("function-kinds.tsv")
    check(kinds and all(len(kind.split()) == 6 for kind in kinds), "incorrect kind fields")
    check(kinds == sorted({line.split("\t")[1] for line in by_function}), "missing or unexpected kinds")
    names = {row.split("\t")[3] for row in rows if row.split("\t")[1] in {"function", "variant"}}
    check(names == {line.split("\t")[0] for line in by_function}, "unaccounted functions or variants")
    # where the code starts, and the slow path that must not have run
    places = [[[int(offset) for offset in place.split("-")] for place in line.split("\t")[2].split()] for line in by_function]
    check(all(found == sorted(found) and all(len(place) == 1 or place[0] < place[1] for place in found) for found in places),
          "wrong places")
    check(any(places), "no place proves any kind")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("fastgen", type=Path)
    parser.add_argument("helpers", type=Path)
    parser.add_argument("corpus", type=Path)
    parser.add_argument("--profile", choices=["base", "mod"], default="base")
    args = parser.parse_args()
    args.fastgen = args.fastgen.resolve()
    manifest = args.corpus / "build_shards/fastgen.tsv"
    lines = manifest.read_text(encoding="utf-8").splitlines()
    rows = [row for row in lines[1:] if row.split("\t")[0] in {"shared", args.profile}]
    with tempfile.TemporaryDirectory(prefix="fastgen \u03b4 ") as directory:
        root = Path(directory)
        for target in ("windows", "linux"):
            for cpu in ("v2", "v3"):
                single = root / f"{target}-{cpu}-single"
                parallel = root / f"{target}-{cpu}-parallel"
                first = compile_corpus(args, single, target, cpu, 1)
                inventory(single, target, rows)
                second = compile_corpus(args, parallel, target, cpu, 4)
                check(first == second, f"nondeterministic output for {target} {cpu}")
        bad = root / "bad.tsv"
        index = next(i for i, line in enumerate(lines) if line in rows and "\tfunction\t" in line)
        lines[index] += "_wrong_symbol"
        bad.write_text("\n".join(lines), encoding="utf-8")
        compile_corpus(args, root / "invalid", "linux", "v2", 4, bad_manifest=bad)


if __name__ == "__main__":
    main()
