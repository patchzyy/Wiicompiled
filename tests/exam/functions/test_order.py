"""what the memory order test concludes from logs, without a compiler or a game."""
import re
import sys
import tempfile
import unittest
from collections import Counter
from pathlib import Path
from types import SimpleNamespace
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
sys.path.insert(0, str(Path(__file__).resolve().parent))

import mutate
import order
from common import Failed, NotRun
from order import (ENTRY, HEADER, IS_SIZED, IS_WHOLE, IS_WRITE, MAGIC, READ, READ_RANGE, WRITE, WRITE_RANGE, Access, Different,
                   Operation, Trial, Unknown, Verdict, follow, forms, inside, operation, read_disassembly, read_log, translate, weigh)

RAM = 0x80001000


def load(offset, width=4, position=0, base=RAM):
    return Access(READ, (base + offset) % order.SPACE, width, position)


def store(offset, data=b"\1\2\3\4", position=0, base=RAM):
    return Access(WRITE, (base + offset) % order.SPACE, len(data), position, data)


def vectors(*accesses):
    """a trial of clang's, all in vector registers."""
    return Trial(list(accesses), vectors=set(range(len(accesses))))


def same_order(stated, candidate, reference=None, cut=(False, False, False)):
    reference = stated if reference is None else reference
    return follow(Trial(stated, cut[0]), Trial(candidate, cut[1]), Trial(reference, cut[2]))


