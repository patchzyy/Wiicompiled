"""Assemble one SDK from the native builds of its processor levels. Nothing in this module ships to players."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import shutil
import stat
import subprocess
import tempfile
import time
import zipfile

from sdk_link import stage_link
from sdk_macos import stage_macos_link


LAUNCHER = Path(__file__).resolve().parent
REPO = LAUNCHER.parent
WINDOWS = os.name == "nt"
MACOS = platform.system() == "Darwin"
ARM = platform.machine().lower() in ("arm64", "aarch64")
RIDS = ("win-x64", "linux-x64", "linux-arm64", "osx-arm64")
RID = ("win" if WINDOWS else "osx" if MACOS else "linux") + ("-arm64" if ARM else "-x64")
EXE = ".exe" if WINDOWS else ""
# the best one first. the tools are built for the last one, so they run everywhere
CPUS = ["arm64"] if ARM else ["v3", "v2"]
LINKER = "ld64.lld" if MACOS else "ld.lld"


def digest(path):
    sha = hashlib.sha256()
    with path.open("rb") as stream:
        while block := stream.read(1 << 20):
            sha.update(block)
    return sha.hexdigest()


def copy(source, destination):
    destination.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy(source, destination)


def maintainer_tool(build, name):
    output = build / "maintainer" / name
    subprocess.run(["dotnet", "build", LAUNCHER / name, "-c", "Release",
                    "--artifacts-path", build / "dotnet", "-o", output], check=True)
    return ["dotnet", output / (name + ".dll")]


def stage_tools(args, stage):
    tools = stage / "tools"
    copy(args.llvm / (LINKER + EXE), tools / (LINKER + EXE))
    if MACOS:
        copy(args.llvm / "libLLVM.dylib", tools / "libLLVM.dylib")
    copy(args.build / CPUS[-1] / "fastgen" / ("fastgen" + EXE), tools / ("fastgen" + EXE))
    if WINDOWS:
        for name in ("libLLVM-22.dll", "libc++.dll", "libunwind.dll", "libwinpthread-1.dll"):
            copy(args.llvm / name, tools / name)
        for dll in args.redist.glob("*.dll"):
            copy(dll, tools / dll.name)
            copy(dll, stage / "assets/common" / dll.name)

    for project, binary, name in (
        ("translator/src/Translator.Cli", "Translator.Cli", "translator"),
        ("builder/WiiCompiled.Builder.Cli", "wiicompiled-build", "wiicompiled-build"),
    ):
        output = args.build / "publish" / name
        subprocess.run(["dotnet", "publish", REPO / project, "-c", "Release", "-r", RID,
                        "--self-contained", "true", "-p:PublishSingleFile=true",
                        "-p:IncludeNativeLibrariesForSelfExtract=true", "-p:DebugType=None",
                        "-p:WiiCompiledSdkTool=true", "-p:Deterministic=true",
                        "-p:IncludeSourceRevisionInInformationalVersion=false",
                        "--artifacts-path", args.build / "dotnet", "-o", output], check=True)
        copy(output / (binary + EXE), tools / (name + EXE))

    resolver = maintainer_tool(args.build, "WiiCompiled.Setup.Common.Cli")
    nod = subprocess.check_output([*resolver, "--workspace", REPO], text=True).splitlines()[-1]
    copy(Path(nod), tools / ("nodtool" + EXE))
    for name in ("translator", "wiicompiled-build", "fastgen", LINKER, "nodtool"):
        (tools / (name + EXE)).chmod(0o755)


def stage_assets(args, stage):
    assets = REPO / "runtime/assets"
    common = stage / "assets/common"
    licenses = common / "licenses"
    copy(REPO / "LICENSE", licenses / "WiiCompiled-LICENSE.txt")
    copy(REPO / "THIRD-PARTY-NOTICES.md", licenses / "THIRD-PARTY-NOTICES.md")
    copy(REPO / "aurora-main/LICENSE", licenses / "Aurora-LICENSE.txt")
    copy(LAUNCHER / "nodtool-LICENSE-MIT.txt", licenses / "nodtool-LICENSE-MIT.txt")
    if WINDOWS:
        copy(args.llvm.parent / "LICENSE.TXT", licenses / "LLVM-MinGW-LICENSE.txt")
        copy(args.dependencies / "cppwinrt/LICENSE.txt", licenses / "CppWinRT-LICENSE.txt")
        (licenses / "Microsoft-VC-Runtime.txt").write_text(
            "Microsoft Visual C++ Runtime\nhttps://visualstudio.microsoft.com/license-terms/\n", encoding="utf-8")
    else:
        copy(LAUNCHER / "artifacts/downloads/LLVM-22.1.8-LICENSE.TXT", licenses / "LLVM-LICENSE.txt")
        if not MACOS:
            for package in ("libc6-dev", "gcc-13-base"):
                copy(Path("/usr/share/doc") / package / "copyright", licenses / (package + "-copyright.txt"))
            for name in ("GPL-2", "GPL-3", "LGPL-2.1"):
                copy(Path("/usr/share/common-licenses") / name, licenses / (name + ".txt"))
        copy(assets / "certs/cacert.pem", common / "cacert.pem")

    dsp = assets / "dsp/dsp_coef.bin"
    if digest(dsp) != "d7741279c2e8ec5c5fb318f8fbdd6de6bf583520d288e836a5383233a4238179":
        raise ValueError("unexpected DSP coefficient ROM")
    copy(dsp, common / "dsp_coef.bin")
    shutil.copytree(assets / "wii", common / "wii_bootstrap", symlinks=True)
    (common / "wiimote-service-v1").touch()
    copy(assets / "pipeline/initial_pipeline_cache.db", stage / "assets/games/RMC/initial_pipeline_cache.db")
    for product in ("WiiCompiled", "RetroRewind"):
        for icon in (product + ".ico", product + ".png"):
            copy(REPO / "runtime/resources" / icon, stage / "resources" / icon)
    catalog = Path("translator/src/Translator.Core/NewGame/Signatures.jsonl")
    copy(REPO / catalog, stage / "workspace" / catalog)


def stage_profile(args, stage, cpu, games):
    build = args.build / cpu
    destination = stage / "lib" / cpu
    destination.mkdir(parents=True)
    copy(build / "fastgen/support/helpers.txt", destination / "helpers.txt")
    archives = set()
    for line in (build / "sdk-games.txt").read_text(encoding="utf-8").splitlines():
        game, path = line.split("|", 1)
        archives.add(game)
        copy(Path(path), destination / "games" / game / "libmkw_runtime.a")
    if archives != {game for game, info in games.items() if info["code"]}:
        raise ValueError(f"{cpu} game archives disagree with the game folders: {archives}")
    if MACOS:
        stage_macos_link(build, destination, args.llvm, "/usr/bin/clang")
    else:
        stage_link(build, destination, WINDOWS)

    if WINDOWS:
        assets = stage / "assets" / cpu
        for line in (build / "sdk-dlls.txt").read_text(encoding="utf-8").splitlines():
            if line:
                copy(Path(line), assets / Path(line).name)
        for name in ("dxcompiler.dll", "dxil.dll"):
            copy(args.dependencies / "dawn_prebuilt/bin" / name, assets / name)
        for name in ("libc++.dll", "libunwind.dll", "libwinpthread-1.dll"):
            copy(args.llvm.parent / "x86_64-w64-mingw32/bin" / name, assets / name)
        for name in ("webgpu_dawn.dll", "dxcompiler.dll", "dxil.dll", "SDL3.dll"):
            if not (assets / name).is_file():
                raise FileNotFoundError(assets / name)


def inventory(stage):
    refused = re.compile(r"[\\:\x00-\x1f]|[. ](/|$)|\.(dol|rel|rso|rvz|iso|wbfs|ps1|sh|command|cmake|cpp|h|hpp)$",
                         re.IGNORECASE)
    files = {}
    seen = set()
    for path in sorted(stage.rglob("*")):
        if path.is_symlink():
            raise ValueError(f"link in SDK: {path}")
        if path.is_dir() or path == stage / "sdk.json":
            continue
        name = path.relative_to(stage).as_posix()
        if (not path.is_file() or refused.search(name) or name.lower() in seen
                or path.name.lower() in ("game_data.bin", "mod_data.bin")):
            raise ValueError(f"invalid SDK path: {name}")
        seen.add(name.lower())
        files[name] = digest(path)
    return files


def fingerprints(files, sources):
    # every backend participates in room compatibility, independent of the host
    netplay = hashlib.sha256(b"wiicompiled-netplay-v3\n")
    groups = {}
    for name in ("compile", "translator", "runtime", "native", "glue"):
        line = f"{name} {sources[name]}\n".encode()
        netplay.update(line)
        groups[name] = hashlib.sha256(line)
    for name in sorted(files):
        if "/games/" in name or "/licenses/" in name:
            continue
        # the two self-contained .NET bundles include the publishing SDK's runtime.
        # their projects and shared code above drive updates. files still verifies every byte.
        if name in ("tools/translator", "tools/translator.exe", "tools/wiicompiled-build", "tools/wiicompiled-build.exe"):
            continue
        if name.startswith(("workspace/", "tools/nodtool")):
            group = "translator"
        elif name.endswith("/libmkw_runtime.a"):
            group = "runtime"
        elif name.startswith("resources/"):
            group = "glue"
        elif name.startswith("tools/") or name.endswith(("/link.json", "/helpers.txt", "/libfastgen_support.a")):
            group = "compile"
        else:
            group = "native"
        groups[group].update(f"{name} {files[name]}\n".encode())
    return netplay.hexdigest(), {key: sha.hexdigest() for key, sha in groups.items()}


def archive(stage, target, files):
    timestamp = subprocess.check_output(["git", "-C", REPO, "log", "-1", "--format=%ct"], text=True)
    date = time.gmtime(int(timestamp))[:6]
    target.parent.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(target, "w") as package:
        for name in sorted([*files, "sdk.json"]):
            source = stage / name
            entry = zipfile.ZipInfo(name, date)
            entry.create_system = 3
            mode = 0o755 if not WINDOWS and name.startswith("tools/") else 0o644
            entry.external_attr = (stat.S_IFREG | mode) << 16
            entry.compress_type = zipfile.ZIP_DEFLATED
            entry.file_size = source.stat().st_size
            with source.open("rb") as reader, package.open(entry, "w") as writer:
                shutil.copyfileobj(reader, writer, 1 << 20)


def package(args, stage):
    stage_assets(args, stage)
    subprocess.run([args.cmake, f"-DRID={RID}", f"-DSDK_VERSION={args.version}",
                    f"-DOUTPUT_DIR={stage.as_posix()}", "-P", LAUNCHER / "SdkInfo.cmake"], check=True)
    manifest = stage / "sdk.json"
    info = json.loads(manifest.read_text(encoding="utf-8"))
    for cpu in CPUS:
        stage_profile(args, stage, cpu, info["games"])
    stage_tools(args, stage)
    index = maintainer_tool(args.build, "SdkIndex")
    subprocess.run([*index, REPO / "runtime/src", stage / "workspace/runtime/src"], check=True)
    files = inventory(stage)
    for game, data in info["games"].items():
        assets = "".join(f"{name} {files[name]}\n" for name in sorted(files) if name.startswith(f"assets/games/{game}/"))
        if assets:
            data["code"] = hashlib.sha256(f"{data['code'] or ''}\n{assets}".encode()).hexdigest()
    netplay, shared = fingerprints(files, info["sourceHashes"])
    info.update(cpus=CPUS, files=files, shared=shared, netplay=netplay)
    manifest.write_text(json.dumps(info, indent=2) + "\n", encoding="utf-8")
    return files


def main():
    parser = argparse.ArgumentParser()
    for option in ("build", "stage", "output", "cmake", "llvm"):
        parser.add_argument("--" + option, type=Path, required=True)
    parser.add_argument("--redist", type=Path, required=WINDOWS)
    parser.add_argument("--dependencies", type=Path, required=WINDOWS)
    parser.add_argument("--version", default="")
    args = parser.parse_args()
    if RID not in RIDS:
        parser.error(f"there is no {RID} SDK, only {', '.join(RIDS)}")
    stage = args.stage.absolute()
    if stage.exists() and (stage.is_symlink() or not (stage / "sdk.json").is_file()):
        parser.error(f"refusing to replace an unrelated directory: {stage}")
    stage.parent.mkdir(parents=True, exist_ok=True)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=stage.parent) as work, \
            tempfile.TemporaryDirectory(dir=args.output.parent) as output:
        fresh = Path(work) / "sdk"
        files = package(args, fresh)
        candidate = Path(output) / args.output.name
        archive(fresh, candidate, files)
        if stage.exists():
            stage.rename(Path(work) / "previous")
        fresh.rename(stage)
        candidate.replace(args.output)
    print(f"{args.output} sha256={digest(args.output)}")


if __name__ == "__main__":
    main()
