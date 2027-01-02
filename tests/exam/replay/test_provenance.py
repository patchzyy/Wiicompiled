import hashlib
import json
import struct
import tempfile
import unittest
from pathlib import Path

from compare import provenance


def sha(data):
    return hashlib.sha256(data).hexdigest()


class ProvenanceTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.builds = {}
        self.projects = {}
        self.disc = self.root / "disc"
        (self.disc / "sys").mkdir(parents=True)
        (self.disc / "sys/boot.bin").write_bytes(b"ABC123\x00\x01")
        (self.disc / "sys/main.dol").write_bytes(b"main")
        for index, name in enumerate(("reference", "clang", "fastgen")):
            folder = self.root / name
            project = self.projects[name] = folder / "projects/local"
            assets = project / "Assets"
            nested = "sub/" if index else ""
            (assets / nested).mkdir(parents=True)
            (assets / "main.dol").write_bytes(b"main")
            (assets / nested / "one.rel").write_bytes(b"module")
            manifest = f"rels:\n  - path: {nested}one.rel\n".encode()
            (project / "recomp.yml").write_bytes(manifest)
            mapping = b"80000000 Init\n80001000 Play\n"
            if not index:
                mapping = b"\xef\xbb\xbf 80001000 Play \r\n\r\n80000000 Init\r\n"
            (project / "MAP.txt").write_bytes(mapping)

            program = bytearray(257)
            struct.pack_into("<6s12xH12xQ14xHH", program, 0, b"\x7fELF\x02\x01", 62, 64, 56, 1)
            struct.pack_into("<IIQ16xQ", program, 64, 1, 5, 256, 1)
            program[256] = index
            (folder / "game").write_bytes(program)
            (folder / "link.map").write_text(f"{name}.o:(.text)\n")
            self.builds[name] = {"exe": f"{name}/game", "map": f"{name}/link.map", "objects": [f"{name}.o"]}
            if name != "fastgen":
                self.builds[name]["project"] = project if not index else project / "recomp.yml"
            if index:
                metadata = {"gameId": "ABC123", "revision": 1, "disc": 0, "dol": sha(b"main"),
                            "exeSha256": sha(program), "modules": sha(manifest), "project": None}
                (folder / "build.json").write_text(json.dumps(metadata))

    def check(self, **options):
        return provenance(self.builds, self.root.joinpath, disc=self.disc, **options)

    def test_original_without_build_record_and_relocated_modules(self):
        builds = self.check(candidate_project=self.projects["reference"])
        inputs = builds["reference"]["inputs"]
        self.assertEqual(inputs["module_count"], 2)
        self.assertEqual(inputs["map_lines"], 2)
        self.assertEqual(builds["clang"]["inputs"], inputs)
        self.assertEqual(builds["fastgen"]["inputs"], inputs)

    def test_stripped_and_instrumented_reference_keep_the_same_project(self):
        original = self.check()["reference"]
        path = self.root / "reference/game"
        path.write_bytes(path.read_bytes() + b"symbols")
        with_symbols = self.check()["reference"]
        self.assertNotEqual(original["exe"], with_symbols["exe"])
        self.assertEqual(original["code"], with_symbols["code"])
        path.write_bytes(path.read_bytes()[:256] + b"\x03")
        instrumented = self.check()["reference"]
        self.assertNotEqual(original["code"], instrumented["code"])
        self.assertEqual(original["inputs"], instrumented["inputs"])
        path.write_bytes((self.root / "clang/game").read_bytes() + b"symbols")
        with self.assertRaisesRegex(ValueError, "identical executable code"):
            self.check()

    def test_missing_original_or_empty_evidence(self):
        original = self.builds["reference"].pop("project")
        with self.assertRaisesRegex(ValueError, "reference.project"):
            self.check()
        self.builds["reference"]["project"] = original
        (original / "Assets/main.dol").write_bytes(b"")
        with self.assertRaisesRegex(ValueError, "empty main.dol"):
            self.check()
        (original / "MAP.txt").write_bytes(b" \r\n")
        with self.assertRaisesRegex(ValueError, "empty function map"):
            self.check()

    def test_renamed_duplicate_or_missing_functions(self):
        for name, project in self.projects.items():
            path = project / "MAP.txt"
            old = path.read_bytes()
            for changed in (old.replace(b"Init", b"Boot"), old + b"80000000 Init\n", b"80000000 Init\n"):
                with self.subTest(name=name, changed=changed), self.assertRaisesRegex(ValueError, "MAP.txt"):
                    path.write_bytes(changed)
                    self.check()
            path.write_bytes(old)

    def test_changed_or_extra_modules(self):
        assets = self.projects["reference"] / "Assets"
        (assets / "sub").mkdir()
        extra = assets / "sub/one.rel"
        extra.write_bytes(b"module")
        with self.assertRaisesRegex(ValueError, "modules"):
            self.check()
        extra.unlink()
        (assets / "one.rel").write_bytes(b"other")
        with self.assertRaisesRegex(ValueError, "modules"):
            self.check()
        (assets / "main.dol").write_bytes(b"other")
        with self.assertRaisesRegex(ValueError, "main.dol"):
            self.check()

    def test_wrong_disc(self):
        (self.disc / "sys/boot.bin").write_bytes(b"ABC123\x00\x02")
        with self.assertRaisesRegex(ValueError, "different revision"):
            self.check()
        (self.disc / "sys/boot.bin").write_bytes(b"ABC123\x00\x01")
        (self.disc / "sys/main.dol").write_bytes(b"other")
        with self.assertRaisesRegex(ValueError, "different dol"):
            self.check()

    def test_all_projects_matching_does_not_override_the_disc(self):
        for name in ("clang", "fastgen"):
            (self.root / name / "build.json").unlink()
        (self.disc / "sys/main.dol").write_bytes(b"other")
        with self.assertRaisesRegex(ValueError, "replay disc"):
            self.check()

    def test_stale_builder_pins(self):
        project = self.projects["clang"]
        record = self.root / "clang/build.json"
        metadata = json.loads(record.read_text())
        manifest = (project / "recomp.yml").read_bytes()
        metadata["project"] = sha(manifest + b"\0" + (project / "MAP.txt").read_bytes())
        record.write_text(json.dumps(metadata))
        (project / "recomp.yml").write_bytes(manifest.replace(b"\n", b"\r\n"))
        self.check()
        (project / "MAP.txt").write_bytes(b"80000000 New\n")
        with self.assertRaisesRegex(ValueError, "build.json project"):
            self.check()
        (project / "recomp.yml").write_bytes(b"rels: []")
        with self.assertRaisesRegex(ValueError, "recomp.yml"):
            self.check()

    def test_kept_and_exam_projects_are_independent_checks(self):
        other = self.root / "other"
        (other / "Assets").mkdir(parents=True)
        (other / "Assets/main.dol").write_bytes(b"main")
        (other / "MAP.txt").write_bytes(b"80000000 Init\n")
        with self.assertRaisesRegex(ValueError, "exam build"):
            self.check(candidate_project=other)
        self.builds["fastgen"]["project"] = self.projects["clang"]
        (self.projects["fastgen"] / "MAP.txt").write_bytes(b"80000000 Init\n")
        with self.assertRaisesRegex(ValueError, "kept project"):
            self.check()

    def test_clang_snapshot_detects_replaced_shared_projects(self):
        self.builds["clang"]["projectInputs"] = self.check()["clang"]["inputs"]
        for project in self.projects.values():
            (project / "MAP.txt").write_bytes(b"80000000 Other\n")
        with self.assertRaisesRegex(ValueError, "saved project inputs"):
            self.check()


if __name__ == "__main__":
    unittest.main()