class Order(unittest.TestCase):
    def differs(self, kind, stated, candidate, reference=None):
        with self.assertRaisesRegex(Different, f"^{kind}"):
            same_order(stated, candidate, reference)

    def test_same(self):
        self.assertEqual(same_order([load(0), store(4)], [load(0), store(4)]), Counter())
        self.assertEqual(same_order([], []), Counter())

    def test_order(self):
        self.differs("another order", [store(0), store(4)], [store(4), store(0)])
        self.differs("another order", [load(0), load(4)], [load(4), load(0)])
        self.differs("another order", [load(0), store(0)], [store(0), load(0)])

    def test_same_order_does_not_depend_on_clang(self):
        # clang moved them as well. the c++ decides, not clang
        self.differs("another order", [store(0), store(4)], [store(4), store(0)], [store(4), store(0)])

    def test_overlapping_stores_keep_their_order(self):
        self.differs("another order", [store(0), store(2)], [store(2), store(0)])

    def test_number(self):
        self.differs("one too many", [store(0)], [store(0), store(0)])
        self.differs("one too many", [load(0), store(4)], [load(0), load(0), store(4)])
        self.differs("missing", [store(0), store(0)], [store(0)])
        self.differs("missing", [load(0), load(4)], [load(0)])
        self.differs("missing", [store(0), store(4)], [store(4)])

    def test_width(self):
        self.differs("another width", [load(0, 8)], [load(0, 4), load(4, 4)])
        self.differs("another width", [load(0, 4), load(4, 4)], [load(0, 8)])
        self.differs("another width", [store(0, b"abcdefgh")], [store(0, b"abcd"), store(4, b"efgh")])
        # two different values are no fill
        self.differs("another width", [store(0, b"abcd"), store(4, b"efgh")], [store(0, b"abcdefgh")])

    def test_a_store_in_bytes(self):
        """what fastgen's helper did with quantized pairs. clang joining them, or not, changes nothing."""
        for data in (b"abcd", b"ab", b"abcdefgh"):
            whole, single = [store(0, data)], [store(i, data[i:i + 1]) for i in range(len(data))]
            for reference in (whole, single):
                self.differs("another width", whole, single, reference)
                self.differs("another width", single, whole, reference)

    def test_halves_of_saved_registers(self):
        """v2 has to split 32 bytes, upper half first as clang does. nothing else is as good."""
        low, high = store(0, bytes(range(16))), store(16, bytes(range(16, 32)))
        self.assertEqual(same_order([high, low], [high, low]), Counter())
        self.differs("another order", [high, low], [low, high])
        self.differs("another width", [store(0, low.data + high.data)], [low, high])

    def test_a_pair_over_the_end_of_memory(self):
        halves, pair = [load(-4, base=0), load(0, base=0)], [load(-4, 8, base=0)]
        self.differs("another width", halves, pair, halves)
        self.differs("another width", halves, pair, pair)

    def test_kinds(self):
        """the same mistake in two places is one kind."""
        kinds = set()
        for stated, candidate in (([store(0)], [store(0, b"\1")]), ([load(0), store(64)], [load(0), store(64, b"\1")])):
            with self.assertRaises(Different) as raised:
                same_order(stated, candidate)
            kinds.add(order.kind_of(str(raised.exception)))
        self.assertEqual(kinds, {"another width: a 4-byte write, became a 1-byte write"})

    def test_value_and_position(self):
        self.differs("another value", [store(0, b"abcd")], [store(0, b"abce")])
        self.differs("on the other side", [store(0, position=0)], [store(0, position=1)])
        self.differs("on the other side", [load(0, position=1)], [load(0, position=0)])

    def test_fill(self):
        zeros = [store(i, bytes(4)) for i in (0, 4, 8, 12)]
        self.assertEqual(same_order(zeros, [store(0, bytes(16))]), Counter(fills=1))
        self.assertEqual(same_order(zeros[::-1], [store(0, bytes(16))]), Counter(fills=1))
        self.assertEqual(same_order([zeros[1], zeros[2], zeros[0]], [store(0, bytes(8)), store(8, bytes(4))]), Counter(fills=1))
        pattern = [store(i, b"\1\2") for i in (0, 2, 4)]
        self.assertEqual(same_order(pattern, [store(0, b"\1\2\1\2"), store(4, b"\1\2")]), Counter(fills=1))
        mixed = [store(0, bytes(2)), store(2, bytes(1)), store(3, bytes(1))]
        self.assertEqual(same_order(mixed, [store(0, bytes(4))]), Counter(fills=1))

    def test_fill_over_the_end_of_memory(self):
        self.assertEqual(same_order([store(-4, bytes(4), base=0), store(0, bytes(4), base=0)], [store(-4, bytes(8), base=0)]),
                         Counter(fills=1))

    def test_what_is_no_fill(self):
        zeros = [store(0, bytes(4)), store(4, bytes(4))]
        for stated, candidate in (
                (zeros, [store(0, bytes(4)), store(4, bytes(8))]),                      # too long
                ([*zeros, store(8, bytes(4))], [store(0, bytes(8))]),                   # too short
                ([zeros[0], store(8, bytes(4))], [store(0, bytes(8))]),                 # over a hole
                ([zeros[0], load(32), zeros[1]], [load(32), store(0, bytes(8))]),       # across a read
                ([zeros[0], store(4, bytes(4), position=1)], [store(0, bytes(8), position=1)]),     # across a call
                ([store(0, bytes(4))], [store(0, bytes(2)), store(2, bytes(2))]),       # narrower
                (zeros, [store(0, b"\0\0\0\0\0\0\0\1")]),
                ([store(i, bytes(4), base=0xCC008000) for i in (0, 4)], [store(0, bytes(8), base=0xCC008000)])):
            with self.subTest(stated=stated), self.assertRaises(Different):
                same_order(stated, candidate)

    def test_fill_around_an_unused_read(self):
        stated = [store(0, bytes(4)), load(64), store(4, bytes(4))]
        wide = [store(0, bytes(8))]
        self.assertEqual(same_order(stated, wide, [stated[0], stated[2]]), Counter(fills=1))
        with self.assertRaises(Different):
            same_order(stated, wide)

    def test_unused_reads(self):
        stated = [load(0), load(0), store(8)]
        # as often as clang, not less
        self.assertEqual(same_order(stated, stated[1:], stated[1:]), Counter({"unused reads": 1}))
        with self.assertRaises(Different):
            same_order(stated, stated[2:], stated[1:])
        with self.assertRaises(Different):
            same_order(stated, stated[1:])
        # clang may do them together
        wide = [load(0, 8)]
        with self.assertRaises(Different):
            same_order([load(0), load(4)], [load(0)], wide)

    def test_a_store_is_never_unused(self):
        with self.assertRaises(Different):
            same_order([store(0), store(0)], [store(0)], [store(0)])

    def test_ranges(self):
        fill = [Access(WRITE_RANGE, RAM, 32, 0, bytes(32))]
        halves = [store(16, bytes(16)), store(0, bytes(16))]
        self.assertEqual(same_order(fill, fill), Counter())
        self.assertEqual(same_order(fill, halves), Counter(ranges=1))
        copied = [Access(READ_RANGE, RAM, 8, 0), Access(WRITE_RANGE, RAM + 64, 8, 0, bytes(8))]
        self.assertEqual(same_order(copied, [load(0, 8), store(64, bytes(8))]), Counter(ranges=2))
        for wrong in (halves[:1], [halves[0], halves[0]], [*halves, store(32, bytes(16))], [store(0, b"\1" * 32)],
                      [store(-16, bytes(16)), store(0, bytes(16))]):
            with self.subTest(wrong=wrong), self.assertRaises(Different):
                same_order(fill, wrong)

    def test_cut_off(self):
        stated = [load(0), load(4), load(8)]
        self.assertEqual(same_order(stated[:2], stated, cut=(True, False, True)), Counter({"cut off": 1}))
        self.assertEqual(same_order(stated, stated[:2], cut=(False, True, False)), Counter({"cut off": 1}))
        # what is there still counts
        with self.assertRaises(Different):
            same_order([load(0), load(4)], [load(4), load(0)], cut=(True, True, False))
        # nobody knows whether clang does this one
        with self.assertRaises(Unknown):
            same_order(stated, [load(0), load(8)], [load(0)], (False, False, True))

    def test_clang_stays_inside(self):
        stated = [load(0), load(4), store(8), store(8, b"abcd")]
        inside(Trial(stated), Trial([load(0, 8), store(8, b"abcd")]))
        inside(Trial(stated), Trial([]))
        for wrong in ([load(8)], [load(0, 8, position=1)], [store(12)], [store(0)]):
            with self.subTest(wrong=wrong), self.assertRaises(NotRun):
                inside(Trial(stated), Trial(wrong))

    def test_clang_reads_over_gaps(self):
        """func_80104100 for v3: every other word, read with whole registers up to the last one."""
        words = [load(offset) for offset in range(0, 64, 8)]
        first, second, third = load(0, 32), load(32, 16), load(48, 8)
        self.assertEqual(inside(Trial(words), vectors(second, third, load(56), first)), [second, third, first])
        # the same with doubles, and over the end of memory
        self.assertEqual(inside(Trial([load(offset, 8) for offset in (0, 16, 32)]), vectors(first, load(32, 8))), [first])
        ends = [load(offset, base=0) for offset in (-16, -8, 0)]
        self.assertEqual(inside(Trial(ends), vectors(load(-16, 16, base=0), ends[2])), [load(-16, 16, base=0)])
        # all of it is stated, so nothing is special
        self.assertEqual(inside(Trial([load(0), load(4), load(8), load(12)]), vectors(load(0, 16))), [])

    def test_what_is_no_gap(self):
        words = [load(offset) for offset in range(0, 64, 8)]
        device = [load(offset, base=0xCC006000) for offset in range(0, 64, 8)]
        for stated, wrong in ((words, load(56, 16)),                            # nothing behind it
                              (words, load(-8, 16)), (words, load(4, 16)),      # starts with what nobody asked for
                              (words, load(0, 16, position=1)),                 # after a call
                              ([load(0), load(20)], load(0, 16)),               # a gap as long as the register
                              ([load(0), store(8), store(16)], load(0, 16)),    # only written there
                              (words, store(0, bytes(16))), ([store(o) for o in range(0, 64, 8)], store(0, bytes(16))),
                              (device, load(0, 16, base=0xCC006000))):
            wrong = Access(*wrong)
            with self.subTest(wrong=str(wrong)), self.assertRaisesRegex(NotRun, "doesn't state"):
                inside(Trial(stated), vectors(wrong))
        # a register for numbers has no lanes to drop
        with self.assertRaisesRegex(NotRun, "doesn't state"):
            inside(Trial(words), Trial([load(0, 8)]))

    def test_gaps_allow_the_candidate_nothing(self):
        words = [load(offset) for offset in range(0, 32, 8)]
        clang = [load(0, 16), load(16, 8), load(24)]
        self.assertEqual(same_order(words, words, clang), Counter())
        self.differs("another width", words, clang, clang)
        # clang read all of them, so none is unused
        self.differs("missing", words, words[1:], clang)


