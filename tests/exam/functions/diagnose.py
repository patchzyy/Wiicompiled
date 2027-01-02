"""says what exactly differs between clang's and the candidate's version of a function.

works on the folder run.py left behind, nothing is built. without functions: everything its report calls different.
with functions: every trial of them, both with and without a published registry. it only explains, the verdict is run.py's."""
import argparse
import re
import subprocess
import sys
from dataclasses import dataclass, field
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
sys.path.insert(0, str(Path(__file__).resolve().parent))

from common import EXE, NotRun, need, parallel, read_json
from compare import WAYS
from image import HERE, name_hash

FLAVOURS = ("cold", "published")
SECONDS = 30        # the program itself stops after two
STOPPED = f"exam: had to be stopped after {SECONDS} seconds"
SHOWN = 12          # of one kind, the files have the rest
EVENT = re.compile(r"  (call|lookup|native|store|fifo|service|mark|jump|option|fatal) ([0-9a-f]+)((?: [0-9a-f]{2,16})*) -> ([0-9a-f]{16})")
WORDS = re.compile(r"    [0-9a-f]{8}(?: [0-9a-f]{8})*")
CHANGED = re.compile(r"   @([0-9A-F]{8}) ([0-9A-F]{8}) \(was [0-9A-F]{8}\)")
MEMORY = re.compile(r"  memory ([0-9A-F]{8}) ([0-9A-F]{8}) \(first ([0-9A-F]{8})\)")
END = re.compile(r"end ([a-z-]+), mxcsr ([0-9a-f]+)")
STATE = re.compile(r"  state ([0-9a-f]+) ([0-9a-f]+)")
DIGEST = re.compile(r"[0-9a-f]{16}")
REASON = re.compile(r"(cold|published): trial (\d+)")
# CpuContext, as the 32-bit words of a dump
SPECIAL = ("cr", "lr", "ctr", "xer", "fpscr", "pc")
LATE = (*(f"gqr{i}" for i in range(8)), "hid0", "hid1", "hid2", "srr0", "srr1", "msr")
HOST = ("executing", "interrupts")
CONTEXT_WORDS = 32 + len(SPECIAL) + 64 + len(LATE)


@dataclass
class Step:
    """something the function did that others can see, and everything they could see then."""
    kind: str
    what: str
    data: str
    digest: str
    words: list = field(default_factory=list)
    changed: dict = field(default_factory=dict)     # since the step before


@dataclass
class Dump:
    steps: list
    outcome: str = "cut off"
    mxcsr: str = ""
    words: list = field(default_factory=list)
    state: tuple = ()
    memory: dict = field(default_factory=dict)      # address -> now, where it isn't what it was at the start
    first: dict = field(default_factory=dict)
    digest: str = ""


def read(text):
    """one dump. a program that died in the middle leaves one without an end."""
    dump, place = Dump([]), None
    for line in text.splitlines():
        if match := EVENT.fullmatch(line):
            need(dump.outcome == "cut off", f"an event after the end: {line!r}")
            place = Step(match[1], match[2], match[3].strip(), match[4])
            dump.steps.append(place)
        elif match := END.fullmatch(line):
            dump.outcome, dump.mxcsr = match[1], match[2]
            place = dump
        elif place and WORDS.fullmatch(line):
            place.words += line.split()
        elif (match := CHANGED.fullmatch(line)) and isinstance(place, Step):
            place.changed[match[1]] = match[2]
        elif (match := STATE.fullmatch(line)) and place is dump:
            dump.state = match.groups()
        elif (match := MEMORY.fullmatch(line)) and place is dump:
            dump.memory[match[1]], dump.first[match[1]] = match[2], match[3]
        elif DIGEST.fullmatch(line):
            dump.digest = line
        else:
            need(not line or line.startswith("exam: "), f"not a dump: {line[:80]!r}")
    for part in (*dump.steps, dump):
        need(len(part.words) in (0, CONTEXT_WORDS) or dump.outcome == "cut off", f"{len(part.words)} words of registers")
    return dump


def registers(words):
    """name -> value, floats as one number."""
    if len(words) != CONTEXT_WORDS:
        return {}
    at = 32 + len(SPECIAL)
    result = {f"r{i}": words[i] for i in range(32)} | dict(zip(SPECIAL, words[32:at]))
    result |= {f"f{i}": words[at + 2 * i + 1] + words[at + 2 * i] for i in range(32)}
    return result | dict(zip(LATE, words[at + 64:]))


def nan(value):
    return len(value) == 16 and int(value, 16) << 1 & (1 << 64) - 1 > 0xFFE0000000000000


