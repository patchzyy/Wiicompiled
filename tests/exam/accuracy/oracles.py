import csv
import hashlib
import json
import re
import struct
from collections import Counter


def require(condition, message):
    if not condition:
        raise ValueError(message)


def csv_rows(path):
    with path.open(encoding="utf-8-sig", newline="") as f:
        return list(csv.DictReader(f))


def checked(root, name, digest):
    path = (root / name).resolve()
    require(path.is_relative_to(root.resolve()), f"invalid reference path {name}")
    require(hashlib.sha256(path.read_bytes()).hexdigest() == digest, f"wrong SHA-256 for {path}")
    return path


# starts are a separate signal from the number of individual assertions.
STARTS = {
    "CPU": (1, 1, 1, 2, 1, 16, 2, 55, 1, 1, 1, 3, 1),
    "GX": (1, 1, 31923, 2048, 1, 1, 2),
}
UNSCORED = {"ipc_timing": "IOS", "fs_timing": "IOS", "240p Suite (Wii)": "Visual"}


def hardware(root):
    rows = csv_rows(root / "results-pokes.csv")
    ids = {}
    for group, prefix in (("CPU", "full"), ("GX", "gx"), ("GX", "poke5")):
        names = (root / "probe" / (prefix + "-ids.txt")).read_text().splitlines()
        require(len(set(names)) == len(names) == len(STARTS[group]), f"invalid probe IDs for {prefix}")
        require(names == ids.setdefault(group, names), "GX probe IDs disagree")
    expected = {(g, n) for g in ids for n in ids[g]} | {(g, n) for n, g in UNSCORED.items()}
    require(Counter((r["group"], r["program"]) for r in rows) == Counter(expected),
            "missing, duplicate or unexpected hwtests program")
    for row in rows:
        group, name = row["group"], row["program"]
        checked(root, row["tested_dol"], row["sha256"])
        if name in UNSCORED:
            require(row["outcome"] == "Unscored", f"unexpected baseline for {name}")
            continue
        row["index"] = ids[group].index(name)
        failed = int(row["checks_failed"])
        total = int(row["checks_total"])
        require(total > 0 and total == int(row["checks_passed"]) + failed, f"bad count for {name}")
        if name == "clipping":
            require((row["outcome"], failed, total, row["mismatches_by_source_line"]) ==
                    ("Failed", 5, 16, "line 221 (5)"), "GX clipping baseline changed")
        else:
            require(row["outcome"] == "Passed" and failed == 0, f"unexpected baseline for {name}")
    return rows


def score(row, raw):
    started, ended, total, failed, first, last, done, *hist = struct.unpack(">IIQQIII2048I", raw)
    name, idx = row["program"], row["index"]
    require(started == ended == STARTS[row["group"]][idx] and done == 0xc0de0000 | idx,
            f"{name} incomplete or wrong probe {started}/{ended} marker {done:08x}")
    require(total == int(row["checks_total"]), f"{name} ran {total} of {row['checks_total']} checks")
    require(sum(hist) == failed and failed <= int(row["checks_failed"]), f"{name} had {failed} failures")
    if failed:
        require(name == "clipping" and first == last == 221 and hist[221] == failed,
                f"{name} new failure site {first}..{last}")
    else:
        require(first == last == 0, f"{name} inconsistent failure counters")
    return dict(program=name, group=row["group"], checks=total, failures=failed,
                knownFailures=int(row["checks_failed"]), sha256=row["sha256"])


