import json
from pathlib import Path
import shutil
import subprocess
from tempfile import TemporaryDirectory
import unittest

from package_sdk import EXE, fingerprints, inventory
from sdk_link import stage_link
from sdk_macos import parse, read_macho, stage_macos_link
from test_sdk_versions import check_versions


class SdkPackagingTests(unittest.TestCase):
    sources = {group: group for group in ("compile", "translator", "glue", "runtime", "native")}

    def test_shared_fingerprints_exclude_other_games(self):
        files = {"tools/fastgen": "first", "lib/v2/helpers.txt": "helpers", "assets/common/dsp_coef.bin": "dsp"}
        before = fingerprints(files, self.sources)
        files.update({"lib/v2/games/ABC/libmkw_runtime.a": "code", "assets/games/ABC/icon": "icon",
                      "workspace/runtime/src/games/ABC/ABCP01-0/recomp.yml": "version"})
        self.assertEqual(before, fingerprints(files, self.sources))
        for key in ("lib/v3/libfastgen_support.a", "lib/v2/helpers.txt",
                    "lib/v3/link.json", "tools/ld.lld", "tools/ld64.lld", "tools/libLLVM.dylib", "tools/fastgen"):
            self.assertNotEqual(before[1]["compile"], fingerprints({**files, key: "second"}, self.sources)[1]["compile"])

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
                           ("lib/v2/libc.so", "native"), ("lib/arm64/system/Cocoa.tbd", "native"), ("tools/libLLVM-22.dll", "compile")):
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

    def test_linux_arm_libraries_without_a_linker_script(self):
        with TemporaryDirectory() as temp:
            build = Path(temp)
            args = ["-m", "aarch64linux", "-o", "probe", "-L" + str(build), "-dynamic-linker", "/lib/ld-linux-aarch64.so.1",
                    "sdk_probe.cpp.o", "libmkw_runtime.a", "libfastgen_support.a", "-lm", "-lc"]
            for name in ("libmkw_runtime.a", "libfastgen_support.a"):
                (build / name).touch()
            (build / "libm.so").write_bytes(b"\x7fELF\xff\xfe")
            (build / "libc.so").write_text("GROUP ( AS_NEEDED ( ) )", encoding="utf-8")
            (build / "sdk-link.json").write_text(json.dumps(args), encoding="utf-8")
            dest = build / "sdk"
            dest.mkdir()
            stage_link(build, dest, False)
            self.assertEqual((dest / "libm.so").read_bytes(), b"\x7fELF\xff\xfe")
            line = json.loads((dest / "link.json").read_text(encoding="utf-8"))["arguments"]
            self.assertIn("/lib/ld-linux-aarch64.so.1", line)

    def test_macos_options_keep_their_values(self):
        line = ["-platform_version", "macos", "12.0.0", "15.5", "-L", "a", "-Lb", "-lc++", "-lto_library", "x",
                "-weak_framework", "MetalFX", "-dynamic", "probe.o"]
        self.assertEqual(list(parse(line)), [
            ("-platform_version", ["macos", "12.0.0", "15.5"]), ("-L", ["a"]), ("-L", ["b"]), ("-l", ["c++"]),
            ("-lto_library", ["x"]), ("-weak_framework", ["MetalFX"]), ("-dynamic", []), ("", ["probe.o"])])

    @unittest.skipUnless(all(map(shutil.which, ("ld64.lld", "clang", "llvm-nm", "llvm-ar"))), "needs the tools of llvm")
    def test_macos_link_needs_no_apple_files(self):
        def library(name, symbols, version="1.2.3", extra=""):
            return (f"--- !tapi-tbd\ntbd-version: 4\ntargets: [ x86_64-macos, arm64-macos ]\ninstall-name: '{name}'\n"
                    f"current-version: {version}\n{extra}exports:\n  - targets: [ arm64-macos ]\n    {symbols}\n...\n")

        with TemporaryDirectory() as temp:
            build = Path(temp) / "path with spaces"
            root, tools, destination = build / "MacOSX.sdk", build / "tools", build / "sdk"
            frameworks = root / "System/Library/Frameworks"
            for folder in (root / "usr/lib", tools, destination / "games/ABC"):
                folder.mkdir(parents=True)
            (root / "usr/lib/libSystem.tbd").write_text(
                library("/usr/lib/libSystem.B.dylib", "symbols: [ dyld_stub_binder, _puts, _memcpy, _never_used ]"))
            (root / "usr/lib/libc++.tbd").write_text(
                library("/usr/lib/libc++.1.dylib", "symbols: [ ___cxa_throw ]\n    weak-symbols: [ __Znwm, __ZdlPv ]"))
            for name, symbols, extra in (
                ("Cocoa", "symbols: [ _NSUnused ]", "reexported-libraries:\n  - targets: [ arm64-macos ]\n    libraries: "
                 "[ '/System/Library/Frameworks/AppKit.framework/Versions/C/AppKit' ]\n"),
                ("AppKit", "objc-classes: [ NSWindow ]", ""), ("MetalFX", "objc-classes: [ MTLFXScaler ]", ""),
                ("CoreAudio", "symbols: [ _AudioStart ]", "")):
                inside = f"{name}.framework/Versions/{'C' if name == 'AppKit' else 'A'}"
                (frameworks / inside).mkdir(parents=True)
                for path in (frameworks / f"{name}.framework", frameworks / inside):
                    (path / f"{name}.tbd").write_text(library(f"/System/Library/Frameworks/{inside}/{name}", symbols, extra=extra))

            def compile_to(output, source):
                (build / "source.c").write_text(source)
                subprocess.run(["clang", "-target", "arm64-apple-macos12.0", "-O1", "-ffreestanding", "-c",
                                build / "source.c", "-o", output], check=True)

            def archive(output, source):
                compile_to(build / "member.o", source)
                subprocess.run(["llvm-ar", "rcs", output, build / "member.o"], check=True)

            compile_to(build / "sdk_probe.cpp.o", "int main(void) { return 0; }")
            archive(build / "libmkw_runtime.a", """
                extern int puts(const char*), guest(void), helper(void), builtin(void); extern void* _Znwm(unsigned long);
                extern char window __asm("_OBJC_CLASS_$_NSWindow"); void* windows[] = {&window};
                int main(void) { return puts(_Znwm(4)) + guest() + helper() + builtin(); }""")
            archive(build / "libfastgen_support.a", "int helper(void) { return 1; }")
            archive(tools / "libclang_rt.osx.a", "int builtin(void) { return 1; }")
            # only the archive of this game needs coreaudio
            archive(destination / "games/ABC/libmkw_runtime.a", "extern int AudioStart(void); int abc(void) { return AudioStart(); }")
            for tool in ("ld64.lld", "llvm-nm"):
                shutil.copy(shutil.which(tool), tools / tool)

            system = ["-syslibroot", str(root), "-framework", "Cocoa", "-weak_framework", "MetalFX", "-lc++", "-lSystem"]
            line = ["-demangle", "-no_deduplicate", "-search_paths_first", "-headerpad_max_install_names", "-dynamic",
                    "-mllvm", "-enable-linkonceodr-outlining", "-arch", "arm64", "-platform_version", "macos", "12.0.0", "15.5", "-o", "probe",
                    "sdk_probe.cpp.o", "libmkw_runtime.a", "libfastgen_support.a", "-framework", "CoreAudio", *system,
                    "/Applications/Xcode.app/lib/darwin/libclang_rt.osx.a"]
            (build / "sdk-link.json").write_text(json.dumps(line), encoding="utf-8")
            compile_to(build / "probe.o", "int main(void) { return 0; }")
            subprocess.run([tools / "ld64.lld", "-dynamic", "-arch", "arm64", "-platform_version", "macos", "12.0.0", "15.5",
                            "-o", build / "probe", build / "probe.o", *system], check=True)
            stage_macos_link(build, destination, tools, shutil.which("clang"))

            line = json.loads((destination / "link.json").read_text(encoding="utf-8"))["arguments"]
            self.assertNotIn(str(build), " ".join(line))
            self.assertFalse([part for part in line if part in ("-syslibroot", "-framework") or part.startswith("-l")])
            start = line.index("-force_load")
            self.assertEqual(line[start:start + 4], ["-force_load", "{cpu}/libmkw_runtime.a", "-force_load", "{game-runtime}"])
            self.assertEqual(line[line.index("{cpu}/system/MetalFX.tbd") - 1], "-weak_library")
            self.assertNotEqual(line[line.index("{cpu}/system/Cocoa.tbd") - 1], "-weak_library")
            stubs = "".join(path.read_text(encoding="utf-8") for path in (destination / "system").iterdir())
            for symbol in ("_puts", "__Znwm", "_OBJC_CLASS_$_NSWindow", "_AudioStart"):
                self.assertEqual(stubs.count(f"'{symbol}'"), 1)
            self.assertNotIn("used", stubs)
            self.assertNotIn("_guest", stubs)
            self.assertRegex((destination / "system/libc++.1.tbd").read_text(encoding="utf-8"), r"weak-symbols: *\[ '__Znwm' \]")

            # the same thing the builder does
            compile_to(build / "game.o", "int guest(void) { return 2; }")
            final = []
            for part in line:
                final.append({"{objects}": str(build / "game.o"), "{game-runtime}": str(destination / "games/ABC/libmkw_runtime.a")}.get(
                    part, part.replace("{cpu}", str(destination)).replace("{out}", str(build / "game")).replace("{map}", str(build / "map"))))
            subprocess.run([tools / "ld64.lld", *final], check=True)
            game = read_macho(build / "game")
            self.assertEqual(game["oldest"], (12, 0))
            self.assertEqual(game["imports"]["_puts"], "/usr/lib/libSystem.B.dylib")
            self.assertEqual(game["imports"]["_AudioStart"], "/System/Library/Frameworks/CoreAudio.framework/Versions/A/CoreAudio")
            self.assertNotIn(None, game["imports"].values())
