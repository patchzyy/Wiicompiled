"""Check debug Coverlet sequence points against the translator's C++ writers."""

import argparse
import json
import re
import sys
import xml.etree.ElementTree as ET
from pathlib import Path


CORE = Path(__file__).resolve().parents[1] / "src" / "Translator.Core"
SHARDS = "TranslatedBuildShardEmitter.cs"
WRITE = re.compile(r"\.\s*(?:Append(?:Line|Format|Join|Block)?|Insert)\s*\(")
EXPRESSION = re.compile(r'(?:=>|\breturn\s+|\?|^:|\s:|\?.*?:)\s*\$?"')
CONTINUED_EXPRESSION = re.compile(r'(?:=>|\breturn|(?<![=!<>])=|\b(?:Emit|Add)\w*\s*\()\s*$')
INTERPOLATED = re.compile(r'(?:^|[\s=(,+?:\[])(?:\$+@?|@\$)"')
LITERAL = re.compile(r'\b(?:Emit|Add)\w*\s*\([^"]*@?"[^"\s]|[\w\]]\s*\+?=\s*@?"[^",\s].*;')
DIAGNOSTIC = re.compile(r'\bthrow\s+new\s+\w+Exception\s*\(')
REWRITE = re.compile(r'\.Replace\s*\(')
REGISTER_CHOICE = re.compile(r'[?:]\s*Ctx\w+Name\s*\(')
CONDITIONAL = re.compile(
    r'^(?:else\s+)?if\s*\(|\?\s*(?:[A-Za-z_]\w*\s*:\s*\$?"|\$?"[^"]*"\s*:\s*(?:\$?"|[A-Za-z_]))'
    r'|' + REGISTER_CHOICE.pattern)
STRING_ARM = re.compile(r'^[?:]\s*(?:[$@]*"|string\.Empty\b)|^' + REGISTER_CHOICE.pattern)
CORPUS_TEST = "Translator.Tests.FastgenCoverageTests.SyntheticBroadwayProgramsReachTheShardWriter"


def check_run(results):
    run = ET.parse(results / "fastgen.trx")
    tests = run.findall(".//{*}UnitTestResult")
    if len(tests) != 1 or tests[0].get("testName") != CORPUS_TEST or tests[0].get("outcome") != "Passed":
        raise ValueError(f"expected one passing test, --filter FullyQualifiedName={CORPUS_TEST}")
    return run


def coverage_report(results, run):
    # vstest copies the collector's original report into the trx deployment directory.
    reports = list(results.rglob("coverage.cobertura.xml"))
    deployment = run.find(".//{*}Deployment")
    links = [element.attrib["href"].replace("\\", "/") for element in run.findall(".//{*}UriAttachment/{*}A")
             if element.get("href", "").endswith("coverage.cobertura.xml")]
    if deployment is None or len(links) != 1:
        raise ValueError("expected one Coverlet attachment in fastgen.trx")
    attachment = results / deployment.attrib["runDeploymentRoot"] / "In" / links[0]
    if attachment not in reports or len(reports) > 2:
        raise ValueError(f"missing or ambiguous Coverlet report in {results}")
    for other in reports:
        if other != attachment and other.read_bytes() != attachment.read_bytes():
            raise ValueError("Coverlet output differs from the corpus test attachment")
    return attachment


