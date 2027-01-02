"""writes a copy of a translated game whose code says which calls it makes.

both generators read the same source, so one hook line per call site, guard arm and function start counts
in both. the hook is a host call they already know, with a graphics command that doesn't exist, see count.cpp.
the numbers in the hooks are the places in counted.json."""
import re
import shutil
from dataclasses import dataclass, field

from common import need, parallel, read_json, write_json
from manifest import MARKER, read_manifest

FUNCTION, CALLED, RESIDENT, TAKEN, DECLINED = range(1, 6)
HOOK = "GX_HLE_FIFO_WriteCommand(0xFE, 0x{:08X}u, {});\n"
LIMIT = 1 << 28

WORDS = re.compile(r"\b(?:MKW_STATIC_TRANSLATED_(?:GUARDED_)?CALL|InvokeDirectCpu|InvokeIndirectCpu|InvokeIndirectJump|"
                   r"InvokeGuestLongjmp|MkwStateFreeAbiEnabled|TryInvokeResidentNativeCpu|MKW_TRANSLATED_BODY_CALL|"
                   r'MKW_STATE_FREE_CALL)\b|^[ \t]*if \(const int32_t |^[ \t]*\w+\(ctx\);|'
                   r'^extern "C" void \w+\(CpuContext\* MKW_RESTRICT ctx\)$', re.M)
ENTRY = re.compile(r'^(?:extern "C" void (\w+)\(CpuContext\* ctx\);|MKW_TRANSLATED_ENTRY\((\w+)\))', re.M)
ALIAS = re.compile(r'extern "C" void \w+\(CpuContext\* MKW_RESTRICT ctx\)')
BODY = re.compile(r'extern "C" void MKW_TRANSLATED_BODY_CALL MKW_TRANSLATED_BODY\((\w+)\)\(CpuContext\* MKW_RESTRICT ctx\)')
PROFILED = re.compile(r"MKW_PPC_NO_INLINE static void MKW_TRANSLATED_BODY_CALL (\w+_gqr_impl)\(CpuContext\* MKW_RESTRICT ctx\)")
CLONE = re.compile(r'extern "C" .*\bMKW_STATE_FREE_CALL (\w+)\([^;]*\)')
LANDING = "    GuestJumpFrame jump_frame;\nguest_jump_entry:\n    try {\n"

ADDRESS = r"0x([0-9A-Fa-f]+)u"
STATIC = re.compile(rf"MKW_STATIC_TRANSLATED_(GUARDED_)?CALL\({ADDRESS}, (?:MKW_TRANSLATED_BODY\((\w+)\)|(\w+)), ctx(?:, {ADDRESS})?\);")
DIRECT = re.compile(rf"InvokeDirectCpu<{ADDRESS}>\(ctx\);")
# the target is written twice, so it may only be a value
INDIRECT = re.compile(r"InvokeIndirect(Cpu|Jump)\(([\w &~>.\-\[\]]+), ctx(?:, &\w+)?\);")
LONGJMP = re.compile(rf"InvokeGuestLongjmp<{ADDRESS}>\(ctx, [&\w]+\);")
NAMED = re.compile(r"(\w+)\(ctx\);")
HINT = r"(?: \[\[\w+\]\])?"
STATE_FREE = re.compile(rf"if \(MkwStateFreeAbiEnabled\({ADDRESS}\) && .*\){HINT} \{{")
RETURN_GUARD = re.compile(rf"if \(const int32_t \w+ = KnownTranslatedCpuCall<{ADDRESS}>.* \? .* : 0\){HINT} \{{")
NATIVE = re.compile(rf"if \(!TryInvokeResidentNativeCpu<{ADDRESS}>\(.*\)\){HINT} \{{")
ACTIVE = re.compile(rf"IsBaseTranslatedCpuTargetActive<{ADDRESS}>")
CLONE_CALL = re.compile(r"\b(\w+_statefree\w*)\(")
TEXT = re.compile(r'"(?:[^"\\\n]|\\.)*"')


@dataclass
class Site:
    function: str
    number: int         # in its function, as in calls.tsv
    construct: str
    target: int = 0     # 0 when only the running game knows it
    entry: str = ""     # the function its source names
    active: list = field(default_factory=list)  # its guards ask whether these are still the base game's


