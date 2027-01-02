"""builds the two programs the function test compares: one with clang's version of every function, one
with the candidate's. everything else in them is the same code."""
import errno
import hashlib
import os
import re
import shutil
import struct
import tempfile
from dataclasses import dataclass
from pathlib import Path

import registry
from common import EXE, JOBS, REPO, Failed, execute, need, parallel, tool
from hints import read_hints
from manifest import chunks, read_manifest
from places import assembly, read_places

HERE = Path(__file__).resolve().parent
RUNTIME = REPO / "runtime"
WINDOWS = os.name == "nt"
OBJECT = ".obj" if WINDOWS else ".o"
SYMBOL = re.compile(r"GUEST_SYMBOL\((.+), 0x([0-9A-Fa-f]{1,8})u\)")
MISSING = 0xF0000000    # kMissingGuestSymbols
BODY = re.compile(r'^extern "C" void MKW_TRANSLATED_BODY_CALL MKW_TRANSLATED_BODY\((\w+)\)\(CpuContext\* MKW_RESTRICT ctx\)(?=\r?\n\{)', re.M)
CONTEXT_NATIVE = re.compile(r'^\s*(?:extern "C" void (\w+)\(CpuContext\* ctx\);|MKW_TRANSLATED_TRAIT\(\w+, (\w+),)', re.M)
PROTOTYPE = re.compile(r'^\s*(?:extern "C" )?(void|u?int(?:8|16|32|64)_t|float|double) (\w+)\(([^()]*)\);', re.M)
DEFINITION = re.compile(r'\b(\w+)\([^;{}]*\)\s*(?:noexcept\s*)?\{')
RECORD = re.compile(r'^\s*\{0x([0-9A-Fa-f]{8})u?, "[^"]*", &(\w+),', re.M)
HEADER = '#include "guest_abi/guest_abi.h"\n'
SHARD_HEADER = '// Translator-owned content-addressed aggregate shard; do not edit.\n' + HEADER
HEADERS = ("guest_abi/native_cpu_calls.inc", "guest_abi/memory_access.h", "isa/ppc_isa_int.h")
HELPERS = ("fpu_helpers.cpp", "ppc_quantized.cpp", "hle/audio/dsp_io.cpp")


def cache_object(made, stored):
    try:
        os.replace(made, stored)
    except OSError as error:
        if error.errno != errno.EXDEV and getattr(error, "winerror", None) != 17:
            raise
        # a separate cache volume still needs an atomic rename for readers
        with tempfile.TemporaryDirectory(dir=stored.parent) as folder:
            staged = Path(folder) / stored.name
            shutil.copyfile(made, staged)
            os.replace(staged, stored)
        made.unlink()


@dataclass
class Setup:
    sdk: Path
    generated: Path
    cpu: str
    cxx: Path
    out: Path
    cache: Path
    profile: str = "base"


def name_hash(name):
    value = 0xCBF29CE484222325
    for byte in name.encode():
        value = (value ^ byte) * 0x100000001B3 & 0xFFFFFFFFFFFFFFFF
    return value


def translated_flags():
    """the options that change what the c++ means, from the place the product builds take them from."""
    text = (RUNTIME / "cmake/TranslatedCode.cmake").read_text(encoding="utf-8")
    found = re.search(r"set\(MKW_TRANSLATED_PPC_FP_OPTIONS ([^)]+)\)", text)
    need(found and "-O2" in text and "-mno-red-zone" in text, "TranslatedCode.cmake changed, check the reference's flags")
    return found[1].split()


def flags(setup):
    result = [f"-march=x86-64-{setup.cpu}", "-std=gnu++20", "-O2", *translated_flags(), "-w", "-DNOMINMAX", "-DNDEBUG"]
    if setup.cpu == "v2":
        result.append("-DMKW_X86_CPU_PROFILE_V2=1")
    return result


def reference_flags(setup):
    # a self call at the end has to stay a call, and a loop that waits for the game has to stay a loop
    return flags(setup) + ["-DMKW_TRANSLATED_CODE=1", "-fno-optimize-sibling-calls", "-fno-finite-loops",
                           *(["-mno-red-zone"] if WINDOWS else [])]