# the Wii response is big endian. each compare returned only the selected CR nibble.
class Wii:
    def __init__(self, root):
        sums = dict(re.findall(r"^(\S+)\s+SHA-256 ([0-9a-f]{64})",
                               (root / "wiibench3-results.txt").read_text(encoding="utf-8"), re.M))
        data = checked(root, "wc-cmp-1231a.bin", sums["wc-cmp-1231a.bin"]).read_bytes()
        self.inputs = checked(root, "inputs.json", sums["inputs.json"])
        inputs = json.loads(self.inputs.read_bytes())
        self.words = inputs["words"]
        values = inputs["values"]
        require(len(self.words) == 68 and self.words[5] == 0x7d358000, "invalid Wii probe inventory")
        magic, cr, xer, b, exception = struct.unpack_from(">5I", data)
        require(magic == 0x57334331 and not exception and data[-8:] == bytes(8), "bad Wii status")
        self.cases = [(5, 0x80080000, 0xc952e3f7, 8, 0, cr, xer, b)]
        self.cmp = {}
        self.carry = {}
        at = 20
        for op in range(64):
            shift = 28 - (op // 2 % 8) * 4
            for a in values:
                for b in values if op < 32 else values[:1]:
                    for so, seed in enumerate((0x01234567, 0xfdb97531)):
                        field = data[at]
                        at += 1
                        require(field < 16, "invalid Wii compare field")
                        self.cmp[op, a, b, so] = field
                        flags = so * 0xe0000000
                        result = (seed & ~(15 << shift)) | (field << shift)
                        self.cases.append((op, a, b, seed, flags, result, flags, b))
        for sub, oe, a, flags in inputs["arith"]:
            dst, xer = struct.unpack_from(">II", data, at)
            at += 8
            self.carry[sub, oe, a, flags] = dst, xer
            self.cases.append((64 + 2 * sub + oe, a, 0x12345678, 0x89abcdef, flags,
                               0x89abcdef, xer, dst))
        require(at + 8 == len(data) and len(self.cmp) == 24320 and len(self.carry) == 200
                and len(self.cases) == 24521, "truncated or duplicate Wii observations")

    def advance(self, name, op, regs):
        a = regs[op >> 16 & 31]
        if name == "cmp":
            require(op & 0xfc4007ff == 0x7c000000, "unexpected compare opcode")
            field = op >> 23 & 7
            idx = 2 * field + (op >> 21 & 1)
            nibble = self.cmp[idx, a, regs[op >> 11 & 31], regs[34] >> 31]
            shift = 28 - 4 * field
            regs[32] = (regs[32] & ~(15 << shift)) | (nibble << shift)
        else:
            sub = int(name == "subfmex")
            require(op >> 26 == 31 and op >> 1 & 511 == 234 - 2 * sub and op & 1 == 0,
                    "unexpected carry opcode")
            regs[op >> 21 & 31], regs[34] = self.carry[sub, op >> 10 & 1, a, regs[34]]


POINT = struct.Struct("<37I")
WII_TRACES = {"cmp", "addmex", "subfmex"}


def compare_bean(name, dol, golden, trace, stock, wii):
    text, base, size, entry = (struct.unpack_from(">I", dol, n)[0] for n in (0, 72, 144, 224))
    count = size // 4 - 1
    require(count == (128 if name == "sanity" else 100128) and size % 4 == 0
            and base == entry == 0x80004000, f"{name} unexpected DOL layout")
    ops = struct.unpack_from(f">{count+1}I", dol, text)
    require(ops[-1] == 0x48000000, "missing final loop")
    require(len(trace) == POINT.size * (count + 1), f"{name} incomplete trace")
    require(golden.readline().startswith(b"Dolphin 2409-249-dirty | Interpreter64 DC"),
            "unexpected Dolphin reference")
    expected = [0] * 36
    stock_offset = 0
    for i in range(count + 1):
        pc = base + 4 * i
        if i < count:
            tokens = golden.readline().rstrip(b"\r\n").split(b" ", 94)
            require(int(tokens[3], 16) == pc and int(tokens[1][2:], 16) == ops[i] == int(tokens[93], 16),
                    f"{name} Dolphin trace disagrees with DOL at {pc:08x}")
        if name in WII_TRACES and i > 128:
            wii.advance(name, ops[i - 1], expected)
        elif i < count:
            ca, ov = int(tokens[19], 16), int(tokens[22], 16)
            require(ca <= 1 and ov <= 3, "invalid Dolphin XER")
            cr = 0
            for digit in tokens[9:17]:
                cr = cr << 4 | int(digit, 16)
            expected = [int(x, 16) for x in tokens[30:93:2]] + [
                cr, int(tokens[28], 16), ca << 29 | ov << 30, int(tokens[24], 16)]
        actual = POINT.unpack_from(trace, i * POINT.size)
        require(actual[0] == pc, f"{name} wrong trace PC at {pc:08x}")
        if i < count or name in WII_TRACES:
            for reg, (observed, wanted) in enumerate(zip(actual[1:], expected, strict=True)):
                if observed != wanted:
                    raise ValueError(f"{name} PC {pc:08x} register {reg} got {observed:08x}, expected {wanted:08x}")
        if i % 256 == 0 or i == count:
            require(POINT.unpack_from(stock, stock_offset) == actual,
                    f"{name} uninstrumented state differs at {pc:08x}")
            stock_offset += POINT.size
    require(stock_offset == len(stock) and not golden.readline(), f"{name} extra checkpoints")
    return dict(program=name, group="BeanWii", checks=count, stock=stock_offset // POINT.size,
                wiiTransitions=count - 128 if name in WII_TRACES else 0, failures=0)
