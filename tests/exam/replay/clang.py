"""builds clang's version of a game the sdk has built with --keep-work, for the replay comparison.

the translated source, the runtime, the game's data and the linker command are the kept ones, only
fastgen's objects are replaced. this compares nothing. it is the new clang build, not the frozen one."""
import argparse
import hashlib
import json
import os
import re
import shutil
import sys
import tarfile
import time
from datetime import datetime, timezone
from pathlib import Path

# run.py and compare.py also exist in functions, the ones next to this file come first
sys.path += [str(Path(__file__).resolve().parents[1]), str(Path(__file__).resolve().parents[1] / "functions")]

import measure
from common import EXE, JOBS, NotRun, execute, need, new_folder, parallel, read_json, sha256, write_json
from compare import code_hash, linked_objects, project_inputs
from image import BODY, OBJECT, RUNTIME, WINDOWS, header_symbols, translated_flags, without_natives
from manifest import read_manifest

CODE = "/objects/code/"
DSP = "dsp_programs.cpp"
# the recipes of the shader cache, a replay starts without one
LEFT_OUT = {"initial_pipeline_cache.db"}
TEXT = re.compile(r"\.(cpp|h|hpp|inc|c|S|cmake|txt|json|jsonl|yml|cs|csproj|props|targets|resx|in|rc|pem|md|py|def)$")
# what the flags below were copied from
EXPECTED = (
    ("TranslatedCode.cmake", "-O2 ${MKW_TRANSLATED_PPC_FP_OPTIONS} ${MKW_TRANSLATED_VECTOR_OPTIONS} "
                             "-mllvm -hot-cold-split=true -w -pipe)"),
    ("TranslatedCode.cmake", "set(MKW_TRANSLATED_VECTOR_OPTIONS -fno-slp-vectorize)"),
    ("TranslatedCode.cmake", 'set(MKW_TRANSLATED_VECTOR_OPTIONS -fslp-vectorize "SHELL:-mllvm -enable-ipra")'),
    ("TranslatedCode.cmake", "target_compile_definitions(${target} PRIVATE MKW_TRANSLATED_CODE=1)"),
    ("TranslatedPgo.cmake", "list(APPEND MKW_TRANSLATED_PGO_COMPILE_OPTIONS -ffunction-sections)"),
    ("PublicProducts.cmake", '"LINKER:--Xlink=/ignore:4037" "LINKER:--Xlink=/order:@${MKW_TRANSLATED_PGO_ORDER}"'),
    ("PublicProducts.cmake", '"${MKW_RUNTIME_SOURCE_DIR}/game/guest_symbols.cpp" "${MKW_GENERATED_DIR}/dsp_programs.cpp")'),
    ("RuntimeLibrary.cmake", "target_compile_options(${target} PRIVATE -O3 -ffast-math -w -pipe)"),
)


# how the product builds compile


def check_flags():
    for name, text in EXPECTED:
        need(text in (RUNTIME / "cmake" / name).read_text(encoding="utf-8"), f"{name} changed, check the flags in clang.py")


def common_flags(cpu):
    return ["-DNDEBUG", "-DNOMINMAX", "-DTARGET_PC", "-std=gnu++20", "-w", "-pipe", f"-march=x86-64-{cpu}",
            *(["-DMKW_X86_CPU_PROFILE_V2=1"] if cpu == "v2" else [])]


def translated_options(cpu, windows=WINDOWS):
    vectors = ["-fslp-vectorize", "-mllvm", "-enable-ipra"] if windows else ["-fno-slp-vectorize"]
    return [*common_flags(cpu), "-DMKW_TRANSLATED_CODE=1", "-O2", *translated_flags(), *vectors,
            "-mllvm", "-hot-cold-split=true", *(["-mno-red-zone"] if windows else [])]


def sound_options(cpu):
    return [*common_flags(cpu), "-DSDL_MAIN_HANDLED", "-D_DISABLE_STRING_ANNOTATION", "-D_DISABLE_VECTOR_ANNOTATION",
            "-O3", "-ffast-math"]


def take_profile(game, folder):
    """the recorded profile and function order of this game, where the product builds have them."""
    archive = RUNTIME / "pgo" / f"{game}.profdata.tar.xz"
    if not archive.is_file():
        return None, None
    folder.mkdir()
    files = {}
    with tarfile.open(archive, "r:xz") as tar:
        for member in tar:
            name = Path(member.name)
            if member.isfile() and name.suffix in (".profdata", ".order"):
                need(name.suffix not in files, f"{archive} has two {name.suffix} files")
                files[name.suffix] = folder / name.name
                files[name.suffix].write_bytes(tar.extractfile(member).read())
    need(".profdata" in files, f"{archive} has no profile")
    return files[".profdata"], files.get(".order") if WINDOWS else None


