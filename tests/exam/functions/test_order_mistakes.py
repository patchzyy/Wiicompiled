"""where the memory order test puts its mistakes: only in code that a trial it can judge gets to."""
import re
import sys
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
sys.path.insert(0, str(Path(__file__).resolve().parent))

import mutate
import order
from common import Failed, NotRun
from manifest import chunks
from order import ENTRY, IS_WRITE, READ, WRITE, Access, Operation, ran

RAM = 0x80001000
CODES = [("read", 4), ("read", 8), ("write", 2), ("write", 4), ("write", 8)]
KNOWN = {code: Operation(code[0] == "read", code[0] == "write", code[1]) for code in CODES}
RETURNED = ("returned", 2, "a" * 16)
MARKED = ("returned", 2, "b" * 16)

STORES = "    MemoryInline::FlatWrite32D<4>(r3, r4);\n    MemoryInline::FlatWrite32D<8>(r3, r5);\n"
LATER = "    MemoryInline::FlatWrite32D<20>(r3, r4);\n    MemoryInline::FlatWrite32D<24>(r3, r5);\n"
LOADS = "    r6 = MemoryInline::FlatRead32D<12>(r3);\n"
RETURN = "    return;\n"
VARIANT = ('}\n\nextern "C" MKW_PPC_NO_INLINE Result MKW_STATE_FREE_CALL f_statefree(uint32_t r3)\n{\n' + LATER +
           "    r7 = MemoryInline::FlatRead32D<28>(r3);\n")
PAIR_READ = """    {
        const auto resolved_pair = MemoryInline::ReadResolvedPair32(guest_range_0, 0u);
        if (resolved_pair.valid) {
            r5 = resolved_pair.first;
            r6 = resolved_pair.second;
        } else {
            r5 = MemoryInline::ReadResolved32(guest_range_0, 0u, r3);
            r6 = MemoryInline::ReadResolved32(guest_range_0, 4u, (r3 + 4));
        }
    }
"""
PAIR_WRITE = """    if (!MemoryInline::WriteResolvedPair32(guest_range_0, 0u, (r5))) {
        MemoryInline::WriteResolved32(guest_range_0, 0u, r3, r5);
        MemoryInline::WriteResolved32(guest_range_0, 4u, (r3 + 4), r6);
    }
"""
PAIRS = PAIR_READ + PAIR_WRITE
NO_RANGE = "    // no range\n"
ACCESS = re.compile(r"MemoryInline::(FlatWrite|FlatRead|WriteResolved|ReadResolved)(Pair)?(16|32)(?:D<(\d+)>)?\((?:guest_range_0, (\d+)u)?")


def accesses(body):
    """what a trial of a function does, and whether it gets to the mark. it ends at the first return."""
    found, marked, skipping = [], False, ""
    whole = NO_RANGE not in body
    for line in mutate.own(body).splitlines(keepends=True):
        if line == RETURN:
            break
        marked |= mutate.MARK in line
        # the halves are only for a pair without a range
        if skipping:
            skipping = "" if line == skipping else skipping
            continue
        for name, pair, bits, near, far in ACCESS.findall(line):
            if pair and not whole:
                continue
            kind, width = WRITE if "Write" in name else READ, int(bits) // 8 * (2 if pair else 1)
            offset = int(near or far)
            found.append(Access(kind, RAM + offset, width, 0, bytes([offset + 1] * width) if kind == WRITE else b""))
            if pair:
                skipping = "    }\n"
    return found, marked


def log(own, cut=False):
    entries = b"".join(ENTRY.pack(a.address, CODES.index(("write" if a.kind == WRITE else "read", a.width)), a.position,
                                  IS_WRITE if a.kind == WRITE else 0, a.data.ljust(32, b"\0")) for a in own)
    return CODES, entries, cut, 0