class Forms(unittest.TestCase):
    def test_forms(self):
        trial = Trial([load(0, 8), store(2, bytes(4)), load(0xFFE), store(-2, bytes(4), base=0), store(16, bytes(2), position=1)], stores=1)
        found = forms(trial, "r0 = PPC_PsqLKnownInline<0u, 0u, 0x00000000u>(ctx, r3);", Counter(fills=1))
        self.assertLessEqual({"8 byte read", "pair 8 byte read", "4 byte write", "overlapping read", "across two pages",
                              "around the end of memory", "writes around a device store", "fills"}, found)
        self.assertFalse({"pair 4 byte write", "unused reads", "overlapping write"} & found)

    def test_pairs(self):
        """an ordinary access of the same width is no proof that a pair was seen."""
        trial, seen = Trial([load(0, 8), store(0, bytes(8))]), {"pair 8 byte read", "pair 8 byte write"}
        read, write = "PPC_PsqLKnownInline<0u, 0u, 0x00000000u>(ctx, r3)", "PPC_PsqStKnownStackInline<0u, 0u, 0x00000000u>(ctx, r1, f1.d)"
        for body, expected in ((f"{read}; {write};", seen),
                               (f"{read}; PpcLoadPairPsqFloatDInline<8>(r3); PpcStoreQuietPairPsqFloatInline<-8>(r4, f1);", seen),
                               (f"{read}; {write}; MemoryInline::FlatWriteFloat64D<8>(r3, f1);", {"pair 8 byte read"}),
                               (f"{read}; {write}; MemoryInline::FlatReadFloat64(r3);", {"pair 8 byte write"}),
                               (f"{read}; {write}; PPC_PsqLKnownInline<1u, 0u, 0x00000000u>(ctx, r3);", {"pair 8 byte write"}),
                               (f"{read}; {write}; PPC_PsqStGqrInline<0u, 2u>(ctx->gqr[2], r3, f1.d);", {"pair 8 byte read"}),
                               ("MemoryInline::FlatRead64(r3); MemoryInline::FlatWrite64(r3, r4);", set())):
            with self.subTest(body=body):
                self.assertEqual({form for form in forms(trial, body, Counter()) if form.startswith("pair")}, expected)

    def test_both_ends(self):
        self.assertIn("both ends of memory", forms(Trial([load(-4, base=0), load(0, base=0)]), "", Counter()))
        for one in ([load(-4, base=0)], [load(0, base=0), load(0)]):
            self.assertNotIn("both ends of memory", forms(Trial(one), "", Counter()))

    def test_around_the_end(self):
        """one access that goes on at 0. two that meet there, or one that only gets to the end, are something else."""
        name = "around the end of memory"
        for one in (load(-4, 8, base=0), load(-1, 2, base=0), store(-2, bytes(4), base=0)):
            self.assertIn(name, forms(Trial([one]), "", Counter()))
        whole = Access(WRITE_RANGE, order.SPACE - 16, 32, 0, bytes(32))
        for others in ([load(-8, 8, base=0)], [load(-4, base=0), load(0, base=0)], [load(0, 8, base=0)], [whole]):
            self.assertNotIn(name, forms(Trial(others), "", Counter()))

    def test_apart(self):
        found = forms(Trial([store(0), store(4), load(0)]), "", Counter())
        self.assertEqual(found, {"4 byte write", "4 byte read"})

    def test_required(self):
        self.assertIn("32 byte read", order.required("v3"))
        self.assertNotIn("32 byte read", order.required("v2"))
        for cpu in ("v2", "v3"):
            self.assertLessEqual({"16 byte write", "read of a range", "writes around a device store", "both ends of memory"},
                                 order.required(cpu))

    def test_required_on_every_system(self):
        """linux has the first bytes again after the end as well, so it gets no way around a form."""
        for cpu in ("v2", "v3"):
            found = []
            for windows in (True, False):
                with mock.patch.object(order, "WINDOWS", windows):
                    found.append(order.required(cpu))
            self.assertEqual(*found)
            self.assertIn("around the end of memory", found[0])

    def complete(self, seen):
        """a --complete run of one function that is equal and shows these forms."""
        function = SimpleNamespace(name="func_a")
        builder = SimpleNamespace(stated=lambda: "stated", reference=lambda: "reference", candidate=lambda: ("candidate",),
                                  sources={"a.cpp": [function]}, texts={"a.cpp": ""}, entries=[("func_a", "func_a", function)])
        comparison = SimpleNamespace(run=lambda *_: {"f0": Verdict(compared=1, forms=seen)})

        def mistakes(*arguments):
            arguments[-1]["mistakes"] = {kind: {"made": 1, "noticed": 1} for kind in order.MISTAKES}
        report = {}
        with mock.patch.object(order, "OrderBuilder", return_value=builder), \
                mock.patch.object(order, "both", return_value=(SimpleNamespace(read_text=lambda: ""), None)), \
                mock.patch.object(order, "chunks", return_value=("", ["body"])), \
                mock.patch.object(order, "Comparison", return_value=comparison), \
                mock.patch.object(order, "mistakes", side_effect=mistakes):
            order.test(SimpleNamespace(cpu="v3"), SimpleNamespace(only=None, functions=None, trials=32, milliseconds=1000, complete=True),
                       report)
        return report

    def test_a_missing_form_is_no_pass(self):
        every = order.required("v3")
        for windows in (True, False):
            with self.subTest(windows=windows), mock.patch.object(order, "WINDOWS", windows):
                self.assertEqual(self.complete(every)["gaps"], [])
                with self.assertRaisesRegex(Failed, "1 things are not proven.*never seen: around the end of memory"):
                    self.complete(every - {"around the end of memory"})


