"""what the exam reads from programs and libraries itself: their code, where it is loaded and what a .net program carries."""
import hashlib
import struct
from dataclasses import dataclass

from common import need

BUNDLE = hashlib.sha256(b".net core bundle").digest()
MANAGED = {1, 3, 4, 5}    # assemblies, the two json files and symbols


@dataclass(frozen=True)
class Code:
    base: int     # what a disassembler adds to every address
    sha256: str   # of the executable sections only, a .net program's payload stands behind them


def _pe(data):
    start = struct.unpack_from("<I", data, 0x3C)[0]
    need(data[start:start + 4] == b"PE\0\0", "not a windows program")
    count, optional = struct.unpack_from("<H", data, start + 6)[0], struct.unpack_from("<H", data, start + 20)[0]
    need(struct.unpack_from("<H", data, start + 24)[0] == 0x20B, "not a 64 bit program")
    sections = []
    for at in range(start + 24 + optional, start + 24 + optional + 40 * count, 40):
        size, address, stored, offset = struct.unpack_from("<4I", data, at + 8)
        if struct.unpack_from("<I", data, at + 36)[0] & 0x20000000:
            sections.append((address, data[offset:offset + min(size, stored)]))
    return struct.unpack_from("<Q", data, start + 24 + 24)[0], sections


def _elf(data):
    need(data[4:6] == b"\x02\x01", "not a 64 bit program")
    table, (width, count) = struct.unpack_from("<Q", data, 0x28)[0], struct.unpack_from("<HH", data, 0x3A)
    sections = []
    for at in range(table, table + width * count, width):
        kind, flags, address, offset, size = struct.unpack_from("<IQQQQ", data, at + 4)
        if flags & 4 and kind != 8:
            sections.append((address, data[offset:offset + size]))
    return 0, sections


def code(path):
    data = path.read_bytes()
    base, sections = _elf(data) if data[:4] == b"\x7fELF" else _pe(data)
    need(sections, f"{path.name} has no code")
    digest = hashlib.sha256()
    for address, content in sections:
        digest.update(struct.pack("<QQ", address, len(content)) + content)
    return Code(base, digest.hexdigest())


def shared_library(path):
    with open(path, "rb") as stream:
        start = stream.read(18)
    return start[:4] == b"\x7fELF" and struct.unpack_from("<H", start, 16)[0] == 3


def native_files(path):
    """files inside a single file .net program that hold code a disassembler of the program doesn't show."""
    data = path.read_bytes()
    found = data.find(BUNDLE)
    at = struct.unpack_from("<q", data, found - 8)[0] if found >= 8 else 0
    if not at:    # fastgen and the others, or a host without a payload
        return []

    def text(at):
        size = shift = 0
        while True:
            byte = data[at]
            at, size, shift = at + 1, size | (byte & 0x7F) << shift, shift + 7
            if byte < 0x80:
                return data[at:at + size].decode("utf-8"), at + size

    version, _, count = struct.unpack_from("<IIi", data, at)
    need(version == 6, f"{path.name} packs its files in a way the exam doesn't know: {version}")
    _, at = text(at + 12)
    at, result = at + 40, []
    for _ in range(count):
        kind = data[at + 24]
        name, at = text(at + 25)
        if kind not in MANAGED:
            result.append(name)
    return result