def exported_forms(corpus):
    shards = corpus / "build_shards"
    rows = (shards / "fastgen.tsv").read_text(encoding="utf-8").splitlines()
    if not rows or rows[0] != "fastgen\t1":
        raise ValueError("missing synthetic function manifest")
    files = {path for scope, kind, path, _ in (row.split("\t") for row in rows[1:])
             if kind == "function" and scope in ("shared", "base")}
    source = "\n".join((shards / path).read_text(encoding="utf-8") for path in sorted(files))
    symbols = (corpus / "guest_symbols_translated.inc").read_text(encoding="utf-8")
    forms = {
        "state-free guard": "MkwStateFreeAbiEnabled(",
        "state-free one-result call": " = increment_statefree(",
        "state-free two-result call": " = write_xer_ctr_statefree(",
        "resident void native": "TryInvokeResidentNativeCpu<0x8008E000u>(nullptr,",
        "resident result native": "TryInvokeResidentNativeCpu<0x8008E040u>(&r3,",
        "typed native": "InvokeDirectCpu<0x8008E080u>(ctx)",
        "typed floating arguments": "InvokeDirectCpu<0x8008E0C0u>(ctx)",
        "context native": "InvokeDirectCpu<0x8008E100u>(ctx)",
        "registry fallback": "InvokeDirectCpu<0x8008E140u>(ctx)",
        "resident copy fallback": "TryInvokeResidentNativeCpu<0x8008E180u>(nullptr,",
        "known single addition": "PpcFaddsSingleInline(",
        "cached integer comparison": "SetCRResident(cached_cr, cached_xer,",
        "cached float comparison": "SetCRFloatResident(cached_cr,",
        "cached raw condition": "GetCRBitResident(cached_cr, 0, 2)",
        "signed wide local": "    int64_t wide_signed_0 = 0;",
        "unsigned wide local": "    uint64_t wide_unsigned_0 = 0;",
        "rounded local": "    float rounded_0 = 0.0f;",
        "register comparison": "if ((static_cast<uint32_t>(r3) < static_cast<uint32_t>(r4)))",
        "guarded initializer": "MemoryInline::ProbeStackGuard8(",
        "static call with runtime options": "MKW_STATIC_TRANSLATED_CALL(0x80080300u,",
        "static call with FPR guard": "MKW_STATIC_TRANSLATED_GUARDED_CALL(0x",
        "shared LR dispatcher": "lr_continuation_dispatch:",
        "LR lookup": "TranslatedFunctionRegistry::FindByAddressPtr(",
        "switch case": "case 0x80080230u:",
        "stack save GPR": "WriteResolved32(guest_thunk_stack,",
        "stack restore GPR": "ReadResolved32(guest_thunk_stack,",
        "stack save FPR": "WriteResolvedFloat64(guest_thunk_stack,",
        "stack restore FPR": "ReadResolvedFloat64(guest_thunk_stack,",
    }
    found = {name: text in source for name, text in forms.items()}
    for name, address in (("GXLoadPosMtxIndx", "8008E000"), ("OSRestoreInterrupts", "8008E040"),
                          ("GXBegin", "8008E080"), ("GXInitTexObjLOD", "8008E0C0"),
                          ("nw4r::lyt::detail::DrawQuad", "8008E100"), ("EGG::ScnRenderer::CreatePath", "80080300")):
        found[name] = f"GUEST_SYMBOL({name}, 0x{address}u)" in symbols
    return found


def table_forms(corpus):
    found = {}
    for label, root, symbol, pointer in (
            ("body", corpus / "build_shards", "func_80004000", True),
            ("public", corpus / "public_entry" / "shards", "func_80520400", False)):
        rows = (root / "fastgen.tsv").read_text(encoding="utf-8").splitlines()
        if not rows or rows[0] != "fastgen\t1":
            raise ValueError(f"missing {label} table manifest")
        for table in ("registration", "dispatch"):
            records = [line.strip() for scope, kind, path, _ in (row.split("\t") for row in rows[1:])
                       if scope == "base" and kind == table
                       for line in (root / path).read_text(encoding="utf-8").splitlines()
                       if line.strip().startswith("{0x") and f"&{symbol}," in line]
            suffix = f", MKW_TRANSLATED_BODY_POINTER({symbol})}}," if pointer else ", false},"
            found[f"{label} {table} record"] = len(records) == 1 and records[0].endswith(suffix)
    return found