class Logs(unittest.TestCase):
    def test_operations(self):
        for text, expected in {
                "mov eax, dword ptr [rcx + rdx]": (True, False, 4),
                "movbe rax, qword ptr [rcx + 0x10]": (True, False, 8),
                "movzx eax, byte ptr [rcx]": (True, False, 1),
                "mov word ptr [rcx - 2], ax": (False, True, 2),
                "movbe dword ptr [rcx], eax": (False, True, 4),
                "movlps qword ptr [rcx], xmm0": (False, True, 8),
                "vextracti128 xmmword ptr [rcx], ymm0, 1": (False, True, 16),
                "vmovups ymm0, ymmword ptr [rcx]": (True, False, 32),
                "or byte ptr [rcx], 1": (True, True, 1),
                "lock xadd dword ptr [rcx], eax": (True, True, 4),
                "test byte ptr [rcx], 1": (True, False, 1),
                "rep stosd dword ptr es:[rdi], eax": (False, True, 4),
                "sete byte ptr [rcx]": (False, True, 1),
                "pinsrw xmm0, word ptr [rcx], 0": (True, False, 2)}.items():
            with self.subTest(text=text):
                self.assertEqual(operation(text)[:3], expected)
        for text, vector in {"vmovdqu xmm0, xmmword ptr [rbx + rax]": True, "vmovdqu ymm2, ymmword ptr [rbx + rax]": True,
                             "vmovq xmm1, qword ptr [rbx + rax]": True, "movbe rax, qword ptr [rbx + rax]": False,
                             "vmovdqu xmmword ptr [rbx + rax], xmm0": False}.items():
            with self.subTest(text=text):
                self.assertEqual(operation(text).vector, vector)
        for text in ("movsb byte ptr es:[rdi], byte ptr [rsi]", "fxsave [rcx]", "nop", "xchg eax, dword ptr [rcx]",
                     "frobnicate dword ptr [rcx], eax"):
            with self.subTest(text=text), self.assertRaises(NotRun):
                operation(text)

    def test_disassembly(self):
        text = ("a.obj:\tfile format coff-x86-64\n\nDisassembly of section .text:\n\n0000000000000000 <exam_slots>:\n"
                "       0:      \tmov\teax, dword ptr [rcx]\n       2:      \tnop\n"
                "      20:      \tmov\tbyte ptr [rcx], al\n      22:      \t<unknown>\n")
        self.assertEqual(read_disassembly(text, 2), ["mov eax, dword ptr [rcx]", "mov byte ptr [rcx], al"])
        with self.assertRaises(NotRun):
            read_disassembly(text, 3)

    def test_log(self):
        load_code, store_code = b"\x8b\x01".ljust(16, b"\0"), b"\x80\x09\x01".ljust(16, b"\0")
        known = {load_code: Operation(True, False, 4), store_code: Operation(True, True, 1)}
        data = HEADER.pack(MAGIC, ord("f"), 7, 0, 2, 0, 2, 0) + load_code + store_code
        data += ENTRY.pack(RAM, 0, 1, 0, bytes(32)) + ENTRY.pack(RAM + 4, 1, 2, IS_WRITE, b"\5" * 32)
        data += HEADER.pack(MAGIC, ord("f"), 7, 1, 3, 1, 0, 6)
        data += ENTRY.pack(RAM, 0, 0, 0, bytes(32)) + ENTRY.pack(RAM, 8, 0, IS_SIZED | IS_WRITE, b"abcdefgh".ljust(32, b"\0"))
        data += ENTRY.pack(RAM, 100, 0, IS_SIZED | IS_WHOLE, bytes(32))
        logs, wanted = {}, set()
        read_log(data + data[:40], logs, wanted)    # a crash came in between
        self.assertEqual(wanted, known.keys())
        first, second = (translate(logs["f7"][i], known) for i in range(2))
        self.assertEqual(first, Trial([load(0, 4, 1), load(4, 1, 2), store(4, b"\5", 2)], False, 0))
        self.assertEqual(second, Trial([load(0), store(0, b"abcdefgh"), Access(READ_RANGE, RAM, 100, 0)], True, 6))
        known[load_code] = Operation(True, False, 4, True)
        self.assertEqual(translate(logs["f7"][0], known).vectors, {0})
        with self.assertRaises(NotRun):
            read_log(bytes(64), {}, set())
        with self.assertRaises(NotRun):
            translate(([load_code], ENTRY.pack(RAM, 0, 0, IS_WRITE, bytes(32)), False, 0), known)

    def test_layout(self):
        # order.h is what the program was built with
        text = (Path(order.HERE) / "order.h").read_text(encoding="utf-8")
        values = dict(re.findall(r"(k\w+) = (\d+),", text))
        self.assertEqual([int(values[name]) for name in ("kWrite", "kSized", "kWhole")], [IS_WRITE, IS_SIZED, IS_WHOLE])
        self.assertEqual((HEADER.size, ENTRY.size), (32, 48))
        self.assertIn(f"0x{MAGIC:08X}", (Path(order.HERE) / "order_main.cpp").read_text(encoding="utf-8"))


