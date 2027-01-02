import json
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
from unittest import mock

import package_sdk
from package_sdk import CPUS, EXE, REPO, fingerprints, inventory, proven_kinds
from sdk_link import stage_link
from test_sdk_versions import check_versions


class SdkPackagingTests(unittest.TestCase):
    sources = {group: group for group in ("compile", "translator", "glue", "runtime", "native")}

    def test_shared_fingerprints_exclude_other_games(self):
        files = {"tools/fastgen": "first", "lib/v2/kinds.txt": "proven", "assets/common/dsp_coef.bin": "dsp"}
        before = fingerprints(files, self.sources)
        files.update({"lib/v2/games/ABC/libmkw_runtime.a": "code", "assets/games/ABC/icon": "icon",
                      "workspace/runtime/src/games/ABC/ABCP01-0/recomp.yml": "version"})
        self.assertEqual(before, fingerprints(files, self.sources))
        for key in ("lib/v3/libfastgen_support.a", "lib/v2/helpers.txt", "lib/v2/kinds.txt",
                    "lib/v3/link.json", "tools/ld.lld", "tools/fastgen"):
            self.assertNotEqual(before[1]["compile"], fingerprints({**files, key: "second"}, self.sources)[1]["compile"])

    def test_every_system_ships_its_own_proven_kinds(self):
        with TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "v3.txt").write_text("a list for every system", encoding="utf-8")
            for rid in ("win-x64", "linux-x64"):
                (root / rid).mkdir()
                (root / rid / "v3.txt").write_text(rid, encoding="utf-8")
                with mock.patch.object(package_sdk, "RID", rid):
                    self.assertEqual(proven_kinds(root, "v3").read_text(encoding="utf-8"), rid)
                    self.assertTrue(all(proven_kinds(REPO / "tests/exam/kinds", cpu).is_file() for cpu in CPUS))

    def test_source_changes_affect_their_component_and_netplay(self):
        netplay, shared = fingerprints({}, self.sources)
        for group in self.sources:
            changed, after = fingerprints({}, {**self.sources, group: "changed"})
            self.assertNotEqual(netplay, changed)
            self.assertEqual([key for key in shared if shared[key] != after[key]], [group])

    def test_bundle_metadata_does_not_override_source_identity(self):
        with TemporaryDirectory() as temp:
            stage = Path(temp)
            (stage / "tools").mkdir()
            for tool in ("translator", "wiicompiled-build", "translator.exe", "wiicompiled-build.exe"):
                path = stage / "tools" / tool
                path.write_bytes(b"bundle")
                before = inventory(stage)
                path.write_bytes(b"another publish of the same sources")
                after = inventory(stage)
                self.assertNotEqual(before, after)
                self.assertEqual(fingerprints(before, self.sources), fingerprints(after, self.sources))

    def test_native_code_and_runtime_inputs_are_content_addressed(self):
        for key, group in (("assets/v3/SDL3.dll", "native"), ("lib/v2/libmkw_runtime.a", "runtime"),
                           ("tools/nodtool.exe", "translator"), ("resources/WiiCompiled.ico", "glue"),
                           ("lib/v2/libc.so", "native"), ("tools/libLLVM-22.dll", "compile")):
            before = fingerprints({key: "first"}, self.sources)[1]
            after = fingerprints({key: "second"}, self.sources)[1]
            self.assertEqual([name for name in before if before[name] != after[name]], [group])

    def test_version_check_rejects_stale_or_changed_packages(self):
        files = {f"tools/{name}{EXE}": "fixed" for name in ("translator", "wiicompiled-build")}
        netplay, shared = fingerprints(files, self.sources)
        first = dict(version="1.0.0", files=files, sourceHashes=self.sources, shared=shared, games={}, netplay=netplay)
        second = dict(first, version="2.0.0")
        check_versions(first, second)
        for bad in (first, dict(second, netplay="other"), dict(second, shared={}),
                    dict(second, files={key: "rebuilt" for key in files})):
            with self.assertRaises(ValueError):
                check_versions(first, bad)

    def test_no_player_scripts_or_disc_files(self):
        with TemporaryDirectory() as temp:
            for name in ("game.iso", "input.dol", "LocalBuild.ps1", "build.sh", "runtime.cpp", "header.h",
                         "game_data.bin", "mod_data.bin"):
                path = Path(temp) / name
                path.touch()
                with self.assertRaises(ValueError):
                    inventory(path.parent)
                path.unlink()

    def test_relocatable_link_inputs(self):
        with TemporaryDirectory() as temp:
            build = Path(temp) / "path with spaces"
            lib = build / "toolchain"
            lib.mkdir(parents=True)
            args = ["-o", "probe", "-L" + str(lib), "sdk_probe.cpp.obj", "cpu.obj", "libmkw_runtime.a",
                    "libfastgen_support.a", "-lc++"]
            for name in args[4:7]:
                (build / name).touch()
            for name in ("libc++.dll.a", "libc++.a"):
                (lib / name).touch()
            (build / "sdk-link.json").write_text(json.dumps(args), encoding="utf-8")
            destination = build / "SDK"
            destination.mkdir()
            stage_link(build, destination, True)
            line = json.loads((destination / "link.json").read_text(encoding="utf-8"))["arguments"]
            self.assertIn("{cpu}/libc++.dll.a", line)
            self.assertFalse((destination / "libc++.a").exists())
            self.assertNotIn(str(build), " ".join(line))
            self.assertEqual(line[3:9], ["{objects}", "{cpu}/cpu.obj", "--whole-archive",
                                         "{cpu}/libmkw_runtime.a", "{game-runtime}", "--no-whole-archive"])
            (lib / "libc++.dll.a").unlink()
            (lib / "libc++.a").unlink()
            with self.assertRaises(FileNotFoundError):
                stage_link(build, destination, True)

    def test_linux_link_uses_static_cxx_and_keeps_the_system_loader(self):
        with TemporaryDirectory() as temp:
            build = Path(temp)
            args = ["-o", "probe", "-L", str(build), "-dynamic-linker", "/lib64/ld-linux-x86-64.so.2",
                    "--dependency-file=CMakeFiles/mkw_sdk_probe.dir/link.d", "--dependency-file", "build/link.d",
                    "sdk_probe.cpp.o", "libmkw_runtime.a", "libfastgen_support.a", "-Bstatic", "-l", "stdc++", "-Bdynamic"]
            for name in ("libmkw_runtime.a", "libfastgen_support.a", "libstdc++.so", "libstdc++.a"):
                (build / name).touch()
            (build / "sdk-link.json").write_text(json.dumps(args), encoding="utf-8")
            dest = build / "sdk"
            dest.mkdir()
            stage_link(build, dest, False)
            line = json.loads((dest / "link.json").read_text(encoding="utf-8"))["arguments"]
            self.assertIn("{cpu}/libstdc++.a", line)
            self.assertIn("/lib64/ld-linux-x86-64.so.2", line)
            self.assertFalse(any("dependency-file" in flag or "link.d" in flag for flag in line))
            self.assertFalse((dest / "libstdc++.so").exists())
