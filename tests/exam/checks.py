"""what the gates decide, apart from how they get their input. each of these is also fed something wrong."""
import json
import re
import xml.etree.ElementTree as ElementTree
from collections import Counter
from pathlib import Path

from common import Failed, need


def release_files(listed, archived, unpacked):
    """path -> sha256 three times: what sdk.json says, what is in the release file, what was tested."""
    need(listed, "sdk.json lists no files")
    for what, found in (("the release file", archived), ("the tested sdk", unpacked)):
        wrong = sorted(path for path in listed.keys() | found.keys() if listed.get(path) != found.get(path))
        if wrong:
            raise Failed(f"{what} doesn't match sdk.json: {wrong[:5]}")


def builds(first, second, limits, ghz, game):
    """two clean builds of one game. returns the seconds on the target."""
    for field in ("exeSha256", "objects", "fingerprint"):
        need(first.get(field) and second.get(field), f"a build says nothing about {field}")
    for field in ("exeSha256", "objects", "fingerprint", "programs", "skippedPrograms"):
        if first.get(field) != second.get(field):
            raise Failed(f"building twice gives another {field}")
    if not first["gameId"].startswith(game["id"]) or bool(first["mod"]) != game["mod"]:
        raise Failed(f"this is {first['gameId']}{' with a mod' if first['mod'] else ''}, not the game of the plan")
    if first.get("skippedPrograms"):
        raise Failed(f"skipped programs: {first['skippedPrograms']}")
    if first["unprovenKinds"]:
        raise Failed(f"uses {len(first['unprovenKinds'])} unproven kinds of code")
    need(ghz > 0, "host_ghz is missing")
    times = {}
    for step in ("compile", "link", "total"):
        times[step] = round(max(b["seconds"][step] for b in (first, second)) * ghz / limits["target_ghz"], 1)
    build_times(times, limits)
    return times


def build_times(times, limits):
    for step in ("compile", "link"):
        need(times[step] > 0, f"no time for {step}")
        if times[step] > limits[f"{step}_seconds"]:
            raise Failed(f"{step} takes {times[step]} s on the target, {limits[step + '_seconds']} s are allowed")


def counts(*values):
    need(all(type(value) is int and value > 0 for value in values), f"nothing was counted: {values}")


def checksums(*values):
    need(all(isinstance(value, str) and re.fullmatch("[0-9a-f]{64}", value) for value in values), f"not the checksum of a file: {values}")


def kinds(used, proven, shipped):
    need(used, "no build used any kind of code")
    if used - proven:
        raise Failed(f"{len(used - proven)} kinds were never proven: {sorted(used - proven)[:5]}")
    if shipped - proven:
        raise Failed(f"the sdk calls {len(shipped - proven)} kinds proven that are not: {sorted(shipped - proven)[:5]}")
    if used - shipped:
        raise Failed(f"{len(used - shipped)} kinds are missing from the sdk's list")


def calls(report):
    """what functions/calls.py found."""
    need(report, "the conditions of the calls were not compiled")
    if report["wrong"]:
        raise Failed(f"clang decides {len(report['wrong'])} differently: {report['wrong'][:3]}")
    need(report["shards"] > 0 and report["sites"] > 0 and report["conditions"] > 0, "no calls")
    return {name: report[name] for name in ("shards", "sites", "conditions")}


def native_build(cache, sources, cpu):
    """cache: what CMakeCache.txt says. tests of another checkout or processor level prove nothing here."""
    home = cache.get("CMAKE_HOME_DIRECTORY")
    need(home and Path(home).resolve() in [Path(s).resolve() for s in sources], f"a build of {home}, not of this checkout")
    levels = {cache[name] for name in ("MKW_X86_CPU_PROFILE", "FASTGEN_X86_PROFILE") if name in cache}
    need(levels == {cpu}, f"a build for {sorted(levels)}, not {cpu}")


def junit(text, required):
    """every test ran and passed, and the ones the plan names are among them."""
    cases = list(ElementTree.fromstring(text).iter("testcase"))
    need(cases, "no tests")
    for case in cases:
        name = case.get("name")
        if case.find("failure") is not None or case.find("error") is not None or case.get("status") == "fail":
            raise Failed(f"{name} failed")
        need(case.find("skipped") is None and case.get("status", "run") == "run", f"{name} was skipped")
    missing = set(required) - {case.get("name") for case in cases}
    need(not missing, f"missing tests: {sorted(missing)}")
    return len(cases)


def trx(text):
    """the same for dotnet's format."""
    outcomes = Counter(e.get("outcome") for e in ElementTree.fromstring(text).iter() if e.tag.endswith("}UnitTestResult"))
    need(outcomes, "no tests")
    if outcomes["Failed"]:
        raise Failed(f"{outcomes['Failed']} tests failed")
    need(set(outcomes) == {"Passed"}, f"tests that didn't run: {dict(outcomes)}")
    return outcomes["Passed"]


