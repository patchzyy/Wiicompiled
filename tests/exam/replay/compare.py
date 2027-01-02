"""Evidence from linked code, every virtual frame and the final saved files."""

import hashlib
import json
import re
import struct
from pathlib import Path

from measure import NotRun, require


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def code_hash(path):
    # timestamps, resources and build records do not prove different machine code.
    with path.open("rb") as exe:
        def read(offset, fmt):
            exe.seek(offset)
            return struct.unpack(fmt, exe.read(struct.calcsize(fmt)))

        sections = []
        if exe.read(2) == b"MZ":
            pe, = read(60, "<I")
            sig, arch, count, extra = read(pe, "<4sHH12xH")
            require((sig, arch) == (b"PE\0\0", 0x8664), "expected x64 PE")
            for i in range(count):
                size, offset, flags = read(pe + 24 + extra + i * 40 + 16, "<II12xI")
                if flags & 0x20000000 and size:
                    sections.append((offset, size))
        else:
            magic, arch, table, stride, count = read(0, "<6s12xH12xQ14xHH")
            require((magic, arch) == (b"\x7fELF\x02\x01", 62) and stride == 56, "expected x64 ELF")
            for i in range(count):
                kind, flags, offset, size = read(table + stride * i, "<IIQ16xQ")
                if kind == 1 and flags & 1 and size:
                    sections.append((offset, size))
        require(sections, "missing executable code")
        code = hashlib.sha256()
        for offset, size in sections:
            require(size <= path.stat().st_size - offset, "truncated executable")
            exe.seek(offset)
            code.update(exe.read(size))
        return code.hexdigest()


def linked_objects(path):
    # lld ELF and MinGW maps associate input sections with object paths.
    objects = set()
    with path.open(encoding="utf-8", errors="replace") as stream:
        for line in stream:
            if ".text" in line:
                objects.update(re.findall(r"([^\\/\s():]+\.o(?:bj)?):\(\.text[^)]*\)", line))
    return objects


def text_hash(text):
    return hashlib.sha256(text.encode("utf-8")).hexdigest()


def project_inputs(path, metadata):
    if path.is_file():
        require(path.name.lower() == "recomp.yml", f"expected a project folder or recomp.yml: {path}")
        path = path.parent
    mapping = (path / "MAP.txt").read_text(encoding="utf-8-sig")
    lines = sorted(line for line in map(str.strip, mapping.splitlines()) if line)
    require(lines, f"empty function map in {path}")
    assets = path / "Assets"
    main = assets / "main.dol"
    require(main.stat().st_size, f"empty main.dol in {path}")
    # keep repeated names and repeated map entries, even when folders or line order change.
    dol = digest(main)
    modules = sorted((file.name, dol if file == main else digest(file))
                     for file in assets.rglob("*") if file.is_file())
    if not metadata.get("mod") and "dol" in metadata:
        require(metadata["dol"] == dol, f"{main} differs from build.json")

    replaced = path / "replaced-code.txt"
    replacements = replaced.read_text(encoding="utf-8-sig") if replaced.exists() else ""
    # the builder pins each project's own files. manifest paths can differ across builds.
    if "modules" in metadata or metadata.get("project") is not None:
        manifest = (path / "recomp.yml").read_text(encoding="utf-8-sig")
        if "modules" in metadata:
            require(metadata["modules"] == text_hash(manifest), f"{path}/recomp.yml differs from build.json")
        if metadata.get("project") is not None:
            files = [manifest, mapping]
            if replaced.exists():
                files.append(replacements)
            require(metadata["project"] == text_hash("\0".join(files)), f"{path} differs from build.json project")
    return {"dol": dol, "modules": text_hash(json.dumps(modules)), "module_count": len(modules),
            "function_map": text_hash("\n".join(lines)), "map_lines": len(lines),
            "replaced_code": text_hash(replacements)}


def same_inputs(name, actual, source, expected):
    for field, label in (("dol", "main.dol"), ("modules", "modules"), ("function_map", "MAP.txt"),
                         ("replaced_code", "replaced-code.txt")):
        require(actual[field] == expected[field], f"{name} and {source} differ in {label}")


def disc_identity(root):
    if not (root / "sys").is_dir():
        root = root / "DATA"
    with (root / "sys/boot.bin").open("rb") as stream:
        header = stream.read(8)
    require(len(header) == 8, "incomplete disc header")
    return {"gameId": header[:6].decode("ascii"), "disc": header[6], "revision": header[7],
            "dol": digest(root / "sys/main.dol")}


