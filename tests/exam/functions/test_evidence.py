"""a second look must not make a difference go away, and only a trial that counts may prove that a variant ran."""
import sys
import unittest
from pathlib import Path
from types import SimpleNamespace

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
sys.path.insert(0, str(Path(__file__).resolve().parent))

import image
import run
from common import NotRun
from compare import Results, judge, parse

SAME, OTHER = "0" * 16, "1" * 16


def trial(outcome="returned", digest=SAME):
    return outcome, 2, digest


def results(text):
    found = Results()
    parse(text + "end\n", found, True)
    return found


class SecondLook(unittest.TestCase):
    good = [trial()] * 8

    def compare(self, candidate, enough=lambda item, verdict: False, reference=None):
        """candidate and reference: what they do with this patience."""
        looks = []

        def execute(program, items, flavour, patience=1):
            looks.append((program, patience))
            return Results({"f0": (candidate if program == "b" else reference or (lambda _: self.good))(patience)})
        verdicts, _, _ = run.compare(SimpleNamespace(trials=8, run=execute), "a", "b", ["f0"], "cold", enough)
        return verdicts["f0"], [patience for program, patience in looks if program == "b"]

    def test_difference_stays(self):
        """each of these was gone when the next run happened to be right."""
        for wrong in (trial(digest=OTHER), trial("limit"), trial("crash"), trial("hang"), trial("host-state")):
            with self.subTest(wrong=wrong):
                last = wrong[0] in ("crash", "hang")
                first = [*self.good[:3], wrong, *([] if last else self.good[4:])]
                verdict, looks = self.compare(lambda patience: first if patience == 1 else self.good)
                self.assertEqual((verdict.state, looks), ("different", [1]))
                self.assertIn("trial 3", verdict.reason)

    def test_difference_next_to_a_timeout(self):
        """time may explain one trial, not the other."""
        first = [trial("timeout"), *self.good[:6], trial(digest=OTHER)]
        verdict, looks = self.compare(lambda patience: first if patience == 1 else self.good)
        self.assertEqual((verdict.state, looks), ("different", [1]))

    def test_difference_in_the_second_look(self):
        slow = [*self.good[:7], trial("timeout")]
        verdict, looks = self.compare(lambda patience: {1: slow, 8: [*self.good[:7], trial(digest=OTHER)]}.get(patience, self.good))
        self.assertEqual((verdict.state, looks), ("different", [1, 8]))

    def test_undecided_still_gets_one(self):
        slow = [*self.good[:7], trial("timeout")]
        verdict, looks = self.compare(lambda patience: slow if patience == 1 else self.good, lambda item, verdict: True)
        self.assertEqual((verdict.state, looks), ("equal", [1, 8]))
        # both too slow in the same trials: equal so far, and not enough
        both = lambda patience: slow if patience == 1 else self.good
        verdict, looks = self.compare(both, lambda item, verdict: len(verdict.finished) == 8, both)
        self.assertEqual((verdict.state, len(verdict.finished), looks), ("equal", 8, [1, 8]))


