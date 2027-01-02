"""Smoke-test the candidate zip with no development tools on PATH. An x64 one needs an x86-64-v3 runner."""

import json
import os
from pathlib import Path
import re
import stat
import subprocess
import sys
import zipfile

from package_sdk import CPUS, EXE, LAUNCHER, MACOS, RID, WINDOWS, digest, fingerprints, inventory
from sdk_macos import OLDEST, SYSTEM, read_macho


def extract(package, sdk):
    with zipfile.ZipFile(package) as archive:
        names = set()
        for entry in archive.infolist():
            name = entry.filename
            mode = entry.external_attr >> 16
            if (name.lower() in names or not stat.S_ISREG(mode) or name.startswith("/") or
                    ".." in name.split("/") or "\\" in name or ":" in name):
                raise ValueError(f"invalid SDK entry {name}")
            names.add(name.lower())
            path = Path(archive.extract(entry, sdk))
            if not WINDOWS:
                path.chmod(mode & 0o777)

    info = json.loads((sdk / "sdk.json").read_text(encoding="utf-8"))
    if info["schema"] != 2 or info["rid"] != RID or info["cpus"] != CPUS:
        raise ValueError("wrong SDK schema, platform or CPU profiles")
    files = inventory(sdk)
    if info["files"] != files or (info["netplay"], info["shared"]) != fingerprints(files, info["sourceHashes"]):
        raise ValueError("damaged SDK or stale fingerprints")
    for name in files:
        if re.search(r"(^|/)(clang(-\d+|\+\+)?|cmake|ninja)(\.exe)?$", name, re.IGNORECASE):
            raise ValueError(f"development tool in SDK: {name}")
    return info


def check_glibc(path):
    versions = re.findall(rb"GLIBC_2\.(\d+)", path.read_bytes())
    if versions and max(map(int, versions)) > 38:
        raise ValueError(f"{path.name} needs a newer glibc than 2.38")


def check_macos(path, *beside):
    """Runs on the oldest macOS, with nothing but its own libraries and the given ones beside the program."""
    program = read_macho(path)
    if program["oldest"] is None or program["oldest"] > OLDEST:
        raise ValueError(f"{path.name} needs macOS {program['oldest']}")
    for library in program["libraries"]:
        if not library["name"].startswith(SYSTEM) and library["name"] not in beside:
            raise ValueError(f"{path.name} needs {library['name']}")
    subprocess.run(["/usr/bin/codesign", "--verify", "--strict", path], check=True)


def check_program(path):
    if MACOS:
        check_macos(path, "@loader_path/libLLVM.dylib")
    elif not WINDOWS:
        check_glibc(path)


def check_libraries(exe):
    if MACOS:
        check_macos(exe)
    elif not WINDOWS:
        libraries = subprocess.check_output(["/usr/bin/ldd", exe], text=True, env={**os.environ, "PATH": "/usr/bin:/bin"})
        for line in libraries.splitlines():
            if not re.match(r"\s*(linux-vdso\.so|/?(?:lib(?:64)?/)?ld-linux|lib(c|m|mvec|dl|rt|pthread)\.so)", line):
                raise ValueError(f"unexpected runtime dependency: {line}")


def make_disc(disc, game):
    dol = bytearray(0x11C)
    for line in (LAUNCHER / "test-game.txt").read_text(encoding="utf-8").splitlines():
        if line and not line.startswith("#"):
            offset, word, _ = line.split(" ", 2)
            position = int(offset, 16)
            dol[position:position + 4] = bytes.fromhex(word)
    (disc / "sys").mkdir(parents=True)
    (disc / "files").mkdir()
    (disc / "sys/main.dol").write_bytes(dol)
    (disc / "sys/boot.bin").write_bytes(game.encode().ljust(32, b"\0") + b"SDK test".ljust(64, b"\0"))


def main(package, work):
    first = work / "first é"
    first.mkdir(parents=True, exist_ok=False)
    info = extract(package, first)
    os.environ["PATH"] = os.path.join(os.environ["SystemRoot"], "System32") if WINDOWS else ""
    sdk = work / "moved SDK é"
    first.rename(sdk)
    builder = sdk / "tools" / ("wiicompiled-build" + EXE)
    for tool in (sdk / "tools").iterdir():
        check_program(tool)
    subprocess.run([builder, "check-sdk", "--sdk", sdk], check=True, cwd=work)
    for game in ("TEST01", "RMCT01"):
        disc = work / ("disc " + game)
        make_disc(disc, game)
        identities = set()
        for cpu in CPUS:
            out = work / f"{game} {cpu}"
            subprocess.run([builder, "game", "--disc", disc, "--out", out, "--cpu", cpu], check=True, cwd=work)
            play = out.rename(work / f"moved {game} {cpu}")
            record = json.loads((play / "build.json").read_text(encoding="utf-8"))
            exe = play / ("WiiCompiled" + EXE)
            identities.add(record["identity"])
            if record["cpu"] != (cpu if cpu == "arm64" else "x86-64-" + cpu) or record["gameId"] != game or record["netplay"] != info["netplay"]:
                raise ValueError(f"wrong build record: {game} {cpu}")
            if record["exeSha256"].lower() != digest(exe):
                raise ValueError(f"wrong executable digest: {game} {cpu}")
            if (play / "initial_pipeline_cache.db").exists() != game.startswith("RMC"):
                raise ValueError("wrong per-game runtime assets")
            output = subprocess.check_output([exe, "--version"], text=True, cwd=play, timeout=30)
            if not output.startswith("WiiCompiled"):
                raise ValueError(f"game did not print its version: {output}")
            check_program(exe)
            check_libraries(exe)
        if len(identities) != 1:
            raise ValueError(f"CPU-dependent netplay identity for {game}")
    if inventory(sdk) != info["files"]:
        raise ValueError("a game build changed the SDK")
    print(f"{RID} passed, sha256={digest(package)}")


if __name__ == "__main__":
    main(Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve())