def pairs(expected, actual, missing):
    """(name, expected, actual) of everything that isn't the same."""
    return [(name, expected.get(name, missing), actual.get(name, missing))
            for name in [*expected, *(name for name in actual if name not in expected)]
            if expected.get(name, missing) != actual.get(name, missing)]


def table(title, rows):
    lines = [f"    {name}: expected {a}, actual {b}" + (" (both nan)" if nan(a) and nan(b) else "") for name, a, b in rows[:SHOWN]]
    if len(rows) > SHOWN:
        lines.append(f"    and {len(rows) - SHOWN} more")
    return [f"  {title}", *lines] if rows else []


def label(step, names):
    name = names.get((step.kind, step.what)) or names.get(step.what)
    return f"{step.kind} {name or step.what}" + (f" ({step.data})" if step.data else "")


def memory_at_end(a, b):
    first = a.first | b.first
    return table("end: memory", [(name, *(d.memory.get(name, f"{first[name]} as at the start") for d in (a, b)))
                                 for name, _, _ in sorted(pairs(a.memory, b.memory, ""))])


def explain(reference, candidate, names=None):
    """what is different, first the earliest. nothing when the two did the same."""
    names, lines = names or {}, []
    for number, (a, b) in enumerate(zip(reference.steps, candidate.steps)):
        if a == b:
            continue
        where = f"event {number}"
        if (a.kind, a.what, a.data) != (b.kind, b.what, b.data):
            lines += [f"  {where}: expected {label(a, names)}, actual {label(b, names)}"]
            if a.words and b.words:
                lines += table(f"{where}: registers", pairs(registers(a.words), registers(b.words), "?"))
            return lines    # from here on they do other things
        what = f"{where}, {label(a, names)}"
        seen = table(f"{what}: registers", pairs(registers(a.words), registers(b.words), "?"))
        seen += table(f"{what}: memory", pairs(a.changed, b.changed, "not written"))
        if seen:
            return lines + seen + (memory_at_end(reference, candidate) if lines else [])
        if not lines:
            lines += [f"  {what}: memory differs, programs from before this don't say where"]
    if len(reference.steps) != len(candidate.steps):
        longer, side = max((reference, "expected"), (candidate, "actual"), key=lambda pair: len(pair[0].steps))
        number = min(len(reference.steps), len(candidate.steps))
        return lines + [f"  event {number}: only in {side}: {label(longer.steps[number], names)}"]
    a, b = reference, candidate
    if a.outcome != b.outcome:
        return lines + [f"  end: expected {a.outcome}, actual {b.outcome}"]
    lines += table("end: registers", pairs(registers(a.words), registers(b.words), "?"))
    lines += memory_at_end(a, b)
    lines += table("end: host", pairs({"mxcsr": a.mxcsr} | dict(zip(HOST, a.state)), {"mxcsr": b.mxcsr} | dict(zip(HOST, b.state)), "?"))
    if not lines and a.digest != b.digest:
        lines = [f"  the digests differ ({a.digest}, {b.digest}) in something the dump doesn't show"]
    return lines


