"""what is published has to be what was tested, with made-up sdks, installers and a made-up checkout."""
import copy
import hashlib
import json
import struct
import subprocess
import unittest
import zipfile
from pathlib import Path
from unittest import mock

import checks
import exam
import gates
import release
from common import Failed, NotRun, read_json, sha256, write_json
from test_exam import PLAN, Case

RIDS = tuple(PLAN["archives"])
COMMIT = "c" * 40


def digest(data):
    return hashlib.sha256(data).hexdigest()


def pack(path, files):
    with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED) as archive:
        for name, data in files.items():
            archive.writestr(name, data)


class Release(Case):
    def setUp(self):
        super().setUp()
        self.candidate, self.appimages = self.folder / "candidate", {}
        self.candidate.mkdir()
        # an appimage is unpacked by itself, so here it only says which sdk would come out
        patch = mock.patch.object(release, "execute", self.extract)
        patch.start()
        self.addCleanup(patch.stop)

    def extract(self, arguments, log, *more, cwd=None, **options):
        self.assertEqual(arguments[1:], ["--appimage-extract"])
        for name, data in {**self.appimages[Path(arguments[0]).read_bytes()], "../share/releases.json": b"[]"}.items():
            path = cwd / "squashfs-root/usr/sdk" / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(data)

    def sdk(self, rid, version="1.2.3", build="b", **info):
        """path -> content of everything in an sdk."""
        files = {f"tools/fastgen{gates.EXE}": f"fastgen {rid} {build}".encode(), "lib/v3/link.json": b"{}"}
        described = {"schema": 2, "version": version, "commit": COMMIT, "minWiiWizard": "1.0.0", "guestAbi": 3, "buildId": build,
                     "netplay": "n", "games": {"RMC": {"title": "Mario Kart Wii", "code": None}}, "rid": rid, "cpus": ["v3", "v2"],
                     "shared": {"runtime": f"runtime {rid}"}, "files": {name: digest(data) for name, data in files.items()}, **info}
        return {**files, "sdk.json": json.dumps(described).encode()}

    def installer(self, rid, sdk):
        """an installer that brings this sdk."""
        path = self.candidate / PLAN["installers"][rid]
        if rid == "win-x64":
            host, payload = b"MZ a setup", self.folder / "payload.zip"
            pack(payload, {"payload-manifest.json": b"{}", **{f"Sdk/{name}": data for name, data in sdk.items()}})
            zipped = payload.read_bytes()
            path.write_bytes(host + zipped + struct.pack("<8sqq", b"MKWCPAY1", len(host), len(zipped)))
        else:
            path.write_bytes(b"\x7fELF appimage %d" % len(self.appimages))
            self.appimages[path.read_bytes()] = sdk

    def describe(self):
        """what Write-SdkManifest.ps1 writes about the zips."""
        platforms = {}
        for rid, name in PLAN["archives"].items():
            with zipfile.ZipFile(self.candidate / name) as archive:
                info, size = json.loads(archive.read("sdk.json")), sum(member.file_size for member in archive.infolist())
            platforms[rid] = {"file": name, "size": (self.candidate / name).stat().st_size, "installedSize": size,
                              "sha256": sha256(self.candidate / name), "shared": info["shared"]}
        write_json(self.candidate / "sdk.json", {**{key: info[key] for key in release.COMMON}, "published": "today",
                                                 "platforms": platforms})

    def make(self, version="1.2.3", installers=True, **info):
        for rid, name in PLAN["archives"].items():
            sdk = self.sdk(rid, version, **info)
            pack(self.candidate / name, sdk)
            if installers:
                self.installer(rid, sdk)
        self.describe()

    def check(self):
        """all of it on one system, the way the gate does it on each."""
        files = exam.candidate_files(self.candidate)
        _, sdks = release.check_files(self.candidate, files, PLAN)
        found = {}
        for rid in RIDS:
            work = self.folder / f"work-{len(list(self.folder.glob('work-*')))}"
            work.mkdir()
            found[rid] = release.check_installer(self.candidate, files, PLAN, rid, sdks[rid], work)
        return found

    def refused(self, error, words):
        return self.assertRaisesRegex(error, words)

    def edit(self, change):
        manifest = read_json(self.candidate / "sdk.json")
        change(manifest)
        write_json(self.candidate / "sdk.json", manifest)


