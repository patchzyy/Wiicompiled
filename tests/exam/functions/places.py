"""which code of the candidate ran. a kind of operation only counts where its own code did.

fastgen lists for every function and kind the places that prove it, as offsets from the function's fast entry.
"96" has to run. "96-400" has to run in a trial in which 400 doesn't, that is the slow path behind a check.
the candidate's program watches all of them and names the ones that ran by number. more in fastgen/src/places.h."""
import re
from dataclasses import dataclass, field

from common import need

PLACE = re.compile(r"(\d+)(?:-(\d+))?")
EVERY_RUN = 1 << 31     # exam.h


@dataclass
class Places:
    first: int      # number of the first one in the whole program
    offsets: list
    slow: dict = field(default_factory=dict)    # number -> numbers of the slow paths that must not run with it


def rows(path):
    """(function, kind, [(place, slow path or None)]) for every line, the lines of a function are together."""
    with open(path, encoding="utf-8") as file:
        for number, line in enumerate(file, 1):
            row = line.rstrip("\n").split("\t")
            found = [PLACE.fullmatch(word) for word in row[2].split()] if len(row) == 3 else [None]
            need(row[0] and all(found), f"{path.name}:{number}: not function, kind, places")
            yield row[0], row[1], [(int(m[1]), int(m[2]) if m[2] else None) for m in found]


def read_places(path, names):
    """function or variant -> its places. names: all of them, in the order that numbers the places."""
    found, pairs, fills, stores = {}, {}, {}, {}
    for name, kind, listed in rows(path):
        # F_HOST with or without F_IMMB. each individual check has its own code past the null branch.
        if kind.startswith("stg.") and kind.partition(" ")[0].endswith((".32", ".33")):
            checked, other = stores.setdefault(name, (set(), set()))
            direct = " host " in kind and ".shared." not in kind
            if direct:
                need(listed and all(0 < place < EVERY_RUN and slow is None for place, slow in listed),
                     f"{name}: missing direct host store proof for {kind}")
            for place, _ in listed:
                need(place not in checked and (not direct or place not in other),
                     f"{name}: reused host store proof for {kind}")
                (checked if direct else other).add(place)
        # the two arms of a page check have different code. a fixed address needs no check.
        if kind.startswith("stg.split.") or (kind.startswith("stg.fill.") and " absolute " not in kind):
            wide, split = fills.setdefault(name, (set(), set()))
            arm = split if kind.startswith("stg.split.") else wide
            need(listed and all(0 < place < EVERY_RUN and slow is None for place, slow in listed),
                 f"{name}: missing direct fill proof for {kind}")
            arm.update(place for place, _ in listed)
        own = found.setdefault(name, set())
        for place, slow in listed:
            own.add(place)
            if slow is not None:
                own.add(slow)
                pairs.setdefault(name, set()).add((place, slow))
    for name, (wide, split) in fills.items():
        need(wide and split and wide.isdisjoint(split), f"{name}: need separate places for wide and split stores")
    need(found.keys() == set(names), f"{path.name}: not the functions of the game: {sorted(found.keys() ^ set(names))[:3]}")
    result, count = {}, 0
    for name in names:
        own = result[name] = Places(count, sorted(found[name]))
        count += len(own.offsets)
        if name in pairs:
            number = {offset: i for i, offset in enumerate(own.offsets, own.first)}
            for place, slow in sorted(pairs[name]):
                own.slow.setdefault(number[place], []).append(number[slow])
    return result


def assembly(places):
    """the tables traps.cpp reads, as exam.h describes them."""
    lines = []
    for name, own in places.items():
        every = {*own.slow, *(slow for listed in own.slow.values() for slow in listed)}
        offsets = [offset | EVERY_RUN if number in every else offset for number, offset in enumerate(own.offsets, own.first)]
        lines += [".p2align 3", f"{name}_exam_places: .quad {name}_fast", f"    .long {', '.join(map(str, [own.first, len(offsets), *offsets]))}"]
    count = sum(len(own.offsets) for own in places.values())
    return [*lines, ".p2align 3", ".globl exam_place_count", f"exam_place_count: .quad {count}"]


def credit(places, trials):
    """what the trials prove: numbers, and (number, slow path) where the one ran without the other.
    trials: for each that counts the numbers that ran."""
    slow = {number: listed for own in places.values() for number, listed in own.slow.items()}
    result = set()
    for ran in map(set, trials):
        result |= ran
        result |= {(number, other) for number in ran & slow.keys() for other in slow[number] if other not in ran}
    return result


def proven(path, places, ran):
    """the kinds that have a place that ran. ran: what credit says."""
    result, name, number = set(), None, {}
    for row, kind, listed in rows(path):
        if row != name:
            name, own = row, places[row]
            number = {offset: i for i, offset in enumerate(own.offsets, own.first)}
        if any((number[place] if slow is None else (number[place], number[slow])) in ran for place, slow in listed):
            result.add(kind)
    return result
