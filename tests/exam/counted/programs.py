"""builds the counting programs of a kept game: clang's and the candidate fastgen's, from one instrumented source.

everything but the translated code is what the game was built from, see replay/clang.py."""
import re
from argparse import Namespace
from pathlib import Path

import clang
from common import EXE, JOBS, Failed, execute, need, sha256
from image import OBJECT, RUNTIME, WINDOWS

HERE = Path(__file__).resolve().parent
NATIVES = RUNTIME / "include/guest_abi/native_cpu_calls.inc"
WRAPPED = ("GX_HLE_FIFO_WriteCommand", "_ZN26TranslatedFunctionRegistry14RegisterSymbolE22TranslatedFunctionInfo")


def known_natives(text):
    """the functions translated code calls without asking the registry."""
    lines = [line for line in text.splitlines() if re.match(r"MKW_KNOWN_\w+\(", line)]
    names = [re.match(r"MKW_KNOWN_\w+\([\w:]+, (\w+)[,)]", line) for line in lines]
    need(lines and all(names), "cannot read the list of known natives")
    return list(dict.fromkeys(name[1] for name in names))


def stand_ins(texts):
    """the functions of the runtime that generated tables and calls name instead of a translated one."""
    found = []
    for text in texts:
        lines = re.findall(r"^[ \t]*REGISTER_TRANSLATED_FUNCTION\b.*", text, re.M)
        names = [re.match(r"\s*REGISTER_TRANSLATED_FUNCTION\([\w:~+]+, (\w+)\);", line) for line in lines]
        need(all(names), f"cannot read a stand-in: {lines}")
        found += [name[1] for name in names]
    return list(dict.fromkeys(found))


def compile_counter(build, known, hosts):
    include = build.out / "counter"
    include.mkdir()
    for file, macro, names, first in (("known_natives.inc", "KNOWN_NATIVE", known, 0), ("stand_ins.inc", "STAND_IN", hosts, len(known))):
        listed = "".join(f"{macro}({number}, {name})\n" for number, name in enumerate(names, first))
        (include / file).write_text(listed, encoding="utf-8", newline="\n")
    made = include / f"exam_call_counter{OBJECT}"
    build.run("counter", [build.cxx, *clang.common_flags(build.cpu), "-O2", "-fno-fast-math", *([] if WINDOWS else ["-fPIC"]),
                          f"-I{RUNTIME / 'include'}", f"-I{include}", "-c", HERE / "count.cpp", "-o", made])
    return made


def fastgen(build, generated, out, audit_log):
    """the sdk's own fastgen, with the list of calls it made. returns the objects in its order."""
    library = build.sdk / "lib" / build.cpu
    tool = build.sdk / "tools" / f"fastgen{EXE}"
    build.sdk_files({f"tools/fastgen{EXE}", f"lib/{build.cpu}/helpers.txt"})
    execute([tool, "--shards", generated / "build_shards", "--dsp", generated / "dsp_programs.cpp",
             "--natives", generated / "guest_symbols_translated.inc", "--helpers", library / "helpers.txt",
             "--manifest", generated / "build_shards/fastgen.tsv", "--disabled-natives", generated / "disabled_natives.txt",
             "--out", out, "--target", "windows" if WINDOWS else "linux", "--cpu", build.cpu, "--threads", JOBS,
             "--profile", build.profile, "--audit", "1"], audit_log, Failed)
    return [out / name for name in (out / "objects.txt").read_text(encoding="utf-8").split()]


class Program(clang.Build):
    """a build whose translated code comes from the instrumented folder."""

    def __init__(self, setup, generated, out):
        super().__init__(Namespace(**setup, out=out))
        self.instrumented = generated
        self.known = known_natives(NATIVES.read_text(encoding="utf-8"))
        self.hosts = stand_ins(path.read_text(encoding="utf-8") for path in sorted((RUNTIME / "src").rglob("*.cpp")))
        self.natives = [*self.known, *self.hosts]   # in the order of their numbers
        need(len(self.natives) == len(set(self.natives)), "a stand-in is a known native too")

    def link(self, name, arguments):
        # the control link of the kept files stays as it was
        if name == "link":
            arguments = [*arguments, *(f"--wrap={symbol}" for symbol in (*WRAPPED, *self.natives))]
        super().link(name, arguments)

    def objects(self):
        raise NotImplementedError

    def make(self):
        """the program for a replay case."""
        objects, order = self.objects()
        program, link_map, code = self.make_program([*objects, compile_counter(self, self.known, self.hosts)], order)
        self.add_files(program)
        need(clang.runtime_hash() == self.sources, "runtime/ changed while this was building")
        return {"exe": program.as_posix(), "map": link_map.as_posix(), "objects": code, "sha256": sha256(program)}


class Clang(Program):
    def objects(self):
        self.shards = self.instrumented / "build_shards"
        return self.compile()


class Fastgen(Program):
    def objects(self):
        return fastgen(self, self.instrumented, self.out / "code", self.out / "logs/fastgen.log"), None

    def check_map(self, link_map, objects, candidate):
        """fastgen gives its objects the same names again, so they are checked by their folder."""
        everything = clang.map_objects(link_map)
        missing = [path.name for path in objects if path.name not in everything]
        need(not missing, f"not in the program: {missing[:5]}")
        text = link_map.read_text(encoding="utf-8", errors="replace").replace("\\", "/")
        need(f"{self.work.as_posix()}/objects/code/" not in text, "the kept objects are still in the program")
        return [path.name for path in objects if path.name in clang.linked_objects(link_map)]


def same_as_kept(build, out, log):
    """fastgen makes the kept objects again, so the calls it lists now are the ones of the real build."""
    objects = fastgen(build, build.generated, out, log)
    kept = (build.code / "objects.txt").read_text(encoding="utf-8").split()
    need(sorted(path.name for path in objects) == sorted(kept), "the kept build has other objects")
    for path in objects:
        need(sha256(path) == sha256(build.code / path.name), f"{path.name} is not what the kept build has")
    return (out / "calls.tsv").read_text(encoding="utf-8")
