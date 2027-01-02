"""a function that calls setjmp tells the runtime whose landing it is. the test has to see who that was."""
import re
import sys
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
sys.path.insert(0, str(Path(__file__).resolve().parent))

import diagnose
import image
import jumps
import run
from common import NotRun

JUMPS = """{{
    GuestJumpFrame jump_frame;
guest_jump_entry:
    try {{
    if (jump_frame.TakeLanding(ctx, 0x{:08X}u)) {{
        switch (ctx->lr) {{
        case 0x80004004u: goto guest_jump_80004004;
        }}
    }}
    jump_frame.Mark(ctx);
}}
"""
PLAIN = "{\n    r3 = (r4 + 8);\n}\n"


def shard(**bodies):
    return "#include <cstdint>\n" + "".join(f'#line 1 "{name}.cpp"\n{body}' for name, body in bodies.items())


def functions(*names):
    return [SimpleNamespace(name=name) for name in names]


class StandIns(unittest.TestCase):
    source = (image.HERE / "standins.cpp").read_text(encoding="utf-8")
    header = (image.RUNTIME / "include/guest_abi/guest_jump.h").read_text(encoding="utf-8")

    @staticmethod
    def types(parameters):
        """without names, one that isn't used has none in a stand-in."""
        return [re.sub(r"\bstruct |(?<=[*&]) \w+$|(?<=\w) \w+$", "", one.strip()) for one in parameters.split(",") if one.strip()]

    def test_every_member_has_one(self):
        """a new one would only be missed by the linker, and another signature not even by it."""
        members = re.search(r"^class GuestJumpFrame \{(.+?)^\};", self.header, re.M | re.S)[1]
        declared = re.findall(r"^    (?!friend)(\w+) (\w+)\(([^)]*)\)( noexcept)?;", members, re.M)
        self.assertLessEqual({"TakeLanding", "Mark", "MarkContext", "Land", "Forget"}, {name for _, name, _, _ in declared})
        for result, name, parameters, quiet in declared:
            found = re.search(rf"^{result} GuestJumpFrame::{name}\(([^)]*)\){quiet} \{{", self.source, re.M)
            self.assertTrue(found, name)
            self.assertEqual(self.types(found[1]), self.types(parameters), name)

    def test_owner_is_compared(self):
        landing = re.search(r"^bool GuestJumpFrame::TakeLanding\(const CpuContext\*, uint32_t owner\) noexcept \{\n(.+?)^\}",
                            self.source, re.M | re.S)[1]
        self.assertLess(landing.index("digest.Add(owner);"), landing.index("return "))
        # not counted and nothing thrown: it is noexcept, and the answers of the calls after it stay the same
        self.assertNotIn("Record(", landing)
        # both programs get there. clang's calls it itself, fastgen's helper does it for the other
        helper = (image.REPO / "fastgen/support/support.h").read_text(encoding="utf-8")
        self.assertIn("->TakeLanding(c, owner);", helper)

    def test_dump_says_who(self):
        line = re.search(r'printf\("(  mark 2 [^"]+)\\n", owner', self.source)[1]
        self.assertEqual(line, "  mark 2 %08x -> %016llx")
        first, second = (diagnose.read(line.replace("llx", "x") % (owner, owner) + "\n") for owner in (0x80004000, 0))
        self.assertEqual(diagnose.explain(first, first), [])
        self.assertEqual(diagnose.explain(first, second), ["  event 0: expected mark 2 (80004000), actual mark 2 (00000000)"])


class WrongOwners(unittest.TestCase):
    texts = {"a.cpp": shard(f=PLAIN, g=JUMPS.format(0x80004000), h=PLAIN), "b.cpp": shard(i=PLAIN)}
    sources = {"a.cpp": functions("f", "g", "h"), "b.cpp": functions("i")}

    def test_only_the_owner_changes(self):
        names, changed = jumps.wrong_owners(self.texts, self.sources, {"f", "g", "h", "i"})
        self.assertEqual((names, list(changed)), ({"g"}, ["a.cpp"]))
        self.assertEqual(changed["a.cpp"], self.texts["a.cpp"].replace("TakeLanding(ctx, 0x80004000u)", "TakeLanding(ctx, 0x80004004u)"))

    def test_not_usable(self):
        self.assertEqual(jumps.wrong_owners(self.texts, self.sources, {"f", "h", "i"}), (set(), {}))

    def test_written_in_another_way(self):
        """then nobody knows whether a wrong one would be noticed."""
        for landing in ("TakeLanding()", "TakeLanding(ctx, owner)"):
            texts = {**self.texts, "a.cpp": self.texts["a.cpp"].replace("TakeLanding(ctx, 0x80004000u)", landing)}
            with self.assertRaises(NotRun):
                jumps.wrong_owners(texts, self.sources, {"g"})

    def test_same_as_the_translator(self):
        source = (image.REPO / "translator/src/Translator.Core/CodeGen/CxxLinearCodeGenerator.GuestJumps.cs").read_text(encoding="utf-8")
        self.assertIn(jumps.FRAME, source)
        written = re.search(r'\$"(    if \(jump_frame\.TakeLanding.+?)"\)', source)[1]
        self.assertRegex(written.replace("{entryPoint:X8}", "80004000").replace("{{", "{"), jumps.LANDING)

    def mistakes(self, noticed):
        built, report = [], {}

        def altered(_builder, _runner, _reference, _numbers, name, wanted, changed):
            built.append((name, set(wanted), changed))
            return noticed(set(wanted)) if name == "mistakes" else set(wanted)
        every = {"f", "g", "h", "i"}
        with mock.patch.object(run, "altered", altered):
            try:
                run.mistakes(SimpleNamespace(texts=self.texts, sources=self.sources), None, None, {n: n for n in every}, every, report)
            except NotRun as error:
                return built, report["mistakes"], str(error)
        return built, report["mistakes"], None

    def test_in_the_same_program(self):
        built, report, error = self.mistakes(lambda wanted: wanted)
        self.assertEqual((error, report[jumps.KIND]), (None, {"made": 1, "noticed": 1}))
        # no build of its own, and no second mistake in the same function
        self.assertEqual([name for name, _, _ in built], ["marks-1", "mistakes"])
        self.assertNotIn("g", built[0][1])
        self.assertEqual(built[1][1], {"f", "g", "h", "i"})
        text = built[1][2]["a.cpp"]
        self.assertIn("TakeLanding(ctx, 0x80004004u)", text)
        self.assertEqual(text.count("r3 = (r4 + 12);"), 2)
        self.assertEqual(report["wrong constant"], {"made": 3, "ran": 3, "noticed": 3})

    def test_missed(self):
        """the others don't make up for it."""
        _, report, error = self.mistakes(lambda wanted: wanted - {"g"})
        self.assertIn("wrong landing owner: ['g']", error)
        self.assertEqual(report[jumps.KIND], {"made": 1, "noticed": 0})
        self.assertEqual(report["wrong constant"]["noticed"], 3)


if __name__ == "__main__":
    unittest.main()