def profile_options(profile, order):
    if not profile:
        return []
    return [f"-fprofile-use={profile.as_posix()}", "-Wno-profile-instr-out-of-date", "-Wno-profile-instr-unprofiled",
            "-Wno-profile-instr-missing", "-Wno-backend-plugin", *(["-ffunction-sections"] if order else [])]


def runtime_hash():
    """the runtime-v1 hash of Launcher/SdkInfo.cmake, which every sdk.json has."""
    files = [p for folder in ("src", "include", "cmake") for p in (RUNTIME / folder).rglob("*") if p.is_file()]
    names = [p.relative_to(RUNTIME).as_posix() for p in files]
    names = [n for n in names if not re.search(r"(^|/)\.", n) and not n.startswith("src/games/")] + ["CMakeLists.txt"]

    def line(name):
        data = (RUNTIME / name).read_bytes()
        if TEXT.search(name):
            data = data.replace(b"\r\n", b"\n")
        return f"runtime/{name} {hashlib.sha256(data).hexdigest()}\n"

    return hashlib.sha256(("runtime-v1\n" + "".join(map(line, sorted(names)))).encode()).hexdigest()


# the kept linker command


def quoted(argument, windows=WINDOWS):
    """one line of a response file, as LinkLine.cs writes it."""
    argument = argument if windows else argument.replace("\\", "\\\\")
    return '"' + argument.replace('"', '\\"') + '"\n'


def unquoted(line, windows=WINDOWS):
    need(len(line) > 1 and line[0] == line[-1] == '"', f"unexpected linker argument: {line}")
    return line[1:-1].replace('\\"', '"') if windows else re.sub(r"\\(.)", r"\1", line[1:-1])


def swap(arguments, names, objects, program, link_map):
    """the kept command with other objects in the place of fastgen's, and with its own output."""
    names = sorted(names)
    need(names, "the build has no objects")
    start = next((i for i, a in enumerate(arguments) if a.endswith(CODE + names[0])), None)
    need(start is not None, "link.rsp doesn't have fastgen's objects")
    work = arguments[start][:-len(CODE + names[0])]
    end = start + len(names)
    need(arguments[start:end] == [f"{work}{CODE}{name}" for name in names] and sum(CODE in a for a in arguments) == len(names),
         "link.rsp and objects.txt differ")
    need(arguments.count("-o") == 1, "link.rsp has no single output")
    old = arguments[arguments.index("-o") + 1]
    # longest first, linux programs have no extension
    moved = [(old.removesuffix(".exe") + ".pdb", program.with_suffix(".pdb").as_posix()),
             (f"{work}/link.map", link_map.as_posix()), (old, program.as_posix())]
    need(sum(f"{work}/link.map" in a for a in arguments) == 1, "link.rsp writes no map")

    def move(argument):
        for before, after in moved:
            if before in argument:
                return argument.replace(before, after)
        return argument

    rest = [move(a) for a in arguments[:start]], [move(a) for a in arguments[end:]]
    need(not any(old.rpartition("/")[0] + "/" in a for part in rest for a in part), "link.rsp writes files this doesn't know")
    return [*rest[0], *(Path(o).as_posix() for o in objects), *rest[1]], Path(work), Path(old).name


def map_objects(path):
    """every object that ended up in the program, also the ones with only data."""
    with path.open(encoding="utf-8", errors="replace") as stream:
        return {name for line in stream for name in re.findall(r"([^\\/\s():]+\.o(?:bj)?):\(", line)}


