"""mistakes a code generator could make, put into the c++ it reads. the test has to notice them."""
import hashlib
import os
import re
import shutil
from collections import Counter
from pathlib import Path

from manifest import chunks

PER_KIND = 12
ROUNDS = 4          # of looking for places that run
LOOKS = 4           # functions looked at for each one that is needed

# one change each, in the last place that will do: the first is often only the stack frame
MISTAKES = {
    "wrong constant": (r"^(    r\d+ = \(r\d+ \+ )(-?\d+)(\);)$", lambda m: f"{m[1]}{int(m[2]) + 4}{m[3]}"),
    "wrong store address": (r"(MemoryInline::FlatWrite(?:Ram)?(?:32|16|8)D<)(-?\d{1,4})(>)",
                            lambda m: f"{m[1]}{int(m[2]) + 8}{m[3]}"),
    "lost store": (r"^    MemoryInline::FlatWrite\w*(?:<[^>]*>)?\([^;]*\);$", lambda m: ""),
    "wrong load width": (r"(= MemoryInline::FlatRead)32(D<)", lambda m: f"{m[1]}16{m[2]}"),
    "lost register": (r"^    ctx->gpr\[(?:0|3|4|5)\] = r\d+;$", lambda m: ""),
    "flipped branch": (r"(static_cast<u?int32_t>\(r\d+\) )(==|!=)( static_cast)",
                       lambda m: m[1] + ("!=" if m[2] == "==" else "==") + m[3]),
    "signed for unsigned": (r"if \(\(static_cast<(u?int32_t)>\((\w+)\) < static_cast<\1>\((\w+)\)\)\)",
                            lambda m: "if ((static_cast<{0}>({1}) < static_cast<{0}>({2})))".format(
                                "int32_t" if m[1] == "uint32_t" else "uint32_t", m[2], m[3])),
    "lost call": (r"^    MKW_STATIC_TRANSLATED(?:_GUARDED)?_CALL\([^;]*\);$", lambda m: ""),
    "lost guard": (r"MKW_STATIC_TRANSLATED_GUARDED_CALL\((.*), (ctx), \w+\);",
                   lambda m: f"MKW_STATIC_TRANSLATED_CALL({m[1]}, {m[2]});"),
    "wrong float operation": (r"PpcFaddsSingleInline\(", lambda m: "PpcFsubsSingleInline("),
    "wrong shift": (r"(PpcRotl32Inline\(static_cast<uint32_t>\(\w+\), static_cast<uint32_t>\()(\d+)(\)\))",
                    lambda m: f"{m[1]}{(int(m[2]) + 1) % 32}{m[3]}"),
}

# nothing else writes this register, and every trial that finishes compares it
MARK, MARKED = "ctx->hid1 = 0x4D41524Bu;", "hid1"
STATE_FREE = re.compile(r'^extern "C" (?!void MKW_TRANSLATED_BODY_CALL)[^;{}]*\n\{', re.M)
ROTATED = re.compile(r"    (\w+) = (PpcRotl32Inline\(.*\));")
ADDED = re.compile(r"    \w+ = (PpcFaddsSingleInline\(.*\));")
LOADED = re.compile(r"    (\w+) = MemoryInline::FlatRead32D<.*;")
STORED = re.compile(r"    (ctx->gpr\[\d+\]) = (r\d+);")
ORDERED = re.compile(r"    if \(\(static_cast<\w+>\((\w+)\) < static_cast<\w+>\((\w+)\)\)\) \{")


def rotation(line, wrong, after):
    before, now = ROTATED.fullmatch(line), ROTATED.fullmatch(wrong)
    if not before or not now:
        return None
    # the next line often keeps only a few of the bits
    kept = re.match(rf"    \w+ = \({before[1]} & (-?\d+)\);", after)
    return " != ".join(f"({m[2]} & {kept[1]})" if kept else m[2] for m in (before, now))


def addition(line, wrong, after):
    before = ADDED.fullmatch(line)
    return before and " != ".join(f"PpcBitCastToU32Inline({text})" for text in (
        before[1], before[1].replace("PpcFaddsSingleInline", "PpcFsubsSingleInline", 1)))


def signs(line, wrong, after):
    m = ORDERED.fullmatch(line)
    return m and f"(static_cast<uint32_t>({m[1]}) >> 31) != (static_cast<uint32_t>({m[2]}) >> 31)"


def register(line, wrong, after):
    m = STORED.fullmatch(line)
    return m and f"{m[1]} != {m[2]}"


def loaded(line, wrong, after):
    m = LOADED.fullmatch(line)
    return m and f"{m[1]} != 0"


# when the changed line does something else than the right one. every other kind always does
MATTERS = {"wrong shift": rotation, "wrong float operation": addition, "signed for unsigned": signs,
           "lost register": register, "wrong load width": loaded}


def own(text):
    """only the function itself. its state-free versions are behind it, and no trial of the function gets there."""
    other = STATE_FREE.search(text)
    return text[:other.start()] if other else text


def places(text, pattern, change):
    """the matches that would change something, the last one first."""
    return [match for match in reversed(list(re.finditer(pattern, text, re.M))) if change(match) != match[0]]


def put(text, match, change):
    return text[:match.start()] + change(match) + text[match.end():]


