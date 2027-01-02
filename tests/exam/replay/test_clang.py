import argparse
import hashlib
import json
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

import clang
from clang import OBJECT, WINDOWS, NotRun
from common import EXE

SHARD = ('#include "shard_a_traits.h"\n#line 1 "{0}.cpp"\nMKW_TRANSLATED_ENTRY({0})\n'
         'extern "C" void MKW_TRANSLATED_BODY_CALL MKW_TRANSLATED_BODY({0})(CpuContext* MKW_RESTRICT ctx)\n{{\n}}\n')
ROWS = ["shared\tfunction\tbase_common/shard_a.cpp\tfunc_80001000",
        "base\tregistration\tbase_registration/registration_0.cpp\t1", "base\tdispatch\tbase_dispatch/table.cpp\t1",
        "mod\tfunction\tretro_mod/shard_m.cpp\tfunc_mod",
        "mod\tregistration\tmod_registration/registration_1.cpp\t2", "mod\tdispatch\tmod_dispatch/table_m.cpp\t2",
        "shared\tdsp\tdsp_programs.cpp\t0"]


def digest(data):
    return hashlib.sha256(data).hexdigest()


class Rules(unittest.TestCase):
    def test_flags_are_the_products(self):
        clang.check_flags()
        windows, linux = clang.translated_options("v3", True), clang.translated_options("v2", False)
        for option in ("-fno-fast-math", "-ffp-contract=off", "-O2", "-DMKW_TRANSLATED_CODE=1", "-hot-cold-split=true"):
            self.assertIn(option, windows)
            self.assertIn(option, linux)
        self.assertIn("-mno-red-zone", windows)
        self.assertNotIn("-mno-red-zone", linux)
        self.assertIn("-DMKW_X86_CPU_PROFILE_V2=1", linux)
        self.assertNotIn("-DMKW_X86_CPU_PROFILE_V2=1", windows)
        self.assertNotIn("-DMKW_TRANSLATED_CODE=1", clang.sound_options("v3"))

    def test_changed_flags_are_noticed(self):
        with patch.object(clang, "EXPECTED", (("TranslatedCode.cmake", "-O9"),)), self.assertRaises(NotRun):
            clang.check_flags()

    def test_disabled_natives(self):
        text = ("// generated\nGUEST_SYMBOL(GXBegin, 0x80001000u)\nGUEST_SYMBOL(A::B, 0x80002000u)\n"
                "GUEST_SYMBOL(Gone, 0xFFFFFFFCu)\nGUEST_SYMBOL(GXEnd, 0x80003000u)\n")
        self.assertEqual(clang.without_natives(text, set(), set()), text)
        changed = clang.without_natives(text, {0x80001000, 0x80002000, 0x80003000}, {"A::B"}).splitlines()
        self.assertEqual(changed[1:], ["GUEST_SYMBOL(GXBegin, 0xFFFFFFF8u)", "GUEST_SYMBOL(A::B, 0x80002000u)",
                                       "GUEST_SYMBOL(Gone, 0xFFFFFFFCu)", "GUEST_SYMBOL(GXEnd, 0xFFFFFFF4u)"])
        with self.assertRaises(NotRun):
            clang.without_natives("GUEST_SYMBOL(GXBegin)\n", set(), set())

    def test_kept_symbols_are_no_natives(self):
        natives = (clang.RUNTIME / "include/guest_abi/native_cpu_calls.inc").read_text(encoding="utf-8")
        kept = clang.header_symbols()
        self.assertIn("OSLoadContext", kept)
        for name in kept:
            self.assertNotRegex(natives, rf'NATIVE\({name},|GUEST_ADDRESS(_OF)?\("?{name}"?\)')

    def test_quoting(self):
        for windows in (True, False):
            for argument in ("plain", "C:/a b/c.obj", 'with "quotes"', *([] if windows else ["/a\\b/c"])):
                line = clang.quoted(argument, windows)
                self.assertEqual(clang.unquoted(line.rstrip("\n"), windows), argument)
        with self.assertRaises(NotRun):
            clang.unquoted("-o")


