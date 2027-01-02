import concurrent.futures
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
from pathlib import Path

from oracles import require

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[2]
EXE = ".exe" if os.name == "nt" else ""
JOBS = max(1, int(os.getenv("WORKLOAD_JOBS", "1")))


class BuildBlocked(Exception):
    def __init__(self, step, reason):
        super().__init__(f"{step}: {reason}")
        self.step = step
        self.reason = reason


class SharedSteps:
    """A failed step owns its partial outputs until the end of this run."""

    def __init__(self):
        self.values = {}
        self.failures = {}

    def check(self, step):
        if step in self.failures:
            raise BuildBlocked(*self.failures[step])

    def get(self, step, prepare):
        self.check(step)
        if step not in self.values:
            try:
                self.values[step] = prepare()
            except BuildBlocked as error:
                # a nested prerequisite already identified the failing step.
                self.failures[step] = (error.step, error.reason)
                raise
            except Exception as error:
                self.failures[step] = (step, str(error) or type(error).__name__)
                raise BuildBlocked(*self.failures[step]) from error
        return self.values[step]


def execute(args, cwd, log, timeout=1800, exits=(0,), **env):
    with log.open("wb") as stream:
        result = subprocess.run(args, cwd=cwd, env={**os.environ, **env}, timeout=timeout,
                                stdout=stream, stderr=subprocess.STDOUT)
    if result.returncode not in exits:
        with log.open(encoding="utf-8", errors="replace") as output:
            detail = ""
            for line in output:
                if line.strip():
                    detail = line.strip()
                if "error:" in line.lower():
                    break
        raise RuntimeError(f"{args[0]} exited {result.returncode} ({log}) {detail[:1000]}")
    return result.returncode


def probe_translator(folder, trace):
    # the saved trace method uses the translator's own per-instruction IR markers.
    folder.mkdir()
    for name in ("Probe.cs", "Probe.csproj"):
        shutil.copyfile(HERE / name, folder / name)
    core = folder / "Core"
    shutil.copytree(REPO / "translator/src/Translator.Core", core, ignore=shutil.ignore_patterns("bin", "obj"))
    if trace:
        generator = core / "CodeGen/CxxLinearCodeGenerator.cs"
        source = generator.read_text(encoding="utf-8-sig")
        source, count = re.subn(r"var flagElision = PlanFlagElision\([^;]+;", "var flagElision = FlagElisionPlan.Empty;", source)
        residency = "var residencyOwnsPrimaryBody = !emitStateFreeLeafVariant;"
        require(count == 1 and source.count(residency) == 1, "review trace instrumentation after translator change")
        generator.write_text(source.replace(residency, "var residencyOwnsPrimaryBody = false;"), encoding="utf-8")
        emitter = core / "CodeGen/CxxLinearCodeGenerator.EmitInstruction.cs"
        source = emitter.read_text(encoding="utf-8-sig")
        marker = "case IrTracePpc trace:"
        require(source.count(marker) == 1, "no unique trace marker")
        emitter.write_text(source.replace(marker, marker + """
                if (trace.RawHex != "0x4E800020")
                    sb.AppendLine($"{pad}ReportMissingCpuTarget<true>(0x{trace.Address:X8}u, ctx);");
        """), encoding="utf-8")
    execute(["dotnet", "build", "Probe.csproj", "-c", "Release", "-o", folder / "tool",
             f"-m:{JOBS}"], folder, folder / "build.log")
    return folder / "tool/Probe.dll"


def project_map(root, image):
    if image == "full":
        nm = (root / "probe/full.nm").read_text()
        return "".join(f"{a} 0x{a}\n" for a in re.findall(r"^([0-9a-f]{8}) [tT] ", nm, re.M))
    bindings = (root / "probe/gx.map").read_text()
    if image == "poke5":
        # pokegx.py linked only reachable stubs, in sorted libogc symbol order.
        names = [line.split()[1] for line in bindings.splitlines() if " 0x" not in line]
        names[names.index("GXPokeAlphaRead") + 1:names.index("GXSetNumChans")] = [
            "GXPokeAlphaUpdate", "GXPokeBlendMode", "GXPokeColorUpdate", "GXPokeDither",
            "GXPokeZMode", "GXSetCopyFilter"]
        dol = (root / "poke5-files/sys/main.dol").read_bytes()
        offset, base, length = (struct.unpack_from(">I", dol, p)[0] for p in (0, 72, 144))
        trap = bytes.fromhex("7fe000084e800020")
        addresses = [base + i for i in range(0, length, 4) if dol[offset+i:offset+i+8] == trap]
        require(len(addresses) == len(names) == 29, "unexpected GX adapter layout")
        bindings = "".join(f"{a:08x} {n}\n" for a, n in zip(addresses, names, strict=True))
        bindings += f"{base:08x} 0x{base:08x}\n"
    # reserve separate data blocks outside the fixture, FIFO, EFB and result ranges.
    globals_ = ["__GXData", "GX::sData", "GX::sCPUFifo", "GX::sCurrentThread", "GX::sDisplayListFifo",
                "GX::sDisplayListOldCpuFifo", "GX::sDisplayListSavedData", "GX::sDrawDone", "GX::sFifoObj",
                "GX::sFifoThreadQueue", "GX::sFifoWrapped", "GX::sFinishQueue", "GX::sGPFifo"]
    return bindings.rstrip() + "\n" + "".join(f"{0x80800000 + i*0x1000:08x} {s}\n" for i, s in enumerate(globals_))


