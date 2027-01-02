"""reads what a counting program wrote and decides whether both generators made the same calls."""
import re
import struct
from collections import Counter, defaultdict
from dataclasses import dataclass, field

from common import need
from instrument import CALLED, DECLINED, FUNCTION, RESIDENT, TAKEN, both_profiles
from manifest import read_manifest

# the numbers of count.cpp
PENDING, NATIVE = 6, 7
KINDS = {FUNCTION: "entered", CALLED: "called", RESIDENT: "asked", TAKEN: "taken", DECLINED: "declined",
         PENDING: "interrupts due", NATIVE: "entered"}
HEADER, NAME, FIRST_KNOWN = struct.Struct("<8sIIQ40x"), struct.Struct("<I124s"), 4096
RECORD = re.compile(r'^\s*\{0x([0-9A-Fa-f]{8})u, "[^"]*", &(\w+), FunctionKind::(\w+), \w+, 0x[0-9A-Fa-f]+u, (\d+)u,', re.M)
DISPATCH = re.compile(r"^\s*(?:\{0x([0-9A-Fa-f]{8})u, &|MKW_GUARDED_INDIRECT_RECORD\(0x([0-9A-Fa-f]{8})u, )(\w+), 0x[0-9A-Fa-f]+u\b", re.M)
NATIVES = {"native","native_typed", "native_pure"}


@dataclass
class Counts:
    events: Counter     # (kind, call site or 0, value) -> how often
    natives: dict       # number -> (guest address or 0, name)


def read_counts(path, known):
    """known: the host functions translated code binds itself, in the order count.cpp numbers them."""
    data = memoryview(path.read_bytes())
    need(len(data) > HEADER.size, f"{path} is too short")
    magic, bits, names, lost = HEADER.unpack_from(data)
    slots = HEADER.size + names * NAME.size
    need(magic == b"WCCALLS1" and bits < 32 and len(data) == slots + (16 << bits), f"{path} is not a file of count.cpp")
    need(lost == 0, f"{lost} calls had no room in {path}")
    natives = {FIRST_KNOWN + number: (0, name) for number, name in enumerate(known)}
    for number in range(min(names, FIRST_KNOWN)):
        address, text = NAME.unpack_from(data, HEADER.size + number * NAME.size)
        if text[0]:
            natives[number] = (address, text.split(b"\0")[0].decode("utf-8"))
    events, words = Counter(), data[slots:].cast("Q")
    for index, key in enumerate(words[::2]):
        if key:
            value = key & 0xFFFFFFFF
            kind, site = key >> 60, key >> 32 & 0x0FFFFFFF
            need(kind in KINDS and (kind != NATIVE or value in natives), f"{path}: unknown event {key:016x}")
            events[kind, site, value] = words[index * 2 + 1]
    need(any(kind == FUNCTION for kind, _, _ in events), f"{path}: no translated function ever ran")
    return Counts(events, natives)


class Game:
    """what the source of an instrumented game says about its calls."""

    def __init__(self, folder, profile, functions, sites, hosts):
        """hosts: the functions of the runtime that can stand in for a translated one."""
        self.functions, self.sites = functions, sites
        shards = folder / "build_shards"
        manifest = read_manifest(shards / "fastgen.tsv", profile)
        self.owners = {name: function.name for function in manifest.functions for name in (function.name, *function.aliases)}
        # a native the game can't use is named before the runtime drops it
        self.disabled = {int(line, 16) for line in (folder / "disabled_natives.txt").read_text(encoding="utf-8").split()}
        winners = {}
        self.base = set()   # where the game has functions, replaced or not
        for path in sorted(shards.glob("*registration/*.cpp")):
            rows = RECORD.findall(path.read_text(encoding="utf-8"))
            self.base |= {int(address, 16) for address, _, kind, _ in rows if kind == "BaseTranslated"}
            if path.relative_to(shards).as_posix() not in manifest.tables:
                continue
            need(len(rows) == manifest.tables[path.relative_to(shards).as_posix()][1], f"{path}: unreadable rows")
            for address, name, kind, priority in rows:
                new = int(priority), name, kind
                if new[0] >= winners.get(int(address, 16), (-1,))[0]:
                    winners[int(address, 16)] = new
        need(winners and all(name in self.owners for _, name, _ in winners.values()), "the registration names unknown functions")
        self.winners = {address: self.owners[name] for address, (_, name, _) in winners.items()}
        self.replaced = {address for address, (_, _, kind) in winners.items() if kind == "ModTranslated"}
        # only the dispatch table says where a function of the runtime stands in
        self.stand_ins = {}
        for name, (kind, count) in manifest.tables.items():
            if kind != "dispatch":
                continue
            rows = DISPATCH.findall((shards / name).read_text(encoding="utf-8"))
            need(len(rows) == count, f"{name}: unreadable rows")
            self.stand_ins |= {int(plain or masked, 16): entry for plain, masked, entry in rows if entry not in self.owners}
        unknown = sorted(set(self.stand_ins.values()) - set(hosts))
        need(not unknown, f"the dispatch table names unknown functions: {unknown[:5]}")
        self.winners |= self.stand_ins

    def hooks(self):
        """functions of the mod that stand in the game's own code: address -> name."""
        if not self.base:
            return {}
        first, last = min(self.base), max(self.base)
        return {address: self.winners[address] for address in sorted(self.replaced) if first <= address <= last}

    def function(self, value):
        name = self.functions[value >> 1][0]
        return both_profiles(name)[1 - (value & 1)] if name.endswith("_gqr_impl") else name

    def describe(self, event, natives):
        kind, number, value = event
        if number:
            site = self.sites[number]
            target = f" 0x{site.target:08X}" if site.target else ""
            where = f"{site.function} call {site.number} ({site.construct}{target})"
        else:
            where = "the runtime"
        what = {FUNCTION: lambda: " " + self.function(value), CALLED: lambda: f" 0x{value:08X}",
                NATIVE: lambda: f" native {natives[value][1]}"}.get(kind, str)()
        return f"{where}: {KINDS[kind]}{what}"


