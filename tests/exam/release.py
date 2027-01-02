"""the files of one release belong together: sdk.json describes exactly these zips, and the installers bring the same sdks."""
import contextlib
import hashlib
import io
import json
import re
import shutil
import struct
import zipfile
import zlib
from dataclasses import dataclass

from common import Failed, execute, need, read_json, sha256

MANIFEST = "sdk.json"
# Write-SdkManifest.ps1 takes these from the zips, which have to agree about them
COMMON = ("schema", "version", "commit", "minWiiWizard", "guestAbi", "buildId", "netplay", "games")
NIGHTLY = re.compile(r"\d+\.\d+\.\d+-nightly\.\d+")
# PayloadArchive.cs: where the zip behind the setup starts, and its length
FOOTER, MAGIC = struct.Struct("<8sqq"), b"MKWCPAY1"


@dataclass(frozen=True)
class Sdk:
    info: dict
    files: dict     # path -> sha256, without sdk.json
    manifest: str   # sha256 of sdk.json
    size: int       # unpacked


class Slice(io.RawIOBase):
    """a part of a file that reads like a file of its own."""

    def __init__(self, stream, start, length):
        self.stream, self.start, self.length, self.at = stream, start, length, 0

    def readable(self):
        return True

    def seekable(self):
        return True

    def seek(self, offset, whence=io.SEEK_SET):
        self.at = max(0, offset + {io.SEEK_SET: 0, io.SEEK_CUR: self.at, io.SEEK_END: self.length}[whence])
        return self.at

    def readinto(self, buffer):
        self.stream.seek(self.start + self.at)
        data = self.stream.read(max(0, min(len(buffer), self.length - self.at)))
        buffer[:len(data)] = data
        self.at += len(data)
        return len(data)


@contextlib.contextmanager
def readable(name):
    """a damaged file is a wrong file."""
    try:
        yield
    except (zipfile.BadZipFile, zlib.error, EOFError, NotImplementedError, UnicodeDecodeError, json.JSONDecodeError) as error:
        raise Failed(f"{name} is damaged: {error}") from error


def zipped(archive, name, prefix=""):
    """path -> sha256 of the files below prefix."""
    found = {}
    for member in archive.infolist():
        path = member.filename.replace("\\", "/")
        if member.is_dir() or not path.startswith(prefix):
            continue
        path = path.removeprefix(prefix)
        if path in found:
            raise Failed(f"{path} is in {name} twice")
        with archive.open(member) as stream:
            found[path] = hashlib.file_digest(stream, "sha256").hexdigest()
    return found


def read_sdk(path):
    with readable(path.name), zipfile.ZipFile(path) as archive:
        files = zipped(archive, path.name)
        if MANIFEST not in files:
            raise Failed(f"no {MANIFEST} in {path.name}")
        info = json.loads(archive.read(MANIFEST).decode("utf-8-sig"))
        size = sum(member.file_size for member in archive.infolist())
    if not isinstance(info, dict):
        raise Failed(f"{MANIFEST} in {path.name} is not a json object")
    return Sdk(info, {name: hash for name, hash in files.items() if name != MANIFEST}, files[MANIFEST], size)


def expected_files(version, plan):
    """nightlies are for WiiWizard, which needs no installer."""
    installers = [] if NIGHTLY.fullmatch(version) else plan["installers"].values()
    return {MANIFEST, *plan["archives"].values(), *installers}