class Files(Release):
    def test_complete(self):
        self.make()
        found = self.check()
        for rid, name in PLAN["installers"].items():
            self.assertEqual((found[rid]["file"], found[rid]["sha256"]), (name, sha256(self.candidate / name)))

    def test_nightly_has_no_installers(self):
        self.make("1.2.3-nightly.4", installers=False)
        self.assertEqual(self.check(), {rid: None for rid in RIDS})
        self.installer("win-x64", self.sdk("win-x64", "1.2.3-nightly.4"))
        with self.refused(Failed, "don't belong"):
            self.check()

    def test_sdk_json_of_older_zips(self):
        # the same commit and build, packed once more
        for rid, name in PLAN["archives"].items():
            self.make()
            before = read_json(self.candidate / "sdk.json")
            pack(self.candidate / name, {**self.sdk(rid), "sdk.json": self.sdk(rid)["sdk.json"] + b"\n"})
            self.describe()
            self.assertNotEqual(before["platforms"][rid]["sha256"], read_json(self.candidate / "sdk.json")["platforms"][rid]["sha256"])
            write_json(self.candidate / "sdk.json", before)
            with self.subTest(rid), self.refused(Failed, f"describes another {name}.*sha256"):
                self.check()

    def test_every_value_of_a_platform(self):
        for rid in RIDS:
            for key, value in (("sha256", "0" * 64), ("size", 1), ("installedSize", 1), ("file", "other.zip"), ("shared", {}), ("more", 1)):
                self.make()
                self.edit(lambda manifest: manifest["platforms"][rid].update({key: value}))
                with self.subTest(f"{rid} {key}"), self.refused(Failed, f"describes another.*{key}"):
                    self.check()

    def test_swapped_platforms(self):
        first, second = RIDS

        def swap(manifest):
            platforms = manifest["platforms"]
            platforms[first], platforms[second] = platforms[second], platforms[first]
        self.make()
        self.edit(swap)
        with self.refused(Failed, "describes another"):
            self.check()
        # the files themselves, described as they are
        self.make()
        one, two = (self.candidate / PLAN["archives"][rid] for rid in RIDS)
        first_data, second_data = one.read_bytes(), two.read_bytes()
        one.write_bytes(second_data)
        two.write_bytes(first_data)
        self.describe()
        with self.refused(Failed, "is the sdk for"):
            self.check()

    def test_platforms(self):
        for change in (lambda m: m["platforms"].pop("linux-x64"), lambda m: m["platforms"].update({"osx-arm64": {}})):
            self.make()
            self.edit(change)
            with self.refused(Failed, "is for"):
                self.check()

    def test_zips_of_different_builds(self):
        for key, value in (("buildId", "older"), ("commit", "d" * 40), ("version", "1.2.2"), ("guestAbi", 2), ("games", {}),
                           ("netplay", None)):
            self.make()
            pack(self.candidate / PLAN["archives"]["win-x64"], self.sdk("win-x64", **{key: value}))
            self.describe()
            with self.subTest(key), self.refused(Failed, f"don't agree about {key}"):
                self.check()

    def test_other_files(self):
        self.make()
        for name in ("notes.txt", "WiiCompiled-SDK-osx-arm64.zip", "old/WiiCompiled-Setup.exe"):
            path = self.write(f"candidate/{name}", "more")
            with self.subTest(name), self.refused(Failed, "don't belong"):
                self.check()
            path.unlink()
        for name in ("sdk.json", *PLAN["archives"].values(), *PLAN["installers"].values()):
            self.make()
            (self.candidate / name).unlink()
            with self.subTest(name), self.assertRaises(NotRun):
                self.check()

    def test_zip_with_other_content(self):
        sdk = self.sdk("win-x64")
        listed = f"tools/fastgen{gates.EXE}"
        for change in ({**sdk, listed: b"changed"}, {**sdk, "more": b""}, {name: data for name, data in sdk.items() if name != listed}):
            self.make()
            pack(self.candidate / PLAN["archives"]["win-x64"], change)
            self.describe()
            with self.refused(Failed, "other files than its"):
                self.check()

    def test_damaged_zip(self):
        self.make()
        path = self.candidate / PLAN["archives"]["linux-x64"]
        path.write_bytes(path.read_bytes()[:-30])
        with self.refused(Failed, "is damaged"):
            self.check()


