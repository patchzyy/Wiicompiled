"""Check that the exported programs use every runtime helper and template form the translator can write."""

import argparse
import itertools
import re
import sys
from collections import namedtuple
from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]
CORE = ROOT / "translator" / "src" / "Translator.Core"
INCLUDE = ROOT / "runtime" / "include"
HEADERS = ("guest_abi/guest_abi.h", "dsp/execute.h")
INLINES = "CxxLinearCodeGenerator.Inlines.cs"
SHARDS = "TranslatedBuildShardEmitter.cs"

# marks an interpolation in a C# string. one that only indents reads as a blank.
HOLE = "\0"
INDENTS = ("pad", "inner", "indent")
# the writers append these to a complete helper name.
SUFFIXES = ("Native", "D")

NEXT = re.compile(r'//|/\*|\'|[$@]*"|[()\[\]{}:]')
STRING = re.compile(r'([$@]*)("{3,}|")')
CHARACTER = re.compile(r"'(?:\\[^'\n]+|\\'|[^'\\\n])'")
NAME = re.compile(r"(?:\w+::)*[A-Za-z]\w*")
CALL = re.compile(r"(?<![\w:\0])((?:[A-Za-z_]\w*::)*[A-Za-z_][\w\0]*)"
                  r"(?=\s*(?:<[^;(){}]*>)?\s*[({]|<[^;(){}]*>?$)")
WORD = re.compile(r"(?<![\w\0])[A-Za-z_]\w*(?![\w\0])")
CPP_NOISE = re.compile(r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])+\'', re.S)
TEMPLATE = re.compile(r"template\s*<([^{};]*?)>\s*(?:requires[^{;]*?)?(?:(?:[^(){};]|\[\[.*?\]\])*?)\b(\w+)\s*\(", re.S)
FORM = re.compile(r"\b([A-Za-z_]\w*)\s*(?:<([^<>;(){}]*)>)?\s*(?=[({])")

CONTEXT_CR = "the register cache always rewrites it to the Resident form"
NO_NI = "nothing in Lifting or Translation makes the NoNI targets"
EXCEPTIONS = {
    "GetCRBit": CONTEXT_CR,
    "SetCR": CONTEXT_CR,
    "SetCRFloat": CONTEXT_CR,
    "PPC_Stwcx": "ir name, written as PPC_StwcxWithContext",
    "Program": "prefix of the numbered dsp functions",
    "ReadResolved": "the width behind it is never empty",
    "WriteResolved": "the width behind it is never empty",
}

# parameters with a fixed set of values, by the name the headers give them.
CHOICES = {"W": (0, 1), "Lane": (0, 1), "A": (0, 1), "B": (0, 1), "Step": (-1, 1), "GQR": (0, 4, 5, 6, 7)}
# an identity, not a choice. one call is enough.
IDENTITIES = ("Target",)
# written inside another template of the export, which passes its own argument on.
FORWARDED = {"ExecuteFixed": "RunOp"}
# the one segment address that is not a positive int.
CALLS = ("PPC_ReadSegment(-2147483648)", "PPC_WriteSegment(-2147483648,")

Parameter = namedtuple("Parameter", "type name default")
Inventory = namedtuple("Inventory", "expected known library makes_noni")


def literals(source):
    """Every C# string, also the ones inside an interpolation, as (line, text)."""
    found = []

    def code(at, nested):
        depth = 0
        while match := NEXT.search(source, at):
            at, token = match.start(), match[0]
            if token == "//":
                end = source.find("\n", at)
                at = len(source) if end < 0 else end
            elif token == "/*":
                at = source.index("*/", at) + 2
            elif token == "'":
                character = CHARACTER.match(source, at)
                at = character.end() if character else at + 1
            elif token.endswith('"'):
                at = string(STRING.match(source, at))
            elif nested and depth == 0 and token in "}:":
                return source.index("}", at)
            else:
                depth += (token in "([{") - (token in ")]}")
                at += 1
        return len(source)

    def string(start):
        at, quote, text = start.end(), start[2], []
        raw, verbatim, dollars = len(quote) > 1, "@" in start[1], start[1].count("$")
        brace = "{" * (dollars if raw else min(dollars, 1))
        while not source.startswith(quote, at) or (verbatim and source.startswith('""', at)):
            if at >= len(source):
                raise ValueError("unterminated C# string")
            if verbatim and source.startswith('""', at):
                text.append('"')
                at += 2
            elif source[at] == "\\" and not raw and not verbatim:
                text.append({"n": "\n", '"': '"', "\\": "\\"}.get(source[at + 1], " "))
                at += 2
            elif brace and not raw and source[at:at + 2] in ("{{", "}}"):
                text.append(source[at])
                at += 2
            elif brace and source.startswith(brace, at):
                end = code(at + len(brace), True)
                text.append(" " if source[at + len(brace):end].strip() in INDENTS else HOLE)
                at = end + len(brace)
            else:
                text.append(source[at])
                at += 1
        found.append((source.count("\n", 0, start.start()) + 1, "".join(text)))
        return at + len(quote)

    code(0, False)
    return found