class Link(unittest.TestCase):
    def setUp(self):
        self.old = ["-L/sdk/lib/v3", "-o", "/b/out.partial-1/Game.exe", "/sdk/lib/v3/crt2.o", "/b/work/objects/code/fg_000.obj",
                    "/b/work/objects/code/fg_001.obj", "/b/work/objects/game/game_data.obj", "/sdk/lib/v3/libmkw_runtime.a",
                    "--pdb=/b/out.partial-1/Game.pdb", "--Xlink=/lldmap:/b/work/link.map"]

    def swap(self, arguments, names=("fg_001.obj", "fg_000.obj")):
        return clang.swap(arguments, names, [Path("/o/a.cpp.obj")], Path("/n/Game.exe"), Path("/n/link.map"))

    def test_only_code_and_outputs_change(self):
        new, work, name = self.swap(self.old)
        self.assertEqual(new, ["-L/sdk/lib/v3", "-o", "/n/Game.exe", "/sdk/lib/v3/crt2.o", "/o/a.cpp.obj",
                               "/b/work/objects/game/game_data.obj", "/sdk/lib/v3/libmkw_runtime.a", "--pdb=/n/Game.pdb",
                               "--Xlink=/lldmap:/n/link.map"])
        self.assertEqual((work, name), (Path("/b/work"), "Game.exe"))

    def test_linux(self):
        new, _, name = clang.swap(["-o", "/b/out.partial-1/Game", "/b/work/objects/code/fg_0.o", "-Map=/b/work/link.map"],
                                  ["fg_0.o"], [Path("/o/a.cpp.o")], Path("/n/Game"), Path("/n/link.map"))
        self.assertEqual((new, name), (["-o", "/n/Game", "/o/a.cpp.o", "-Map=/n/link.map"], "Game"))

    def test_refused(self):
        for arguments, names in ((self.old, ["fg_000.obj"]), (self.old, []), (self.old, ["fg_000.obj", "fg_002.obj"]),
                                 (self.old[:-1], ["fg_000.obj", "fg_001.obj"]),
                                 (self.old + ["/out:/b/out.partial-1/other"], ["fg_000.obj", "fg_001.obj"])):
            with self.subTest(arguments=arguments, names=names), self.assertRaises(NotRun):
                self.swap(arguments, names)


