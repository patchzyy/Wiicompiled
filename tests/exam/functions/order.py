"""compares every read and write of guest memory: order, width, and how often.

three programs from the same c++, run on the same seeds with guest memory that is closed between two accesses:
  stated     clang without optimization. does every access once, in its place and as wide as it is written
  reference  clang as the product used it
  candidate  fastgen's
the candidate has to do what is stated. it may write one value over neighbours in wider steps, clear or copy a range in
any steps, and leave out a read that clang leaves out as well. half of the trials use pointers that overlap.
needs what run.py needs. with --complete, for the made-up programs, every function and every form of access has to be seen."""
import argparse
import copy
import hashlib
import re
import shutil
import struct
import sys
import time
from collections import Counter
from dataclasses import dataclass, field, replace
from itertools import count
from pathlib import Path
from typing import NamedTuple

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
sys.path.insert(0, str(Path(__file__).resolve().parent))

import mutate
from common import EXE, Failed, NotRun, execute, need, new_folder, read_json, sha256, tool, write_json
from compare import DEFINITE
from image import HERE, OBJECT, WINDOWS, Builder, Setup, check_setup, flags
from manifest import chunks
from run import FINISH, FLAVOURS, NOTICED, Runner, both

TRIALS = 32
PROGRAMS = ("stated", "reference", "candidate")
PLAIN = ("memcpy", "memmove", "memset")
SLICE = 1280        # functions whose logs are kept at the same time
SHOWN = 200         # functions that are listed, each with a file of its logs
MOST_FILL = 4096    # bytes fastgen puts together at most
SPACE = 1 << 32
PAIRS = (2, 4, 8)   # of bytes, halves and words

# order.h
HEADER, ENTRY, INSTRUCTION = struct.Struct("<8I"), struct.Struct("<4I32s"), 16
MAGIC = 0x3144524F
IS_WRITE, IS_SIZED, IS_WHOLE = 1, 2, 4

READ, WRITE, READ_RANGE, WRITE_RANGE = range(4)
NAMES = ("read", "write", "read of a range", "write of a range")


class Access(NamedTuple):
    kind: int
    address: int
    width: int
    position: int       # events and device stores before it
    data: bytes = b""   # a write's, the first 32 bytes of a range

    def __str__(self):
        value = f" = {self.data.hex()}" if self.data else ""
        return f"{self.width}-byte {NAMES[self.kind]} at {self.address:08X}{value}"


class Cut(Exception):
    """the log ends here, the run didn't."""


@dataclass
class Trial:
    accesses: list
    cut: bool = False
    stores: int = 0     # to devices
    vectors: set = field(default_factory=set)   # the numbers of reads into a vector register

    def at(self, index):
        if index < len(self.accesses):
            return self.accesses[index]
        if self.cut:
            raise Cut
        return None


class Different(Exception):
    pass


class Unknown(Exception):
    """the candidate left out a read, and clang's log ends too early to say whether clang does."""


# what the instructions do

SLOT = 32   # an instruction and enough nops that the next one is read from its start
LINE = re.compile(r"^\s*([0-9a-f]+):\s+(.+?)\s*$")
SIZES = {"byte": 1, "word": 2, "dword": 4, "qword": 8, "xmmword": 16, "ymmword": 32}
OPERAND = re.compile(r"\b(byte|word|dword|qword|xmmword|ymmword) ptr (?:[c-g]s:)?\[")
STORES = re.compile(r"v?(?:mov\w*|pextr\w|extract\w+|maskmov\w+)|set\w+|stos\w*")
CHANGES = re.compile(r"add|sub|and|or|xor|inc|dec|neg|not|adc|sbb|sh[lr]d?|sa[lr]|ro[lr]|rc[lr]|xchg|xadd|cmpxchg|bt[rsc]")
LOOKS = re.compile(r"cmp|test|bt|push|i?mul|i?div")


class Operation(NamedTuple):
    reads: bool
    writes: bool
    width: int
    vector: bool = False    # a read into a vector register


def operation(text):
    """what one instruction with one operand in memory does."""
    words = text.split("#")[0].split(None, 1)
    while words and words[0] in ("lock", "rep", "repe", "repne"):
        words = words[1].split(None, 1) if len(words) > 1 else []
    found = OPERAND.findall(text)
    need(len(words) == 2 and len(found) == 1, f"cannot tell what this does to memory: {text!r}")
    name, width = words[0], SIZES[found[0]]
    if not OPERAND.match(words[1]):
        need(not re.fullmatch(r"xchg|xadd", name), f"cannot tell what this does to memory: {text!r}")
        return Operation(True, False, width, re.match(r"[xy]mm\d", words[1]) is not None)
    if STORES.fullmatch(name):
        return Operation(False, True, width)
    if CHANGES.fullmatch(name):
        return Operation(True, True, width)
    need(LOOKS.fullmatch(name), f"cannot tell what this does to memory: {text!r}")
    return Operation(True, False, width)