def weaken(text, names):
    """a weak body can be replaced at link time, so clang neither inlines it nor looks into it."""
    found = BODY.findall(text)
    need(sorted(found) == sorted(names), f"expected the bodies of {names[:3]}..., found {found[:3]}...")
    return BODY.sub(lambda m: m[0].replace('extern "C" void', 'extern "C" __attribute__((weak)) void', 1), text)


# natives a pack replaced


def header_symbols():
    """the symbols the guest abi needs for more than its list of natives."""
    return {name.strip() for folder in ("guest_abi", "isa") for path in (RUNTIME / "include" / folder).glob("*.h")
            if path.name != "guest_symbols.h"
            for name in re.findall(r"GUEST_ADDRESS\(([^)]+)\)", path.read_text(encoding="utf-8"))}


def without_natives(text, disabled, keep):
    """the symbols as translated code sees them. a disabled native moves to an address no game has,
    as the translator does for missing ones, so a call goes to the translated function."""
    lines = text.splitlines()
    symbols = {}
    for line in lines:
        if line and not line.startswith("//"):
            match = SYMBOL.fullmatch(line)
            need(match, f"unexpected guest symbol: {line}")
            symbols[line] = (match[1], int(match[2], 16))
    used = {address for _, address in symbols.values()}
    free = (address for address in range(0xFFFFFFFC, 0xF0000000, -4) if address not in used)
    result = []
    for line in lines:
        name, address = symbols.get(line, (None, None))
        if address in disabled and name not in keep:
            line = f"GUEST_SYMBOL({name}, 0x{next(free):08X}u)"
        result.append(line)
    return "\n".join(result) + "\n"


def one_missing_address(text, runtime):
    """both lists number the symbols the game doesn't have on their own. a seeded call to such a number would then mean
    something else in translated code than in the runtime, so translated code gets the runtime's."""
    known = {name: int(address, 16) for name, address in SYMBOL.findall(runtime)}

    def same(match):
        if int(match[2], 16) < MISSING:
            return match[0]
        need(known.get(match[1], 0) >= MISSING, f"{match[1]} is only missing in translated code")
        return f"GUEST_SYMBOL({match[1]}, 0x{known[match[1]]:08X}u)"
    return SYMBOL.sub(same, text)


def prepare_symbols(generated, destination):
    # keep the runtime registry intact. only translated calls must fall back to a guest body
    shutil.copyfile(generated / "guest_symbols.inc", destination / "guest_symbols.inc")
    disabled = {int(word, 16) for word in (generated / "disabled_natives.txt").read_text(encoding="utf-8").split()}
    name = "guest_symbols_translated.inc"
    text = one_missing_address((generated / name).read_text(encoding="utf-8"),
                               (generated / "guest_symbols.inc").read_text(encoding="utf-8"))
    (destination / name).write_text(without_natives(text, disabled, header_symbols()), encoding="utf-8", newline="\n")