class Pointers(unittest.TestCase):
    def test_places(self):
        """the end of memory is one of the places pointers that overlap are at, and as often on every system."""
        text = (Path(order.HERE) / "order_main.cpp").read_text(encoding="utf-8")
        # a system without the first bytes after the end would only crash
        self.assertIn("static_assert(GuestFlat::kFlatWrapsAccess);", text)
        self.assertNotRegex(text, r"kFlatFoldsDisplacement|_WIN32|__linux__")
        overlap = text[text.index("void Overlap("):text.index("void WriteLog(")]
        places = int(re.search(r"switch \(pick % (\d+)\) \{", overlap)[1])
        self.assertEqual([int(number) for number in re.findall(r"case (\d+):", overlap)], list(range(places - 1)))
        self.assertRegex(overlap, r"default: base = 0; break;")
        # from there, accesses of 2, 4 and 8 bytes start before the end and stop behind it
        distances = {int(number) for number in re.search(r"distances\[\] = \{([^}]*)\}", overlap)[1].split(",")}
        for width in (2, 4, 8):
            self.assertTrue(any(-width < distance < 0 for distance in distances))


class Weigh(unittest.TestCase):
    def weigh(self, ends, accesses=((), (), ()), known=None):
        codes = [4, 16]
        known = known or {width: Operation(True, False, width, width == 16) for width in codes}

        def log(own):
            return (codes, b"".join(ENTRY.pack(a.address, codes.index(a.width), a.position, 0, bytes(32)) for a in own), False, 0)
        verdict, kept = Verdict(), []
        logs = [{i: log(own) for i in range(len(trials))} for own, trials in zip(accesses, ends)]
        weigh(ends, logs, known, "", verdict, "cold", lambda *what: kept.append(what))
        return verdict, kept

    def test_weigh(self):
        fine, other = ("returned", 2, "a" * 16), ("returned", 2, "b" * 16)
        same = ([load(0)],) * 3
        self.assertEqual(self.weigh([[fine]] * 3, same)[0].compared, 1)
        found, kept = self.weigh([[fine]] * 3, ([load(0), load(4)], [load(0), load(4)], [load(4), load(0)]))
        self.assertEqual((found.compared, len(found.different), len(kept)), (0, 1, 1))
        # pointers that overlap are new to the function test, so a difference there counts here too
        for end in (other, ("crash", 0, "0" * 16), ("hang", 0, "0" * 16), ("host-state", 2, "a" * 16)):
            self.assertEqual(len(self.weigh([[fine], [fine], [end]], same)[0].different), 1)
        for ends in ([[other], [fine], [fine]], [[fine], [fine], [("timeout", 2, "a" * 16)]], [[("pages", 2, "a" * 16)]] * 3,
                     [[], [fine], [fine]]):
            found = self.weigh(ends, same)[0]
            self.assertEqual((found.compared, found.different, sum(found.skipped.values())), (0, [], 1))


    def test_untrusted(self):
        """one bad log says which trial it is, and ends neither the other trials nor the report."""
        end, same = ("returned", 2, "a" * 16), ([load(0)],) * 3
        fine = [[end, end]] * 3
        found, kept = self.weigh(fine, ([load(0)], [load(64)], [load(0)]))
        self.assertEqual((found.compared, found.different, [what[:2] for what in found.untrusted]), (0, [], [("cold", 0), ("cold", 1)]))
        self.assertIn("clang does a 4-byte read at 80001040", found.untrusted[0][2])
        self.assertEqual([len(trials) for _, _, trials, _ in kept], [3, 3])
        # an instruction nobody knows. the log names its program
        found, kept = self.weigh(fine, ([load(0)], [load(0, 16)], [load(0)]), {4: Operation(True, False, 4), 16: "cannot tell: fxsave"})
        self.assertEqual(found.untrusted[0], ("cold", 0, "reference: cannot tell: fxsave"))
        self.assertEqual(len(kept[0][2]), 1)
        self.assertEqual(self.weigh(fine, same, {4: Operation(True, False, 4), 16: "cannot tell: fxsave"})[0].compared, 2)

    def test_wider(self):
        end, words = ("returned", 2, "a" * 16), [load(offset) for offset in range(0, 32, 8)]
        found, kept = self.weigh([[end]] * 3, (words, [load(0, 16), load(16), load(24)], words))
        self.assertEqual((found.compared, found.wider, kept), (1, [("cold", 0, "16-byte read at 80001000")], []))
        # what clang may do is a difference in the candidate
        found, _ = self.weigh([[end]] * 3, (words, words, [load(0, 16), load(16), load(24)]))
        self.assertEqual((found.compared, len(found.different)), (0, 1))

    def test_listed(self):
        found = {"b": [("cold", 3, "x"), ("published", 1, "y")], "a": [("published", 0, "z")], "c": []}
        self.assertEqual(order.listed(found), ["a\tpublished\ttrial 0\tz", "b\tcold\ttrial 3\tx"])