def by_name(counts):
    """the two programs can number their natives differently."""
    named = Counter()
    for (kind, site, value), count in counts.events.items():
        named[kind, site, counts.natives[value] if kind == NATIVE else value] += count
    return named


def differences(game, left, right):
    first, second = by_name(left), by_name(right)
    lines = []
    for event in sorted(first.keys() | second.keys(), key=str):
        if first[event] != second[event]:
            kind, site, value = event
            text = game.describe((kind, site, 0), {0: value}) if kind == NATIVE else game.describe(event, {})
            lines.append((site, f"{text}: {first[event]} and {second[event]} times"))
    return lines


def read_routes(text):
    """calls.tsv as function -> [(construct, target, route)], in the order of the source."""
    routes = defaultdict(list)
    for line in text.splitlines():
        row = line.split("\t")
        need(len(row) == 5 and int(row[1]) == len(routes[row[0]]), f"not a call site: {line!r}")
        routes[row[0]].append((row[2], 0 if row[3] == "-" else int(row[3], 16), row[4]))
    return dict(routes)


def site_routes(sites, routes):
    """the route of every counted site. both lists have to be the same calls."""
    expected = defaultdict(list)
    for site in sites[1:]:
        for name in both_profiles(site.function):
            expected[name].append((site.construct, site.target))
    found = {name: [row[:2] for row in rows] for name, rows in routes.items()}
    wrong = sorted(name for name in expected.keys() | found.keys() if expected.get(name) != found.get(name))
    need(not wrong, f"fastgen lists other calls than the source has: {wrong[:5]}")
    result = [None]
    for site in sites[1:]:
        found = {routes[name][site.number][2] for name in both_profiles(site.function)}
        need(len(found) == 1, f"{site.function} call {site.number} has two routes")
        result.append(found.pop())
    return result


def rules(game, routes, counts):
    """what has to be true in any program, also when both of them do the same."""
    sites = defaultdict(lambda: defaultdict(Counter))
    for (kind, site, value), count in counts.events.items():
        if site:
            sites[site][kind][value] += count
    native_addresses = {address for address, _ in counts.natives.values()} - game.disabled
    stand_ins = set(game.stand_ins.values())
    wrong = []
    for number, kinds in sorted(sites.items()):
        site, route = game.sites[number], routes[number]
        entry = game.owners.get(site.entry, site.entry)     # the source can use another name of it
        total = {kind: kinds[kind].total() for kind in KINDS}
        taken, declined = total[TAKEN], total[DECLINED]
        entered = Counter()
        for value, count in kinds[FUNCTION].items():
            entered[game.functions[value >> 1][0]] += count
        # a stand-in is called like the translated function it is there for
        for value, count in kinds[NATIVE].items():
            address, name = counts.natives[value]
            if not address and name in stand_ins:
                entered[name] += count
        functions = entered.total()
        natives = total[FUNCTION] + total[NATIVE] - functions

        def must(condition, text):
            if not condition:
                wrong.append(f"{site.function} call {site.number} ({site.construct}, {route}): {text}")

        if site.construct == "resident":
            answered = total[RESIDENT] - declined
            must(natives == answered and not functions, f"answered {answered} times, {natives} natives and {functions} functions started")
            due = {"never": total[RESIDENT], "native_pure": 0}.get(route, total[PENDING])
            must(declined == due, f"declined {declined} times instead of {due}")
        elif site.construct in ("statefree", "return_guard"):
            must(route != "never" or not taken, f"took the short way {taken} times")
            must(route != "statefree" or not declined, f"declined {declined} times")
            replaced = (game.replaced | native_addresses | game.stand_ins.keys()).intersection(site.active)
            must(not taken or not replaced, f"used the game's own code of {len(replaced)} replaced functions")
            must(not natives and entered == ({entry: taken} if entry and taken else {}), f"started {dict(entered)}")
        else:
            called = total[CALLED]
            must(functions + natives == called, f"called {called} times, {functions} functions and {natives} natives started")
            if entry:
                allowed = Counter({entry: called})
            else:
                allowed = Counter()
                for address, count in kinds[CALLED].items():
                    if address in game.winners:
                        allowed[game.winners[address]] += count
            must(all(count <= allowed[name] for name, count in entered.items()), f"started {dict(entered)}")
            must(not functions if route in NATIVES else not natives if route in ("body", "body_guarded") else True,
                 f"{functions} functions and {natives} natives started")
    return wrong


@dataclass
class Totals:
    """over every recording."""
    sites: set = field(default_factory=set)
    functions: set = field(default_factory=set)
    decisions: Counter = field(default_factory=Counter)

    def add(self, game, counts):
        for (kind, site, value), count in counts.events.items():
            if site and kind in (CALLED, RESIDENT, TAKEN, DECLINED):
                self.sites.add(site)
            if kind == FUNCTION:
                self.functions.add(game.functions[value >> 1][0])
            if site:
                self.decisions[f"{game.sites[site].construct} {KINDS[kind]}"] += count


def hook_coverage(hooks, reached, equal):
    """equal: functions the function test ran in both versions with the same calls."""
    replayed = sorted({name for name in hooks.values() if name in reached})
    direct = sorted({name for name in hooks.values() if name not in reached and name in equal})
    missing = [f"0x{address:08X} {name}" for address, name in hooks.items() if name not in reached and name not in equal]
    return {"total": len(hooks), "replayed": len(replayed), "direct": direct, "missing": missing}
