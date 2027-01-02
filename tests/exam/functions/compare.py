"""decides what two result files of the function test mean."""
from collections import Counter
from dataclasses import dataclass, field

from common import NotRun, need

FINISHED = {"returned", "unwound", "jumped", "trapped"}
DEFINITE = FINISHED | {"limit", "fatal"}     # both versions have to end like this at the same point
OPEN = {"timeout", "pages"}                  # depends on how fast or how careful the code is
OUTCOMES = DEFINITE | OPEN | {"crash", "host-state", "hang"}
ENOUGH = 3
# what a trial is for, its number modulo 4. main.cpp does it
WAYS = ("the plain entry", "a call that throws", "another rounding mode", "the public entry")


@dataclass
class Results:
    items: dict = field(default_factory=dict)       # "f12" -> [(outcome, events, digest)]
    places: dict = field(default_factory=dict)      # "f12" -> trial -> numbers of the places that ran in it
    variants: dict = field(default_factory=dict)    # the same for variants

    def add(self, part):
        """the results of other items."""
        self.items |= part.items
        self.places |= part.places
        self.variants |= part.variants


def parse(text, results, complete):
    """adds one process's output. returns the item it ended in when it didn't get to the end."""
    lines = text.split("\n")
    need(lines[-1] == "" or not complete, "a result file was cut off")
    current, ended = None, False
    for line in lines[:-1]:
        need(not ended, "text after the end of a result file")
        words = line.split(" ")
        if line == "end":
            ended = True
        elif words[0] == ">" and len(words) == 2:
            current = words[1]
            need(current not in results.items, f"{current} ran twice")
            results.items[current] = []
        elif words[0] in ("c", "v") and len(words) > 1 and current and results.items[current]:
            # belongs to the trial in the line before
            kept = results.places if words[0] == "c" else results.variants
            trials, number = kept.setdefault(current, {}), len(results.items[current]) - 1
            need(number not in trials, f"{current}: two lists of the same kind for trial {number}")
            trials[number] = [int(word) for word in words[1:]]
        else:
            need(current and len(words) == 4 and words[1] in OUTCOMES and len(words[3]) == 16 and
                 int(words[0]) == len(results.items[current]), f"not a result: {line!r}")
            results.items[current].append((words[1], int(words[2]), words[3]))
    need(ended or not complete, "a result file has no end")
    return None if ended else current


@dataclass
class Verdict:
    state: str      # equal | different | unfinished | again
    reason: str = ""
    ways: frozenset = frozenset()               # of the trials that finished
    ends: Counter = field(default_factory=Counter)   # how the trials ended that are the same in both
    finished: frozenset = frozenset()           # their numbers
    places: dict = field(default_factory=dict)  # trial -> what ran in the candidate
    variants: dict = field(default_factory=dict)


def exercised(verdict, stopped=False, kind="places"):
    """what ran in every trial that counts: the ones that finished and were the same in both. kind: places or variants.
    stopped: the function always ends in the same place on purpose, and every trial did."""
    ran = getattr(verdict, kind)
    if stopped:
        return list(ran.values())
    if verdict.state != "equal":
        return []
    return [ran[trial] for trial in verdict.finished if trial in ran]


def judge(reference, candidate, trials, final=False):
    """reference and candidate: the trials of one function. different wins over everything else."""
    finished, ends, again = set(), Counter(), False
    for version in (reference, candidate):
        ended = version and version[-1][0] in ("crash", "hang")
        if len(version) != trials and not ended:
            raise NotRun(f"{len(version)} of {trials} trials")
    for number in range(trials):
        pair = [v[number] if number < len(v) else None for v in (reference, candidate)]
        if None in pair:
            # a crash ends the process, so what comes after it is unknown on that side only
            break
        ours, theirs = pair[1][0], pair[0][0]
        if "host-state" in (ours, theirs):
            return Verdict("different", f"trial {number}: a register of the caller is lost ({theirs}, {ours})")
        if ours in OPEN or theirs in OPEN:
            if ours in OPEN and theirs in OPEN:
                ends[ours] += 1
            elif final:
                return Verdict("different", f"trial {number}: {theirs} became {ours}")
            else:
                again = True
        elif "crash" in (ours, theirs) or "hang" in (ours, theirs):
            if ours != theirs:
                return Verdict("different", f"trial {number}: {theirs} became {ours}")
            ends[ours] += 1
        elif pair[0] != pair[1]:
            what = f"{theirs} became {ours}" if ours != theirs else (
                f"{pair[0][1]} events became {pair[1][1]}" if pair[0][1] != pair[1][1] else "other registers, memory or calls")
            return Verdict("different", f"trial {number}: {what}")
        else:
            ends[ours] += 1
            if ours in FINISHED:
                finished.add(number)
    if again:
        return Verdict("again")
    ways, finished = frozenset(number % len(WAYS) for number in finished), frozenset(finished)
    if sum(ends[end] for end in FINISHED) >= min(ENOUGH, trials):
        return Verdict("equal", "", ways, ends, finished)
    reason = ", ".join(f"{count}x {name}" for name, count in sorted(ends.items()))
    return Verdict("unfinished", reason, ways, ends, finished)