class Kept(unittest.TestCase):
    def test_every_function(self):
        """one that differs in every trial doesn't take the place of the others."""
        with tempfile.TemporaryDirectory() as folder:
            comparison = order.Comparison(SimpleNamespace(setup=SimpleNamespace(out=Path(folder))), 32, 1000)
            trials = [Trial([load(0)]), Trial([load(0)], True), Trial([store(0)])]

            def files():
                return sorted(path.name for path in (Path(folder) / "differences").iterdir())
            for number in range(order.SHOWN + 5):
                comparison.keep("func_a")("cold", number, trials, "first" if number == 0 else "later")
            comparison.keep("func_b")("published", 3, trials, "other")
            self.assertEqual(files(), ["func_a-cold-0.txt", "func_b-published-3.txt"])
            text = (Path(folder) / "differences/func_a-cold-0.txt").read_text(encoding="utf-8")
            self.assertTrue(text.startswith("first\n"))
            for part in ("stated:", "reference:", "cut off", "candidate:", str(store(0))):
                self.assertIn(part, text)
            # mistakes made on purpose
            comparison.kept = None
            comparison.keep("func_c")("cold", 0, trials, "on purpose")
            self.assertEqual(len(files()), 2)


class Mistakes(unittest.TestCase):
    BODY = """    r0 = MemoryInline::FlatRead32D<20>(r1);
    MemoryInline::FlatWriteRam32D<36>(r1, r0);
    MemoryInline::FlatWriteRam32D<24>(r1, r30);
    {
        const auto resolved_pair = MemoryInline::ReadResolvedPair32(guest_range_0, 0u);
        if (resolved_pair.valid) {
            r5 = resolved_pair.first;
            r6 = resolved_pair.second;
        } else {
            r5 = MemoryInline::ReadResolved32(guest_range_0, 0u, r3);
            r6 = MemoryInline::ReadResolved32(guest_range_0, 4u, (r3 + 4));
        }
    }
    if (!MemoryInline::WriteResolvedPair32(guest_range_0, 0u, (r5))) {
        MemoryInline::WriteResolved32(guest_range_0, 0u, r3, r5);
        MemoryInline::WriteResolved32(guest_range_0, 4u, (r3 + 4), r6);
    }
"""

    def made(self, kind):
        text = mutate.apply(self.BODY, *order.MISTAKES[kind])
        self.assertIsNotNone(text)
        return text

    def test_mistakes(self):
        lines = self.BODY.splitlines(keepends=True)
        self.assertEqual(self.made("two stores swapped"), "".join([lines[0], lines[2], lines[1], *lines[3:]]))
        self.assertEqual(self.made("a store twice"), "".join([*lines[:3], lines[2], *lines[3:]]))
        self.assertIn("r0 = (MemoryInline::FlatRead32D<20>(r1) | MemoryInline::FlatRead32D<20>(r1));", self.made("a read twice"))
        halves = self.made("a store in two halves")
        self.assertIn("FlatWriteRam16D<24>(r1, static_cast<uint16_t>((static_cast<uint32_t>(r30) >> 16)));", halves)
        self.assertIn("FlatWriteRam16D<26>(r1, static_cast<uint16_t>(r30));", halves)
        pair = self.made("a pair read in two halves")
        self.assertNotIn("resolved_pair", pair)
        self.assertIn("\n    r5 = MemoryInline::ReadResolved32(guest_range_0, 0u, r3);\n    r6 = ", pair)
        pair = self.made("a pair written in two halves")
        self.assertNotIn("WriteResolvedPair32", pair)
        self.assertIn("\n    MemoryInline::WriteResolved32(guest_range_0, 0u, r3, r5);\n    MemoryInline::", pair)

    def test_noticed(self):
        """a test that misses a kind of mistake says nothing."""
        with tempfile.TemporaryDirectory() as folder:
            builder = SimpleNamespace(texts={}, sources={}, shards=Path(folder), setup=SimpleNamespace(out=Path(folder)),
                                      candidate=lambda name, shards: ("wrong", None))
            planned = {"a": "a store twice", "b": "a read twice"}
            numbers, names = {"a": "f0", "b": "f1"}, {"f0": "a", "f1": "b"}

            def run(noticed, untrusted=()):
                comparison = SimpleNamespace(kept=0, run=lambda programs, items, *_: {
                    item: Verdict(different=[("cold", 0, "x")] if names[item] in noticed else [],
                                  untrusted=[("cold", 4, "x")] if names[item] in untrusted else []) for item in items})
                with mock.patch.object(mutate, "plan", return_value=(planned, {})), mock.patch.object(mutate, "write_shards"):
                    return order.mistakes(builder, comparison, ("stated", "reference", "candidate"), numbers, names, {"a", "b"})
            self.assertEqual(run({"a", "b"})["a read twice"], {"made": 1, "noticed": 1})
            with self.assertRaises(NotRun):
                run({"a"})
            with self.assertRaisesRegex(NotRun, "can't be trusted.*b.*trial 4"):
                run({"a", "b"}, {"b"})
            builder.candidate = mock.Mock(side_effect=Failed("no"))
            with self.assertRaises(NotRun):
                run({"a", "b"})


