import hashlib
import json
import os
import subprocess
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
EXE = ".exe" if os.name == "nt" else ""
JOBS = max(1, int(os.getenv("WORKLOAD_JOBS") or os.cpu_count() or 1))


class NotRun(Exception):
    """the check could not be done, so it says nothing about the candidate. never a pass."""


class Failed(Exception):
    """the candidate did something wrong."""


def need(condition, message):
    if not condition:
        raise NotRun(message)


def sha256(path):
    with open(path, "rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def files_sha256(files):
    """one checksum for path -> sha256."""
    return hashlib.sha256("".join(f"{value}  {name}\n" for name, value in sorted(files.items())).encode()).hexdigest()


def generated_sha256(generated):
    """of everything in a generated folder that the function test reads."""
    names = ("guest_symbols.inc", "guest_symbols_translated.inc", "game_data.bin", "disabled_natives.txt", "dsp_programs.cpp",
             "expected_ends.tsv")
    files = [*(generated / name for name in names), *(generated / "build_shards").rglob("*")]
    return files_sha256({path.relative_to(generated).as_posix(): sha256(path) for path in files if path.is_file()})


def read_json(path):
    try:
        value = json.loads(Path(path).read_text(encoding="utf-8-sig"))
    except (OSError, ValueError) as error:
        raise NotRun(f"cannot read {path}: {error}") from error
    need(isinstance(value, dict), f"{path} is not a json object")
    return value


def write_json(path, value):
    Path(path).write_text(json.dumps(value, indent=1, sort_keys=False) + "\n", encoding="utf-8", newline="\n")


def new_folder(path):
    path = Path(path).resolve()
    need(not path.exists() or (path.is_dir() and not any(path.iterdir())), f"{path} is not empty")
    path.mkdir(parents=True, exist_ok=True)
    return path


def execute(arguments, log, error=NotRun, timeout=3600, cwd=None, env=None):
    """runs a program and keeps everything it said in log."""
    arguments = [str(a) for a in arguments]
    try:
        with open(log, "wb") as stream:
            code = subprocess.run(arguments, stdout=stream, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL,
                                  timeout=timeout, cwd=cwd, env={**os.environ, **(env or {})}).returncode
    except (OSError, subprocess.TimeoutExpired) as problem:
        raise error(f"{Path(arguments[0]).name}: {problem}") from problem
    if code:
        tail = Path(log).read_text(encoding="utf-8", errors="replace").strip().splitlines()[-12:]
        raise error(f"{Path(arguments[0]).name} exited {code}, see {log}\n" + "\n".join(tail))


def parallel(work, items):
    """every result in order. the first error ends it."""
    with ThreadPoolExecutor(JOBS) as pool:
        futures = [pool.submit(work, item) for item in items]
        try:
            return [future.result() for future in futures]
        except BaseException:
            pool.shutdown(cancel_futures=True)
            raise


def tool(cxx, name):
    """a tool of the developer toolchain the compiler belongs to."""
    # clang++ is often a link to clang, with the other tools next to only one of them
    for path in (Path(cxx).absolute(), Path(cxx).resolve()):
        if path.with_name(name + EXE).is_file():
            return path.with_name(name + EXE)
    raise NotRun(f"no {name} next to {cxx}")
