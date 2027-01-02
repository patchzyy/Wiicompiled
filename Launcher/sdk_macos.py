"""Stage the recorded ld64.lld invocation for a Mac without Xcode.

Apple's SDK can't be redistributed, so the system libraries are described by stubs of our own. They
only have the names of the symbols that our archives import."""

import json
from pathlib import Path
import re
import shutil
import struct
import subprocess
from tempfile import TemporaryDirectory

from sdk_link import write_manifest


OLDEST = (12, 0)
SYSTEM = ("/usr/lib/", "/System/Library/")
HOMEBREW = ("/opt/homebrew/", "/usr/local/")
TARGET = "arm64-macos"
# the linker and the code generator add these themselves
IMPLICIT = {"dyld_stub_binder", "_objc_msgSend", "___gxx_personality_v0", "__Unwind_Resume"}
# every game brings these
GAME = {"__ZN6WiiDsp11RunCompiledERNS_4CoreEj", "_kGame", "_kGameData", "_kMkwSetupVersion", "_kModData"}

# options of the system linker and how many values follow them
SYSTEM_OPTIONS = {"-syslibroot": 1, "-framework": 1, "-weak_framework": 1, "-needed_framework": 1}
DROPPED_OPTIONS = {"-o": 1, "-rpath": 1, "-dependency_info": 1, "-lto_library": 1, "-object_path_lto": 1, "-map": 1,
                   # only for link-time optimization
                   "-mllvm": 1}
KEPT_OPTIONS = {"-arch": 1, "-platform_version": 3, "-e": 1, "-u": 1, "-undefined": 1,
                "-stack_size": 1, "-headerpad": 1, "-pagezero_size": 1, "-sectcreate": 3, "-force_load": 1}


def read_macho(path):
    """The libraries, imported symbols and oldest system of a linked arm64 program."""
    data = path.read_bytes()
    magic, cpu = struct.unpack_from("<2I", data)
    if magic != 0xFEEDFACF or cpu != 0x0100000C:
        raise ValueError(f"not an arm64 Mach-O file: {path}")
    libraries, imports, oldest = [], {}, None
    position = 32
    for _ in range(struct.unpack_from("<I", data, 16)[0]):
        command, size = struct.unpack_from("<2I", data, position)
        if command in (0xC, 0x80000018, 0x8000001F):
            name, _, current, compatible = struct.unpack_from("<4I", data, position + 8)
            name = data[position + name:position + size].split(b"\0")[0].decode()
            libraries.append({"name": name, "current": current, "compatible": compatible, "weak": command == 0x80000018})
        elif command == 0x32:
            version = struct.unpack_from("<I", data, position + 12)[0]
            oldest = (version >> 16, version >> 8 & 0xFF)
        elif command == 2:
            symbols, count, strings, _ = struct.unpack_from("<4I", data, position + 8)
            for entry in range(symbols, symbols + count * 16, 16):
                name, kind, _, description, _ = struct.unpack_from("<IBBHQ", data, entry)
                # only undefined external symbols come from a library
                if kind & 0xEF == 1:
                    end = data.index(b"\0", strings + name)
                    imports[data[strings + name:end].decode()] = description >> 8
        position += size
    return {"libraries": libraries, "oldest": oldest,
            # symbols that no library has get a special number instead of one of the list
            "imports": {name: libraries[ordinal - 1]["name"] if 0 < ordinal <= len(libraries) else None
                        for name, ordinal in imports.items()}}


def parse(arguments):
    """Split the command line in options with their values. Inputs have no option."""
    arities = {**SYSTEM_OPTIONS, **DROPPED_OPTIONS, **KEPT_OPTIONS}
    items = iter(arguments)
    for item in items:
        if item in ("-L", "-F", "-l"):
            yield item, [next(items)]
        elif item[:2] in ("-L", "-F", "-l") and item not in arities:
            yield item[:2], [item[2:]]
        elif item.startswith("-"):
            yield item, [next(items) for _ in range(arities.get(item, 0))]
        else:
            yield "", [item]