class Variants(unittest.TestCase):
    names = ["a_statefree", "b_statefree", "c_statefree"]

    def verdict(self, text, reference=None):
        found = results(f"> f0\n{text}")
        verdict = judge(reference or found.items["f0"], found.items["f0"], 4)
        verdict.variants = found.variants.get("f0", {})
        return verdict

    def reached(self, *proof):
        return run.reached(self.names, proof)

    def text(self, *ends):
        """one trial for each (outcome, variants)."""
        return "".join(f"{i} {end} 2 {SAME}\n" + (f"v {ran}\n" if ran else "") for i, (end, ran) in enumerate(ends))

    def test_format(self):
        found = results(f"> f0\n0 returned 2 {SAME}\nc 4\nv 0 2\n1 returned 2 {SAME}\nv 1\n> f1\n0 returned 2 {SAME}\nv 0\n")
        self.assertEqual(found.variants, {"f0": {0: [0, 2], 1: [1]}, "f1": {0: [0]}})
        self.assertEqual(found.places, {"f0": {0: [4]}})
        other = Results()
        other.add(found)
        self.assertEqual(other.variants, found.variants)
        # without its trial, as it was written before, nobody knows what it proves
        for line in ("v0\n", "v\n", "v 0\nv 1\n"):
            with self.subTest(line=line), self.assertRaises(NotRun):
                results(f"> f0\n0 returned 2 {SAME}\n{line}")
        with self.assertRaises(NotRun):
            results("> f0\nv 0\n")

    def test_only_trials_that_count(self):
        verdict = self.verdict(self.text(("returned", "0"), ("returned", ""), ("trapped", "1"), ("timeout", "2")))
        self.assertEqual(verdict.state, "equal")
        self.assertEqual(self.reached(("cold", verdict, False)), {"cold": {"a_statefree", "b_statefree"}, "published": set()})
        for end in ("timeout", "pages", "limit", "crash"):
            with self.subTest(end=end):
                ends = [("returned", "")] * 3 + [(end, "2")]
                self.assertEqual(self.reached(("cold", self.verdict(self.text(*ends)), False))["cold"], set())

    def test_nothing_from_a_function_that_differs(self):
        text = self.text(*[("returned", "0")] * 4)
        verdict = self.verdict(text, [trial()] * 3 + [trial(digest=OTHER)])
        self.assertEqual((verdict.state, self.reached(("cold", verdict, False))["cold"]), ("different", set()))

    def test_expected_end(self):
        """a function that always stops in the same place proves what ran before it."""
        verdict = self.verdict(self.text(*[("fatal", "1")] * 4))
        self.assertEqual(self.reached(("published", verdict, False))["published"], set())
        self.assertEqual(self.reached(("published", verdict, True)), {"cold": set(), "published": {"b_statefree"}})

    def test_second_look_brings_its_own(self):
        """the first one ran out of time after it had entered another variant."""
        def execute(program, items, flavour, patience=1):
            late = program == "b" and patience == 1
            found = Results({"f0": [trial("timeout" if late else "returned")] * 8})
            if program == "b":
                found.variants = {"f0": {0: [2 if late else 0]}}
            return found
        verdicts, _, _ = run.compare(SimpleNamespace(trials=8, run=execute), "a", "b", ["f0"], "cold")
        self.assertEqual(self.reached(("cold", verdicts["f0"], False))["cold"], {"a_statefree"})


class Program(unittest.TestCase):
    """what the program writes down."""
    traps, main = ((image.HERE / name).read_text(encoding="utf-8") for name in ("traps.cpp", "main.cpp"))

    def part(self, text, start, end):
        return text[text.index(start):text.index(end, text.index(start))]

    def test_entry_alone_proves_nothing(self):
        entered = self.part(self.traps, "if (entry->kind == Kind::Variant) {", "return true;")
        self.assertIn("g_entered.push_back(entry);", entered)
        self.assertNotRegex(entered, r"g_ranVariants|seen|g_itemEntered")

    def test_seen_after_a_finished_run_of_the_same_function(self):
        collect = self.part(self.traps, "void CollectPlaces(bool finished) {", "\n}\n")
        self.assertLess(collect.index("g_ranVariants.clear();"), collect.index("g_ranVariants.push_back(entry->owner);"))
        self.assertLess(collect.index("if (!finished) continue;"), collect.index("entry->seen = true;"))
        self.assertIn("CollectPlaces(outcome <= Outcome::Trapped);", self.traps)
        self.assertIn("entry->seen = false;", self.part(self.traps, "void NewItem() {", "\n}\n"))

    def test_written_with_their_trial(self):
        loop = self.part(self.main, "for (unsigned trial = 0; trial < trials; ++trial) {", "\n        }\n")
        order = [loop.index(text) for text in ('"%u %s %u %016llx\\n"', "if (Traps::Broken()) {", 'PrintNumbers(result, "c", Traps::Places());',
                                               'PrintNumbers(result, "v", Traps::Variants());')]
        self.assertEqual(order, sorted(order))


if __name__ == "__main__":
    unittest.main()