def read_disassembly(text, count):
    found = {}
    for line in text.splitlines():
        match = LINE.match(line)
        if match and int(match[1], 16) % SLOT == 0:
            found[int(match[1], 16) // SLOT] = " ".join(match[2].split())
    need(all(i in found for i in range(count)), "not every instruction was disassembled")
    return [found[i] for i in range(count)]


class Instructions:
    """what the instructions in the logs of a program do. the same bytes are only looked at once."""
    def __init__(self, builder):
        self.builder, self.known, self.round = builder, {}, 0
        self.folder = builder.setup.out / "instructions"
        self.folder.mkdir()

    def learn(self, wanted):
        new = sorted(set(wanted) - self.known.keys())
        if not new:
            return
        source = self.folder / f"{self.round}.S"
        self.round += 1
        lines = [".text", ".globl exam_slots", "exam_slots:"]
        lines += [f"    .byte {', '.join(map(str, code[:15].ljust(SLOT, bytes([0x90]))))}" for code in new]
        source.write_text("\n".join(lines) + "\n", encoding="ascii", newline="\n")
        made = self.builder.compile(source, source.with_suffix(OBJECT), [])
        listing = source.with_suffix(".txt")
        execute([tool(self.builder.setup.cxx, "llvm-objdump"), "-d", "--no-show-raw-insn", "--x86-asm-syntax=intel", made], listing)
        for code, text in zip(new, read_disassembly(listing.read_text(encoding="utf-8", errors="replace"), len(new))):
            self.known[code] = text


def read_log(data, logs, wanted):
    """item -> trial -> what WriteLog wrote, instructions by their bytes. a crash cuts the last one off."""
    at, codes = 0, []
    while at + HEADER.size <= len(data):
        magic, kind, index, number, count, cut, fresh, stores = HEADER.unpack_from(data, at)
        need(magic == MAGIC, "not a log of guest memory")
        first = at + HEADER.size
        entries = first + fresh * INSTRUCTION
        at = entries + count * ENTRY.size
        if at > len(data):
            break
        codes += [data[i:i + INSTRUCTION] for i in range(first, entries, INSTRUCTION)]
        wanted.update(codes[len(codes) - fresh:])
        logs.setdefault(f"{chr(kind)}{index}", {})[number] = (codes, data[entries:at], bool(cut), stores)


def translate(log, known):
    codes, data, cut, stores = log
    accesses, vectors = [], set()
    for address, what, position, kind, written in ENTRY.iter_unpack(data):
        if kind & IS_SIZED:
            write = kind & IS_WRITE
            accesses.append(Access((WRITE if write else READ) + (READ_RANGE if kind & IS_WHOLE else 0), address, what,
                                   position, written[:what] if write else b""))
            continue
        does = known[codes[what]]
        need(not isinstance(does, str), does)
        reads, writes, width, vector = does
        # the fault says the same, apart from an instruction that does both
        need(writes == bool(kind & IS_WRITE), "an instruction does something else than its fault says")
        if reads:
            if vector:
                vectors.add(len(accesses))
            accesses.append(Access(READ, address, width, position))
        if writes:
            accesses.append(Access(WRITE, address, width, position, written[:width]))
    return Trial(accesses, cut, stores, vectors)


# the comparison

def touched(access):
    return [(access.position, (access.address + i) % SPACE) for i in range(access.width)]


class Spared:
    """the reads clang left out: how often it reads a byte less than stated, between two events."""
    def __init__(self, stated, reference):
        self.stated, self.reference, self.left = stated, reference, None

    def allows(self, access):
        if access.kind != READ:
            return False
        if self.left is None:
            self.left = Counter()
            for access_, step in [(a, 1) for a in self.stated.accesses] + [(a, -1) for a in self.reference.accesses]:
                if access_.kind in (READ, READ_RANGE):
                    for place in touched(access_):
                        self.left[place] += step
        last = self.reference.accesses[-1].position if self.reference.accesses else 0
        if self.reference.cut and access.position >= last:
            raise Unknown
        return all(self.left[place] > 0 for place in touched(access))

    def take(self, access):
        for place in touched(access):
            self.left[place] -= 1


def one_range(stated, i, candidate, j):
    """a whole copy or fill, done in steps that touch every byte once. returns how far both logs got."""
    whole, steps, left = stated.at(i), set(), 0
    kind = whole.kind - READ_RANGE
    while left < whole.width:
        step = candidate.at(j)
        if step is None or step.kind != kind or step.position != whole.position:
            return None
        offset = (step.address - whole.address) % SPACE
        place = range(offset, offset + step.width)
        if place.stop > whole.width or not steps.isdisjoint(place):
            return None
        known = whole.data[place.start:place.stop]
        if step.data[:len(known)] != known:
            return None
        steps.update(place)
        left += step.width
        j += 1
    return i + 1, j


def is_device(address):
    return address >> 25 == 0xCC000000 >> 25


def one_value(stated, i, candidate, j, spared):
    """writes of one value to neighbours that became fewer, wider ones over the same bytes."""
    first, begin = candidate.at(j), j
    if first is None or first.kind != WRITE or is_device(first.address):
        return None
    before, after, members, skipped = {}, b"", [], []
    while len(after) < MOST_FILL:
        step = candidate.at(j)
        if step is None or step.kind != WRITE or step.position != first.position or \
                (step.address - first.address) % SPACE != len(after):
            return None
        after += step.data
        j += 1
        while len(before) < len(after):
            write = stated.at(i)
            if write is not None and spared.allows(write):
                skipped.append(write)
                i += 1
                continue
            if write is None or write.kind != WRITE or write.position != first.position:
                return None
            offset = (write.address - first.address) % SPACE
            if offset >= MOST_FILL or any(k in before for k in range(offset, offset + write.width)):
                return None
            before |= dict(enumerate(write.data, offset))
            members.append(write)
            i += 1
        if len(before) != len(after) or any(before.get(k) != value for k, value in enumerate(after)):
            continue
        same = len({write.data for write in members}) == 1 or len(set(after)) == 1
        if not same or len(members) <= j - begin:
            return None
        for read in skipped:
            spared.take(read)
        return i, j
    return None


def describe(stated, i, candidate, j):
    ours, theirs = candidate.at(j), stated.at(i)
    near = 16
    if theirs is None:
        kind = "one too many"
    elif ours is None:
        kind = "missing"
    elif ours[:2] == theirs[:2] and ours.width != theirs.width:
        kind = "another width"
    elif ours[:3] == theirs[:3] and ours.position == theirs.position:
        kind = "another value"
    elif ours[:3] == theirs[:3]:
        kind = "on the other side of a call or device store"
    elif ours in stated.accesses[i + 1:i + near]:
        kind = "another order" if theirs in candidate.accesses[j + 1:j + near] else "missing"
    else:
        kind = "one too many" if theirs in candidate.accesses[j + 1:j + near] else "another access"
    return f"{kind}: number {i} is a {theirs or 'stop'}, became a {ours or 'stop'}"


def kind_of(reason):
    """a reason without its numbers and places, to count what goes wrong."""
    return re.sub(r" number \d+ is| at [0-9A-F]{8}(?: = [0-9a-f]+)?", "", reason)


def follow(stated, candidate, reference):
    """raises Different or Unknown, or returns how often the candidate used each thing it may do."""
    used, spared = Counter(), Spared(stated, reference)
    i = j = 0
    try:
        while True:
            theirs, ours = stated.at(i), candidate.at(j)
            if theirs is None and ours is None:
                return used
            if theirs == ours:
                i, j = i + 1, j + 1
                continue
            found = None
            if theirs is not None and ours is not None:
                found = one_range(stated, i, candidate, j) if theirs.kind >= READ_RANGE else one_value(stated, i, candidate, j, spared)
                used["ranges" if theirs.kind >= READ_RANGE else "fills"] += found is not None
            if found:
                i, j = found
            elif theirs is not None and spared.allows(theirs):
                spared.take(theirs)
                used["unused reads"] += 1
                i += 1
            else:
                raise Different(describe(stated, i, candidate, j))
    except Cut:
        used["cut off"] += 1
        return used


def between(access, stated):
    """whether all an access reads too much lies between stated reads. for every other word clang loads all of them into
    a vector register and drops the lanes in between. only then: it starts with a stated byte, and behind every gap, that
    is always shorter than the access, comes another one. stated: what the c++ reads."""
    if access.kind != READ:
        return False
    gap = access.width  # the first byte has to be there
    for offset in range(2 * access.width):
        address = (access.address + offset) % SPACE
        if is_device(address):
            return False
        if (access.position, address) in stated:
            gap = 0
            if offset >= access.width - 1:
                return True
        else:
            gap += 1
            if gap >= access.width:
                return False
    return False


def inside(stated, reference):
    """clang may join, drop and move accesses between two events. it can't write anything that isn't stated, and only read
    what is in between. returns the reads that do. the candidate never gets this: it is compared with what is stated."""
    if reference.accesses == stated.accesses:
        return []
    allowed, wider = (set(), set()), []
    for access in stated.accesses:
        allowed[access.kind % 2].update(touched(access))
    last = stated.accesses[-1].position if stated.accesses else 0
    for number, access in enumerate(reference.accesses):
        if stated.cut and access.position >= last:
            break
        if allowed[access.kind % 2].issuperset(touched(access)):
            continue
        need(number in reference.vectors and between(access, allowed[READ]),
             f"clang does a {access} that the c++ doesn't state, so the log can't be trusted")
        wider.append(access)
    return wider


# what has to be seen

READERS = r"PPC_PsqL|PpcLoad\w*Psq|Memory(?:Inline)?::\w*(?:Read|Copy)"
WRITERS = r"PPC_PsqSt|PpcStore\w*Psq|Memory(?:Inline)?::\w*(?:Write|Zero|Copy)"


def only_pairs(body, any_access, pair):
    """whether all a function reads, or writes, is pairs of a type that is known to the translator."""
    calls = re.findall(rf"\b(?:{any_access})\w*(?:<[^;(]*?>)?\(", body)
    return bool(calls) and all(re.match(pair, call) for call in calls)


def forms(trial, body, used):
    """the forms of access of a trial that was the same. body: the function's c++"""
    found = {f"{access.width} byte {NAMES[access.kind]}" for access in trial.accesses if access.kind < READ_RANGE}
    found |= {NAMES[access.kind] for access in trial.accesses if access.kind >= READ_RANGE}
    # next to other accesses nobody knows which ones were the pairs
    if only_pairs(body, READERS, r"PPC_PsqLKnown\w*<0u,|PpcLoadPairPsq"):
        found |= {f"pair {width} byte read" for width in PAIRS if f"{width} byte read" in found}
    if only_pairs(body, WRITERS, r"PPC_PsqStKnown\w*<0u,|PpcStore(?:Quiet)?PairPsq"):
        found |= {f"pair {width} byte write" for width in PAIRS if f"{width} byte write" in found}
    found |= {name for name in ("fills", "unused reads") if used[name]}
    writes = [access for access in trial.accesses if access.kind == WRITE]
    for access in trial.accesses:
        if access.address % 4096 + access.width > 4096 and access.kind < READ_RANGE:
            found.add("across two pages" if access.address + access.width <= SPACE else "around the end of memory")
    pages = {access.address // 4096 for access in trial.accesses}
    if {0, SPACE // 4096 - 1} <= pages:
        found.add("both ends of memory")
    # each pair once is enough, loops repeat them
    places = {(access.address, access.width) for access in writes[:24]}
    for address, width, kind in {(a.address, a.width, a.kind) for a in trial.accesses[:24]}:
        if any((address, width) != other and address < other[0] + other[1] and other[0] < address + width for other in places):
            found.add(f"overlapping {NAMES[kind % 2]}")
    if trial.stores and len({access.position for access in writes}) > 1:
        found.add("writes around a device store")
    return found


def required(cpu):
    saved = (16,) if cpu == "v2" else (16, 32)  # registers at once
    wanted = {f"{width} byte {way}" for width in (1, 2, 4, 8, *saved) for way in ("read", "write")}
    wanted |= {f"pair {width} byte {way}" for width in PAIRS for way in ("read", "write")}
    wanted |= {"fills", "read of a range", "write of a range", "overlapping read", "overlapping write", "across two pages",
               "writes around a device store", "both ends of memory", "around the end of memory"}
    return wanted


# the programs

class OrderBuilder(Builder):
    forced = ()     # only for the program that says what is stated

    def compile(self, source, output, arguments):
        return super().compile(source, output, [*arguments, *(self.forced if source.suffix == ".cpp" else ())])

    def shared_objects(self):
        if self.objects is None:
            objects = super().shared_objects()
            own = {name: self.compile(HERE / f"order_{name}.cpp", self.common / f"order_{name}{OBJECT}", flags(self.setup))
                   for name in ("memory", "main")}
            need(own.keys() <= {path.stem for path in objects}, "the function test has other files now")
            self.objects = [own.get(path.stem, path) for path in objects]
        return self.objects

    def link(self, folder, objects, libraries, places=None):
        options = [f"-Wl,--wrap={name}" for name in PLAIN]
        if self.forced:
            # without optimization even code that can never run asks for its functions
            options.append("-Wl,--Xlink=-force:unresolved" if WINDOWS else "-Wl,--unresolved-symbols=ignore-all")
        return super().link(folder, objects, [*libraries, *options], places)

    def stated(self):
        self.shared_objects()
        forced = ["-O0", "-include", HERE / "order_stated.h"]
        key = hashlib.sha256((HERE / "order_stated.h").read_bytes()).hexdigest()[:16]
        own = copy.copy(self)
        own.forced = forced
        own.setup = replace(self.setup, out=self.setup.out / "stated", cache=self.setup.cache / f"stated-{key}")
        own.setup.out.mkdir()
        own.setup.cache.mkdir(parents=True, exist_ok=True)
        return own.reference(use_pch=False)


@dataclass
class Verdict:
    compared: int = 0
    skipped: Counter = field(default_factory=Counter)   # why trials say nothing
    used: Counter = field(default_factory=Counter)
    accesses: Counter = field(default_factory=Counter)  # by program
    forms: set = field(default_factory=set)
    different: list = field(default_factory=list)       # (flavour, trial, reason)
    untrusted: list = field(default_factory=list)       # the same, when the logs themselves are wrong
    wider: list = field(default_factory=list)           # (flavour, trial, clang's first read over a gap)


def weigh(ends, logs, known, body, verdict, flavour, keep):
    """adds the trials of one function. ends and logs: of stated, reference and candidate."""
    for number in range(max(map(len, ends))):
        # a crash ends the process, so what comes after it is unknown
        if any(number >= len(own) for own in ends):
            verdict.skipped["after a crash"] += 1
            return
        stated, reference, candidate = (own[number] for own in ends)
        if stated == reference != candidate and stated[0] in DEFINITE and candidate[0] in DEFINITE | {"crash", "hang", "host-state"}:
            verdict.different.append((flavour, number, "does something else than clang's version, see run.py and diagnose.py"))
            continue
        outcomes = [own[number][0] for own in ends]
        if not DEFINITE.issuperset(outcomes):
            verdict.skipped[" / ".join(dict.fromkeys(outcomes))] += 1
            continue
        if not stated == reference == candidate:
            verdict.skipped["clang's two versions differ"] += 1
            continue
        trials = []
        try:
            for name, own in zip(PROGRAMS, logs):
                need(number in own, f"{name} has no log of this trial")
                try:
                    trials.append(translate(own[number], known))
                except NotRun as error:
                    raise NotRun(f"{name}: {error}") from error
            wider = inside(trials[0], trials[1])
        except NotRun as error:
            # the other trials and functions still say something, and the report names this one
            verdict.untrusted.append((flavour, number, str(error)))
            keep(flavour, number, trials, str(error))
            continue
        if wider:
            verdict.wider.append((flavour, number, str(wider[0])))
        for name, trial in zip(PROGRAMS, trials):
            verdict.accesses[name] += len(trial.accesses)
        try:
            used = follow(trials[0], trials[2], trials[1])
        except Different as error:
            verdict.different.append((flavour, number, str(error)))
            keep(flavour, number, trials, str(error))
            continue
        except Unknown:
            verdict.skipped["clang's log ends too early"] += 1
            continue
        verdict.compared += 1
        verdict.used += used
        verdict.forms |= forms(trials[0], body, used)


class Comparison:
    def __init__(self, builder, trials, milliseconds):
        self.builder, self.trials, self.milliseconds = builder, trials, milliseconds
        self.instructions = Instructions(builder)
        self.known = {}     # instruction bytes -> operation, or why nobody knows
        self.runs, self.kept = 0, set()
        (builder.setup.out / "runs").mkdir()
        (builder.setup.out / "differences").mkdir()

    def one(self, program, items, flavour):
        self.runs += 1
        folder = self.builder.setup.out / "runs" / str(self.runs)
        results = Runner(folder, self.trials, self.milliseconds).run(program, items, flavour)
        logs, wanted = {}, set()
        for file in sorted(folder.glob("*.order")):
            try:
                read_log(file.read_bytes(), logs, wanted)
            except NotRun as error:
                raise NotRun(f"{file.name}, {flavour}: {error}") from error
        self.instructions.learn(wanted)
        for code in wanted - self.known.keys():
            try:
                self.known[code] = operation(self.instructions.known[code])
            except NotRun as error:
                self.known[code] = str(error)   # said again with the function and trial that needs it
        shutil.rmtree(folder)
        return results.items, logs

    def keep(self, name):
        def write(flavour, number, trials, reason):
            # one of every function, or the first few would take all of them
            if self.kept is None or name in self.kept or len(self.kept) == SHOWN:
                return
            self.kept.add(name)
            lines = [reason]
            for program, trial in zip(PROGRAMS, trials):
                lines += ["", f"{program}:", *(f"{i:5} after {access.position:3}: {access}" for i, access in enumerate(trial.accesses)),
                          *(["cut off"] if trial.cut else [])]
            file = self.builder.setup.out / "differences" / f"{re.sub(r'[^A-Za-z0-9_]', '_', name)[:120]}-{flavour}-{number}.txt"
            file.write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")
        return write

    def each(self, programs, items):
        """(flavour, item, its ends, its logs), the last two by program."""
        for flavour in FLAVOURS:
            for first in range(0, len(items), SLICE):
                part = items[first:first + SLICE]
                ends, logs = zip(*(self.one(program, part, flavour) for program in programs))
                for item in part:
                    yield flavour, item, [own[item] for own in ends], [own.get(item, {}) for own in logs]

    def run(self, programs, items, names, bodies):
        verdicts = {item: Verdict() for item in items}
        for flavour, item, ends, logs in self.each(programs, items):
            weigh(ends, logs, self.known, bodies.get(item, ""), verdicts[item], flavour, self.keep(names[item]))
        return verdicts


# mistakes that leave the same values everywhere, so only the order test can notice them
STORE = r"    MemoryInline::(?:FlatWrite|WriteResolved)\w+(?:<[^>\n]*>)?\([^;\n]*\);\n"
WORD = r"MemoryInline::FlatRead32(?:D<-?\d+>)?\([^;\n]*\)"
MISTAKES = {
    "two stores swapped": (rf"^({STORE})(?!\1)({STORE})", lambda m: m[2] + m[1]),
    "a store twice": (rf"^{STORE}", lambda m: m[0] * 2),
    "a read twice": (rf"^(    r\d+ = )({WORD});$", lambda m: f"{m[1]}({m[2]} | {m[2]});"),
    "a store in two halves": (r"^(    MemoryInline::FlatWrite(?:Ram)?)32D<(-?\d+)>\((\w+), (\w+)\);$", lambda m: (
        f"{m[1]}16D<{m[2]}>({m[3]}, static_cast<uint16_t>((static_cast<uint32_t>({m[4]}) >> 16)));\n"
        f"{m[1]}16D<{int(m[2]) + 2}>({m[3]}, static_cast<uint16_t>({m[4]}));")),
    "a pair read in two halves": (
        r"^    \{\n        const auto resolved_pair = MemoryInline::ReadResolvedPair32\([^;\n]*\);\n"
        r"        if \(resolved_pair\.valid\) \{\n(?:            [^\n]*\n){2}        \} else \{\n"
        r"            ([^\n]*\n)            ([^\n]*\n)        \}\n    \}\n", lambda m: f"    {m[1]}    {m[2]}"),
    "a pair written in two halves": (
        r"^    if \(!MemoryInline::WriteResolvedPair32\([^;\n]*\)\) \{\n        ([^\n]*;\n)        ([^\n]*;\n)    \}\n",
        lambda m: f"    {m[1]}    {m[2]}"),
}


# these only matter where the pair is done at once. a range over the end of memory is read and written in halves anyway
AT_ONCE = {"a pair read in two halves": READ, "a pair written in two halves": WRITE}


def listed(found):
    """the first (flavour, trial, reason) of every function that has one."""
    return [f"{name}\t{flavour}\ttrial {number}\t{reason}" for name, every in sorted(found.items())
            for flavour, number, reason in every[:1]][:SHOWN]


def altered(builder, name, changed):
    """fastgen's program of the same translation with some files changed."""
    shards = builder.setup.out / f"{name}-shards"
    mutate.write_shards(builder.shards, shards, changed)
    try:
        return builder.candidate(name, shards)[0]
    except Failed as error:
        raise NotRun(f"cannot build the {name}: {error}") from error


def marked_pairs(builder, wanted, changed):
    """function -> READ or WRITE, where the mark is in front of a pair."""
    found = {}
    for path, text in changed.items():
        for function, body in zip(builder.sources[path], chunks(text)[1]):
            if function.name in wanted:
                behind = body.partition(f"{mutate.MARK}\n")[2]
                found |= {function.name: kind for name, kind in AT_ONCE.items() if re.compile(MISTAKES[name][0], re.M).match(behind)}
    return found


def ran(ends, logs, known, pair=None):
    """whether the mark was reached in a trial in which a mistake there could be noticed: clang's versions agree, all logs
    are whole, and the mark, a register, is all that is different. pair: the access that has to be there at once."""
    for number, (stated, reference, candidate) in enumerate(zip(*ends)):
        if not stated == reference != candidate or stated[0] not in DEFINITE or candidate[:2] != stated[:2]:
            continue
        if any(number not in own or own[number][2] for own in logs):
            continue
        try:
            trials = [translate(own[number], known) for own in logs]
            follow(trials[0], trials[2], trials[1])
        except (Different, Unknown, NotRun):
            continue
        if pair is None or any(access.kind == pair and access.width == 8 for access in trials[0].accesses):
            return True
    return False


def share(known):
    """function -> kind. a function gets one mistake, and every kind as many functions as the others leave it. one that is
    found in few places takes them from a kind that has more."""
    owner = {}

    def take(kind, asked):
        asked.add(kind)
        for name in known[kind]:
            if name not in owner:
                owner[name] = kind
                return True
        for name in known[kind]:
            if owner[name] not in asked and take(owner[name], asked):
                owner[name] = kind
                return True
        return False
    for _ in range(mutate.PER_KIND):
        for kind in known:
            take(kind, set())
    return owner


def choose(builder, known):
    """which function gets which mistake, and the changed files. only places that ran, so there is nothing to fill up with."""
    planned, changed, owner = {}, {}, share(known)
    for kind, found in known.items():
        places = {name: place for name, place in found.items() if owner.get(name) == kind}
        more, files = mutate.plan(builder.texts | changed, builder.sources, set(places), {kind: MISTAKES[kind]}, {kind: places})
        planned |= more
        changed |= files
    return planned, changed


def mistakes(builder, comparison, programs, numbers, names, usable, report=None):
    comparison.kept = None      # all of these are meant to differ
    rounds = count(1)

    def reached(wanted, changed):
        program, pairs = altered(builder, f"marks-{next(rounds)}", changed), marked_pairs(builder, set(wanted), changed)
        seen = {names[item] for _, item, ends, logs in comparison.each((*programs[:2], program), [numbers[name] for name in wanted])
                if ran(ends, logs, comparison.known, pairs.get(names[item]))}
        return [name for name in wanted if name in seen]    # always in the same order
    # where a mistake goes is decided before one is made. a place no trial gets to would say nothing about the test
    known = mutate.look(builder.texts, builder.sources, usable, reached, MISTAKES)
    planned, changed = choose(builder, known)
    made = Counter(planned.values())
    idle = [kind for kind, mistake in MISTAKES.items() if not made[kind] and any(
        function.name in usable and mutate.places(mutate.own(body), *mistake)
        for path, functions in builder.sources.items() for function, body in zip(functions, chunks(builder.texts[path])[1]))]
    result = {kind: {"made": made[kind], "noticed": 0} for kind in MISTAKES}
    if report is not None:
        # also when it isn't enough
        report["mistakes"] = result
    result["never ran"] = idle
    need(planned, f"no function to put a mistake in, never seen to run: {idle}")
    wrong = altered(builder, "mistakes", changed)
    verdicts = comparison.run((*programs[:2], wrong), [numbers[name] for name in planned], names, {})
    untrusted = listed({name: verdicts[numbers[name]].untrusted for name in planned})
    need(not untrusted, f"the logs of the mistakes can't be trusted: {untrusted[:1]}")
    noticed = {name for name in planned if verdicts[numbers[name]].different}
    for kind, seen in Counter(planned[name] for name in noticed).items():
        result[kind]["noticed"] = seen
    result["not noticed"] = sorted(f"{name}: {kind}" for name, kind in planned.items() if name not in noticed)
    # a kind the game has but nobody tried is no better than one that is missed
    blind = [kind for kind in MISTAKES if kind in idle or made[kind] and not result[kind]["noticed"]]
    need(not blind and len(noticed) >= NOTICED * len(planned), f"the test misses mistakes: {blind or result['not noticed'][:5]}")
    return result


def test(setup, args, report):
    started = time.monotonic()
    builder = OrderBuilder(setup)
    programs = builder.stated(), builder.reference(), builder.candidate()[0]
    report["build_seconds"] = round(time.monotonic() - started, 1)
    first, _ = both(programs[1:], "tables", [])
    guards = [row[1] for row in (line.split("\t") for line in first.read_text().splitlines()) if row[0] == "dispatch" and row[6] == "1"]

    bodies_of = {}
    for path, functions in builder.sources.items():
        bodies_of |= {function.name: body for function, body in zip(functions, chunks(builder.texts[path])[1])}
    numbers = {name: f"f{i}" for i, (name, _, _) in enumerate(builder.entries)}
    names = {item: name for name, item in numbers.items()} | {f"g{i}": f"guard {address}" for i, address in enumerate(guards)}
    bodies = {numbers[name]: bodies_of[function.name] for name, _, function in builder.entries}
    items = list(names)
    if args.only:
        unknown = [name for name in args.only if name not in numbers]
        need(not unknown, f"no function {unknown}")
        items = [numbers[name] for name in args.only]
    elif args.functions:
        # always the same ones, from everywhere in the game
        items = sorted(items, key=lambda item: hashlib.sha256(names[item].encode()).digest())[:args.functions]

    comparison = Comparison(builder, args.trials, args.milliseconds)
    verdicts = comparison.run(programs, items, names, bodies)
    different = {names[item]: v.different for item, v in verdicts.items() if v.different}
    untrusted = {names[item]: v.untrusted for item, v in verdicts.items() if v.untrusted}
    wider = {names[item]: v.wider for item, v in verdicts.items() if v.wider}
    unproven = {names[item]: v.skipped for item, v in verdicts.items() if not v.different and not v.untrusted and not v.compared}
    seen = set().union(*(v.forms for v in verdicts.values()))
    report["functions"] = {"total": len(names), "tested": len(items), "equal": len(items) - len(different.keys() | untrusted.keys()) - len(unproven),
                           "different": len(different), "untrusted": len(untrusted), "unproven": len(unproven)}
    report["trials"] = {"compared": sum(v.compared for v in verdicts.values()),
                        "skipped": dict(sum((v.skipped for v in verdicts.values()), Counter()))}
    report["accesses"] = dict(sum((v.accesses for v in verdicts.values()), Counter()))
    report["allowed"] = dict(sum((v.used for v in verdicts.values()), Counter()))
    report["forms"] = sorted(seen)
    report["not seen"] = sorted(required(setup.cpu) - seen)
    report["different"] = listed(different)
    report["untrusted"] = listed(untrusted)
    # no mistake and nothing the candidate may do. here to be looked at
    report["clang reads over gaps"] = {"functions": len(wider), "trials": sum(map(len, wider.values())), "first": listed(wider)}
    # functions by kind, one can have several
    report["kinds"] = dict(Counter(kind for found in different.values()
                                   for kind in {kind_of(reason) for *_, reason in found}).most_common())
    report["unproven"] = [f"{name}\t{dict(why)}" for name, why in sorted(unproven.items())]
    if different:
        raise Failed(f"{len(different)} functions use guest memory in another way, the first: {report['different'][0]}")
    need(not untrusted, f"the logs of {len(untrusted)} functions can't be trusted, the first: {(report['untrusted'] or [''])[0]}")
    if args.only:
        raise NotRun("only some functions were asked for")
    usable = {names[item] for item, v in verdicts.items() if item[0] == "f" and v.compared}
    mistakes(builder, comparison, programs, numbers, names, usable, report)
    if args.complete:
        untried = [kind for kind in MISTAKES if not report["mistakes"][kind]["made"]]
        gaps = [*report["unproven"], *(f"never seen: {form}" for form in report["not seen"]), *(f"never tried: {kind}" for kind in untried)]
        report["gaps"] = gaps
        if gaps:
            raise Failed(f"{len(gaps)} things are not proven, the first: {gaps[0]}")
    elif len(unproven) > (1 - FINISH) * len(items):
        raise Failed(f"{len(unproven)} of {len(items)} functions could not be compared, {1 - FINISH:.0%} may")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--sdk", type=Path, required=True, help="the candidate's sdk, unpacked")
    parser.add_argument("--generated", type=Path, required=True, help="the generated folder of a translated game")
    parser.add_argument("--cpu", choices=("v2", "v3"), required=True)
    parser.add_argument("--cxx", type=Path, required=True, help="developer clang++ for this system")
    parser.add_argument("--out", type=Path, required=True, help="new folder")
    parser.add_argument("--cache", type=Path, help="keeps clang's objects for the next run, can be run.py's")
    parser.add_argument("--profile", choices=("base", "mod"), default="base")
    parser.add_argument("--complete", action="store_true", help="every function and form of access has to be seen")
    parser.add_argument("--trials", type=int, default=TRIALS)
    parser.add_argument("--milliseconds", type=int, default=1000, help="time limit of one run of one function")
    parser.add_argument("--functions", type=int, metavar="COUNT", help="only so many of a big game, always the same ones")
    parser.add_argument("--only", action="append", metavar="FUNCTION", help="look at one function, never a pass")
    args = parser.parse_args()
    report = {"check": "memory-order", "status": "not_run", "cpu": args.cpu, "profile": args.profile, "complete": args.complete,
              "trials": args.trials, "flavours": FLAVOURS}
    code, out = 2, None
    try:
        out = new_folder(args.out)
        need(args.trials >= 8, "fewer than 8 trials leave out a way in or the pointers that overlap")
        need(not args.complete or args.trials >= TRIALS and not args.functions, f"--complete needs {TRIALS} trials of every function")
        need(args.functions is None or args.functions > 0, "--functions needs a number above 0")
        sdk = args.sdk.resolve()
        report["sdk"] = {key: read_json(sdk / "sdk.json").get(key) for key in ("version", "buildId", "rid")}
        setup = Setup(sdk, args.generated.resolve(), args.cpu, args.cxx.absolute(), out,
                      (args.cache or out / "cache").resolve(), args.profile)
        check_setup(setup)
        report["fastgen_sha256"] = sha256(sdk / "tools" / f"fastgen{EXE}")
        report["support_sha256"] = sha256(sdk / "lib" / args.cpu / "libfastgen_support.a")
        test(setup, args, report)
        report["status"], code = "pass", 0
    except Failed as error:
        report["status"], report["reason"], code = "fail", str(error), 1
    except (NotRun, OSError, ValueError, KeyError) as error:
        report["reason"] = f"{type(error).__name__}: {error}"
    if out:
        write_json(out / "report.json", report)
        for line in report.get("gaps", []):
            print(line)
    print(f"memory order {args.cpu}: {report['status']}" + (f": {report['reason']}" if "reason" in report else ""))
    return code


if __name__ == "__main__":
    sys.exit(main())