@dataclass
class Scan:
    functions: list = field(default_factory=list)
    sites: list = field(default_factory=list)
    hooks: list = field(default_factory=list)   # position, kind, number in this file, value


def depth(text):
    """how many blocks text leaves open, None when it closes more than it opens."""
    level = 0
    for brace in re.findall("[{}]", TEXT.sub("", text)):
        level += 1 if brace == "{" else -1
        if level < 0:
            return None
    return level


def other_arm(text, start, indent):
    """where the else of the block that starts at start begins, and the block before it."""
    marker, search = f"\n{indent}}} else {{\n", start - 1
    while True:
        found = text.find(marker, search)
        need(found >= 0, "a guarded call without another way")
        level = depth(text[start:found + 1])
        need(level is not None, "a guarded call without another way")
        if level == 0:
            return found + len(marker), text[start:found + 1]
        search = found + 1


def after_statement(text, start):
    """whether another statement fits in front of the line at start."""
    while start > 0:
        before = text.rfind("\n", 0, start - 1) + 1
        line = text[before:start - 1].split("//")[0].rstrip()
        if line:
            return line[-1] in "{};:"
        start = before
    return False


def scan(text):
    """every function and call site of a shard, and where its hooks go."""
    found, function, count, entries, line_start = Scan(), None, 0, set(), -1
    marks = [match.start() for match in MARKER.finditer(text)]
    need(marks, "a shard without functions")

    def hook(position, kind, value="0u"):
        number = len(found.functions if kind == FUNCTION else found.sites)
        found.hooks.append((position, kind, number, value))

    def site(construct, target="", entry="", active=()):
        nonlocal count
        found.sites.append(Site(function, count, construct, int(target or "0", 16), entry, [int(a, 16) for a in active]))
        count += 1

    for begin, end in zip(marks, marks[1:] + [len(text)]):
        function, entries = None, {name for pair in ENTRY.findall(text, begin, end) for name in pair if name}
        for word in WORDS.finditer(text, begin, end):
            start = text.rfind("\n", 0, word.start()) + 1
            if start == line_start:
                continue
            line_start = start
            stop = text.find("\n", start)
            need(stop >= 0, "a line without an end")
            whole = text[start:stop]
            line = whole.split(" //")[0].strip()
            if line in ("#undef MKW_STATIC_TRANSLATED_CALL", "#undef MKW_STATIC_TRANSLATED_GUARDED_CALL"):
                continue
            indent = whole[:len(whole) - len(whole.lstrip())]
            body, profiled, clone = (pattern.fullmatch(line) for pattern in (BODY, PROFILED, CLONE))
            if body or profiled or clone:
                function, count = (body or profiled or clone)[1], 0
                found.functions.append(function)
                need(text.startswith("\n{\n", stop), f"{function} has no body")
                start = stop + 3
                if text.startswith("    GuestJumpFrame", start):
                    need(text.startswith(LANDING, start), f"{function} lands in another way")
                    start += len(LANDING)
                hook(start, FUNCTION, "gqr_entry_profile" if profiled else "0u")
                continue
            if ALIAS.fullmatch(line):
                function = None     # only another name of the function before it
                continue
            if "MKW_STATE_FREE_CALL" in line and line.endswith(";"):
                continue
            named = NAMED.fullmatch(line)
            if named and (function is None or named[1] not in entries):
                continue
            need(function, f"a call outside of a function: {line[:120]}")

            fixed, direct, indirect, jump, free, guard, native = (pattern.fullmatch(line) for pattern in (
                STATIC, DIRECT, INDIRECT, LONGJMP, STATE_FREE, RETURN_GUARD, NATIVE))
            if free or guard:
                other, arm = other_arm(text, stop + 1, indent)
                clones = set(CLONE_CALL.findall(arm)) if free else set()
                need(len(clones) == bool(free), f"the short way of a state-free call is unusual: {line[:120]}")
                site("statefree" if free else "return_guard", (free or guard)[1], "".join(clones), dict.fromkeys(ACTIVE.findall(line)))
                # a state-free function starts next, a return guard calls nothing
                hook(stop + 1, TAKEN, "1u" if free else "0u")
                hook(other, DECLINED)
                continue
            need(after_statement(text, start), f"no room for a hook before: {line[:120]}")
            if native:
                site("resident", native[1])
                hook(start, RESIDENT)
                hook(stop + 1, DECLINED)
            elif fixed:
                need(bool(fixed[1]) == bool(fixed[5]), f"a guarded call and its mask don't match: {line}")
                site("static_guarded" if fixed[1] else "static", fixed[2], fixed[3] or fixed[4])
                hook(start, CALLED, f"0x{int(fixed[2], 16):08X}u")
            elif direct or jump:
                site("direct" if direct else "longjmp", (direct or jump)[1])
                hook(start, CALLED, f"0x{int((direct or jump)[1], 16):08X}u")
            elif indirect:
                site("indirect" if indirect[1] == "Cpu" else "jump")
                hook(start, CALLED, indirect[2])
            elif named:
                site("named", entry=named[1])
                hook(start, CALLED)
            else:
                need(False, f"a call the counter doesn't know: {line[:160]}")
    return found