def unittests(code, text):
    ran = re.search(r"^Ran (\d+) tests? in ", text, re.M)
    last = text.strip().splitlines()[-1] if text.strip() else ""
    if last.startswith("FAILED") or (ran and code not in (0, 5)):
        raise Failed(last or "tests failed")
    need(ran and int(ran[1]) > 0 and code == 0, "no tests")
    need(last == "OK", f"not every test ran: {last}")
    return int(ran[1])


PREFIXES = {"lock", "rep", "repe", "repz", "repne", "repnz", "data16", "notrack", "cs", "ds", "es", "fs", "gs", "ss", "addr32"}
# what came after x86-64-v2. tzcnt is missing: older processors read it as bsf, which is what compilers mean by it
NEWER = re.compile(r"v(?!err|erw|mcall|mlaunch|mresume|mxo|mrun|mload|msave|mread|mwrite|mptr|mclear|mfunc|mmcall)[a-z0-9]+|movbe[wlq]?|"
                   r"(?:andn|bextr|bls(?:i|r|msk)|bzhi|mulx|pdep|pext|rorx|sarx|shlx|shrx|adcx|adox)[lq]?|lzcnt[wlq]?|"
                   r"aes\w+|pclmul\w+|sha(?:1|256)\w+|k(?:mov|and|or|xor|not|test|ortest|add|unpck|shift)\w+")
CODE = re.compile(r"^\s*([0-9a-f]+):\s+(.*)$")
SYMBOL = re.compile(r"^[0-9a-f]+ <(.*)>:$")


def newer_instructions(lines):
    """(symbol, address, instruction) of everything in a disassembly that an x86-64-v2 processor can't run."""
    symbol, found, count = "", [], 0
    for line in lines:
        name = SYMBOL.match(line)
        if name:
            symbol = name[1]
            continue
        code = CODE.match(line)
        if not code:
            continue
        count += 1
        words = [w for w in code[2].split() if w not in PREFIXES]
        if words and NEWER.fullmatch(words[0]):
            found.append((symbol, int(code[1], 16), words[0]))
    return found, count


def exceptions(rules, rid, repo):
    """code that only runs after a check of the processor. it is either named, for a library whose version we choose,
    or given by address, for a file without names whose code has to be the one that was looked at."""
    result = []
    for rule in rules:
        need(rule.get("reason"), f"an exception without a reason: {rule}")
        need({"on", "files", "reason"} < set(rule) and
             set(rule) - {"on", "files", "reason"} in ({"functions", "source"}, {"code", "ranges"}), f"unclear exception: {rule}")
        need(rule["on"] and set(rule["on"]) <= {"win-x64", "linux-x64"}, f"an exception for no known system: {rule['on']}")
        need(rule["files"] and all(re.fullmatch(r"(?:tools|assets|lib)/[\w./+-]+", f) for f in rule["files"]),
             f"an exception names every file it is for: {rule['files']}")
        if "functions" in rule:
            places = rule["functions"]
            need(places and all(re.fullmatch(r"\w+", name) for name in places), f"an exception names every function: {places}")
        else:
            need(re.fullmatch(r"[0-9a-f]{64}", rule["code"]), f"an exception without the checksum of its code: {rule['files']}")
            places = [tuple(int(end, 16) for end in text.split("-")) for text in rule["ranges"]]
            need(places and all(len(place) == 2 and place[0] < place[1] for place in places) and
                 all(a[1] <= b[0] for a, b in zip(places, places[1:])), f"bad ranges for {rule['files']}")
        need(len(set(places)) == len(places), f"an exception names something twice: {rule['files']}")
        if rid not in rule["on"]:
            continue
        if "functions" in rule:
            file, text = rule["source"]["file"], rule["source"]["text"]
            if not text or text not in (repo / file).read_text(encoding="utf-8"):
                raise Failed(f"{file} has another version now, look at the exceptions for {rule['files']} again")
        result.append({**rule, "places": places})
    return result


def instructions(found, rules, code):
    """found: file -> newer_instructions, rules: exceptions, code: file -> binaries.code. every part of a rule has to be used."""
    wrong, unused = [], []
    allowed = {}
    for rule in rules:
        for file in rule["files"]:
            if file not in found:
                unused.append(f"{file}, which isn't there")
                continue
            base = 0
            if "code" in rule:
                image = code(file)
                base = image.base
                if image.sha256 != rule["code"]:
                    raise Failed(f"{file} has other code than its exceptions are for, it is {image.sha256} now")
            allowed.setdefault(file, []).append((rule, base, set()))
    for file, places in found.items():
        for symbol, address, instruction in places:
            for rule, base, used in allowed.get(file, []):
                place = next((p for p in rule["places"] if (p[0] <= address - base < p[1] if "code" in rule else p == symbol)), None)
                if place is not None:
                    used.add(place)
                    break
            else:
                wrong.append(f"{file}: {symbol or 'no symbol'} {address:#x}: {instruction}")
    if wrong:
        raise Failed(f"{len(wrong)} places need a newer processor: {wrong[:8]}")
    for file, entries in allowed.items():
        for rule, _, used in entries:
            unused += [f"{file} {p if isinstance(p, str) else '-'.join(f'{end:x}' for end in p)}" for p in rule["places"] if p not in used]
    if unused:
        raise Failed(f"{len(unused)} exceptions nothing needs any more: {unused[:8]}")