class Programs(unittest.TestCase):
    def builder(self, folder):
        made = object.__new__(order.OrderBuilder)
        made.common, made.objects = Path(folder), None
        made.setup = order.Setup(Path("sdk"), Path("generated"), "v3", Path("clang++"), Path(folder), Path(folder) / "cache")
        return made

    def test_shared_objects(self):
        """only memory and the main program are others than in the function test."""
        with tempfile.TemporaryDirectory() as folder:
            builder = self.builder(folder)
            theirs = [Path(folder) / f"{name}{order.OBJECT}" for name in ("memory", "traps", "main", "standins")]
            with mock.patch.object(order.Builder, "shared_objects", return_value=theirs), \
                    mock.patch.object(order.Builder, "compile", side_effect=lambda source, output, arguments: output):
                self.assertEqual([path.stem for path in builder.shared_objects()], ["order_memory", "traps", "order_main", "standins"])
                builder.objects = None
                with mock.patch.object(order.Builder, "shared_objects", return_value=theirs[1:]), self.assertRaises(NotRun):
                    builder.shared_objects()

    def test_stated(self):
        """without optimization, its own folder and cache, and nothing of that in the other programs."""
        with tempfile.TemporaryDirectory() as folder:
            builder = self.builder(folder)
            builder.objects, compiled, linked = [], [], []

            def reference(own, *, use_pch=True):
                self.assertEqual(use_pch, not own.forced)
                own.compile(Path("a.cpp"), Path("a.obj"), ["-O2"])
                own.compile(Path("table.S"), Path("table.obj"), [])
                own.link(Path("x"), [], [])
                return own.setup
            with mock.patch.object(order.Builder, "reference", reference), \
                    mock.patch.object(order.Builder, "compile", side_effect=lambda source, output, arguments: compiled.append(arguments)), \
                    mock.patch.object(order.Builder, "link", side_effect=lambda folder, objects, libraries, places: linked.append(libraries)):
                stated, plain = builder.stated(), builder.reference()
            self.assertEqual(compiled[0][:2], ["-O2", "-O0"])
            self.assertEqual(compiled[1:], [[], ["-O2"], []])
            self.assertNotEqual(stated.out, plain.out)
            self.assertNotEqual(stated.cache, plain.cache)
            self.assertEqual(len(linked[0]), len(linked[1]) + 1)


if __name__ == "__main__":
    unittest.main()
