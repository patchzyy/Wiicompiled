"""Exercise a stable version bump in the disposable CI checkout."""

import json
import os
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory
import zipfile

from package_sdk import CPUS, LAUNCHER, RID, WINDOWS


def read_info(package):
    with zipfile.ZipFile(package) as archive:
        return json.loads(archive.read("sdk.json"))


def check_versions(first, second):
    if first["version"] == second["version"]:
        raise ValueError("the second package did not pick up the version change")
    for key in ("sourceHashes", "shared", "netplay", "games"):
        if first[key] != second[key]:
            paths = sorted(set(first["files"]) | set(second["files"]))
            changed = [path for path in paths if first["files"].get(path) != second["files"].get(path)]
            raise ValueError(f"version-only change affected {key}: {first[key]} != {second[key]}, changed files: {changed}")
    for tool in ("tools/translator", "tools/wiicompiled-build"):
        name = tool + (".exe" if WINDOWS else "")
        if first["files"][name] != second["files"][name]:
            raise ValueError(f"version-only change altered {name}")


def check_link_timestamps(build):
    for cpu in CPUS:
        root = build / cpu
        targets = [Path(line) for line in (root / "sdk-dlls.txt").read_text(encoding="utf-8").splitlines()
                   if line and Path(line).is_relative_to(root)]
        if not any(path.name == "SDL3.dll" for path in targets):
            raise ValueError(f"missing local SDL3.dll for {cpu}")
        if cpu == "v2":
            targets.append(root / "fastgen/fastgen.exe")
        for path in targets:
            with path.open("rb") as stream:
                stream.seek(0x3C)
                stream.seek(int.from_bytes(stream.read(4), "little"))
                header = stream.read(12)
                if header[:4] != b"PE\0\0" or header[8:] != bytes(4):
                    raise ValueError(f"expected a PE without a link timestamp: {path}")


def main(package):
    first = read_info(package)
    props = LAUNCHER / "Directory.Build.props"
    original = props.read_bytes()
    # exercise the inherited MSBuild property as well as the SDK version option
    pinned = "123.4.5" if b"<Version>123.4.5</Version>" not in original else "123.4.6"
    version = pinned + "-nightly.1"
    updated = re.sub(rb"<Version>[^<]+</Version>", f"<Version>{pinned}</Version>".encode(), original)
    if updated == original:
        raise ValueError("could not change the pinned version")
    if WINDOWS:
        check_link_timestamps(LAUNCHER / "artifacts/sdk-build" / RID)
    with TemporaryDirectory(dir=os.environ["RUNNER_TEMP"]) as temp:
        output = Path(temp) / package.name
        stage = Path(temp) / "stage"
        if WINDOWS:
            command = ["pwsh", "-NoProfile", "-File", LAUNCHER / "Package-Sdk.ps1", "-Version", version,
                       "-StageDirectory", stage, "-OutputPath", output, "-Parallel", "4"]
        else:
            command = ["bash", LAUNCHER / "package-sdk.sh", RID, "--version", version,
                       "--stage-dir", stage, "--output-dir", temp, "--parallel", "4"]
        try:
            props.write_bytes(updated)
            subprocess.run(command, check=True)
        finally:
            props.write_bytes(original)
        second = read_info(output)
        if second["version"] != version:
            raise ValueError("the SDK version option was ignored")
        check_versions(first, second)


if __name__ == "__main__":
    main(Path(sys.argv[1]))
