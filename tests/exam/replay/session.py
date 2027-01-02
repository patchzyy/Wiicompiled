"""Launch a single local replay in an isolated portable installation."""

import ctypes
import json
import math
import os
import re
import shutil
import signal
import subprocess
import tempfile
from contextlib import contextmanager
from pathlib import Path

from compare import digest
from measure import NotRun, number, require


class GameFailure(ValueError):
    pass


@contextmanager
def affinity(cores):
    # the child inherits the mask before any of its workers can start.
    if cores is None:
        yield
        return
    require(cores and len(set(cores)) == len(cores), "need fixed CPU cores")
    if os.name == "nt":
        kernel = ctypes.WinDLL("kernel32", use_last_error=True)
        process = ctypes.c_void_p(-1)
        current, system = ctypes.c_size_t(), ctypes.c_size_t()
        if not kernel.GetProcessAffinityMask(process, ctypes.byref(current), ctypes.byref(system)):
            raise ctypes.WinError(ctypes.get_last_error())
        old = current.value
        new = sum(1 << number(i, 0, 63) for i in cores)
        require(new & ~old == 0, "unavailable processors")

        def pin(mask):
            if not kernel.SetProcessAffinityMask(process, ctypes.c_size_t(mask)):
                raise ctypes.WinError(ctypes.get_last_error())
    else:
        old = os.sched_getaffinity(0)
        new = set(cores)
        require(new <= old, "unavailable processors")

        def pin(mask):
            os.sched_setaffinity(0, mask)

    pin(new)
    try:
        yield
    finally:
        pin(old)


def launch(command, cwd, env, log, timeout, cores):
    windows = os.name == "nt"
    with log.open("xb") as output, affinity(cores):
        process = subprocess.Popen(command, cwd=cwd, env=env, stdin=subprocess.DEVNULL,
                                   stdout=output, stderr=subprocess.STDOUT,
                                   creationflags=subprocess.CREATE_NO_WINDOW if windows else 0,
                                   start_new_session=not windows)
        try:
            code = process.wait(timeout)
        except subprocess.TimeoutExpired as error:
            raise TimeoutError(f"{log.parent.name} exceeded {timeout}s") from error
        finally:
            if process.poll() is None:
                if windows:
                    process.kill()
                else:
                    os.killpg(process.pid, signal.SIGKILL)
                process.wait(timeout=5)
    if code:
        raise GameFailure(f"exit {code}, see {log}")
    with log.open("rb") as output:
        for line in output:
            require(not re.search(rb"missing (translated )?function|missing_guest_function|"
                                  rb"worker aborted a command list", line, re.I), f"runtime error, see {log}")


def quote(value):
    return json.dumps(value, ensure_ascii=False)


def watch_config(scene):
    lines = [f"watch_every = {math.gcd(scene.start, scene.every)}", "watch = ["]
    for probe in scene.watch:
        path = [number(i, -(1 << 31), 0xffffffff) for i in probe["path"]]
        name, size = probe["name"], probe["size"]
        require(path and size in (1, 2, 4, 8) and re.fullmatch(r"[\w.-]+", name)
                and name not in ("frame", "draws", "presents"), "invalid probe")
        lines.append(f'  {{ name = {quote(name)}, path = {path}, size = {size} }},')
    return lines + ["]"]


def validate(result, mode, clock, frames):
    require(result["mode"] == mode and result["clock"] == clock, "wrong replay mode")
    require(result["status"] == "finished", f"unfinished replay: {result.get('reason')}")
    require(result["frames"] == frames, f"expected {frames} frames, got {result['frames']}")
    require(result["request_differences"] == 0 and result["first_request_difference"] is None,
            f"network diverged at {result['first_request_difference']}")


def inputs(path, frames):
    with path.open("rb") as stream:
        require(stream.read(8) == b"WCINPUT1", "wrong input format")
    size = path.stat().st_size - 8
    require(size % 512 == 0 and size >= frames * 512, "incomplete inputs")