def helper_symbol(tag):
    # fastgen includes explicit template arguments in the helper name.
    value = 1469598103934665603
    for byte in f"ReportMissingCpuTarget{tag}(uint32_t,CpuContext*,".encode("ascii"):
        value = ((value ^ byte) * 1099511628211) & 0xffffffffffffffff
    return f"fgh_{value:016x}"


ENTRY_HELPER = helper_symbol("<false>")
TRACE_HELPER = helper_symbol("<true>")


def probe_helpers(sdk_helpers, destination):
    original = sdk_helpers.read_text(encoding="utf-8")
    symbols = set(original.splitlines())
    require(helper_symbol("") in symbols, "SDK lacks the (target, context) helper")
    require(symbols.isdisjoint((ENTRY_HELPER, TRACE_HELPER)) and ENTRY_HELPER != TRACE_HELPER,
            "probe helper name collision")
    destination.write_text(original.rstrip() + f"\n{ENTRY_HELPER}\n{TRACE_HELPER}\n", encoding="utf-8")


def check_probe_calls(shards):
    require((shards / "accuracy/host.cpp").is_file(), "missing probe entry")
    for source in shards.rglob("*.cpp"):
        tags = re.findall(r"\bReportMissingCpuTarget\s*<([^>]*)>", source.read_text(encoding="utf-8"))
        path = source.relative_to(shards).as_posix()
        if path == "accuracy/host.cpp":
            require(tags == ["false"], "expected one probe entry")
        elif re.fullmatch(r"accuracy/trace_\d+\.cpp", path):
            require(tags and set(tags) == {"true"}, f"invalid trace hooks in {path}")
        else:
            require(not tags, f"probe hook outside instrumented shards in {path}")


def instrument(shards):
    manifest = shards / "fastgen.tsv"
    tables = set()
    lines = manifest.read_text().splitlines()
    entry = None
    for i, line in enumerate(lines[1:], 1):
        scope, kind, path, symbol = line.split("\t")
        if scope != "mod" and kind == "function" and symbol == "func_80004000":
            entry = shards / path
            lines[i] = "\t".join((scope, "auxiliary", path, symbol))
        if scope == "mod" or kind not in ("dispatch", "registration"):
            continue
        file = shards / path
        src = file.read_text(encoding="utf-8")
        if "func_80004000" in src:
            file.write_text(src.replace("func_80004000", "AccuracyHost"), encoding="utf-8")
            tables.add(kind)
    require(entry and tables == {"dispatch", "registration"}, "missing guest entry in generated tables")
    test = shards / "accuracy"
    test.mkdir()
    (test / "host.cpp").write_text('''#line 1 "AccuracyHost.cpp"
MKW_TRANSLATED_ENTRY(AccuracyHost)
extern "C" void MKW_TRANSLATED_BODY_CALL MKW_TRANSLATED_BODY(AccuracyHost)(CpuContext* MKW_RESTRICT ctx)
{
    ReportMissingCpuTarget<false>(0u, ctx);
    return;
}
''')
    lines.append("base\tfunction\taccuracy/host.cpp\tAccuracyHost")
    manifest.write_text("\n".join(lines) + "\n", encoding="utf-8")
    return entry