def undefined_symbols(nm, archives):
    output = subprocess.check_output([nm, "--undefined-only", "--extern-only", "--just-symbol-name", *archives],
                                     text=True, encoding="utf-8")
    lines = (line.strip() for line in output.splitlines())
    # the names of the archives and their members end with a colon.
    # the linker makes the selector stubs itself
    return {line for line in lines if line and not line.endswith(":") and not line.startswith("_objc_msgSend$")}


def weak_symbols(root):
    """Names in the C++ libraries that a program can replace, which the linker has to know."""
    names = set()
    for path in (root / "usr/lib").glob("libc++*.tbd"):
        for block in re.findall(r"weak-symbols:\s*\[([^\]]*)\]", path.read_text(encoding="utf-8")):
            names.update(re.findall(r"[^\s,'\"]+", block))
    return names


def version(value):
    return f"{value >> 16}.{value >> 8 & 0xFF}.{value & 0xFF}"


def write_stub(path, library, symbols, weak):
    def block(key, names):
        listed = ",\n                       ".join(f"'{name}'" for name in sorted(names))
        return [f"    {key + ':':<16} [ {listed} ]"] if names else []

    lines = ["--- !tapi-tbd", "tbd-version:     4", f"targets:         [ {TARGET} ]",
             f"install-name:    '{library['name']}'", f"current-version: {version(library['current'])}",
             f"compatibility-version: {version(library['compatible'])}"]
    if symbols:
        lines += ["exports:", f"  - {'targets:':<16} [ {TARGET} ]",
                  *block("symbols", symbols - weak), *block("weak-symbols", symbols & weak)]
    path.write_text("\n".join([*lines, "...", ""]), encoding="utf-8", newline="\n")


