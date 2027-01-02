import re
from dataclasses import dataclass, field

from common import need

TYPES = ("function", "auxiliary", "alias", "variant", "registration", "dispatch", "dsp")
MARKER = re.compile(r'^#line 1 "[^"\n]+"\r?$', re.M)


@dataclass
class Function:
    name: str
    path: str
    aliases: list = field(default_factory=list)
    variants: list = field(default_factory=list)


@dataclass
class Manifest:
    """everything a translation consists of, from fastgen.tsv, for one profile."""
    rows: list
    functions: list
    tables: dict    # path -> (type, number of entries)
    programs: int


def read_manifest(path, profile):
    need(profile in ("base", "mod"), f"unknown profile {profile}")
    lines = path.read_text(encoding="utf-8").splitlines()
    need(lines and lines[0] == "fastgen\t1", f"{path}: unknown header")
    rows, functions, tables, programs = [], [], {}, []
    for number, line in enumerate(lines[1:], 2):
        row = line.split("\t")
        need(len(row) == 4 and all(row) and row[0] in ("shared", "base", "mod") and row[1] in TYPES,
             f"{path}:{number}: not a manifest row: {line!r}")
        if row[0] not in ("shared", profile):
            continue
        rows.append(tuple(row))
        _, kind, source, value = row
        if kind in ("function", "auxiliary"):    # auxiliary: not in the registration tables
            functions.append(Function(value, source))
        elif kind in ("alias", "variant"):
            need(functions and functions[-1].path == source, f"{path}:{number}: {kind} without a function")
            (functions[-1].aliases if kind == "alias" else functions[-1].variants).append(value)
        elif kind == "dsp":
            programs.append(value)
        else:
            need(source not in tables, f"{path}:{number}: {source} is there twice")
            tables[source] = (kind, int(value))
    names = [n for f in functions for n in (f.name, *f.aliases, *f.variants)]
    need(functions, f"{path}: no functions")
    need(len(names) == len(set(names)), f"{path}: a symbol is there twice")
    need({kind for kind, _ in tables.values()} == {"registration", "dispatch"}, f"{path}: a table is missing")
    need(programs == ["-"] or programs == [str(i) for i in range(len(programs))] and programs,
         f"{path}: the sound programs are incomplete")
    return Manifest(rows, functions, tables, 0 if programs == ["-"] else len(programs))


def chunks(text):
    """a shard's text before its functions, and the text of each function."""
    starts = [match.start() for match in MARKER.finditer(text)]
    need(starts, "a shard without functions")
    return text[:starts[0]], [text[a:b] for a, b in zip(starts, starts[1:] + [len(text)])]