class Played(order.Comparison):
    """a comparison whose programs are folders of c++, and are not run but read."""
    def __init__(self, folder, blind=()):
        self.known, self.kept, self.folder, self.blind, self.seen = dict(KNOWN), set(), folder, blind, []

    def one(self, program, items, flavour):
        self.seen.append(Path(program).name)
        bodies = dict(zip(items_of(self.folder), chunks((Path(program) / "a.cpp").read_text(encoding="utf-8"))[1]))
        original = dict(zip(items_of(self.folder), chunks((self.folder / "shards/a.cpp").read_text(encoding="utf-8"))[1]))
        ends, logs = {}, {}
        for item in items:
            # a test that misses something sees what it expects
            missed = item in self.blind and Path(program).name == "mistakes-shards"
            found, marked = accesses((original if missed else bodies)[item])
            ends[item], logs[item] = [MARKED if marked else RETURNED], {0: log(found)}
        return ends, logs


def items_of(folder):
    return [f"f{i}" for i in range(len(chunks((folder / "shards/a.cpp").read_text(encoding="utf-8"))[1]))]


class Mistakes(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.folder = Path(folder.name)
        self.report = {}

    def make(self, bodies, blind=()):
        """runs the real search, the real plan and the real comparison. returns the mistakes by function number."""
        (self.folder / "shards").mkdir()
        text = '#include "a.h"\n' + "".join(f'#line 1 "f{i}.cpp"\n{{\n{body}}}\n' for i, body in enumerate(bodies))
        (self.folder / "shards/a.cpp").write_text(text, encoding="utf-8", newline="")
        names = [f"name{i}" for i in range(len(bodies))]
        self.builder = SimpleNamespace(
            texts={"a.cpp": text}, sources={"a.cpp": [SimpleNamespace(name=name) for name in names]}, shards=self.folder / "shards",
            setup=SimpleNamespace(out=self.folder), candidate=mock.Mock(side_effect=lambda name, shards: (shards, None)))
        self.comparison = Played(self.folder, blind)
        return order.mistakes(self.builder, self.comparison, (self.folder / "shards",) * 3, {name: f"f{i}" for i, name in enumerate(names)},
                              {f"f{i}": name for i, name in enumerate(names)}, set(names), self.report)

    def wrong(self):
        """the functions of the program with the mistakes."""
        return chunks((self.folder / "mistakes-shards/a.cpp").read_text(encoding="utf-8"))[1]

    def check(self, result, *kinds):
        """these kinds were made, and all of them were noticed."""
        for kind in kinds:
            self.assertGreater(result[kind]["made"], 0, kind)
        for kind in order.MISTAKES:
            self.assertEqual(result[kind]["made"], result[kind]["noticed"], kind)
        self.assertEqual((result["never ran"], result["not noticed"]), ([], []))

    def test_not_in_a_variant(self):
        """the last match is in a state-free version, and no trial of the function gets there."""
        body = STORES + LOADS + RETURN + VARIANT + RETURN
        result, changed = self.make([body] * 60), 0
        self.check(result, "two stores swapped", "a store twice", "a read twice", "a store in two halves")
        for function in self.wrong():
            self.assertTrue(function.endswith(VARIANT + RETURN + "}\n"))
            changed += STORES + LOADS not in function
        self.assertEqual(changed, sum(result[kind]["made"] for kind in order.MISTAKES))
        # without having looked they all land there, and the gate refuses a program that is right
        _, blindly = mutate.plan(self.builder.texts, self.builder.sources, {f"name{i}" for i in range(60)}, order.MISTAKES)
        self.assertTrue(all(STORES + LOADS in function for function in chunks(blindly["a.cpp"])[1]))

    def test_not_behind_the_end(self):
        """the last place of the function itself never runs, the one before it does."""
        later = RETURN + "    r7 = MemoryInline::FlatRead32D<28>(r3);\n" + RETURN
        result = self.make([LOADS + later] * 40)
        self.check(result, "a read twice")
        self.assertEqual(result["a read twice"]["made"], mutate.PER_KIND)
        for function in self.wrong():
            self.assertTrue(function.endswith(later + "}\n"))
        self.assertIn("marks-2-shards", self.comparison.seen)

    def test_only_functions_that_ran(self):
        """no filling up with places nobody saw, they would only hide how good the test is."""
        bodies = [LOADS + RETURN if i % 10 == 0 else RETURN + LOADS + RETURN for i in range(60)]
        result = self.make(bodies)
        self.check(result, "a read twice")
        self.assertEqual(result["a read twice"]["made"], 6)
        for i, function in enumerate(self.wrong()):
            self.assertEqual(f"{{\n{bodies[i]}}}\n" in function, i % 10 != 0)

    def test_pairs_that_are_done_at_once(self):
        """a range over the end of memory is read in halves as it is, func_8009F240. a mistake there changes nothing."""
        bodies = [PAIRS + RETURN if i % 10 == 0 else NO_RANGE + PAIRS + RETURN for i in range(60)]
        result = self.make(bodies)
        self.check(result, *order.AT_ONCE)
        self.assertEqual(sum(result[kind]["made"] for kind in order.AT_ONCE), 6)
        for i, function in enumerate(self.wrong()):
            self.assertEqual(PAIRS in function, i % 10 != 0)

    def test_a_kind_that_never_runs(self):
        """it isn't left out silently, a game where it is there has to show it."""
        with self.assertRaisesRegex(NotRun, "a pair read in two halves"):
            self.make([STORES + LOADS + RETURN] * 60 + [NO_RANGE + PAIR_READ + RETURN] * 20)
        self.assertEqual(self.report["mistakes"]["never ran"], ["a pair read in two halves"])
        self.assertGreater(self.report["mistakes"]["a store twice"]["noticed"], 0)

    def test_nothing_runs(self):
        with self.assertRaisesRegex(NotRun, "no function to put a mistake in"):
            self.make([RETURN + STORES + RETURN] * 3)

    def test_a_kind_the_translation_does_not_have(self):
        result = self.make([STORES + LOADS + RETURN] * 60)
        self.assertEqual(result["a pair read in two halves"], {"made": 0, "noticed": 0})
        self.assertEqual(result["never ran"], [])

    def test_missing_them_still_counts(self):
        """knowing that they ran doesn't make the test any easier."""
        bodies = [STORES + LOADS + RETURN] * 60
        with self.assertRaisesRegex(NotRun, "the test misses mistakes"):
            self.make(bodies, blind={f"f{i}" for i in range(60)})
        found = self.report["mistakes"]
        self.assertEqual(len(found["not noticed"]), sum(found[kind]["made"] for kind in order.MISTAKES))

    def test_marks_that_cannot_be_built(self):
        builder = SimpleNamespace(texts={"a.cpp": f'#line 1 "a.cpp"\n{{\n{STORES}{RETURN}}}\n'}, shards=self.folder,
                                  sources={"a.cpp": [SimpleNamespace(name="a")]}, setup=SimpleNamespace(out=self.folder),
                                  candidate=mock.Mock(side_effect=Failed("no")))
        with mock.patch.object(mutate, "write_shards"), self.assertRaisesRegex(NotRun, "cannot build the marks-1"):
            order.mistakes(builder, SimpleNamespace(kept=set()), (None,) * 3, {"a": "f0"}, {"f0": "a"}, {"a"})

    def test_a_mark_is_no_access(self):
        """it goes in front of the place, and the function reads and writes exactly what it did."""
        for kind, mistake in order.MISTAKES.items():
            body = "{\n" + STORES + LOADS + PAIRS + RETURN + "}\n"
            text = mutate.mark(body, mutate.places(body, *mistake)[0], kind, mistake[1])
            self.assertEqual(text.replace(f"    {mutate.MARK}\n", ""), body)
            self.assertEqual(accesses(text), (accesses(body)[0], True))
            self.assertNotIn("Memory", mutate.MARK)

    def test_marked_pairs(self):
        for kind, mistake in order.MISTAKES.items():
            body = f'#line 1 "a.cpp"\n{{\n{STORES}{LOADS}{PAIRS}{RETURN}}}\n'
            text = mutate.mark(body, mutate.places(body, *mistake)[0], kind, mistake[1])
            builder = SimpleNamespace(sources={"a.cpp": [SimpleNamespace(name="a")]})
            expected = {"a": order.AT_ONCE[kind]} if kind in order.AT_ONCE else {}
            self.assertEqual(order.marked_pairs(builder, {"a"}, {"a.cpp": text}), expected)
            self.assertEqual(order.marked_pairs(builder, set(), {"a.cpp": text}), {})


class Share(unittest.TestCase):
    def counts(self, **known):
        owner = order.share({kind: dict.fromkeys(names, 0) for kind, names in known.items()})
        for name, kind in owner.items():
            self.assertIn(name, known[kind])
        return [list(owner.values()).count(kind) for kind in known]

    def test_share(self):
        many = [f"f{i}" for i in range(40)]
        self.assertEqual(self.counts(a=many), [mutate.PER_KIND])
        self.assertEqual(self.counts(a=many, b=many, c=[]), [mutate.PER_KIND, mutate.PER_KIND, 0])
        # the same few for both
        self.assertEqual(self.counts(a=many[:6], b=many[:6]), [3, 3])

    def test_rare_kinds_come_first(self):
        # whoever is asked first doesn't keep the only place of another
        self.assertEqual(self.counts(a=["x", "y"], b=["x"]), [1, 1])
        self.assertEqual(self.counts(a=["x", "y"], b=["x", "z"], c=["x"]), [1, 1, 1])
        # over two others
        self.assertEqual(self.counts(a=["x", "y"], b=["y", "z"], c=["x"]), [1, 1, 1])


class Ran(unittest.TestCase):
    """a mark says something only when nothing but the mark is different, and the whole log is there."""
    WORD, PAIR = Access(READ, RAM, 4, 0), Access(READ, RAM, 8, 0)

    def ran(self, *ends, logs=None, pair=None):
        logs = logs or [[self.WORD]] * 3
        return ran([[end] for end in ends], [{0: one if isinstance(one, tuple) else log(one)} for one in logs], KNOWN, pair)

    def test_ran(self):
        self.assertTrue(self.ran(RETURNED, RETURNED, MARKED))
        self.assertFalse(self.ran(RETURNED, RETURNED, RETURNED))

    def test_other_ends(self):
        for ends in ((RETURNED, MARKED, MARKED), (RETURNED, RETURNED, ("crash", 0, "0" * 16)), (RETURNED, RETURNED, ("returned", 3, "b" * 16)),
                     (RETURNED, RETURNED, ("fatal", 2, "b" * 16)), (("timeout", 2, "a" * 16),) * 2 + (("timeout", 2, "b" * 16),)):
            with self.subTest(ends=ends):
                self.assertFalse(self.ran(*ends))

    def test_other_accesses(self):
        end = (RETURNED, RETURNED, MARKED)
        self.assertFalse(self.ran(*end, logs=[[self.WORD], [self.WORD], [self.WORD, self.WORD]]))
        for place in range(3):
            logs = [log([self.WORD], cut=i == place) for i in range(3)]
            self.assertFalse(self.ran(*end, logs=logs))

    def test_a_missing_log(self):
        self.assertFalse(ran([[RETURNED], [RETURNED], [MARKED]], [{0: log([self.WORD])}, {0: log([self.WORD])}, {}], KNOWN))

    def test_pairs(self):
        end = (RETURNED, RETURNED, MARKED)
        self.assertTrue(self.ran(*end, logs=[[self.PAIR]] * 3, pair=READ))
        self.assertFalse(self.ran(*end, logs=[[self.PAIR]] * 3, pair=WRITE))
        self.assertFalse(self.ran(*end, pair=READ))

    def test_a_later_trial(self):
        ends = [[RETURNED, RETURNED], [RETURNED, RETURNED], [RETURNED, MARKED]]
        self.assertTrue(ran(ends, [{i: log([self.WORD]) for i in range(2)}] * 3, KNOWN))


class Stated(unittest.TestCase):
    def test_without_a_precompiled_header(self):
        """that one is made with optimization and before order_stated.h, so the stated program must never get it."""
        with tempfile.TemporaryDirectory() as folder:
            builder = object.__new__(order.OrderBuilder)
            builder.common, builder.objects = Path(folder), []
            builder.setup = order.Setup(Path("sdk"), Path("generated"), "v3", Path("clang++"), Path(folder), Path(folder) / "cache")
            with mock.patch.object(order.Builder, "reference", autospec=True) as reference:
                builder.stated()
            self.assertEqual(reference.call_args.kwargs, {"use_pch": False})


if __name__ == "__main__":
    unittest.main()