class Installers(Release):
    def test_another_sdk(self):
        generator = f"tools/fastgen{gates.EXE}"
        for rid in RIDS:
            good, other = self.sdk(rid), self.sdk(next(one for one in RIDS if one != rid))
            for name, sdk in (("an older one", self.sdk(rid, build="older")), ("one other file", {**good, generator: b"older"}),
                              ("a file more", {**good, "tools/clang": b""}), ("the other system's", other),
                              ("another description", {**good, "sdk.json": good["sdk.json"] + b"\n"}), ("none", {}),
                              ("a file less", {path: data for path, data in good.items() if path != generator})):
                self.make()
                self.installer(rid, sdk)
                with self.subTest(f"{rid} {name}"), self.refused(Failed, f"{PLAN['installers'][rid]} brings another sdk"):
                    self.check()

    def test_setup_without_a_payload(self):
        self.make()
        path = self.candidate / PLAN["installers"]["win-x64"]
        good = path.read_bytes()
        start, length = struct.unpack("<qq", good[-16:])
        for name, data in (("only the setup", good[:start]), ("nothing", b""), ("cut off", good[:-1]), ("something behind it", good + b"1"),
                           ("another length", good[:-8] + struct.pack("<q", length - 1)),
                           ("another start", good[:-16] + struct.pack("<qq", -1, length))):
            path.write_bytes(data)
            with self.subTest(name), self.refused(Failed, "has no payload"):
                self.check()
        path.write_bytes(good[:start] + b"\0" * length + good[-24:])
        with self.refused(Failed, "is damaged"):
            self.check()

    def test_file_twice(self):
        self.make()
        path, payload = self.candidate / PLAN["installers"]["win-x64"], self.folder / "twice.zip"
        with zipfile.ZipFile(payload, "w") as archive:
            archive.writestr("Sdk/a", b"1")
            archive.writestr("Sdk/b", b"2")
        # zipfile itself warns when it writes a name twice
        data = payload.read_bytes().replace(b"Sdk/b", b"Sdk/a")
        path.write_bytes(data + struct.pack("<8sqq", b"MKWCPAY1", 0, len(data)))
        with self.refused(Failed, "twice"):
            self.check()

    def test_links(self):
        self.make()
        with mock.patch.object(Path, "is_symlink", lambda path: path.name == "link.json"), self.refused(Failed, "is a link"):
            self.check()

    def test_appimage_is_unpacked_in_the_work_folder(self):
        self.make()
        self.check()
        work = [path for path in self.folder.glob("work-*") if any(path.iterdir())]
        self.assertEqual(work, [])