class Whole(unittest.TestCase):
    """everything around the compiler and the linker, which are stand-ins."""

    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name).resolve()
        self.commands = []
        self.lost = None
        for name, value in (("execute", self.execute), ("runtime_hash", lambda: "current"),
                            ("code_hash", lambda path: path.read_bytes().split(b"|")[0]), ("take_profile", self.profile)):
            patcher = patch.object(clang, name, value)
            patcher.start()
            self.addCleanup(patcher.stop)

    def profile(self, game, folder):
        return None, None

    def write(self, path, data):
        path = self.root / path
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data if isinstance(data, bytes) else data.encode())
        return path

    def execute(self, arguments, log, error=NotRun, timeout=0, cwd=None, env=None):
        arguments = [str(a) for a in arguments]
        self.commands.append(arguments)
        said = ""
        if "--version" in arguments:
            said = f"clang version 1\nTarget: x86_64-{'w64-windows-gnu' if WINDOWS else 'unknown-linux-gnu'}\n"
        elif arguments[-1].startswith("@"):
            lines = Path(arguments[-1][1:]).read_text(encoding="utf-8").splitlines()
            linked = [clang.unquoted(line) for line in lines]
            objects = [a for a in linked if a.endswith(OBJECT) and a != self.lost]
            Path(linked[linked.index("-o") + 1]).write_bytes(b"".join(Path(a).read_bytes() for a in objects) + b"|")
            target = next(a for a in linked if "link.map" in a).partition("=")[2].removeprefix("/lldmap:")
            sections = [(a, ".rdata" if "table" in a or "game_data" in a else ".text") for a in objects]
            Path(target).write_text("".join(f"0 1 2 {a}:({section})\n" for a, section in sections), encoding="utf-8")
        else:
            Path(arguments[arguments.index("-o") + 1]).write_bytes(b"made ")
        Path(log).write_text(said, encoding="utf-8")

    def prepare(self, mod=False, disabled=""):
        profile = "mod" if mod else "base"
        abi = int(clang.re.search(r"VERSION (\d+)", (clang.RUNTIME / "include/guest_abi/abi_version.h").read_text())[1])
        sdk, rid = {}, "win-x64" if WINDOWS else "linux-x64"
        for name in (f"tools/ld.lld{EXE}", "lib/v3/libmkw_runtime.a", "assets/common/dsp_coef.bin",
                     "assets/common/wii_bootstrap/a/b", "assets/v3/lib.dll", "assets/v2/other.dll",
                     "assets/games/RMC/initial_pipeline_cache.db", "assets/games/RSB/brawl.bin"):
            sdk[name] = digest(name.encode())
            self.write(f"sdk/{name}", name)
        info = {"buildId": "B", "shared": {"runtime": "r"}, "rid": rid, "guestAbi": abi, "sourceHashes": {"runtime": "current"}}
        self.write("sdk/sdk.json", json.dumps({**info, "files": sdk}))
        self.write("work/projects/local/recomp.yml", "game_id: RMCP01\n")
        self.write("work/projects/local/MAP.txt", "80001000 GXBegin\n")
        self.write("work/projects/local/Assets/main.dol", b"dol")
        rows = [row for row in ROWS if row.split("\t")[0] in ("shared", profile)]
        for name in {row.split("\t")[2] for row in ROWS}:
            text = SHARD.format("func_mod" if "shard_m" in name else "func_80001000") if "shard" in name else "// table\n"
            self.write(f"work/generated/{'' if name == clang.DSP else 'build_shards/'}{name}", text)
        for folder in ("base_common", "retro_mod"):
            self.write(f"work/generated/build_shards/{folder}/shard_a_traits.h", "#pragma once\n")
        self.write("work/generated/build_shards/fastgen.tsv", "\n".join(["fastgen\t1", *ROWS]) + "\n")
        self.write("work/generated/RuntimeConfig.h", 'constexpr char GAME_ID[] = "RMCP01";\n')
        self.write("work/generated/disabled_natives.txt", disabled)
        self.write("work/generated/guest_symbols_translated.inc", "GUEST_SYMBOL(GXBegin, 0x80001000u)\n")
        code = f"fg_000{OBJECT}"
        self.write("work/objects/code/accounting.tsv", "\n".join(["fastgen\t1", *(f"{row}\t{code}" for row in rows)]) + "\n")
        self.write("work/objects/code/objects.txt", code + "\n")
        self.write(f"work/objects/code/{code}", b"fast ")
        self.write(f"work/objects/game/game_data{OBJECT}", b"data ")
        executable = f"Game{EXE}"
        self.write(f"out/{executable}", b"fast data |published")
        self.write("out/UserData/save.bin", b"private")
        root = self.root.as_posix()
        self.write("work/link.rsp", "".join(map(clang.quoted, [
            "-o", f"{root}/out.partial-1/{executable}", f"{root}/work/objects/code/{code}",
            f"{root}/work/objects/game/game_data{OBJECT}", f"{root}/sdk/lib/v3/libmkw_runtime.a",
            f"{'--Xlink=/lldmap:' if WINDOWS else '-Map='}{root}/work/link.map"])))
        record = {"schema": 1, "sdkBuildId": "B", "shared": {"runtime": "r"}, "guestAbi": abi, "rid": rid, "cpu": "x86-64-v3",
                  "gameId": "RMCP01", "mod": {"code": "1"} if mod else None, "executable": executable,
                  "exeSha256": digest(b"fast data |published"), "disabledNatives": disabled.split(), "unprovenKinds": ["add"]}
        self.write("out/build.json", json.dumps(record))
        if mod:
            self.write("out/inputs/pack.json", '{"code":"1"}')

    def build(self, name="reference", **options):
        arguments = {"work": self.root / "work", "game": self.root / "out", "sdk": self.root / "sdk", "cxx": "clang++",
                     "out": self.root / name, "cache": None, "changed_runtime": False, **options}
        case = clang.Build(argparse.Namespace(**arguments)).make()
        return self.root / name, case

    def names(self, folder):
        return (folder / "objects.txt").read_text(encoding="utf-8").split()

    def test_base(self):
        self.prepare()
        out, case = self.build()
        self.assertEqual(self.names(out), [n + OBJECT for n in ("shard_a.cpp", "registration_0.cpp", "dsp_programs.cpp")])
        self.assertTrue(all(Path(case[key]).is_file() for key in ("exe", "map", "objects", "project")))
        self.assertEqual(case["projectInputs"]["dol"], digest(b"dol"))
        self.assertEqual(case["projectInputs"]["map_lines"], 1)
        files = {p.relative_to(out / "build").as_posix() for p in (out / "build").rglob("*") if p.is_file()}
        self.assertEqual(files, {f"Game{EXE}", "build.json", "dsp_coef.bin", "wii_bootstrap/a/b", "lib.dll"})
        old = json.loads((self.root / "out/build.json").read_text())
        new = json.loads((out / "build/build.json").read_text())
        self.assertEqual(new["exeSha256"], clang.sha256(out / f"build/Game{EXE}"))
        self.assertEqual({k: v for k, v in new.items() if k not in ("exeSha256", "builtUtc")},
                         {k: v for k, v in old.items() if k != "exeSha256"})
        self.assertEqual(json.loads((out / "reference.json").read_text())["profile"], "base")

    def test_mod(self):
        self.prepare(mod=True)
        out, _ = self.build()
        self.assertEqual(self.names(out), [n + OBJECT for n in (
            "shard_a.cpp", "shard_m.cpp", "registration_1.cpp", "dsp_programs.cpp")])
        self.assertTrue((out / "build/inputs/pack.json").is_file())
        # the table has no code, but it is there
        self.assertIn(f"table_m.cpp{OBJECT}", clang.map_objects(out / "link.map"))

    def test_disabled_native(self):
        self.prepare(mod=True, disabled="0x80001000\n")
        out, _ = self.build()
        self.assertNotIn("0x80001000", (out / "include/generated/guest_symbols_translated.inc").read_text())

    def test_cache(self):
        self.prepare()
        cache = self.root / "cache"
        first, _ = self.build("first", cache=cache)
        self.commands.clear()
        second, _ = self.build("second", cache=cache)
        self.assertFalse([c for c in self.commands if "-c" in c])
        self.assertEqual(json.loads((second / "reference.json").read_text())["compiler"]["cached"], 4)
        self.assertEqual(self.names(first), self.names(second))
        # the traits are part of what was compiled
        self.write("work/generated/build_shards/base_common/shard_a_traits.h", "#pragma once\n// other\n")
        self.build("third", cache=cache)
        self.assertEqual(len([c for c in self.commands if "-c" in c]), 1)

    def refused(self, reason):
        with self.assertRaisesRegex(NotRun, reason):
            self.build()
        self.assertFalse((self.root / "reference/reference.json").exists())

    def test_changed_runtime(self):
        self.prepare()
        with patch.object(clang, "runtime_hash", lambda: "newer"):
            self.refused("runtime/ changed")
            out, _ = self.build(changed_runtime=True)
        self.assertTrue(json.loads((out / "reference.json").read_text())["runtimeChanged"])

    def test_wrong_inputs(self):
        for path, data, reason in (
                (f"out/Game{EXE}", b"other", "doesn't match its build.json"),
                ("sdk/lib/v3/libmkw_runtime.a", b"other", "not the file the sdk was made with"),
                ("sdk/assets/v3/lib.dll", b"other", "not the file the sdk was made with"),
                (f"work/objects/code/fg_000{OBJECT}", b"other", "don't make the kept program"),
                ("work/generated/disabled_natives.txt", b"0x80001000\n", "other disabled natives"),
                ("work/objects/code/accounting.tsv", ROWS[0].encode() + b"\n", "something else"),
                ("work/generated/build_shards/base_common/shard_a.cpp", SHARD.format("func_x").encode(), "other functions")):
            with self.subTest(path=path), tempfile.TemporaryDirectory() as temp:
                self.root = Path(temp).resolve()
                self.prepare()
                self.write(path, data)
                self.refused(reason)

    def test_lost_object(self):
        self.prepare()
        self.lost = (self.root / f"reference/objects/table.cpp{OBJECT}").as_posix()
        self.refused("not in the program")


if __name__ == "__main__":
    unittest.main()