def apply(text, pattern, change):
    """text with the last match changed, or None."""
    found = places(text, pattern, change)
    return put(text, found[0], change) if found else None


def mark(text, match, kind, change):
    """text that leaves a mark when this place runs with values for which the mistake matters, or None. nothing else changes."""
    start, end = text.rfind("\n", 0, match.start()) + 1, text.find("\n", match.end())
    line, rest = text[start:end], text[end + 1:]
    before = [one for one in text[:start].splitlines() if one.strip() and not one.lstrip().startswith("//")]
    if end < 0 or MARKED in text or not before or before[-1][-1] not in ";{}:" or not line.startswith("    "):
        return None
    marker = f"    {MARK}\n"
    if kind in MATTERS:
        when = MATTERS[kind](line, put(text, match, change)[start:].split("\n", 1)[0], rest.split("\n", 1)[0])
        if not when:
            return None
        marker = f"    if ({when}) {{\n    {marker}    }}\n"
    # what was loaded is only known after it
    return text[:end + 1] + marker + rest if kind == "wrong load width" else text[:start] + marker + text[start:]


def by_name(sources, usable):
    """(path, number in it, name) of every usable function, in an order that has nothing to do with the game's."""
    return sorted(((path, i, f.name) for path, functions in sources.items() for i, f in enumerate(functions)
                   if f.name in usable), key=lambda item: hashlib.sha256(item[2].encode()).digest())


def joined(split, paths):
    return {path: split[path][0] + "".join(split[path][1]) for path in paths}


def look(texts, sources, usable, reached, mistakes=MISTAKES):
    """finds places where a mistake matters. which ones those are is decided before any mistake was made, and whether the
    test notices a mistake there plays no part in it.
    reached: gets {function: text of a file} and the files, says in which functions a mark was left.
    returns kind -> {function: number of the place}."""
    original, spots = {}, {kind: {} for kind in mistakes}
    for kind, mistake in mistakes.items():
        for path, index, name in by_name(sources, usable):
            if path not in original:
                original[path] = chunks(texts[path])
            if count := len(places(own(original[path][1][index]), *mistake)):
                spots[kind][path, index, name] = count
            # enough, even when every other kind looks at the same ones
            if len(spots[kind]) == PER_KIND * LOOKS * len(mistakes):
                break
    found, tried = {kind: {} for kind in mistakes}, {kind: Counter() for kind in mistakes}
    for _ in range(ROUNDS):
        marked, split = {}, {path: (before, list(bodies)) for path, (before, bodies) in original.items()}
        for kind in sorted(mistakes, key=lambda kind: len(spots[kind])):
            wanted = (PER_KIND - len(found[kind])) * LOOKS
            # functions nobody looked at come first, then the place before the one that didn't do
            for path, index, name in sorted(spots[kind], key=lambda item: tried[kind][item[2]]):
                if wanted <= 0:
                    break
                if name in marked or name in found[kind]:
                    continue
                body = split[path][1][index]
                for number in range(tried[kind][name], spots[kind][path, index, name]):
                    tried[kind][name] = number + 1
                    text = mark(body, places(own(body), *mistakes[kind])[number], kind, mistakes[kind][1])
                    if text:
                        split[path][1][index], marked[name] = text, (kind, number, path)
                        wanted -= 1
                        break
        if not marked:
            break
        for name in reached(list(marked), joined(split, {path for _, _, path in marked.values()})):
            kind, number, _ = marked[name]
            found[kind][name] = number
    return found


def plan(texts, sources, usable, mistakes=MISTAKES, known=None):
    """which function gets which mistake. usable: functions whose two versions were equal.
    known: what look found. those places come first, and the last place of other functions fills up what is missing."""
    order = by_name(sources, usable)
    split, possible = {}, {}
    for kind, (pattern, change) in mistakes.items():
        possible[kind] = []
        for path, index, name in order:
            if path not in split:
                split[path] = chunks(texts[path])
            if apply(split[path][1][index], pattern, change):
                possible[kind].append((path, index, name))
            # enough, even when every other kind takes its functions from these
            if len(possible[kind]) == PER_KIND * len(mistakes):
                break
    result = {}
    # the rarest first, a function gets only one
    for kind in sorted(possible, key=lambda kind: len(possible[kind])):
        good, (pattern, change) = (known or {}).get(kind, {}), mistakes[kind]
        first = [place for place in order if place[2] in good]
        rest = [place for place in possible[kind] if place[2] not in good]
        for path, index, name in [place for place in first + rest if place[2] not in result][:PER_KIND]:
            body = split.setdefault(path, chunks(texts[path]))[1]
            if name in good:
                body[index] = put(body[index], places(own(body[index]), pattern, change)[good[name]], change)
            else:
                body[index] = apply(body[index], pattern, change)
            result[name] = kind
    changed_paths = {path for path, _, name in order if name in result}
    return result, joined(split, changed_paths)


def write_shards(source, target, changed):
    """the same translation with some files changed. the others are only linked to."""
    for path in sorted(p for p in Path(source).rglob("*") if p.is_file()):
        relative = path.relative_to(source).as_posix()
        copy = target / relative
        copy.parent.mkdir(parents=True, exist_ok=True)
        if relative in changed:
            copy.write_text(changed[relative], encoding="utf-8", newline="")
            continue
        try:
            os.link(path, copy)
        except OSError:
            shutil.copyfile(path, copy)
