"""minimum x64 evidence for the synthetic function exam."""
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
sys.path.insert(0, str(Path(__file__).resolve().parent))

import places
from common import NotRun
from compare import Verdict, exercised
from complete import backend_gaps


def kinds(windows):
    yield "mul.0.1 32 imm none large spilled"
    yield "xor.0.0 32 none none probed spilled"
    yield "range.0.0 64 offset none small register"
    yield "stg.0.32 64 host none small register"
    yield "stg.float.0.32 64 host none small register"
    yield "stg.float.0.32 32 host none small register"
    yield "stg.float.0.32 32 host none small spilled"
    for pair in ("ldpair", "stpair", "stscp"):
        yield f"{pair}{'.shared' if windows else ''}.0.2 64 base none small register"
    for width in (8, 16, 32):
        for flags, address in ((2, "offset"), (3, "base"), (32, "host"), (33, "host")):
            yield f"stg.0.{flags} {width} {address} none small register"
            yield f"stg.shared.0.{flags} {width} {address} none small register"
    for op in ("stg.fill", "stg.split", "stg.run"):
        yield f"{op}.shared.0.32 32 host none small spilled"
        if windows:
            yield f"{op}.shared.0.2 32 offset none small register"
        if op != "stg.run":
            for width in (8, 16, 32):
                yield f"{op}.shared.0.33 {width} host none small register"
                if windows:
                    yield f"{op}.shared.0.3 {width} offset none small register"


class BackendCoverageTests(unittest.TestCase):
    def test_every_required_kind_must_have_proof(self):
        for windows in (False, True):
            proof = set(kinds(windows))
            self.assertEqual(backend_gaps(proof, windows), [])
            for row in proof:
                with self.subTest(windows=windows, missing=row):
                    self.assertEqual(len(backend_gaps(proof - {row}, windows)), 1)

    def test_shared_checks_do_not_prove_individual_stores(self):
        proof = [row for row in kinds(True) if not row.startswith("stg.0.")]
        missing = backend_gaps(proof, True)
        self.assertEqual(len(missing), 13)
        self.assertIn("backend: no proven stg.0.33 16 host", missing)
        self.assertIn("backend: no proven stg.0.3 32 base/offset", missing)

    def test_single_stores_need_both_individual_host_paths(self):
        for windows in (False, True):
            for storage in ("register", "spilled"):
                kind = f"stg.float.0.32 32 host none small {storage}"
                proof = set(kinds(windows)) - {kind}
                proof.update([kind.replace(".float", ".shared.float"), kind.replace(".float", ""),
                              kind.replace("small", "large"), kind.replace("host", "offset")])
                self.assertEqual(backend_gaps(proof, windows), [f"backend: no proven {kind}"])

    def test_windows_requires_guest_fills_and_shared_pair_checks(self):
        missing = backend_gaps(kinds(False), True)
        self.assertEqual(len(missing), 12)
        self.assertIn("backend: no proven stg.fill.shared.0.3 8 base/offset", missing)
        self.assertIn("backend: no proven stg.run.shared.0.2 32 base/offset", missing)
        self.assertIn("backend: no proven stg.split.shared.0.3 16 base/offset", missing)
        self.assertIn("backend: no proven ldpair.shared.0.2 64 base/offset", missing)

    def test_short_and_long_fills_are_independent(self):
        for windows in (False, True):
            for form, count in (("run", 1), ("fill", 4), ("split", 4)):
                with self.subTest(windows=windows, form=form):
                    prefix = f"stg.{form}.shared."
                    proof = [row for row in kinds(windows) if not row.startswith(prefix)]
                    missing = backend_gaps(proof, windows)
                    self.assertEqual(len(missing), 2 * count if windows else count)
                    self.assertTrue(all(row.startswith("backend: no proven " + prefix) for row in missing))

    def test_crossing_cannot_be_proven_by_checked_or_wide_stores(self):
        original = "stg.split.shared.0.32 32 host none small spilled"
        proof = set(kinds(True)) - {original}
        for other in ("stg.0.32 32 host none", "stg.shared.0.32 32 host none", "stg.fill.shared.0.32 32 host none",
                      "stg.split.shared.0.32 32 host runtime", "stg.split.shared.float.0.32 32 host none",
                      "stg.run.shared.0.32 32 host none", "stg.join.shared.0.32 32 host none"):
            with self.subTest(other=other):
                self.assertEqual(backend_gaps(proof | {other + " small spilled"}, True),
                                 ["backend: no proven stg.split.shared.0.32 32 host"])

    def test_wrong_operation_flags_address_or_width_cannot_prove_a_fill(self):
        original = "stg.fill.shared.0.33 16 host none small register"
        other = set(kinds(True)) - {original}
        for wrong in ("stg.copy.shared.0.33 16 host", "stg.fill.0.33 16 host", "stg.fill.shared.0.32 16 host",
                      "stg.fill.shared.0.33 16 offset", "stg.fill.shared.0.33 32 host"):
            with self.subTest(wrong=wrong):
                self.assertEqual(backend_gaps(other | {wrong + " none small register"}, True),
                                 ["backend: no proven stg.fill.shared.0.33 16 host"])

    def test_spills_must_belong_to_the_probed_frame(self):
        proof = [row.replace("probed spilled", "probed register") for row in kinds(True)]
        self.assertEqual(backend_gaps(proof, True), ["backend: no proven probed frame with spills"])
        self.assertEqual(backend_gaps(proof + ["xor.0.0 32 none none statefree.probed spilled"], True), [])