def provenance(builds, resolve, *, disc=None, candidate_project=None):
    evidence, expected, linked = {}, {}, {}
    identity = disc_identity(disc) if disc is not None else {}
    for name, build in builds.items():
        exe, link_map = resolve(build["exe"]), resolve(build["map"])
        objects = build["objects"]
        if isinstance(objects, str):
            objects = resolve(objects).read_text(encoding="utf-8-sig").splitlines()
        require(isinstance(objects, list) and objects, f"{name}: need translated object names")
        expected[name] = {Path(obj).name for obj in objects}
        linked[name] = linked_objects(link_map)
        missing = expected[name] - linked[name]
        require(not missing, f"{name} missing translated objects: {sorted(missing)[:5]}")
        evidence[name] = {"exe": digest(exe), "code": code_hash(exe), "map": digest(link_map),
                          "objects": len(expected[name])}
        record = exe.parent / "build.json"
        metadata = {}
        if record.is_file():
            metadata = json.loads(record.read_text(encoding="utf-8-sig"))
            evidence[name]["build"] = digest(record)
            require(metadata.get("exeSha256", evidence[name]["exe"]) == evidence[name]["exe"],
                    f"{name} executable does not match build.json")
            mod = metadata.get("mod")
            require(identity.setdefault("mod", bool(mod)) == bool(mod), f"{name} mod selection differs")
            if mod:
                pack_file = exe.parent / "inputs" / "pack.json"
                evidence[name]["pack"] = digest(pack_file)
                pack = json.loads(pack_file.read_text(encoding="utf-8-sig"))
                for field in ("code", "content"):
                    require(mod.get(field, pack[field]) == pack[field], f"{name} pack {field} changed")
                    require(identity.setdefault("mod." + field, pack[field]) == pack[field],
                            f"{name} has different mod {field}")
                if "payload" in mod:
                    require(identity.setdefault("payload", mod["payload"]) == mod["payload"],
                            f"{name} has a different payload")
            for field in ("gameId", "disc", "revision", "dol", "rid", "cpu"):
                if field in metadata:
                    require(identity.setdefault(field, metadata[field]) == metadata[field],
                            f"{name} has a different {field}")
        kept = link_map.parent / "projects/local"
        if build.get("project"):
            project = resolve(build["project"])
        else:
            require(name == "fastgen" and kept.is_dir(), f"need {name}.project from the original build")
            project = kept
        inputs = evidence[name]["inputs"] = project_inputs(project, metadata)
        if "projectInputs" in build:
            same_inputs(name, inputs, "saved project inputs", build["projectInputs"])
        if name == "fastgen" and kept.is_dir() and project not in (kept, kept / "recomp.yml"):
            same_inputs(name, inputs, "kept project", project_inputs(kept, {}))
    for name in ("clang", "fastgen"):
        same_inputs(name, evidence[name]["inputs"], "reference", evidence["reference"]["inputs"])
    if candidate_project is not None:
        same_inputs("fastgen", evidence["fastgen"]["inputs"], "exam build", project_inputs(candidate_project, {}))
    if disc is not None and not identity.get("mod"):
        require(evidence["fastgen"]["inputs"]["dol"] == identity["dol"], "main.dol differs from replay disc")
    require(len({item["code"] for item in evidence.values()}) == len(builds),
            "two variants have identical executable code")
    for name in ("reference", "clang"):
        require(not (linked["fastgen"] & expected[name] or linked[name] & expected["fastgen"]),
                f"mixed or ambiguous {name} and fastgen object names")
    return evidence


def tree(root):
    require(root.is_dir(), f"missing {root.name}")
    result = {}
    for path in sorted(root.rglob("*")):
        require(not path.is_symlink(), f"symlink in {root.name}")
        name = path.relative_to(root).as_posix()
        result[name] = digest(path) if path.is_file() else "directory"
    return result


def header(stream, frames):
    magic, size, count = struct.unpack("<8sII", stream.read(16))
    # 24 MiB MEM1, 2 MiB Kamek overlay and the whole 128 MiB MEM2 mapping.
    require(magic == b"WCSTATE1" and count == 154, "invalid replay memory header")
    addresses = struct.unpack(f"<{count}I", stream.read(4 * count))
    expected = [0x80000000 + (i << 20) for i in range(26)]
    expected.extend(0x90000000 + (i << 20) for i in range(128))
    require(sorted(addresses) == expected, "missing or duplicate guest memory chunks")
    layout = struct.Struct(f"<6Q2I{count}Q")
    # the last row shows what the inputs of the last frame did.
    require(size == layout.size and Path(stream.name).stat().st_size == stream.tell() + (frames + 1) * size,
            "truncated or extra virtual frames")
    return layout, addresses


def compare(left, right, frames, exceptions=()):
    # only frozen-reference comparisons may supply exact, independently verified differences.
    allowed = {}
    for entry in exceptions:
        require(entry["verified"] in ("Wii", "Dolphin") and entry["reason"].strip(),
                "expected a verified reference difference")
        allowed[entry["field"], entry["old"], entry["new"]] = entry["reason"]

    def check(field, old, new):
        if old != new and allowed.pop((field, old, new), None) is None:
            raise ValueError(f"{field}: {old} != {new}")

    with (left / "state.bin").open("rb") as a, (right / "state.bin").open("rb") as b:
        layout, addresses = header(a, frames)
        require(header(b, frames)[1] == addresses, "changed guest memory layout")
        fields = ["frame", "ticks", "threads", "draws", "audio", "save", "switch_count", "draw_count"]
        fields.extend(f"memory.{address:08x}" for address in addresses)
        for frame in range(frames + 1):
            x, y = a.read(layout.size), b.read(layout.size)
            require(struct.unpack_from("<Q", x)[0] == struct.unpack_from("<Q", y)[0] == frame,
                    f"missing or out-of-order state at {frame}")
            if x != y:
                for field, old, new in zip(fields, layout.unpack(x), layout.unpack(y)):
                    if old != new:
                        check(f"{frame}.{field}", old, new)
    for folder in ("NAND", "save"):
        if folder == "save" and not any((root / folder).exists() for root in (left, right)):
            continue
        x, y = tree(left / folder), tree(right / folder)
        for name in sorted(x.keys() | y.keys()):
            check(f"{folder}/{name}", x.get(name), y.get(name))
    require(not allowed, "unused reference differences")


def equality(run, frames, exceptions, report):
    try:
        baseline = run("clang")
        compare(baseline, run("clang"), frames)
    except (ValueError, OSError, struct.error) as error:
        raise NotRun(f"clang control failed: {error}") from error
    report["clang_repeat"] = True
    compare(run("reference"), baseline, frames, exceptions)
    report["reference_differences"] = len(exceptions)
    compare(baseline, run("fastgen"), frames)
    report["equal_frames"] = frames