def instruction_forms(corpus):
    # use the decoder's acceptance tables independently of the generator's sampling and deduplication.
    catalog = (CORE / "Disassembly" / "BroadwayInstructionSet.cs").read_text(encoding="utf-8-sig")
    tables = {name: set(map(int, re.findall(r"\d+", values))) for name, values in re.findall(
        r"HashSet<int>\s+(\w+)\s*=\s*\[([\d,\s]+)\]", catalog)}
    expected = {"Primary", "PairedArithmetic", "PairedExtended", "Branch", "Integer", "IntegerOverflow",
                "IntegerUpdates", "Single", "Double", "DoubleExtended"}
    if set(tables) != expected:
        raise ValueError("Broadway opcode catalog changed, update the form inventory")
    by_primary = {}
    for line in (corpus / "instructions.tsv").read_text(encoding="utf-8-sig").splitlines():
        _, encoded, _ = line.split("\t")
        word = int(encoded, 16)
        by_primary.setdefault(word >> 26, set()).add(word)
    found = {}

    def require(label, required, seen):
        for form in sorted(required):
            found[f"{label} {form}"] = form in seen

    require("primary", tables["Primary"], by_primary)
    # bit zero is LK on bclr/bcctr and Rc on record-capable forms.
    # stwcx. requires Rc even though there is no plain form.
    optional = {
        "Integer": tables["IntegerOverflow"] | {
            11, 24, 26, 28, 60, 75, 124, 284, 316, 412, 444, 476, 536, 792, 824, 922, 954
        },
        "PairedExtended": tables["PairedExtended"] - {0, 32, 64, 96, 1014},
        "DoubleExtended": tables["DoubleExtended"] - {0, 32, 64},
        "Branch": {16, 528},
    }
    for opcode, table, mask in ((4, "PairedArithmetic", 31), (4, "PairedExtended", 1023),
                                (19, "Branch", 1023), (31, "Integer", 1023), (59, "Single", 31),
                                (63, "Double", 31), (63, "DoubleExtended", 1023)):
        variants = {((word >> 1) & mask, word & 1) for word in by_primary.get(opcode, ())}
        extended = {xo for xo, _ in variants}
        require(table, tables[table], extended)
        either = optional.get(table, tables[table])
        always = {150} if table == "Integer" else set()
        require(f"{table} {'LK' if table == 'Branch' else 'Rc'}",
                {(xo, bit) for xo in either for bit in (0, 1)} | {(xo, 1) for xo in always}, variants)
        require(f"{table} reserved zero", tables[table] - either - always,
                {xo for xo, bit in variants if not bit})
        if table == "Integer":
            overflow = {512 + xo for xo in tables["IntegerOverflow"]}
            require("overflow", overflow, extended)
            require("overflow Rc", {(xo, bit) for xo in overflow for bit in (0, 1)}, variants)
    for opcode in (16, 18):
        require(f"opcode {opcode} AA/LK", range(4), {word & 3 for word in by_primary.get(opcode, ())})
    for opcode in (56, 57, 60, 61):
        require(f"opcode {opcode} psq control", range(16), {(w >> 12) & 15 for w in by_primary.get(opcode, ())})
    for xo in (6, 7, 38, 39):
        seen = {(w >> 7) & 15 for w in by_primary.get(4, ()) if (w >> 1) & 63 == xo}
        require(f"xo {xo} indexed psq control", range(16), seen)
    for opcode in (3, 7, 8, 10, 11, 12, 13, 14, 15, 24, 25, 26, 27, 28, 29):
        require(f"opcode {opcode} immediate", {0, 1, 0x7FFF, 0x8000, 0xFFFF},
                {word & 0xFFFF for word in by_primary.get(opcode, ())})
    for opcode in (20, 21, 23):
        seen = {((w >> 11) & 31, (w >> 6) & 31, (w >> 1) & 31, w & 1) for w in by_primary.get(opcode, ())}
        require(f"opcode {opcode} rotate", {(s, b, e, rc) for s in (0, 1, 31) for rc in (0, 1)
                                          for b, e in ((0, 31), (31, 0), (24, 7), (5, 5), (4, 27))}, seen)
    for xo in (339, 467):
        seen = {((w >> 16) & 31) | ((w >> 6) & 992) for w in by_primary.get(31, ()) if (w >> 1) & 1023 == xo}
        require(f"xo {xo} spr", {1, 8, 9, 26, 27, 268, 269, 912, 919, 920, 1008, 1009}, seen)
    return found


def expression_site(lines, index):
    text = lines[index].strip()
    if not (INTERPOLATED.search(text) or LITERAL.search(text)):
        return False
    # exception messages can span several interpolated strings.
    while index and lines[index - 1].rstrip().endswith(("(", "+")):
        index -= 1
    return not DIAGNOSTIC.search(lines[index]) and not re.search(r'\bconst\s+string\b', text)


def branch_origin(lines, number):
    # coverlet can credit both literal lines whenever the opening statement runs.
    origin = number
    while origin > 1 and lines[origin - 1].lstrip().startswith(("?", ":")):
        origin -= 1
    if origin > 2 and lines[origin - 2].strip() == "{" and " = new " in lines[origin - 3]:
        return origin - 2 if CONDITIONAL.search(lines[number - 1].strip()) or origin != number else None
    if origin == number:
        return None
    first = lines[origin].strip()
    second = lines[origin + 1].strip() if origin + 1 < len(lines) else ""
    paired = first.startswith("?") and (STRING_ARM.match(first) or STRING_ARM.match(second))
    if origin > 1 and lines[origin - 2].rstrip().endswith("(") and WRITE.search(lines[origin - 2]):
        origin -= 1
    if paired or WRITE.search(lines[origin - 1]) or CONDITIONAL.search(lines[number - 1].strip()):
        return origin
    return None