def check_files(folder, files, plan):
    """files: path -> sha256 of everything in folder. returns what sdk.json says, and the sdk of every system."""
    need(MANIFEST in files, f"the candidate has no {MANIFEST}, see Launcher/Write-SdkManifest.ps1")
    manifest = read_json(folder / MANIFEST)
    need(isinstance(manifest.get("version"), str) and isinstance(manifest.get("platforms"), dict), f"{MANIFEST} is not of a release")
    expected = expected_files(manifest["version"], plan)
    extra, missing = sorted(files.keys() - expected), sorted(expected - files.keys())
    if extra:
        raise Failed(f"files that don't belong in the release: {extra[:5]}")
    need(not missing, f"the candidate is not complete: {missing}")
    if manifest["platforms"].keys() != plan["archives"].keys():
        raise Failed(f"{MANIFEST} is for {sorted(manifest['platforms'])}")

    sdks = {}
    for rid, name in plan["archives"].items():
        sdk = sdks[rid] = read_sdk(folder / name)
        if sdk.info.get("rid") != rid:
            raise Failed(f"{name} is the sdk for {sdk.info.get('rid')}")
        if sdk.info.get("files") != sdk.files:
            raise Failed(f"{name} has other files than its {MANIFEST} lists")
        said = manifest["platforms"][rid]
        true = {"file": name, "size": (folder / name).stat().st_size, "installedSize": sdk.size, "sha256": files[name],
                "shared": sdk.info.get("shared")}
        if said != true:
            wrong = sorted(key for key in said.keys() | true.keys() if said.get(key) != true.get(key))
            raise Failed(f"{MANIFEST} describes another {name}: {wrong}")
        for key in COMMON:
            if sdk.info.get(key) is None or sdk.info[key] != manifest.get(key):
                raise Failed(f"{MANIFEST} and {name} don't agree about {key}")
    return manifest, sdks


def windows_payload(path):
    """the sdk inside the setup, on any system."""
    with open(path, "rb") as stream, readable(path.name):
        end = stream.seek(0, io.SEEK_END) - FOOTER.size
        if end < 0:
            raise Failed(f"{path.name} has no payload")
        stream.seek(end)
        magic, start, length = FOOTER.unpack(stream.read())
        if magic != MAGIC or start < 0 or length <= 0 or start + length != end:
            raise Failed(f"{path.name} has no payload")
        with zipfile.ZipFile(io.BufferedReader(Slice(stream, start, length), 1 << 16)) as archive:
            return zipped(archive, path.name, "Sdk/")


def linux_payload(path, folder):
    """the sdk inside the appimage. only linux can unpack it, and no fuse is needed for that."""
    # a downloaded one can't be started
    program = folder / path.name
    shutil.copyfile(path, program)
    program.chmod(0o755)
    execute([program, "--appimage-extract"], folder / "extract.log", cwd=folder)
    unpacked = folder / "squashfs-root"
    need(unpacked.is_dir(), f"{path.name} unpacked nothing")
    sdk, found = unpacked / "usr/sdk", {}
    for file in sorted(sdk.rglob("*")):
        name = file.relative_to(sdk).as_posix()
        if file.is_symlink():
            raise Failed(f"{name} in {path.name} is a link")
        if file.is_file():
            found[name] = sha256(file)
    shutil.rmtree(unpacked)
    program.unlink()
    return found


def same_sdk(name, found, sdk):
    """found: path -> sha256 of the sdk an installer brings."""
    expected = {**sdk.files, MANIFEST: sdk.manifest}
    wrong = sorted(path for path in expected.keys() | found.keys() if expected.get(path) != found.get(path))
    if wrong:
        raise Failed(f"{name} brings another sdk than the release: {len(wrong)} files, {wrong[:5]}")


def check_installer(folder, files, plan, rid, sdk, work):
    """returns what a report says about it, None when this release has none. work is an empty folder."""
    name = plan["installers"][rid]
    if name not in files:
        return None
    same_sdk(name, windows_payload(folder / name) if rid == "win-x64" else linux_payload(folder / name, work), sdk)
    return {"file": name, "sha256": files[name], "sdk_json_sha256": sdk.manifest}


def verify(folder, files, plan, reports):
    """everything that can be seen without the systems themselves. an appimage was unpacked by the exam on linux.
    returns the sdk of every system."""
    manifest, sdks = check_files(folder, files, plan)
    for name, report in reports:
        tested = {key: manifest.get(key) for key in ("version", "commit", "buildId")}
        if report.get("sdk") != tested or report.get("commit") != manifest.get("commit"):
            raise Failed(f"{name} is about another sdk than {MANIFEST}")
        installer = plan["installers"][report["rid"]]
        expected = {"file": installer, "sha256": files[installer],
                    "sdk_json_sha256": sdks[report["rid"]].manifest} if installer in files else None
        rows = [row for row in report["gates"] if row["gate"] == "release"]
        if [(row.get("numbers") or {}).get("installer") for row in rows] != [expected]:
            raise Failed(f"{name} doesn't say that {installer} brings the tested sdk")
    windows = plan["installers"]["win-x64"]
    if windows in files:
        same_sdk(windows, windows_payload(folder / windows), sdks["win-x64"])
    return sdks