class Programs:
    """the two programs in a folder run.py made."""

    def __init__(self, folder):
        self.folder = Path(folder).resolve()
        text = self.read("candidate/table.S")
        need("exam_functions:\n" in text, "candidate/table.S has no functions")
        rows = text.split("\nexam_functions:\n", 1)[1].split(".globl", 1)[0].splitlines()
        fields = [[word.strip() for word in row.replace(".quad", "").split(",")] for row in rows if row.strip()]
        self.items = {row[2]: ("f", index) for index, row in enumerate(fields)}
        self.names = {f"{int(row[0], 16):x}": row[2] for row in fields}
        # an alias comes after the function it belongs to
        self.names |= {("lookup", f"{int(row[1], 16):x}"): row[2] for row in reversed(fields)}
        reasons = re.findall(r'\bFatal\("([^"]+)"', (HERE / "standins.cpp").read_text(encoding="utf-8"))
        self.names |= {("fatal", f"{name_hash(reason):x}"): reason for reason in reasons}
        # the order both programs number the guards in
        guards = [row[1] for row in (line.split("\t") for line in self.read("reference/tables.txt").splitlines())
                  if row[0] == "dispatch" and row[6] == "1"]
        self.items |= {f"guard {address}": ("g", index) for index, address in enumerate(guards)}
        natives = self.folder / "common/natives.cpp"
        if natives.is_file():
            found = re.findall(r'Exam::Native\w*(?:<[^>]*>)?\("(\w+)"', natives.read_text(encoding="utf-8"))
            self.names |= {("native", f"{name_hash(name):x}"): name for name in found}

    def read(self, name):
        path = self.folder / name
        need(path.is_file(), f"{path} is missing, is this the folder of a finished run?")
        return path.read_text(encoding="utf-8")

    def program(self, side):
        return self.folder / side / f"exam{EXE}"

    def arguments(self, name, flavour, trial):
        need(name in self.items, f"no function {name!r}")
        kind, index = self.items[name]
        return ["dump", kind, str(index), str(trial), flavour]

    def command(self, side, name, flavour, trial):
        return " ".join([f'"{self.program(side).as_posix()}"', *self.arguments(name, flavour, trial)])

    def dump(self, side, name, flavour, trial, out):
        """one run in its own process, so nothing that ran before can have a part in it."""
        arguments = [str(self.program(side)), *self.arguments(name, flavour, trial)]
        try:
            text = subprocess.run(arguments, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL,
                                  timeout=SECONDS).stdout.decode("ascii", "replace").replace("\r\n", "\n")
        except subprocess.TimeoutExpired as error:
            text = (error.stdout or b"").decode("ascii", "replace").replace("\r\n", "\n")
            text = text[:text.rfind("\n") + 1] + STOPPED + "\n"
        file = out / f"{name.replace(' ', '-')}-{flavour}-{trial}-{side}.txt"
        file.write_text(text, encoding="ascii", errors="replace", newline="\n")
        return text


def look(programs, name, flavour, trial, out):
    """(the same in both, what to tell about it)."""
    head = f"{name} {flavour} trial {trial} ({WAYS[trial % len(WAYS)]})"
    first, second = (programs.dump(side, name, flavour, trial, out) for side in ("reference", "candidate"))
    stopped = [f"  {side}: {STOPPED.removeprefix('exam: ')}" for side, text in (("expected", first), ("actual", second)) if STOPPED in text]
    if first == second:
        return True, [f"{head}: the same", *stopped]
    repeated = programs.dump("reference", name, flavour, trial, out), programs.dump("candidate", name, flavour, trial, out)
    lines = [f"{head}: different", *(f"  {programs.command(side, name, flavour, trial)}" for side in ("reference", "candidate")), *stopped]
    for side, before, after in zip(("expected", "actual"), (first, second), repeated):
        if before != after:
            lines.append(f"  not repeatable: {side} does something else every time")
    try:
        lines += explain(read(first), read(second), programs.names) or ["  only the text of the dumps differs"]
    except NotRun as error:
        lines.append(f"  cannot read the dumps: {error}")
    return False, lines


def reported(lines):
    """(name, flavour, trial) for every line in the report's different."""
    return [(line.split("\t")[0], flavour, int(trial)) for line in lines for flavour, trial in REASON.findall(line)]


def write(folder, wanted, log):
    """looks at all of them and leaves what it saw in log, the dumps next to it. returns how many it saw differ."""
    programs, out = Programs(folder), log.with_suffix("")
    out.mkdir(exist_ok=True)
    found = parallel(lambda item: look(programs, *item, out), wanted)
    log.write_text("\n".join(line for _, lines in found for line in lines) + "\n", encoding="utf-8", newline="\n")
    return sum(1 for same, _ in found if not same)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder", type=Path, help="what run.py got as --out")
    parser.add_argument("functions", nargs="*", metavar="FUNCTION", help="func_80001234 or 'guard 80001234'")
    parser.add_argument("--flavour", choices=FLAVOURS, help="default both")
    parser.add_argument("--trial", type=int, action="append", help="default all the run had")
    args = parser.parse_args()
    try:
        report = read_json(args.folder / "report.json")
        wanted = [(name, flavour, trial) for name in args.functions for flavour in ([args.flavour] if args.flavour else FLAVOURS)
                  for trial in (args.trial or range(report.get("trials", 8)))]
        if not args.functions:
            wanted = [item for item in reported(report.get("different", []))
                      if args.flavour in (None, item[1]) and (not args.trial or item[2] in args.trial)]
        need(wanted, "nothing to look at")
        log = args.folder / ("looked.log" if args.functions else "differences.log")
        count = write(args.folder, wanted, log)
    except (NotRun, OSError) as error:
        print(error)
        return 2
    print(log.read_text(encoding="utf-8"), end="")
    print(f"{count} of {len(wanted)} differ, see {log.as_posix()} and the dumps in {log.with_suffix('').as_posix()}")
    return 1 if count else 0


if __name__ == "__main__":
    sys.exit(main())