class Verify(Release):
    def reports(self, version="1.2.3"):
        files, installers = exam.candidate_files(self.candidate), self.check()
        sdk = {"version": version, "commit": COMMIT, "buildId": "b"}
        result = []
        for target in PLAN["targets"]:
            rid, cpu = target.split("/")
            result.append((target, {"rid": rid, "cpu": cpu, "commit": COMMIT, "sdk": dict(sdk), "candidate": files, "gates": [
                {"gate": "release", "subject": "", "status": "pass", "numbers": {"files": 2, "installer": copy.copy(installers[rid])}},
                {"gate": "races", "subject": "", "status": "pass"}]}))
        return result

    def verify(self, reports):
        release.verify(self.candidate, exam.candidate_files(self.candidate), PLAN, reports)

    def test_complete(self):
        self.make()
        self.verify(self.reports())
        for name in PLAN["installers"].values():
            (self.candidate / name).unlink()
        self.make("1.2.3-nightly.4", installers=False)
        self.verify(self.reports("1.2.3-nightly.4"))

    def test_reports_about_something_else(self):
        self.make()
        for target in range(len(PLAN["targets"])):
            for name, change in (
                    ("version", lambda r: r["sdk"].update(version="1.2.2")), ("build", lambda r: r["sdk"].update(buildId="older")),
                    ("sdk commit", lambda r: r["sdk"].update(commit="d" * 40)), ("commit", lambda r: r.update(commit="d" * 40)),
                    ("no installer", lambda r: r["gates"][0]["numbers"].update(installer=None)),
                    ("no numbers", lambda r: r["gates"][0].pop("numbers")),
                    ("older installer", lambda r: r["gates"][0]["numbers"]["installer"].update(sha256="0")),
                    ("installer of another sdk", lambda r: r["gates"][0]["numbers"]["installer"].update(sdk_json_sha256="0")),
                    ("never looked", lambda r: r["gates"].pop(0))):
                reports = self.reports()
                change(reports[target][1])
                with self.subTest(f"{PLAN['targets'][target]} {name}"), self.assertRaises(Failed):
                    self.verify(reports)

    def test_files_are_looked_at_again(self):
        self.make()
        reports = self.reports()
        self.edit(lambda manifest: manifest["platforms"]["linux-x64"].update(size=1))
        with self.refused(Failed, "describes another"):
            self.verify(reports)
        # reports that say the right thing about a wrong setup
        self.describe()
        self.installer("win-x64", self.sdk("win-x64", build="older"))
        for _, report in reports:
            if report["rid"] == "win-x64":
                report["gates"][0]["numbers"]["installer"]["sha256"] = sha256(self.candidate / PLAN["installers"]["win-x64"])
        with self.refused(Failed, "brings another sdk"):
            self.verify(reports)

    def test_publishing_asks_for_all_of_it(self):
        self.make()
        arguments = ["verify", "--candidate", str(self.candidate)]
        for target, report in self.reports():
            path = self.folder / f"{target.replace('/', '-')}.json"
            write_json(path, report)
            arguments += ["--report", str(path)]
        with mock.patch.object(exam, "verify_reports") as rows, mock.patch.object(exam, "confirm") as confirm:
            self.assertEqual(self.quiet(exam.main, arguments), 0)
            rows.assert_called_once()
            # every report against the files of its own system
            self.assertEqual([call.args[1:] for call in confirm.call_args_list], [
                (report, release.read_sdk(self.candidate / PLAN["archives"][report["rid"]]).files) for _, report in self.reports()])
            confirm.side_effect = Failed("another fastgen")
            self.assertEqual(self.quiet(exam.main, arguments), 1)
            confirm.side_effect = None
            self.edit(lambda manifest: manifest["platforms"]["win-x64"].update(sha256="0" * 64))
            self.assertEqual(self.quiet(exam.main, arguments), 1)


