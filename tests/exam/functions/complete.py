"""what --complete asks of the made-up programs: there nothing may stay unproven, every function is there for a reason."""
import os

from common import need
from compare import WAYS
from calls import FORMS, MOD_FORMS
from mutate import MISTAKES

TRIALS = 32     # every way in meets every memory profile
ENDS = {"fatal", "limit"}


def backend_gaps(proven, windows=os.name == "nt"):
    """require the actual x64 operation kinds, independently of what the current corpus produced."""
    operations, spills, single_stores = set(), set(), set()
    for line in proven:
        op, width, address, route, frame, storage = line.split()
        if route == "none":
            operations.add((op, int(width), address))
            if (op, width, address, frame) == ("stg.float.0.32", "32", "host", "small"):
                single_stores.add(storage)
        if storage == "spilled":
            spills.add(frame.rsplit(".", 1)[-1])

    missing = []

    def require(op, width, addresses):
        if not any((op, width, address) in operations for address in addresses):
            missing.append(f"backend: no proven {op} {width} {'/'.join(addresses)}")

    # F_CHK (2) and F_HOST (32) identify the two checks. F_IMMB (1) distinguishes constant stores.
    guest = ("base", "offset")
    for flag, addresses in ((2, guest), (32, ("host",))):
        for width in (8, 16, 32):
            for immediate in (0, 1):
                flags = flag | immediate
                require(f"stg.0.{flags}", width, addresses)
                require(f"stg.shared.0.{flags}", width, addresses)
                # narrowing a register creates a fresh value per store. only a word reuses the same register.
                if (windows or flag == 32) and (immediate or width == 32):
                    # short constants stay ordinary stores. longer runs have two paths past the page check.
                    if not immediate:
                        require(f"stg.run.shared.0.{flags}", width, addresses)
                    require(f"stg.fill.shared.0.{flags}", width, addresses)
                    require(f"stg.split.shared.0.{flags}", width, addresses)

    require("range.0.0", 64, ("offset",))
    require("stg.0.32", 64, ("host",))
    require("stg.float.0.32", 64, ("host",))
    for storage in ("register", "spilled"):
        if storage not in single_stores:
            missing.append(f"backend: no proven stg.float.0.32 32 host none small {storage}")

    # without the Windows address-space alias, pairs check the end separately.
    for op in ("ldpair", "stpair", "stscp"):
        require(op + (".shared" if windows else "") + ".0.2", 64, guest)
    for frame in ("large", "probed"):
        if frame not in spills:
            missing.append(f"backend: no proven {frame} frame with spills")
    return missing


def read_expected(path, names):
    """functions that can't return: symbol, how every run of it ends, why. written by whoever makes the programs."""
    if not path.is_file():
        return {}
    expected = {}
    for number, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        row = line.split("\t")
        need(len(row) == 3 and row[1] in ENDS and row[2].strip(), f"{path.name}:{number}: not symbol, {ENDS}, reason")
        need(row[0] in names and row[0] not in expected, f"{path.name}:{number}: {row[0]} is unknown or there twice")
        expected[row[0]] = row[1]
    return expected


def gap(verdict, trials, expected=None, hints=None):
    """why one function isn't proven in one flavour, or None."""
    if verdict.state == "different":
        return verdict.reason
    if expected:
        return None if verdict.ends == {expected: trials} else f"expected {expected} every time, got {dict(verdict.ends)}"
    missing = [way for number, way in enumerate(WAYS) if number not in verdict.ways]
    if verdict.state == "equal" and not missing:
        untried = hints.untried(verdict.finished) if hints else []
        named = ", ".join(f"gqr{index} {'another value' if value is None else f'= {value:08X}'}" for index, value in untried)
        return f"never ran to an end with {named}" if untried else None
    return f"never ran to an end with {', '.join(missing) or 'enough trials'} ({dict(verdict.ends)})"


def unreachable(functions, addresses, routes, shared):
    """variants no call in this profile may use: the mod replaced their function, and clang agrees about every call.
    only those that are also in the game without the mod, where they have to run."""
    result = set()
    for function in functions:
        if routes.get(addresses[function.name]) == {"never"}:
            result |= {v for v in function.variants if v.startswith(f"{function.name}_statefree") and v in shared}
    return result


def gaps(verdicts, trials, expected, variants, reached, unproven, forms, mod_functions, hints):
    """everything that is still open. verdicts: name -> flavour -> Verdict, reached: flavour -> variants.
    mod_functions: how many functions only the mod has, None without a mod."""
    found = []
    for name, flavours in verdicts.items():
        for flavour, verdict in flavours.items():
            reason = gap(verdict, trials, expected.get(name), hints.get(name))
            if reason:
                found.append(f"{name}, {flavour}: {reason}")
    for flavour, names in reached.items():
        found += [f"{name}, {flavour}: nothing calls it" for name in variants if name not in names]
    found += [f"kind {kind}: in no function that was proven" for kind in unproven]
    wanted = FORMS if mod_functions is None else MOD_FORMS
    found += [f"call {' '.join(form)}: no such call" for form in sorted(wanted) if not forms.get(" ".join(form))]
    if mod_functions == 0:
        found.append("the mod has no function of its own")
    return found


def untried(made):
    """mistakes that were never made, so nobody knows whether they would be noticed."""
    return [f"mistake {kind}: no function to put it in" for kind in MISTAKES if not made.get(kind, {}).get("made")]