def sites(path, branch_origins=None):
    # debug sequence points use one-based source lines, including interpolated strings.
    in_traits = in_table = False
    lines = path.read_text(encoding="utf-8-sig").splitlines()
    for number, line in enumerate(lines, 1):
        text = line.strip()
        if not text or text.startswith(("//", "/*", "*")):
            continue
        if path.name == SHARDS:
            if text.startswith("private static "):
                in_traits = "BuildTraitsHeader(" in text
                in_table = False
            if text.startswith("source.Append"):
                in_table = True
            if "source.ToString()" in text:
                in_table = False
            # the same class also writes json, tsv and cmake files.
            if not (in_traits or in_table or "MKW_STATIC_TRANSLATED_" in text):
                continue
        default_value = re.search(r'(?:\breturn\s+|^[?:]\s*)string\.Empty\b', text)
        continued = (number > 1 and text.startswith(('"', '$"')) and
                     CONTINUED_EXPRESSION.search(lines[number - 2]))
        if (WRITE.search(text) or EXPRESSION.search(text) or continued or REWRITE.search(text) or default_value
                or REGISTER_CHOICE.search(text) or expression_site(lines, number - 1)):
            if branch_origins is not None and (origin := branch_origin(lines, number)):
                branch_origins[path.name, number] = (path.name, origin)
            yield number, text


def inventory(core, branch_origins=None):
    codegen = core / "CodeGen"
    paths = [*sorted(codegen.glob("Cxx*.cs")), codegen / "DspProgramGenerator.cs",
             codegen / "RuntimeConfigGenerator.cs", codegen / "RepresentationFormatter.cs", core / "Build" / SHARDS]
    if not (codegen / "CxxLinearCodeGenerator.cs").is_file():
        raise ValueError("missing C++ function writer")
    return {(path.name, line): text for path in paths for line, text in sites(path, branch_origins)}


def probes(xml):
    hits = {}
    for package in ET.parse(xml).iter("package"):
        if package.get("name") != "Translator.Core":
            continue
        for typ in package.findall("classes/class"):
            name = typ.attrib["filename"].replace("\\", "/").split("/")[-1]
            for line in typ.findall("lines/line"):
                key = (name, int(line.attrib["number"]))
                count = int(line.attrib["hits"])
                # an inline conditional can hit the condition without writing anything.
                branches = line.get("condition-coverage")
                previous, complete = hits.get(key, (0, None))
                if branches:
                    complete = complete is not False and branches.startswith("100%")
                hits[key] = previous + count, complete
    if not hits:
        raise ValueError("missing Translator.Core debug coverage")
    return hits


def audit(expected, measured, branch_origins=None):
    if not expected:
        raise ValueError("empty C++ emitter inventory")
    rows = []
    for key, source in sorted(expected.items()):
        file, line = key
        count, complete = measured.get(key, (0, False))
        origin = branch_origins.get(key) if branch_origins else None
        if origin:
            origin_count, origin_complete = measured.get(origin, (0, None))
            if complete is not False:
                complete = origin_complete if origin_count > 0 else None
        # a recorded partial branch is conclusive even for syntax the inventory hasn't seen before.
        covered = count > 0 and complete is not False and (complete is True or not (origin or CONDITIONAL.search(source)))
        reason = None
        if not covered:
            reason = ("no debug sequence point" if key not in measured else
                      "not executed by exported corpus" if not count else
                      "missing branch evidence" if complete is None else "incomplete branch coverage")
        rows.append(dict(file=file, line=line, hits=count, covered=covered, source=source, reason=reason))
    missing = sum(not row["covered"] for row in rows)
    return dict(status="fail" if missing else "pass", sites=len(rows), missing=missing, emitters=rows)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("results", type=Path, help="fresh dotnet test --collect:'XPlat Code Coverage' results directory")
    parser.add_argument("--corpus", required=True, type=Path, help="WIICOMPILED_FASTGEN_CORPUS export from this test")
    args = parser.parse_args()
    try:
        report_path = coverage_report(args.results, check_run(args.results))
        branch_origins = {}
        expected = inventory(CORE, branch_origins)
        report = audit(expected, probes(report_path), branch_origins)
        report["test"] = CORPUS_TEST
        report["forms"] = exported_forms(args.corpus) | instruction_forms(args.corpus) | table_forms(args.corpus)
        for name, found in report["forms"].items():
            if not found:
                print(f"missing exported form: {name}", file=sys.stderr)
                report["status"] = "fail"
        (args.results / "fastgen-coverage.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        for row in report["emitters"]:
            if not row["covered"]:
                print(f"{row['file']}:{row['line']}: {row['reason']}: {row['source']}", file=sys.stderr)
        print(f"{report['sites']} C++ emission sites, {report['missing']} untested")
        return int(report["status"] != "pass")
    except (OSError, ValueError, KeyError, ET.ParseError) as error:
        print(f"cannot verify fastgen coverage: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