class StorePlacesTests(unittest.TestCase):
    wide = "stg.fill.shared.0.3 8 offset none small register"
    split = "stg.split.shared.0.3 8 base none small register"
    split_offset = "stg.split.shared.0.3 8 offset none small register"
    checked = "stg.0.3 8 base none small register"

    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.path = Path(temp.name) / "function-kinds.tsv"

    def read(self, rows):
        self.path.write_text("".join(f"f\t{kind}\t{points}\n" for kind, points in rows), encoding="utf-8")
        return places.read_places(self.path, ["f"])

    def test_only_the_executed_host_store_can_prove_a_spill(self):
        register = "stg.float.0.32 32 host none small register"
        spilled = "stg.float.0.32 32 host none small spilled"
        pointerless = "stg.float.0.32 32 none none small spilled"
        refused = "range.null.0.0 64 offset none small register"
        where = self.read([(register, "32"), (spilled, "64"), (pointerless, "80"), (refused, "96")])
        verdict = Verdict("equal", finished=frozenset({0}), places={0: [0, 2, 3], 1: [1]})
        proof = places.proven(self.path, where, places.credit(where, exercised(verdict)))
        self.assertEqual(proof, {register, pointerless, refused})
        other = set(kinds(True)) - {register, spilled}
        self.assertEqual(backend_gaps(other | proof, True), [f"backend: no proven {spilled}"])
        self.assertEqual(places.proven(self.path, where, places.credit(where, [[1]])), {spilled})

    def test_individually_checked_host_stores_need_distinct_direct_places(self):
        for tag in ("stg.float.0.32", "stg.copy.0.32", "stg.0.32", "stg.0.33"):
            kind = f"{tag} 32 host none small"
            for points in ("", "0", "32", "32 64", "64-96", str(places.EVERY_RUN)):
                with self.subTest(tag=tag, points=points), self.assertRaises(NotRun):
                    self.read([(kind + " register", "32"), (kind + " spilled", points)])

    def test_stores_in_a_straight_run_can_share_a_place(self):
        for tag in ("stg.shared.0.32", "stg.0.36"):
            kind = f"{tag} 32 host none small"
            self.read([(kind + " register", "32"), (kind + " spilled", "32")])

    def test_pointerless_and_shared_stores_cannot_prove_an_individual_host_store(self):
        checked = "stg.float.0.32 32 host none small register"
        for other in ("stg.float.0.32 32 none none small spilled", "stg.shared.float.0.32 32 host none small spilled"):
            for rows in ([(checked, "32"), (other, "32")], [(other, "32"), (checked, "32")]):
                with self.subTest(rows=rows), self.assertRaises(NotRun):
                    self.read(rows)

    def test_only_the_arm_executed_in_equal_finished_trials_counts(self):
        where = self.read([(self.wide, "40"), (self.checked, "88"), (self.split, "120"), (self.split_offset, "128")])

        def proven(*finished):
            verdict = Verdict("equal", finished=frozenset(finished), places={0: [0], 1: [1], 2: [2, 3]})
            return places.proven(self.path, where, places.credit(where, exercised(verdict)))

        self.assertEqual(proven(0), {self.wide})
        self.assertEqual(proven(1), {self.checked})
        self.assertEqual(proven(2), {self.split, self.split_offset})
        self.assertEqual(proven(0, 2), {self.wide, self.split, self.split_offset})

    def test_each_arm_needs_a_distinct_direct_place(self):
        for rows in ([(self.wide, "32")], [(self.split, "64")],
                     [(self.wide, "32 64"), (self.split, "64 96")],
                     [(self.wide, "0"), (self.split, "64")],
                     [(self.wide, "32"), (self.split, str(32 | places.EVERY_RUN))],
                     [(self.wide, "32-64"), (self.split, "64")],
                     [(self.wide, "32"), (self.split, "")]):
            with self.subTest(rows=rows), self.assertRaises(NotRun):
                self.read(rows)

    def test_fixed_address_fill_does_not_need_a_fallback(self):
        self.read([("stg.fill.0.1 8 absolute none small register", "0")])

    def test_one_function_cannot_supply_anothers_missing_arm(self):
        self.path.write_text(f"f\t{self.wide}\t32\ng\t{self.split}\t64\n", encoding="utf-8")
        with self.assertRaises(NotRun):
            places.read_places(self.path, ["f", "g"])


if __name__ == "__main__":
    unittest.main()