class Sessions:
    def __init__(self, case, resolve, out, report, scene):
        self.case, self.resolve, self.out, self.report, self.scene = case, resolve, out, report, scene
        self.frames = number(case["frames"], 1, 2**31 - 1)
        self.timeout = number(case["timeout"], 1, 86400)
        self.recording = Path(case["recording"])
        self.counter = 0

    def config(self, root):
        def directory(path):
            path = self.resolve(path)
            require(path.is_dir(), f"missing fixture folder {path}")
            return quote(path.as_posix())

        (root / "nand").mkdir()
        data = root / "UserData"
        data.mkdir()
        (root / "portable.txt").touch()
        overlays = ", ".join(directory(p) for p in self.case.get("overlays", []))
        lines = ["[paths]", f'dvd_root = {directory(self.case["disc"])}',
                 f'nand_root = {directory(root / "nand")}', f"overlay_roots = [{overlays}]"]
        if "retro_rewind_root" in self.case:
            lines.append(f'retro_rewind_root = {directory(self.case["retro_rewind_root"])}')
        lines.extend(["[video]", "gx_worker = true", "resolution_multiplier = 1.0",
                      "frame_interpolation_fps = 0", "vsync = false", "[audio]", "mix_worker = true",
                      "[controller]", "wii_remotes = false", "[discord]", "enabled = false"])
        (data / "Config.toml").write_text("\n".join(lines) + "\n", encoding="utf-8")

    def stage(self, name, root):
        build = self.case[name]
        exe = self.resolve(build["exe"])
        game = root / exe.name
        shutil.copy2(exe, game)
        if name in self.report.get("builds", {}):
            require(digest(game) == self.report["builds"][name]["exe"], f"{name} executable changed")
        files = {p for p in exe.parent.iterdir()
                 if p.suffix.lower() == ".dll" or ".so" in p.suffixes or p.name in ("dsp_coef.bin", "cacert.pem")}
        bootstrap = exe.parent / "wii_bootstrap"
        if bootstrap.is_dir():
            shutil.copytree(bootstrap, root / bootstrap.name)
        files.update(self.resolve(p) for p in build.get("files", []))
        metadata = exe.parent / "build.json"
        if metadata.is_file():
            files.add(metadata)
            if json.loads(metadata.read_text(encoding="utf-8-sig")).get("mod"):
                (root / "inputs").mkdir()
                shutil.copy2(exe.parent / "inputs" / "pack.json", root / "inputs")
        for file in files:
            target = root / file.name
            require(not target.exists() and file.is_file(), f"invalid runtime dependency {file}")
            shutil.copy2(file, target)
        self.config(root)
        return game

    def session(self, mode, clock, work):
        lines = [f"mode = {quote(mode)}", f"clock = {quote(clock)}", f"frames = {self.frames}",
                 f"recording = {quote(self.recording.as_posix())}", f"work = {quote(work.as_posix())}"]
        if mode == "record":
            require(not self.recording.exists(), "choose a new recording directory")
            inputs(self.resolve(self.case["inputs"]), self.frames)
            require(self.resolve(self.case["nand"]).is_dir(), "need prepared test NAND")
            lines.append("network = false")
            for key in ("nand", "save", "inputs"):
                if key in self.case:
                    lines.append(f"{key} = {quote(self.resolve(self.case[key]).as_posix())}")
        lines.extend(["[observe]", f"every = {int(mode == 'play' and clock == 'virtual')}"])
        if self.scene:
            lines.extend(watch_config(self.scene))
        return "\n".join(lines) + "\n"

    def run(self, name, clock="virtual", mode="play"):
        self.counter += 1
        folder = self.out / f"{self.counter:03}-{name}-{clock}"
        folder.mkdir()
        player = clock == "player"
        with tempfile.TemporaryDirectory(dir=folder) as temp:
            root = Path(temp)
            work = (root if player else folder) / "work"
            work.mkdir()
            game = self.stage(name, root)
            session = folder / "session.toml"
            session.write_text(self.session(mode, clock, work), encoding="utf-8")
            env = {k: v for k, v in os.environ.items() if not k.upper().startswith(("WIICOMPILED_", "MKW_"))}
            env["WIICOMPILED_REPLAY"] = str(session)
            if player:
                env["MKW_FRAME_TRACE"] = "timing"
                if "instruction_counter" in self.case:
                    env["MKW_INSTRUCTION_COUNTER"] = str(number(self.case["instruction_counter"], 0, 15))
            command = [str(game), "--headless", *self.case.get("args", [])]
            launch(command, root, env, folder / "game.log", self.timeout,
                   self.case["cores"] if player else None)
            if not (work / "result.json").is_file():
                raise NotRun(f"{name}: missing replay result, check replay support")
            result = json.loads((work / "result.json").read_text(encoding="utf-8"))
            validate(result, mode, clock, self.frames)
            require((work / "NAND").is_dir(), "missing isolated NAND")
            if player:
                shutil.copy2(work / "result.json", folder)
                shutil.copy2(work / "watch.tsv", folder)
                shutil.copy2(root / "timing.frames.csv", folder)
                work = folder
            values = self.scene.read(work / "watch.tsv") if self.scene else {}
            return work, values