def stage_macos_link(build, destination, tools, compiler):
    """Needs the archives of the games in the destination, because they import symbols as well."""
    linker = tools / "ld64.lld"
    recorded = list(parse(json.loads((build / "sdk-link.json").read_text(encoding="utf-8"))))
    roots = [Path(values[0]) for option, values in recorded if option == "-syslibroot"]
    if len(roots) != 1:
        raise ValueError(f"expected one system root, got {roots}")
    root = roots[0]
    folders = [build / values[0] for option, values in recorded if option == "-L"]
    system, options, result = [], [], []

    def stage(path):
        if str(path.resolve()).startswith(HOMEBREW):
            raise ValueError(f"{path} is only for the macOS of this computer")
        target = destination / path.name
        if target.exists():
            if target.read_bytes() != path.read_bytes():
                raise ValueError(f"conflicting link inputs named {path.name}")
        else:
            shutil.copyfile(path, target)
        return "{cpu}/" + path.name

    for option, values in recorded:
        value = values[0] if values else ""
        if option in ("-L", "-F") or option in SYSTEM_OPTIONS:
            system += [option + value] if option in ("-L", "-F") else [option, *values]
        elif option == "-l":
            static = next((folder / f"lib{value}.a" for folder in folders
                           if not folder.is_relative_to(root) and (folder / f"lib{value}.a").is_file()), None)
            if static:
                result.append(stage(static))
            else:
                system.append(option + value)
        elif option == "-force_load":
            result += [option, stage(build / value)]
        elif option in DROPPED_OPTIONS:
            continue
        elif option:
            if any("/" in part for part in [option, *values]):
                raise ValueError(f"unhandled path in linker option {option} {values}")
            options += [option, *values]
        elif Path(value).name == "sdk_probe.cpp.o":
            result.append("{objects}")
        elif value.endswith((".tbd", ".dylib")) or ".framework/" in value:
            system.append(str(build / value))
        elif Path(value).name == "libclang_rt.osx.a":
            # the one of llvm, which may be redistributed
            result.append(stage(tools / "libclang_rt.osx.a"))
        elif (build / value).is_file():
            path = build / value
            if path.name == "libmkw_runtime.a":
                result += ["-force_load", stage(path), "-force_load", "{game-runtime}"]
            else:
                result.append(stage(path))
        else:
            raise ValueError(f"unresolved link input {value}")

    output = next(values[0] for option, values in recorded if option == "-o")
    probe = read_macho(build / output)
    wanted = undefined_symbols(tools / "llvm-nm", sorted(destination.rglob("*.a"))) | IMPLICIT
    with TemporaryDirectory() as temp:
        work = Path(temp)

        def use(name, symbols):
            source = work / f"{name}.s"
            source.write_text(".data\n.p2align 3\n" + "".join(f'.quad "{symbol}"\n' for symbol in sorted(symbols)) +
                              ".text\n.globl _sdk_imports\n_sdk_imports: ret\n", encoding="utf-8")
            subprocess.run([compiler, "-target", "arm64-apple-macos12.0", "-c", source, "-o", work / f"{name}.o"], check=True)
            return work / f"{name}.o"

        # let the linker itself find the library of every symbol, with Apple's rules for frameworks inside frameworks
        lookup = ["-undefined", "dynamic_lookup"]
        subprocess.run([linker, *options, *system, *lookup, "-e", "_sdk_imports", "-o", work / "imports", use("all", wanted)],
                       check=True, cwd=build)
        found = read_macho(work / "imports")
        origin = {name: library for name, library in found["imports"].items() if library}
        stubs = stage_stubs(destination / "system", probe, found, origin, weak_symbols(root))

        arguments = ["-o", "{out}", *options, *result, "-map", "{map}", *stubs]
        # what a game build does, but with a user of every import instead of a game
        imports = use("system", origin)
        final = []
        for argument in arguments:
            if argument == "{game-runtime}":
                final.pop()
            else:
                final.append(argument.replace("{objects}", str(imports)).replace("{cpu}", str(destination))
                             .replace("{out}", str(work / "game")).replace("{map}", str(work / "map")))
        subprocess.run([linker, *final, *lookup], check=True, cwd=work)
        check_staged(read_macho(work / "game"), probe, origin, wanted)
    write_manifest(destination, arguments)


def stage_stubs(folder, probe, found, origin, weak):
    folder.mkdir()
    libraries = {library["name"]: library for library in probe["libraries"]}
    for library in found["libraries"]:
        # only some archives need this one, so it may be missing
        libraries.setdefault(library["name"], {**library, "weak": True})
    arguments = []
    for name, library in libraries.items():
        if not name.startswith(SYSTEM):
            raise ValueError(f"{name} doesn't come with macOS")
        path = folder / (Path(name).name.removesuffix(".dylib") + ".tbd")
        if path.exists():
            raise ValueError(f"two system libraries are named {path.name}")
        write_stub(path, library, {symbol for symbol, source in origin.items() if source == name}, weak)
        arguments += [*(["-weak_library"] if library["weak"] else []), f"{{cpu}}/system/{path.name}"]
    return arguments


def check_staged(game, probe, origin, wanted):
    wrong = sorted(name for name, library in game["imports"].items() if library != origin.get(name))
    if wrong:
        raise ValueError(f"the stubs give other libraries for {wrong}")
    missing = {name for name, library in game["imports"].items() if library is None}
    if missing - wanted:
        raise ValueError(f"nothing defines {sorted(missing - wanted)}")
    if game["oldest"] != probe["oldest"] or game["oldest"] > OLDEST:
        raise ValueError(f"the game would need macOS {game['oldest']}")
    names = sorted(name for name in missing if not name.startswith("__ZN11GuestSymbolI"))
    if set(names) - GAME:
        raise ValueError(f"the runtime lacks {sorted(set(names) - GAME)}")
    print(f"{len(origin)} symbols come from macOS, a game has to define {len(names)}: {' '.join(names)}")