def linked_only(arguments):
    """a program without a search path of its own loads the system's libraries, never the ones it was linked with."""
    for argument in arguments:
        if argument.startswith("-R") or "rpath" in argument:
            raise Failed(f"programs look for libraries in their own folder: {argument}")


def program_report(code, report):
    """the rules for every program that decides something itself: exit code and report have to agree."""
    status = report.get("status") or {True: "pass", False: "fail"}.get(report.get("passed"))
    need(status in ("pass", "fail", "not_run"), "a report without a status")
    reason = report.get("reason") or "; ".join(map(str, report.get("errors", []))) or "no reason given"
    if status == "fail":
        raise Failed(reason)
    need(status == "pass", reason)
    need(code == 0, f"the report says pass, the program ended with {code}")
    need(not report.get("skipped"), f"{report.get('skipped')} results were skipped")


def memory_order(report, limits, complete):
    """how the candidate reads and writes guest memory. every function of the made-up programs, a fixed number of a game's."""
    need(report.get("check") == "memory-order" and bool(report.get("complete")) == complete, "another kind of test ran")
    functions = report.get("functions") or {}
    order_functions(functions, limits, complete)
    kinds = {name: kind for name, kind in (report.get("mistakes") or {}).items() if isinstance(kind, dict)}
    need(any(kind.get("made") for kind in kinds.values()) and
         all(kind.get("noticed") for kind in kinds.values() if kind.get("made")), "the test missed a kind of mistake")
    need(not complete or all(kind.get("made") for kind in kinds.values()), "not every kind of mistake was tried")
    return functions


def order_functions(functions, limits, complete):
    total, tested, equal = (functions.get(name, 0) for name in ("total", "tested", "equal"))
    need(0 < total and tested == (total if complete else min(total, limits["memory_order_functions"])),
         f"{tested} of {total} functions were looked at")
    if functions.get("different") or equal < limits["functions_finished"] * tested or complete and equal != tested:
        raise Failed(f"only {equal} of {tested} functions use memory as stated")


def counted_calls(report, cases, mod):
    """cases: sha256 of every recording that had to be played. mod: the game has hooks of a mod, they all count."""
    need(report.get("check") == "counted-calls", "a report about something else")
    need(sorted(row.get("case_sha256", "") for row in report.get("recordings", [])) == sorted(cases), "other recordings were played")
    need(all(row.get("frames", 0) > 0 and row.get("calls", 0) > 0 for row in report["recordings"]), "a recording without calls")
    if report.get("different") or report.get("rules"):
        raise Failed("the report says pass and lists calls that differ")
    need((report.get("broken_example") or {}).get("noticed"), "no broken example was noticed")
    sites, hooks = report.get("sites") or {}, report.get("mod_hooks") or {}
    need(sites.get("reached"), "no call was reached")
    if hooks.get("missing"):
        raise Failed(f"{len(hooks['missing'])} mod hooks were never run")
    need(not mod or hooks.get("total"), "no hooks of the mod were found")
    return {"sites": sites, "decisions": report.get("decisions"), "recordings": report["recordings"],
            "mod_hooks": {**hooks, "direct": len(hooks.get("direct", []))}}


def scenes(played, wanted):
    """played: the scene of every case that passed. a name counts because the case checks the game's state for it."""
    states = {}
    for scene in played:
        if scene.get("name"):
            need(scene["name"] not in states, f"{scene['name']} was played twice")
            need(scene.get("expected"), f"{scene['name']} checks nothing")
            states[scene["name"]] = json.dumps([scene["expected"], scene.get("checkpoints")], sort_keys=True)
    missing = [name for name in wanted if name not in states]
    need(not missing, f"no scene for {missing}")
    need(len(set(states.values())) == len(states), "two scenes expect the same of the game, so they don't show two things")
    return sorted(states)


def evidence(entry, files, gate, candidate, rid, cpu, count):
    """something only people can do, written down for exactly these files."""
    need(entry.get("schema") == 1 and entry.get("gate") == gate, "not evidence for this")
    if entry.get("candidate") != candidate:
        raise Failed("this was done with other files")
    need(entry.get("rid") == rid and entry.get("cpu") == cpu, "this was done on another system or processor")
    if entry.get("result") != "pass":
        raise Failed(entry.get("notes") or "it didn't work")
    need(entry.get("by") and entry.get("date") and entry.get("notes"), "who did what, and when?")
    need(entry.get("count", 0) >= count, f"{entry.get('count', 0)} of {count}")
    need(entry.get("files") and entry["files"] == files, "the files that show it are missing or changed")
