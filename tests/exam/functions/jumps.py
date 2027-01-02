"""a landing under the wrong owner, put into the c++ fastgen reads. the runtime finds a saved setjmp by its owner."""
import re

from common import need
from manifest import chunks

KIND = "wrong landing owner"
FRAME = "GuestJumpFrame jump_frame;"
LANDING = re.compile(r"(?<=\bjump_frame\.TakeLanding\(ctx, 0x)[0-9A-F]{8}(?=u\))")


def wrong_owners(texts, sources, usable):
    """every usable function that can land again names another owner.
    returns the names of these functions and the text of their files."""
    names, changed = set(), {}
    for path, functions in sources.items():
        if FRAME not in texts[path]:
            continue
        before, bodies = chunks(texts[path])
        for index, function in enumerate(functions):
            if FRAME not in bodies[index] or function.name not in usable:
                continue
            bodies[index], found = LANDING.subn(lambda match: f"{int(match[0], 16) ^ 4:08X}", bodies[index])
            need(found == 1, f"{function.name}: {found} landings with an owner")
            names.add(function.name)
            changed[path] = before + "".join(bodies)
    return names, changed