def frame_shards(test, entry):
    # use the same dialect as the builder, with no direct guest calls in these fragments.
    source = entry.read_text(encoding="utf-8")
    prefix = source[:source.index('#line 1 "')]
    footer = source[source.rindex("#undef MKW_STATIC_TRANSLATED_CALL"):]
    traits = entry.stem + "_traits.h"
    empty = entry.with_name(traits).read_text(encoding="utf-8").splitlines()[:2]
    require(traits in prefix and empty[0] == "#pragma once", "unexpected translator shard header")
    for file in test.glob("*.cpp"):
        header = file.stem + "_traits.h"
        file.with_name(header).write_text("\n".join(empty) + "\n", encoding="utf-8")
        body = file.read_text(encoding="utf-8")
        file.write_text(prefix.replace(traits, header) + body.rstrip() + "\n" + footer, encoding="utf-8")


class Build:
    def __init__(self, args, image, row):
        self.args = args
        self.sdk = args.sdk
        self.lib = args.sdk / "lib" / args.cpu
        self.folder = args.out / image
        self.folder.mkdir()
        self.work = self.folder / "work"
        self.generated = self.work / "generated"
        self.seed = self.folder / "seed"
        root = args.data / "hwtests-1231"
        self.disc = root / (image + "-files")
        direct = row["outcome"] == "Unscored"
        if row["group"] == "IOS":
            self.disc = (root / row["tested_dol"]).parents[1]
        dol = self.disc / "sys/main.dol"
        require(hashlib.sha256(dol.read_bytes()).hexdigest() == row["sha256"], f"wrong disc DOL for {image}")
        extra = []
        if not direct:
            project = self.folder / "project"
            (project / "Assets").mkdir(parents=True)
            shutil.copyfile(dol, project / "Assets/main.dol")
            game = (self.disc / "sys/boot.bin").read_bytes()[:6].decode("ascii")
            (project / "MAP.txt").write_text(project_map(root, image), encoding="utf-8")
            config = project / "recomp.yml"
            config.write_text(f"game_id: {game}\ndol_sha256: {row['sha256']}\n")
            extra = ["--project", config]
        execute([self.tool("wiicompiled-build"), "game", "--sdk", args.sdk, "--disc", self.disc,
                 *extra, "--out", self.seed, "--work", self.work, "--keep-work",
                 "--cpu", args.cpu, "--threads", str(JOBS)], self.folder, self.folder / "builder.log")
        record = json.loads((self.seed / "build.json").read_bytes())
        require(record["dol"] == row["sha256"] and record["cpu"] == "x86-64-" + args.cpu, "wrong build record")
        self.shards = self.generated / "build_shards"
        self.entry = None if direct else instrument(self.shards)
        self.steps = SharedSteps()
        self.common_step = f"{image} shared clang compilation"

    def tool(self, name):
        return self.sdk / "tools" / (name + EXE)

    def compile(self, file, folder, out, *flags):
        execute([self.args.cxx, "-std=c++20", "-march=x86-64-" + self.args.cpu, "-O2", "-fno-fast-math",
                 "-ffp-contract=off", "-fno-slp-vectorize", "-DMKW_TRANSLATED_CODE", "-I", REPO / "runtime/include",
                 "-I", self.work, "-I", self.generated, "-I", HERE, "-I", folder / "shards/accuracy",
                 *(["-mno-red-zone"] if os.name == "nt" else []),
                 *flags, "-c", file, "-o", out], folder, out.with_suffix(".log"))

    def clang(self, folder, shards):
        files = {}
        for line in (shards / "fastgen.tsv").read_text().splitlines()[1:]:
            scope, kind, path, _ = line.split("\t")
            if scope != "mod":
                files[path] = self.generated / path if kind == "dsp" else shards / path

        def compile_all(sources, dest):
            dest.mkdir()
            def one(item):
                i, source = item
                out = dest / f"shard_{i}.o"
                flags = ["-include", HERE / "probe.h"] if source.parent == shards / "accuracy" else []
                self.compile(source, folder, out, *flags)
                return out
            with concurrent.futures.ThreadPoolExecutor(JOBS) as pool:
                return list(pool.map(one, enumerate(sources)))

        def shared(path):
            return not path.startswith("accuracy/") or path == "accuracy/host.cpp"

        common = self.steps.get(self.common_step, lambda: compile_all(
            [v for k, v in files.items() if shared(k)], self.folder / "clang"))
        return common + compile_all([v for k, v in files.items() if not shared(k)], folder / "code")

    def fastgen(self, folder, shards):
        helpers = folder / "helpers.txt"
        probe_helpers(self.lib / "helpers.txt", helpers)
        code = folder / "code"
        execute([self.tool("fastgen"), "--shards", shards, "--dsp", self.generated / "dsp_programs.cpp",
                 "--natives", self.generated / "guest_symbols_translated.inc", "--helpers", helpers,
                 "--disabled-natives", self.generated / "disabled_natives.txt", "--out", code,
                 "--cpu", self.args.cpu, "--threads", str(JOBS), "--audit", "1"], folder, folder / "fastgen.log")
        return [code / n for n in (code / "objects.txt").read_text().splitlines()]

    def link(self, folder, kind, fixture=None, tools=None):
        self.steps.check(self.common_step)
        shards = folder / "shards"
        shutil.copytree(self.shards, shards)
        test = shards / "accuracy"
        for mode in (["stock", "trace"] if kind == "bean" else ["wii"] if kind == "wii" else []):
            execute(["dotnet", tools[mode], fixture, test, mode], folder, folder / f"{mode}.log")
            with (shards / "fastgen.tsv").open("a", encoding="utf-8") as f:
                f.write((test / f"{mode}.tsv").read_text(encoding="utf-8"))
        if self.entry:
            frame_shards(test, self.entry)
            check_probe_calls(shards)
        objects = (self.fastgen if self.args.mode == "fastgen" else self.clang)(folder, shards)
        if self.entry:
            probe = folder / "probe.o"
            self.compile(HERE / "probe.cpp", folder, probe, "-DPROBE_ENTRY=" + ENTRY_HELPER,
                         "-DPROBE_TRACE=" + TRACE_HELPER, "-DPROBE_" + kind.upper())
            objects.append(probe)
        glue = [p for p in (self.work / "objects/game").iterdir() if p.suffix in (".o", ".obj")]
        require(objects and glue, "incomplete SDK link inputs")
        exe = folder / ("accuracy" + EXE)
        args = []
        for arg in json.loads((self.lib / "link.json").read_bytes())["arguments"]:
            if arg == "{objects}":
                args.extend(p.as_posix() for p in [*objects, *glue])
            elif arg != "{game-runtime}":
                for key, value in (("cpu", self.lib), ("sdk", self.sdk), ("out", exe),
                                   ("map", folder / "link.map"), ("pdb", folder / "link.pdb")):
                    arg = arg.replace("{" + key + "}", value.as_posix())
                args.append(arg)
        rsp = folder / "probe.rsp"
        rsp.write_text("\n".join('"' + a.replace('"', '\\"') + '"' for a in args), encoding="utf-8")
        execute([self.tool("ld.lld"), "@" + str(rsp)], self.lib, folder / "link.log")
        return exe

    def run(self, exe, folder, idx=0, cases=None):
        folder.mkdir()
        if cases is not None:
            (folder / "cases.bin").write_bytes(b"".join(struct.pack("<5I", *c[:5]) for c in cases))
        for source in self.seed.iterdir():
            if source.name in ("WiiCompiled" + EXE, "build.json", "build.log", "UserData", "portable.txt"):
                continue
            if source.is_dir():
                shutil.copytree(source, folder / source.name)
            else:
                os.link(source, folder / source.name)
        binary = folder / ("WiiCompiled" + EXE)
        os.link(exe, binary)
        (folder / "portable.txt").touch()
        (folder / "nand").mkdir()
        user = folder / "UserData"
        user.mkdir()
        (user / "Config.toml").write_text(f"""[paths]
dvd_root = "{self.disc.as_posix()}"
nand_root = "{(folder / 'nand').as_posix()}"
[video]
display_mode = "windowed"
window_width = 640
window_height = 528
widescreen = false
resolution_multiplier = 1.0
frame_interpolation_fps = 0
vsync = false
[controller]
wii_remotes = false
""", encoding="utf-8")
        require(not any(k.startswith("WIICOMPILED_NETPLAY_") for k in os.environ),
                "run accuracy outside of a netplay session")
        status = execute([binary, "--headless"], folder, folder / "output.log", self.args.timeout,
                         exits=(0,) if self.entry else (0, 1), WC_PROBE=str(idx), WIICOMPILED_SHADER_MODE="exact")
        logs = list(user.glob("Logs/*/console.log"))
        require(len(logs) == 1, f"missing or ambiguous runtime log in {folder}")
        text = logs[0].read_text(errors="replace")
        require("process transcript ended" in text, f"incomplete run {logs[0]}")
        if status:
            require("Memory access violation at 0xCC003004" in text and "hardware register write" in text,
                    f"unexpected startup failure in {logs[0]}")
        else:
            require("Runtime error:" not in text, f"runtime error in {logs[0]}")
        return text