def strip_cpp(text):
    return CPP_NOISE.sub(lambda match: " " if match[0][0] == "/" else '""', text)


def parameters(text):
    result = []
    for part in re.split(r",(?![^<]*>)", text):
        part = " ".join(part.split())
        match = re.fullmatch(r"([^=]+?) (\w+)(?: ?= ?(.+))?", part)
        if match and not re.match(r"(?:typename|class)\b", part):
            result.append(Parameter(match[1], match[2], None if match[3] is None else argument(match[3])))
    return tuple(result)


def declarations(include):
    """Names and templates of the headers a translated file includes."""
    texts = {}

    def visit(path):
        if path in texts:
            return
        source = path.read_text(encoding="utf-8-sig")
        texts[path] = strip_cpp(source)
        for name in re.findall(r'#\s*include\s*["<]([^">]+)[">]', source):
            target = next((folder / name for folder in (path.parent, include) if (folder / name).is_file()), None)
            if target:
                visit(target.resolve())

    for header in HEADERS:
        visit((include / header).resolve())
    kinds, templates = {}, {}
    for text in texts.values():
        for kind, pattern in (("macro", r"#\s*define\s+(\w+)"),
                              ("type", r"\b(?:struct|class|union|enum|using)\s+(?:alignas\([^)]*\)\s*)?(\w+)"),
                              ("function", r"\b([A-Za-z_]\w*)\s*(?:<[^;(){}]*>)?\s*\(")):
            for name in re.findall(pattern, text):
                kinds.setdefault(name, set()).add(kind)
        for declared, name in TEMPLATE.findall(text):
            if values := parameters(declared):
                templates.setdefault(name, set()).add(values)
    return kinds, templates


def sources(core):
    # the RuntimeNative files read the runtime's sources, they write no C++.
    paths = [path for folder in ("CodeGen", "Lifting", "Translation", "Analysis")
             for path in sorted((core / folder).rglob("*.cs")) if not path.name.startswith("RuntimeNative")]
    paths.append(core / "Build" / SHARDS)
    if not any(path.name == INLINES for path in paths):
        raise ValueError(f"missing {INLINES}")
    return paths


def inventory(core, kinds):
    """Runtime names in the translator's strings. Targets the inline tables replace are left out."""
    found, patterns, pieces, replaced, library, makes_noni = {}, {}, set(), set(), {}, False
    for path in sources(core):
        lifts = path.parent.name in ("Lifting", "Translation")
        for line, text in literals(path.read_text(encoding="utf-8-sig")):
            origin = f"{path.name}:{line}"
            names = CALL.findall(text)
            if re.fullmatch(r"[\w\0]+", text):
                pieces.update(filter(None, text.split(HOLE)))
            if NAME.fullmatch(text):
                names.append(text)
                makes_noni |= lifts and "noni" in text.lower()
                if path.name == INLINES and text == text.upper():
                    replaced.add(text)
            for name in names:
                if name.startswith("std::"):
                    library.setdefault(name, origin)
                short = name.split("::")[-1]
                (patterns if HOLE in short else found).setdefault(short, origin)
            for name in WORD.findall(text):
                if kinds.get(name, set()) & {"macro", "type"}:
                    found.setdefault(name, origin)
    if not replaced:
        raise ValueError("missing the inline helper tables")
    # an interpolation in a name holds numbers and words from the translator's other strings.
    filled = f"(?:{'|'.join([r'[0-9]', *map(re.escape, sorted(pieces))])})*"
    for pattern, origin in patterns.items():
        expression = re.compile(filled.join(map(re.escape, pattern.split(HOLE))))
        for name in filter(expression.fullmatch, kinds):
            found.setdefault(name, origin)
    for suffix in SUFFIXES:
        for name, origin in list(found.items()):
            if name + suffix in kinds:
                found.setdefault(name + suffix, origin)
    expected = {name: origin for name, origin in found.items()
                if name in kinds and name[0].isupper() and name.upper() not in replaced and name not in SUFFIXES}
    return Inventory(expected, set(found), library, makes_noni)