def write(text, found, functions, sites):
    """text with its hooks. functions and sites are how many there are in the files before it."""
    parts, last = [], 0
    for position, kind, number, value in sorted(found.hooks, key=lambda hook: hook[0]):
        number += functions if kind == FUNCTION else sites
        need(0 < number < LIMIT, "too many calls to number")
        parts += [text[last:position], HOOK.format(kind << 28 | number, value)]
        last = position
    return "".join([*parts, text[last:]])


def instrument(generated, destination, profile):
    """a complete generated folder. only the code of one profile counts, the rest stays as it was."""
    shards, target = generated / "build_shards", destination / "build_shards"
    manifest = read_manifest(shards / "fastgen.tsv", profile)
    paths = list(dict.fromkeys(function.path for function in manifest.functions))
    texts = dict(zip(paths, parallel(lambda path: (shards / path).read_text(encoding="utf-8"), paths)))
    target.mkdir(parents=True)
    for path in generated.iterdir():
        if path.is_file():
            shutil.copyfile(path, destination / path.name)
    for path in shards.rglob("*"):
        name = path.relative_to(shards)
        if path.is_file() and name.as_posix() not in texts:
            (target / name).parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(path, target / name)
    functions, sites = [], []
    for path, text in texts.items():
        need("(0xFE," not in text, f"{path} already has hooks")
        found = scan(text)
        (target / path).parent.mkdir(parents=True, exist_ok=True)
        (target / path).write_text(write(text, found, len(functions), len(sites)), encoding="utf-8", newline="\n")
        functions += [[name, path] for name in found.functions]
        sites += [[site, path] for site in found.sites]
    expected = [name for function in manifest.functions for name in (function.name, *function.variants)]
    made = [name for function, _ in functions for name in both_profiles(function)]
    need(sorted(made) == sorted(expected), "the source has other functions than the manifest")
    write_json(destination / "counted.json", {
        "profile": profile, "functions": functions, "sites": [[*vars(site).values(), path] for site, path in sites]})


def both_profiles(function):
    """the names fastgen gives the two copies of a function with a known quantization."""
    return [f"{function}_true", f"{function}_false"] if function.endswith("_gqr_impl") else [function]


def read(folder):
    """functions and sites by number, the first one is 1. every function with its file."""
    record = read_json(folder / "counted.json")
    return ([None, *map(tuple, record["functions"])], [None, *(Site(*row[:-1]) for row in record["sites"])],
            [None, *(row[-1] for row in record["sites"])])


def refuse(folder, number, path):
    """makes the guard of one state-free call always decline. the game does the same, only the counts change."""
    file = folder / "build_shards" / path
    text = file.read_text(encoding="utf-8")
    hook = text.find(HOOK.format(TAKEN << 28 | number, "1u"))
    need(hook > 0, f"call {number} is not in {path}")
    start = text.rfind("\n", 0, hook - 1) + 1
    line = text[start:hook]
    changed = line.replace("&& KnownTranslatedCpuCall<", "&& !KnownTranslatedCpuCall<", 1)
    need(changed != line, f"cannot change the guard: {line[:160]}")
    file.write_text(text[:start] + changed + text[hook:], encoding="utf-8", newline="\n")