class Run(Release):
    """a whole run with only the release gate, and one more that changes something while it runs."""

    def git(self, *arguments):
        settings = ("user.name=exam", "user.email=exam@localhost", "commit.gpgsign=false", "core.hooksPath=none")
        return subprocess.run(["git", "-C", str(self.repo), *(word for one in settings for word in ("-c", one)), *arguments],
                              check=True, capture_output=True, text=True).stdout

    def setUp(self):
        super().setUp()
        self.repo = self.folder / "checkout"
        self.source = self.write("checkout/runtime/memory.h", "original\n")
        self.git("init", "-q")
        self.git("add", ".")
        self.git("commit", "-q", "-m", "made up")
        self.make(commit=self.git("rev-parse", "HEAD").strip())
        self.unpacked = self.folder / "sdk"
        with zipfile.ZipFile(self.candidate / PLAN["archives"][gates.RID]) as archive:
            archive.extractall(self.unpacked)

    def run_exam(self, change=lambda: None):
        class Change(gates.Gate):
            def broken(self):
                raise Failed("as it should")

            def check(self, subject):
                change()
                return {"changed": 1}

            def confirm(self, subject, numbers):
                checks.counts(numbers["changed"])
        out = self.folder / f"out-{len(list(self.folder.glob('out-*')))}"
        plan = self.write("plan.json", json.dumps({**PLAN, "gates": [{"name": "release"}, {"name": "change"}]}))
        config = self.write("config.json", "{}")
        with mock.patch.object(exam, "PLAN", plan), mock.patch.object(exam, "REPO", self.repo), \
                mock.patch.dict(exam.GATES, {"change": Change}):
            code = self.quiet(exam.main, ["run", "--config", str(config), "--candidate", str(self.candidate), "--sdk", str(self.unpacked),
                                          "--cpu", "v3", "--out", str(out)])
        return code, read_json(out / "report.json")

    def test_nothing_changes(self):
        code, report = self.run_exam()
        self.assertEqual((code, report["status"], report["changed_checkout"]), (0, "pass", False), report)
        self.assertEqual(report["gates"][0]["numbers"]["installer"]["file"], PLAN["installers"][gates.RID])

    def test_sources_change(self):
        code, report = self.run_exam(lambda: self.source.write_text("edited\n"))
        self.assertEqual((code, report["status"], report["changed_checkout"]), (1, "fail", True))
        self.assertIn("checkout changed", report["reason"])

    def test_a_new_source(self):
        code, report = self.run_exam(lambda: self.write("checkout/runtime/more.h"))
        self.assertEqual((code, report["status"], report["changed_checkout"]), (1, "fail", True))

    def test_another_commit(self):
        def change():
            self.source.write_text("edited\n")
            self.git("commit", "-q", "-a", "-m", "another")
        code, report = self.run_exam(change)
        self.assertEqual((code, report["status"]), (1, "fail"))
        self.assertIn("checkout changed", report["reason"])

    def test_sdk_changes(self):
        link = self.unpacked / "lib/v3/link.json"
        for change in (lambda: link.write_text("{ }"), lambda: self.write("sdk/tools/more"),
                       lambda: (self.unpacked / "sdk.json").write_text("{}")):
            code, report = self.run_exam(change)
            self.assertEqual((code, report["status"]), (1, "fail"))
            self.assertEqual([row["status"] for row in report["gates"]], ["pass", "pass"])
            with zipfile.ZipFile(self.candidate / PLAN["archives"][gates.RID]) as archive:
                archive.extractall(self.unpacked)
            (self.unpacked / "tools/more").unlink(missing_ok=True)

    def test_candidate_changes(self):
        code, report = self.run_exam(lambda: self.edit(lambda manifest: manifest.update(published="tomorrow")))
        self.assertEqual((code, report["status"]), (1, "fail"))
        self.assertIn("candidate or the exam", report["reason"])

    def test_checkout_that_was_never_clean(self):
        self.source.write_text("edited\n")
        code, report = self.run_exam()
        self.assertEqual((code, report["status"], report["changed_checkout"]), (2, "not_run", True))

    def test_sdk_of_another_commit(self):
        self.source.write_text("edited\n")
        self.git("commit", "-q", "-a", "-m", "another")
        code, report = self.run_exam()
        self.assertEqual((code, report["status"]), (2, "not_run"))
        self.assertIn("clean checkout", report["reason"])

    def test_older_installer(self):
        self.installer(gates.RID, self.sdk(gates.RID, build="older"))
        code, report = self.run_exam()
        self.assertEqual((code, report["gates"][0]["status"]), (1, "fail"))


if __name__ == "__main__":
    unittest.main()