class Builder:
    def __init__(self, setup):
        self.setup = setup
        self.shards = setup.generated / "build_shards"
        self.manifest = read_manifest(self.shards / "fastgen.tsv", setup.profile)
        self.common = setup.out / "common"
        self.common.mkdir(parents=True)
        setup.cache.mkdir(parents=True, exist_ok=True)
        # the folder can have any name, the sources say generated/
        (self.common / "generated").mkdir()
        prepare_symbols(setup.generated, self.common / "generated")
        self.sources = {}
        for function in self.manifest.functions:
            self.sources.setdefault(function.path, []).append(function)
        self.texts = dict(zip([*self.sources, *self.manifest.tables],
                              parallel(self.read, [*self.sources, *self.manifest.tables])))
        self.resumable, self.addresses = set(), {}
        ordered, written = [], []
        for path, functions in self.sources.items():
            _, bodies = chunks(self.texts[path])
            need(len(bodies) == len(functions), f"{path}: {len(bodies)} functions, {len(functions)} in the manifest")
            ordered += functions
            written += bodies
            self.resumable |= {f.name for f, body in zip(functions, bodies) if "GuestJumpFrame jump_frame;" in body}
        self.hints = read_hints(ordered, written)
        for path in self.manifest.tables:
            self.addresses |= {name: int(address, 16) for address, name in RECORD.findall(self.texts[path])}
        # functions and their other names, in the order both programs number them
        self.entries = []
        for function in self.manifest.functions:
            owner = len(self.entries)
            self.entries.append((function.name, owner, function))
            self.entries += [(alias, owner, function) for alias in function.aliases]
        self.variants = [v for f in self.manifest.functions for v in f.variants]
        self.places = {}    # of the candidate, not of one with mistakes
        self.objects = None

    def read(self, path):
        return (self.shards / path).read_text(encoding="utf-8")

    def include(self):
        return [f"-I{RUNTIME / 'include'}", f"-I{RUNTIME / 'src'}", f"-I{self.common}", f"-I{HERE}"]

    def compile(self, source, output, arguments):
        execute([self.setup.cxx, *arguments, *self.include(), "-c", source, "-o", output],
                output.with_suffix(".log"))
        return output

    def precompile(self, folder, arguments):
        """the header of all translated code, for files that start with it and get exactly these arguments.
        it knows this game's symbols, so it is never kept for another run."""
        source, made = folder / "precompiled.h", folder / "precompiled.pch"
        source.write_text(HEADER, encoding="utf-8", newline="\n")
        # without -fpch-instantiate-templates: templates must not be made before a file's own traits are known
        execute([self.setup.cxx, *arguments, *self.include(), "-x", "c++-header", source, "-o", made], folder / "precompiled.log")
        return made

    # what both programs share

    def natives(self):
        """a stand-in for every function of the runtime that the game's code can name."""
        ours = {name for name, _, _ in self.entries}
        written = (HERE / "standins.cpp").read_text(encoding="utf-8") + "".join(
            (RUNTIME / "src" / name).read_text(encoding="utf-8") for name in ("ppc_helpers.cpp", *HELPERS))
        defined = {m[1] for m in DEFINITION.finditer(written)}
        contexts, typed = set(), {}
        headers = [(RUNTIME / "include" / name).read_text(encoding="utf-8") for name in HEADERS]
        traits = [p.read_text(encoding="utf-8") for p in sorted(self.shards.rglob("*_traits.h"))]
        for text in (*self.texts.values(), *traits, *headers):
            contexts |= {a or b for a, b in CONTEXT_NATIVE.findall(text)}
        for text in headers:
            for result, name, parameters in PROTOTYPE.findall(text):
                if "CpuContext" not in parameters:
                    typed[name] = (result, [p.strip() for p in parameters.split(",") if p.strip()])
        contexts -= ours | defined
        missing = sorted(name for name in contexts if re.match(r"func_|sub_", name))
        need(not missing, f"called but not translated: {missing[:5]}")
        lines = ['#include "exam.h"']
        for name in sorted(contexts):
            lines.append(f'extern "C" void {name}(CpuContext* ctx) {{ Exam::NativeContext("{name}", ctx); }}')
        for name, (result, parameters) in sorted(typed.items()):
            if name in defined | contexts | ours:
                continue
            kinds = [re.sub(r"\s*\w+$", "", p) if " " in p else p for p in parameters]
            arguments = [f"a{i}" for i in range(len(kinds))]
            lines.append(f'extern "C" {result} {name}({", ".join(f"{k} {a}" for k, a in zip(kinds, arguments))}) '
                         f'{{ return Exam::Native<{result}>({", ".join([chr(34) + name + chr(34), *arguments])}); }}')
        lines += ["const ExamNative g_examNatives[] = {",
                  *(f'    {{"{name}", &{name}}},' for name in sorted(contexts)), "    {nullptr, nullptr}};",
                  f"const size_t g_examNativeCount = {len(contexts)};", ""]
        return "\n".join(lines)

    def shared_objects(self):
        if self.objects is None:
            generated = self.common / "natives.cpp"
            generated.write_text(self.natives(), encoding="utf-8", newline="\n")
            registered = self.common / "registered.cpp"
            registry.write(RUNTIME, self.setup.generated, registered)
            # apart from the rest, that already uses them
            symbols = self.common / "symbols.cpp"
            symbols.write_text("\n".join([
                '#include "guest_abi/guest_symbols.h"',
                "#define GUEST_SYMBOL(name, value) template <> const uint32_t GuestSymbol<#name>::address = value;",
                '#include "generated/guest_symbols.inc"', ""]), encoding="utf-8", newline="\n")
            work = [(HERE / name, []) for name in ("memory.cpp", "traps.cpp", "main.cpp", "dsp.cpp", "entry.S")]
            work += [(HERE / name, ["-fno-access-control"]) for name in ("helpers.cpp", "standins.cpp")]
            work += [(generated, []), (registered, []), (symbols, [])] + [(RUNTIME / "src" / name, []) for name in HELPERS]
            self.objects = parallel(lambda item: self.compile(
                item[0], self.common / (item[0].stem + OBJECT),
                [f"-march=x86-64-{self.setup.cpu}"] if item[0].suffix == ".S" else flags(self.setup) + item[1]), work)
        return self.objects

    def address(self, name):
        match = re.fullmatch(r"func_([0-9A-F]{8})", name)
        return self.addresses.get(name, int(match[1], 16) if match else 0)

    def table(self, folder, places):
        """every function with its entry points, as entry.S and exam.h expect it. places: None for clang's version."""
        fast = places is not None
        lines = [".data", ".p2align 4"]
        for name, hints in self.hints.items():
            lines += [f"{name}_exam_hints:", f"    .long {', '.join(map(hex, hints.table()))}"]
        lines += assembly(places or {})
        lines += [".p2align 4", ".globl exam_functions", "exam_functions:"]
        for index, (name, owner, function) in enumerate(self.entries):
            alias = index != owner
            address = self.address(name)
            body = name if not WINDOWS else "0" if alias else f"{name}_sysv"
            lines.append(f"    .quad {name_hash(name):#x}, {address:#x}, {name}, {body}, "
                         f"{f'{name}_fast' if fast and not alias else 0}, {owner}, {int(function.name in self.resumable)}, "
                         f"{function.name}_exam_hints, {f'{function.name}_exam_places' if fast else 0}")
        variants = self.variants if fast else []
        lines += [".globl exam_function_count", f"exam_function_count: .quad {len(self.entries)}",
                  ".globl exam_variants", "exam_variants:", *(f"    .quad {name}_exam_places" for name in variants), "    .quad 0",
                  ".globl exam_variant_count", f"exam_variant_count: .quad {len(variants)}"]
        if not WINDOWS:
            lines.append('.section .note.GNU-stack,"",@progbits')
        source = folder / "table.S"
        source.write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")
        return self.compile(source, folder / f"table{OBJECT}", [])

    def link(self, folder, objects, libraries, places=None):
        program = folder / f"exam{EXE}"
        # ours first: the time limit tells game code from ours by where it is
        everything = [*self.shared_objects(), self.table(folder, places), *objects]
        response = folder / "objects.rsp"
        response.write_text("".join(f'"{Path(p).as_posix()}"\n' for p in everything), encoding="utf-8", newline="\n")
        execute([self.setup.cxx, "-o", program, f"@{response.as_posix()}", *libraries, "-fuse-ld=lld", "-Wl,--icf=none",
                 *(["-static"] if WINDOWS else ["-pthread"])], folder / "link.log")
        return program

    # clang's version

    def reference(self, *, use_pch=True):
        folder = self.setup.out / "reference"
        folder.mkdir()
        arguments = reference_flags(self.setup)
        version = folder / "compiler.log"
        execute([self.setup.cxx, "--version"], version)
        state = hashlib.sha256("\0".join(arguments).encode() + version.read_bytes())
        for header in sorted(p for p in (RUNTIME / "include").rglob("*") if p.is_file()):
            state.update(header.relative_to(RUNTIME).as_posix().encode() + header.read_bytes())
        state.update((self.common / "generated/guest_symbols_translated.inc").read_bytes())
        # only the common first include is shared. each shard still supplies its own traits.
        ready = {path for path in self.sources if use_pch and self.texts[path].startswith((HEADER, SHARD_HEADER))}
        precompiled = self.precompile(folder, arguments) if ready else None

        def build(path):
            text = self.texts.get(path)
            if text is None:
                text = (self.setup.generated / path).read_text(encoding="utf-8")
            elif path in self.sources:
                text = weaken(text, [f.name for f in self.sources[path]])
            parent = (self.shards / path).parent
            key = state.copy()
            if path in ready:
                key.update(b"pch\0" + HEADER.encode())
            key.update(text.encode())
            for name in re.findall(r'^#include "(shard_\w+_traits\.h)"', text, re.M):
                key.update((parent / name).read_bytes())
            stored = self.setup.cache / (key.hexdigest() + OBJECT)
            if not stored.is_file():
                source = folder / (path.replace("/", "_"))
                source.write_text(text, encoding="utf-8", newline="\n")
                include = ["-include-pch", precompiled] if path in ready else []
                made = self.compile(source, source.with_suffix(OBJECT), [*arguments, f"-iquote{parent}", *include])
                source.unlink()
                cache_object(made, stored)
            return stored

        try:
            objects = parallel(build, [*self.sources, *self.manifest.tables, "dsp_programs.cpp"])
        finally:
            if precompiled:
                precompiled.unlink(missing_ok=True)
        return self.link(folder, objects, [])

    # the candidate's version, made by the files that ship

    def candidate(self, name="candidate", shards=None):
        folder = self.setup.out / name
        objects = folder / "objects"
        folder.mkdir()
        library = self.setup.sdk / "lib" / self.setup.cpu
        generated = self.setup.generated
        execute([self.setup.sdk / "tools" / f"fastgen{EXE}", "--shards", shards or self.shards,
                 "--dsp", generated / "dsp_programs.cpp", "--natives", generated / "guest_symbols_translated.inc",
                 "--helpers", library / "helpers.txt", "--manifest", self.shards / "fastgen.tsv",
                 "--disabled-natives", generated / "disabled_natives.txt", "--out", objects,
                 "--target", "windows" if WINDOWS else "linux", "--cpu", self.setup.cpu, "--threads", JOBS,
                 "--profile", self.setup.profile, "--audit", "1"], folder / "fastgen.log", Failed)
        listed = (objects / "objects.txt").read_text(encoding="utf-8").split()
        present = sorted(p.name for p in objects.iterdir() if p.suffix == OBJECT)
        need(sorted(listed) == present, "objects.txt and the objects differ")
        self.account(objects / "accounting.tsv", set(listed))
        names = [name for function in self.manifest.functions for name in (function.name, *function.variants)]
        places = read_places(objects / "function-kinds.tsv", names)
        if shards is None:
            self.places = places
        program = self.link(folder, [objects / file for file in listed], [library / "libfastgen_support.a"], places)
        return program, objects

    def account(self, path, objects):
        """every row of the translation ended up in an object. a missing function is a wrong candidate."""
        rows = [line.split("\t") for line in path.read_text(encoding="utf-8").splitlines()]
        if rows and rows[0][0] == "fastgen":
            rows = rows[1:]
        if sorted(tuple(row[:4]) for row in rows) != sorted(self.manifest.rows):
            raise Failed("accounting.tsv doesn't list what the translation has")
        if {row[4] for row in rows if len(row) == 5} != objects or any(len(row) != 5 for row in rows):
            raise Failed("accounting.tsv names other objects than objects.txt")

    def programs(self):
        """the sound programs' instruction words, for the test that runs them."""
        text = (self.setup.generated / "dsp_programs.cpp").read_text(encoding="utf-8")
        words = {}
        for index, body in re.findall(r"^unsigned Program(\d+)Block\d+\(Core& c, unsigned budget\) \{(.*?)^\}", text, re.M | re.S):
            for pc, word in re.findall(r"c\.iram\[(\d+)\] != 0x([0-9a-f]{4})", body):
                words.setdefault(int(index), {})[int(pc)] = int(word, 16)
        ids = {}
        dispatch = text[text.rfind("unsigned RunCompiled("):]
        for image, body in re.findall(r"case 0x([0-9a-f]{8})u:(.*?)return 0;", dispatch, re.S):
            for index in re.findall(r"Program(\d+)\(c, budget\)", body):
                ids.setdefault(int(index), int(image, 16))
        need(len(words) == len(ids) == self.manifest.programs and all(len(w) == 4096 for w in words.values()),
             "cannot read the sound programs")
        path = self.common / "programs.bin"
        path.write_bytes(b"".join(struct.pack("<I4096H", ids[i], *(words[i][pc] for pc in range(4096))) for i in sorted(words)))
        return path


def check_setup(setup):
    library = setup.sdk / "lib" / setup.cpu
    for path in (setup.cxx, setup.sdk / "tools" / f"fastgen{EXE}", library / "helpers.txt", library / "libfastgen_support.a",
                 setup.generated / "build_shards/fastgen.tsv", setup.generated / "guest_symbols_translated.inc",
                 setup.generated / "guest_symbols.inc", setup.generated / "game_data.bin",
                 setup.generated / "disabled_natives.txt", setup.generated / "dsp_programs.cpp"):
        need(path.is_file(), f"{path} is missing")
    tool(setup.cxx, "llvm-objdump")
