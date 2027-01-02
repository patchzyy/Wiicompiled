"""what fastgen decided about every call. clang has to agree with all of it."""
from collections import Counter

from common import Failed, NotRun, execute, need, parallel
from image import HEADER, reference_flags

CONSTRUCTS = {"static", "static_guarded", "direct", "named", "resident", "statefree", "return_guard", "indirect", "jump", "longjmp"}
ROUTES = {"body", "body_guarded", "native", "native_typed", "native_pure", "registry", "dispatched", "statefree", "never", "runtime"}

# the made-up programs need every one of these. each is another path through fastgen
FORMS = {
    ("static", "body"), ("static_guarded", "body_guarded"), ("named", "body"),
    ("direct", "native"), ("direct", "native_typed"), ("direct", "native_pure"), ("direct", "registry"),
    ("resident", "native_pure"), ("resident", "runtime"), ("resident", "never"),
    ("statefree", "runtime"), ("return_guard", "runtime"),
    ("indirect", "dispatched"), ("jump", "dispatched"), ("longjmp", "registry"),
}
# only a mod can replace a function with one that breaks the caller's assumptions
MOD_FORMS = FORMS | {("direct", "body_guarded"), ("statefree", "never"), ("return_guard", "never")}


def read_forms(text):
    """(construct, route) -> how often."""
    forms = Counter()
    for line in text.splitlines():
        row = line.split("\t")
        need(len(row) == 5 and row[2] in CONSTRUCTS and row[4] in ROUTES, f"not a call the exam knows: {line!r}")
        forms[row[2], row[4]] += 1
    return forms


def state_free_routes(text):
    """guest address -> every route a state-free call to it takes."""
    routes = {}
    for line in text.splitlines():
        _, _, construct, target, route = line.split("\t")
        if construct == "statefree":
            routes.setdefault(int(target, 16), set()).add(route)
    return routes


def compile_checks(builder, path, log, precompiled=None):
    """None when clang agrees with the whole file, otherwise what it said."""
    # the header may only come first where it does anyway
    ready = ["-include-pch", precompiled] if precompiled and path.read_text(encoding="utf-8").startswith(HEADER) else []
    command = [builder.setup.cxx, *reference_flags(builder.setup), *builder.include(), *ready, "-fsyntax-only", path]
    try:
        execute(command, log, Failed)
    except Failed as error:
        said = log.read_text(encoding="utf-8", errors="replace")
        first = next((line for line in said.splitlines() if "static assertion failed" in line), None)
        # any other error says nothing about the calls
        if first is None:
            raise NotRun(f"cannot compile {path.name}: {error}") from error
        return first
    return None


def check(builder, objects):
    """compiles the conditions of every shard, after making sure that a wrong one is noticed."""
    files = sorted(objects.glob("checks_*.cpp"))
    need(files and len(files) == len(builder.sources), f"{len(files)} files with conditions for {len(builder.sources)} shards")
    forms = read_forms((objects / "calls.tsv").read_text(encoding="utf-8"))
    logs = builder.setup.out / "calls"
    logs.mkdir()
    result = {"shards": len(files), "sites": sum(forms.values()), "conditions": 0, "wrong": [],
              "forms": {" ".join(form): count for form, count in sorted(forms.items())}}
    example = None
    for path in files:
        text = path.read_text(encoding="utf-8")
        result["conditions"] += text.count("static_assert(")
        if example is None and "== true);" in text:
            example = text.replace("== true);", "== false);", 1)
    precompiled = builder.precompile(logs, reference_flags(builder.setup))
    if forms:
        need(example, "calls, but no condition to try a mistake with")
        broken = logs / "broken.cpp"
        broken.write_text(example, encoding="utf-8", newline="\n")
        need(compile_checks(builder, broken, logs / "broken.log", precompiled), "clang accepts a wrong condition")
    said = parallel(lambda path: compile_checks(builder, path, logs / f"{path.stem}.log", precompiled), files)
    precompiled.unlink()
    result["wrong"] = [f"{path.name}: {line}" for path, line in zip(files, said) if line]
    return result
