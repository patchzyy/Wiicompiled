"""Record clang's resolved lld invocation, then stage its inputs for direct use by the builder."""

import json
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys


def capture(command):
    # clang expands ninja's response file and quotes every argument in its trace
    trace = subprocess.run([*command, "-###"], stderr=subprocess.PIPE, text=True, check=True)
    for line in trace.stderr.splitlines():
        if line.lstrip().startswith('"'):
            args = shlex.split(line)
            if Path(args[0]).name.lower() in ("ld.lld.exe", "ld.lld", "ld64.lld", "lld"):
                subprocess.run(command, check=True)
                Path("sdk-link.json").write_text(json.dumps(args[1:]), encoding="utf-8")
                return
    raise RuntimeError(f"no lld invocation from clang:\n{trace.stderr}")


def stage_link(build, destination, windows):
    raw = iter(json.loads((build / "sdk-link.json").read_text(encoding="utf-8")))
    args = [arg + next(raw) if arg in ("-L", "-l") else arg for arg in raw]
    search = [build / arg[2:] for arg in args if arg.startswith("-L")]
    staged = {}

    def stage(path):
        name = path.name
        if name in staged:
            if staged[name] != path.resolve():
                raise ValueError(f"conflicting link inputs {staged[name]} and {path}")
            return
        staged[name] = path.resolve()
        if not windows and name in ("libc.so", "libm.so") and not path.read_bytes().startswith(b"\x7fELF"):
            # ubuntu's linker scripts name their inputs by absolute path
            def localize(match):
                dependency = Path(match.group())
                stage(dependency)
                return dependency.name

            script = path.read_text(encoding="utf-8")
            script = re.sub(r"/(?:usr/)?lib[^()\s]+", localize, script)
            (destination / name).write_text(script, encoding="utf-8")
        else:
            shutil.copyfile(path, destination / name)

    def library(name, static):
        if windows:
            candidates = [f"lib{name}.dll.a", f"lib{name}.a", f"{name}.lib"]
        else:
            candidates = [f"lib{name}.a"] if static else [f"lib{name}.so", f"lib{name}.a"]
        if name.startswith(":"):
            candidates = [name[1:]]
        for root in search:
            for candidate in candidates:
                if (root / candidate).is_file():
                    return root / candidate
        raise FileNotFoundError(f"could not resolve -l{name} in {search}")

    result = ["-L{cpu}"]
    static = False
    items = iter(args)
    for arg in items:
        if arg == "-o":
            next(items)
            result.extend(["-o", "{out}"])
        elif arg == "--no-insert-timestamp" or arg.startswith(("-L", "--out-implib=", "--build-id", "--pdb=", "--sysroot=", "--dependency-file=")):
            continue
        elif arg in ("--out-implib", "-rpath", "--sysroot", "--dependency-file"):
            next(items)
        elif arg in ("-dynamic-linker", "--dynamic-linker"):
            result.extend([arg, next(items)])
        elif arg.startswith("-l"):
            path = library(arg[2:], static)
            stage(path)
            result.append("{cpu}/" + path.name)
        elif arg.startswith("-"):
            if arg in ("-Bstatic", "-Bdynamic"):
                static = arg == "-Bstatic"
            if "/" in arg or "\\" in arg or "@" in arg:
                raise ValueError(f"unhandled path in linker option {arg}")
            result.append(arg)
        elif Path(arg).name in ("sdk_probe.cpp.obj", "sdk_probe.cpp.o"):
            result.append("{objects}")
        elif (build / arg).is_file():
            path = build / arg
            stage(path)
            if path.name == "libmkw_runtime.a":
                result.extend(["--whole-archive", "{cpu}/" + path.name, "{game-runtime}", "--no-whole-archive"])
            else:
                result.append("{cpu}/" + path.name)
        elif "/" in arg or "\\" in arg or arg.startswith("@") or arg.endswith((".obj", ".o", ".a", ".lib", ".so")):
            raise ValueError(f"unresolved link input {arg}")
        else:
            result.append(arg)

    result.extend(["--pdb={pdb}", "--Xlink=/pdbaltpath:%_PDB%", "--Xlink=/lldmap:{map}", "--no-insert-timestamp"]
                  if windows else ["--build-id=sha1", "-Map={map}"])
    write_manifest(destination, result)


def write_manifest(destination, arguments):
    for placeholder in ("{objects}", "{game-runtime}", "{out}", "{cpu}/libfastgen_support.a"):
        if arguments.count(placeholder) != 1:
            raise ValueError(f"expected one {placeholder} in {arguments}")
    manifest = json.dumps({"schema": 1, "arguments": arguments}, indent=2)
    (destination / "link.json").write_text(manifest + "\n", encoding="utf-8")


if __name__ == "__main__":
    capture(sys.argv[1:])