def exported(corpus):
    shards = corpus / "build_shards"
    paths = [path for path in sorted(shards.rglob("*")) if path.suffix in (".cpp", ".h", ".inc")]
    paths += [corpus / "dsp_programs.cpp", corpus / "guest_symbols_translated.inc"]
    text = "\n".join(strip_cpp(path.read_text(encoding="utf-8")) for path in paths)
    if "MKW_TRANSLATED_ENTRY(" not in text:
        raise ValueError(f"no translated functions in {shards}")
    return text


def argument(text):
    text = text.strip()
    if text in ("true", "false"):
        return text == "true"
    number = re.fullmatch(r"(-?)(0[xX][0-9a-fA-F]+|\d+)[uUlL]*", text)
    return int(number[1] + number[2], 0) if number else text


def template_gaps(name, declared, forms):
    """forms holds the argument list of every use, None for one without any."""
    defaulted = all(parameter.default is not None for parameter in declared)
    explicit = [form for form in forms if form is not None]
    if not explicit and not defaulted:
        return []  # deduced from the call
    gaps = []
    if defaulted and len(explicit) in (0, len(forms)):
        gaps.append(f"{name} {'without' if explicit else 'with'} template arguments")
    uses = [tuple(form[i] if i < len(form) else parameter.default for i, parameter in enumerate(declared))
            for form in (explicit + [()] if defaulted and None in forms else explicit)]

    def value(parameter, used):
        # a load takes its format from the upper half of the gqr.
        if parameter.name == "GQR" and isinstance(used, int):
            return used >> (16 if name.startswith("PPC_PsqL") else 0) & 7
        return used

    finite = [(i, parameter, (False, True) if parameter.type == "bool" else CHOICES[parameter.name])
              for i, parameter in enumerate(declared) if parameter.type == "bool" or parameter.name in CHOICES]
    seen = {tuple(value(parameter, use[i]) for i, parameter, _ in finite) for use in uses}
    for wanted in itertools.product(*(values for _, _, values in finite)):
        if wanted not in seen:
            values = ", ".join(f"{parameter.name}={used}" for (_, parameter, _), used in zip(finite, wanted))
            gaps.append(f"{name}<{values}>")
    listed = {i for i, _, _ in finite}
    for i, parameter in enumerate(declared):
        if i not in listed and parameter.name not in IDENTITIES and len({use[i] for use in uses}) < 2:
            gaps.append(f"{name} with a second {parameter.name}")
    return gaps


def audit(found, kinds, templates, text, exceptions=EXCEPTIONS, calls=CALLS):
    if not found.expected:
        raise ValueError("empty helper inventory")
    words = set(re.findall(r"[A-Za-z_]\w*", text))
    forms = {}
    for name, arguments in FORM.findall(text):
        forms.setdefault(name, set()).add(tuple(map(argument, arguments.split(","))) if arguments else None)
    problems = [f"{origin}: {name} is not in the export" for name, origin in sorted(found.expected.items())
                if name not in words and (name not in exceptions or
                                          (found.makes_noni and exceptions[name] == NO_NI))]
    problems += [f"{origin}: {name} is not in the export" for name, origin in sorted(found.library.items())
                 if not re.search(rf"{re.escape(name)}\b", text)]
    problems += [f"exception for {name} is stale, the translator no longer writes it"
                 for name in sorted(exceptions.keys() - found.expected.keys())]
    problems += [f"{name} is in the export but not in the translator's strings, the inventory misses it"
                 for name in sorted(forms.keys() & kinds.keys() - found.known)]
    problems += [f"{call} is not in the export" for call in calls if call not in text]
    for name in sorted(found.expected.keys() & templates.keys() & forms.keys()):
        used = forms.get(FORWARDED.get(name), set()) if name in FORWARDED else forms[name]
        for declared in sorted(templates[name], key=str):
            problems += [f"{gap} is not in the export" for gap in template_gaps(name, declared, used)]
    return problems


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("corpus", type=Path, help="WIICOMPILED_FASTGEN_CORPUS export of FastgenCoverageTests")
    args = parser.parse_args()
    try:
        kinds, templates = declarations(INCLUDE)
        found = inventory(CORE, kinds)
        problems = audit(found, kinds, templates, exported(args.corpus))
    except (OSError, ValueError) as error:
        print(f"cannot verify fastgen helpers: {error}", file=sys.stderr)
        return 2
    for problem in problems:
        print(problem, file=sys.stderr)
    print(f"{len(found.expected)} runtime names, {len(EXCEPTIONS)} documented exceptions, {len(problems)} problems")
    return int(bool(problems))


if __name__ == "__main__":
    sys.exit(main())