class Build:
    def __init__(self, arguments):
        self.work, self.game, self.sdk = (Path(p).resolve() for p in (arguments.work, arguments.game, arguments.sdk))
        self.cxx, self.cache = Path(arguments.cxx), arguments.cache and Path(arguments.cache).resolve()
        out = Path(arguments.out).resolve()
        for folder in (self.work, self.game, self.sdk):
            need(folder.is_dir(), f"{folder} is missing")
            need(not out.is_relative_to(folder), f"the output can't be in {folder}")
        self.generated, self.shards = self.work / "generated", self.work / "generated/build_shards"
        self.code = self.work / "objects/code"
        self.record, self.info = read_json(self.game / "build.json"), read_json(self.sdk / "sdk.json")
        self.cpu = self.record["cpu"].removeprefix("x86-64-")
        self.changed = self.check(arguments.changed_runtime)
        self.disabled = self.read_disabled()
        self.manifest = self.read_translation()
        self.out = new_folder(out)
        for name in ("objects", "logs", "include/generated"):
            (self.out / name).mkdir(parents=True)

    def check(self, allow_changes):
        """the kept build, the sdk, this checkout and this pc belong together."""
        record, info = self.record, self.info
        need(record["schema"] == 1 and self.cpu in ("v2", "v3"), "unknown build.json")
        need(record["rid"] == info["rid"] == ("win-x64" if WINDOWS else "linux-x64"), "the build is for another system")
        need(record["sdkBuildId"] == info["buildId"] and record["shared"] == info["shared"], "another sdk made this build")
        need(sha256(self.game / record["executable"]) == record["exeSha256"], "the program doesn't match its build.json")
        abi = re.search(r"MKW_GUEST_ABI_VERSION\s+(\d+)", (RUNTIME / "include/guest_abi/abi_version.h").read_text(encoding="utf-8"))
        need(abi and int(abi[1]) == info["guestAbi"] == record["guestAbi"], "this checkout has another guest abi than the sdk")
        config = (self.generated / "RuntimeConfig.h").read_text(encoding="utf-8")
        need(f'GAME_ID[] = "{record["gameId"]}"' in config, "the work folder is of another game")
        self.sources = runtime_hash()
        changed = self.sources != info["sourceHashes"]["runtime"]
        need(allow_changes or not changed, "runtime/ changed since the sdk was made, so clang would read other headers than its "
                                           "runtime. package the sdk again, or pass --changed-runtime when no header changed")
        check_flags()
        return changed

    def read_disabled(self):
        lines = (self.generated / "disabled_natives.txt").read_text(encoding="utf-8").split()
        need(lines == self.record["disabledNatives"], "the work folder has other disabled natives than build.json")
        return {int(line, 16) for line in lines}

    def read_translation(self):
        """what fastgen compiled decides between base and mod."""
        rows = [tuple(line.split("\t")) for line in (self.code / "accounting.tsv").read_text(encoding="utf-8").splitlines()]
        rows = [row[:4] for row in rows if row[0] != "fastgen"]
        self.profile = "mod" if any(row[0] == "mod" for row in rows) else "base"
        manifest = read_manifest(self.shards / "fastgen.tsv", self.profile)
        need(sorted(rows) == sorted(manifest.rows), "fastgen compiled something else than the kept translation")
        return manifest

    def read_sources(self):
        """path and text of everything to compile, in the order of the game."""
        functions = {}
        for function in self.manifest.functions:
            functions.setdefault(function.path, []).append(function.name)
        paths = {name: self.shards / name for name in [*functions, *self.manifest.tables]} | {DSP: self.generated / DSP}
        texts = dict(zip(paths, parallel(lambda p: p.read_text(encoding="utf-8"), paths.values())))
        for name, expected in functions.items():
            need(sorted(BODY.findall(texts[name])) == sorted(expected), f"{name} has other functions than the manifest")
        objects = [Path(name).name.lower() for name in paths]
        need(len(set(objects)) == len(objects), "two sources have the same name")
        return paths, texts

    def run(self, name, arguments, cwd=None):
        log = self.out / "logs" / f"{name}.log"
        execute(arguments, log, cwd=cwd)
        said = log.read_text(encoding="utf-8", errors="replace")
        if not said:
            log.unlink()
        return said

    def compile(self):
        version = self.run("compiler", [self.cxx, "--version"])
        target = re.search(r"^Target: (\S+)", version, re.M)
        need("clang" in version and target and target[1].startswith("x86_64") and
             re.search("windows-gnu|mingw32" if WINDOWS else "linux", target[1]), f"{self.cxx} is not clang for this system")
        profile, order = take_profile(self.record["gameId"], self.out / "profile")
        include = self.out / "include"
        symbols = include / "generated/guest_symbols_translated.inc"
        symbols.write_text(without_natives((self.generated / symbols.name).read_text(encoding="utf-8"), self.disabled,
                                           header_symbols()), encoding="utf-8", newline="\n")
        includes = [f"-I{RUNTIME / 'include'}", f"-I{include}"]
        translated, sound = translated_options(self.cpu), sound_options(self.cpu)
        profiled = [*translated, *profile_options(profile, order), *includes]
        paths, texts = self.read_sources()

        state = hashlib.sha256(version.encode() + symbols.read_bytes())
        for header in sorted(p for p in (RUNTIME / "include").rglob("*") if p.is_file()):
            state.update(header.relative_to(RUNTIME).as_posix().encode() + b"\0" + header.read_bytes())

        def key(name):
            result = state.copy()
            # the profile by what is in it, its path is different every time
            result.update("\0".join(sound if name == DSP else [*translated, *profile_options(Path("profile"), order)
                                                               ] if profile else translated).encode())
            if profile and name != DSP:
                result.update(profile.read_bytes())
            result.update(texts[name].encode())
            for traits in re.findall(r'^#include "(shard_\w+_traits\.h)"', texts[name], re.M):
                result.update((paths[name].parent / traits).read_bytes())
            return result.hexdigest() + OBJECT

        header = self.out / "guest_abi.pch"
        precompiled = [*profiled, "-Winvalid-pch", "-fpch-instantiate-templates"]
        self.run("pch", [self.cxx, *precompiled, "-x", "c++-header", RUNTIME / "include/guest_abi/guest_abi_pch.h", "-o", header])
        if self.cache:
            self.cache.mkdir(parents=True, exist_ok=True)

        def build(name):
            made = self.out / "objects" / (paths[name].name + OBJECT)
            stored = self.cache and self.cache / key(name)
            if stored and stored.is_file():
                shutil.copyfile(stored, made)
                return made, True
            arguments = [*sound, *includes] if name == DSP else [*precompiled, "-include-pch", header]
            self.run(made.name, [self.cxx, *arguments, "-c", paths[name], "-o", made])
            if stored:
                # another build can be writing the same one
                partial = stored.with_name(f"{stored.name}.{os.getpid()}")
                shutil.copyfile(made, partial)
                os.replace(partial, stored)
            return made, False

        # the big ones first, so the last minute isn't spent on one of them
        queue = sorted(paths, key=lambda name: -len(texts[name]))
        made = dict(zip(queue, parallel(build, queue)))
        header.unlink()
        self.compiler = {"version": version.splitlines()[0], "target": target[1], "translated": translated,
                         "sound": sound, "profile": profile and sha256(profile), "order": order and sha256(order),
                         "cached": sum(cached for _, cached in made.values())}
        return [made[name][0] for name in paths], order

    def sdk_files(self, names):
        """checks files of the sdk against its own list."""
        names = sorted(names)
        listed = self.info["files"]
        for name, found in zip(names, parallel(lambda name: sha256(self.sdk / name), names)):
            need(listed.get(name) == found, f"{name} is not the file the sdk was made with")

    def link(self, name, arguments):
        response = self.out / f"{name}.rsp"
        response.write_text("".join(map(quoted, arguments)), encoding="utf-8", newline="\n")
        self.run(name, [self.sdk / "tools" / f"ld.lld{EXE}", f"@{response}"], cwd=self.sdk / "lib" / self.cpu)

    def make_program(self, objects, order):
        arguments = [unquoted(line) for line in (self.work / "link.rsp").read_text(encoding="utf-8").split("\n") if line]
        names = (self.code / "objects.txt").read_text(encoding="utf-8").split()
        runtime = f"/lib/{self.cpu}/libmkw_runtime.a"
        root = next((a[:-len(runtime)] for a in arguments if a.endswith(runtime)), None)
        need(root and os.path.exists(root) and os.path.samefile(root, self.sdk), "the build was linked with another sdk folder")
        used = {a[len(root) + 1:] for a in arguments if a.startswith(root + "/") and os.path.isfile(a)}
        self.sdk_files(used | {f"tools/ld.lld{EXE}"})

        # the same command with fastgen's objects has to give the kept program again
        control = self.out / "control"
        control.mkdir()
        kept = [self.code / name for name in sorted(names)]
        command, work, executable = swap(arguments, names, kept, control / self.record["executable"], control / "link.map")
        need(executable == self.record["executable"] and work.is_dir() and os.path.samefile(work, self.work),
             "link.rsp is of another build, or the work folder was moved")
        self.link("control", command)
        need(code_hash(control / executable) == code_hash(self.game / executable), "the kept files don't make the kept program")
        shutil.rmtree(control)

        folder, link_map = self.out / "build", self.out / "link.map"
        folder.mkdir()
        command, _, _ = swap(arguments, names, objects, folder / executable, link_map)
        if order:
            command += ["--Xlink=/ignore:4037", f"--Xlink=/order:@{order.as_posix()}"]
        self.link("link", command)
        program = folder / executable
        need(program.is_file() and link_map.is_file(), "the linker made no program")
        return program, link_map, self.check_map(link_map, objects, names)

    def check_map(self, link_map, objects, candidate):
        """every object of clang's is in the program and none of fastgen's. returns the ones with code."""
        everything, code = map_objects(link_map), linked_objects(link_map)
        names = [path.name for path in objects]
        missing = [name for name in names if name not in everything]
        need(not missing, f"not in the program: {missing[:5]}")
        need(not everything & set(candidate), "fastgen's objects are still in the program")
        needed = {Path(f.path).name + OBJECT for f in self.manifest.functions} | {DSP + OBJECT}
        need(needed <= code, f"without code in the program: {sorted(needed - code)[:5]}")
        return [name for name in names if name in code]

    def add_files(self, program):
        folder = program.parent
        prefixes = [f"assets/{name}/" for name in ("common", self.cpu, f"games/{self.record['gameId'][:3]}")]
        assets = {name: name[len(prefix):] for prefix in prefixes for name in self.info["files"]
                  if name.startswith(prefix) and Path(name).name not in LEFT_OUT}
        self.sdk_files(assets)
        for name, target in assets.items():
            (folder / target).parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(self.sdk / name, folder / target)
        if self.record["mod"]:
            shutil.copytree(self.game / "inputs", folder / "inputs")
        # unprovenKinds stays: the runtime acts on it, and both programs have to do the same
        write_json(folder / "build.json", {**self.record, "exeSha256": sha256(program),
                                           "builtUtc": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")})

    def make(self):
        started = time.monotonic()
        project = self.work / "projects/local/recomp.yml"
        inputs = project_inputs(project, self.record)
        objects, order = self.compile()
        compiled = time.monotonic()
        print(f"{len(objects)} objects, {self.compiler['cached']} from the cache, {compiled - started:.0f} s", flush=True)
        program, link_map, code = self.make_program(objects, order)
        self.add_files(program)
        listed = self.out / "objects.txt"
        listed.write_text("".join(f"{name}\n" for name in code), encoding="utf-8", newline="\n")
        need(runtime_hash() == self.sources, "runtime/ changed while this was building")
        need(project_inputs(project, self.record) == inputs, "project changed while building clang")
        case = {"exe": program.as_posix(), "map": link_map.as_posix(), "objects": listed.as_posix(),
                "project": project.as_posix(), "projectInputs": inputs}
        # last, so a folder with this file is complete
        write_json(self.out / "reference.json", {
            "schema": 1, "kind": "clang", "case": case, "gameId": self.record["gameId"], "cpu": self.record["cpu"],
            "rid": self.record["rid"], "profile": self.profile, "disabledNatives": self.record["disabledNatives"],
            "objects": len(objects), "functions": len(self.manifest.functions), "compiler": self.compiler,
            "exeSha256": sha256(program), "candidateSha256": self.record["exeSha256"], "sdkBuildId": self.info["buildId"],
            "runtimeSources": self.sources, "runtimeChanged": self.changed,
            "manifestSha256": sha256(self.shards / "fastgen.tsv"), "jobs": JOBS,
            "seconds": {"compile": round(compiled - started, 1), "total": round(time.monotonic() - started, 1)}})
        return case


def main(arguments=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--work", required=True, help="work folder of wiicompiled-build game --keep-work")
    parser.add_argument("--game", required=True, help="the --out folder of the same build")
    parser.add_argument("--sdk", required=True, help="the unpacked sdk that made it")
    parser.add_argument("--cxx", required=True, help="the developer's clang++")
    parser.add_argument("--out", required=True, help="new folder")
    parser.add_argument("--cache", help="keeps compiled objects for the next time")
    parser.add_argument("--changed-runtime", action="store_true",
                        help="go on when runtime/ is not what the sdk was made from. reference.json says so")
    options = parser.parse_args(arguments)
    try:
        case = Build(options).make()
    except (NotRun, measure.NotRun, OSError, ValueError, KeyError, tarfile.TarError) as error:
        print(f"not built: {type(error).__name__}: {error}", file=sys.stderr)
        return 2
    print(json.dumps(case))
    return 0


if __name__ == "__main__":
    sys.exit(main())
