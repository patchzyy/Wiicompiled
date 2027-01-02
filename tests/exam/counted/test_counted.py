import struct
import sys
import tempfile
import unittest
from collections import Counter
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(path) for path in (HERE, HERE.parent / "replay", HERE.parent, HERE.parent / "functions")
                if str(path) not in sys.path]

import counts
import instrument
import programs
from common import NotRun
from counts import HEADER, NAME, NATIVE, PENDING, Counts, Game, Totals
from instrument import CALLED, DECLINED, FUNCTION, RESIDENT, TAKEN, Site

CALLER, CALLEE, FREE, MASKED, NATIVE_ADDRESS, HOOKED = (0x80001000 + index * 0x100 for index in range(6))


def function(name, body, entries=()):
    return "\n".join(['#line 1 "%s.cpp"' % name, '#include "guest_abi/guest_abi.h"',
                      *(f'extern "C" void {entry}(CpuContext* ctx);' for entry in entries), f"MKW_TRANSLATED_ENTRY({name})",
                      f'extern "C" void MKW_TRANSLATED_BODY_CALL MKW_TRANSLATED_BODY({name})(CpuContext* MKW_RESTRICT ctx)',
                      "{", *body, "}", ""])


def guarded(address, clone):
    known = f"KnownTranslatedCpuCall<0x{address:08X}u>"
    return [f"    if (MkwStateFreeAbiEnabled(0x{address:08X}u) && {known}::kAvailable && "
            f"!{known}::kMustRemainDynamicallyDispatchable && IsBaseTranslatedCpuTargetActive<0x{address:08X}u>()) {{",
            f"        r3 = {clone}(r3, ctx->gqr[3]);", "    } else {", "        ctx->gpr[3] = r3;",
            f"        MKW_STATIC_TRANSLATED_CALL(0x{address:08X}u, MKW_TRANSLATED_BODY(func_free), ctx);", "    }"]


CALLS = function("func_caller", [
    "    ctx->lr = 0x80001004u;",
    f"    MKW_STATIC_TRANSLATED_CALL(0x{CALLEE:08X}u, MKW_TRANSLATED_BODY(func_callee), ctx);",
    f"    MKW_STATIC_TRANSLATED_GUARDED_CALL(0x{MASKED:08X}u, MKW_TRANSLATED_BODY(func_masked), ctx, 0x0000C000u);",
    *guarded(FREE, "func_free_statefree"),
    f"    if (!TryInvokeResidentNativeCpu<0x{NATIVE_ADDRESS:08X}u>(&r3, r3)) {{",
    f"        InvokeDirectCpu<0x{NATIVE_ADDRESS:08X}u>(ctx);", "    }",
    "    InvokeIndirectCpu(ctr & ~3u, ctx, &indirect_site);",
    "    func_other(ctx);", "    helper(ctx);",
    "    InvokeIndirectJump(ctr & ~3u, ctx);", "    return;"], ["func_other"])
CONSTRUCTS = ["static", "static_guarded", "statefree", "static", "resident", "direct", "indirect", "named", "jump"]


def one(body):
    return instrument.scan(function("func_a", body))


def counted(text, functions=0, sites=0):
    return instrument.write(text, instrument.scan(text), functions, sites)


class Instrument(unittest.TestCase):
    def test_shard_footer_is_not_a_call(self):
        footer = "#undef MKW_STATIC_TRANSLATED_CALL\n#undef MKW_STATIC_TRANSLATED_GUARDED_CALL\n"
        self.assertEqual(counted(CALLS + footer), counted(CALLS) + footer)

    def test_every_call_is_a_site_in_order(self):
        found = instrument.scan(CALLS)
        self.assertEqual(found.functions, ["func_caller"])
        self.assertEqual([site.construct for site in found.sites], CONSTRUCTS)
        self.assertEqual([site.number for site in found.sites], list(range(len(CONSTRUCTS))))
        self.assertEqual([site.target for site in found.sites],
                         [CALLEE, MASKED, FREE, FREE, NATIVE_ADDRESS, NATIVE_ADDRESS, 0, 0, 0])
        self.assertEqual([site.entry for site in found.sites],
                         ["func_callee", "func_masked", "func_free_statefree", "func_free", "", "", "", "func_other", ""])
        self.assertEqual(found.sites[2].active, [FREE])

    def test_hooks_stand_where_they_count(self):
        lines = counted(CALLS).splitlines()
        self.assertEqual([line for line in lines if "0xFE" not in line], CALLS.splitlines())

        def after(text):
            return lines[next(index for index, line in enumerate(lines) if text in line) + 1]

        def before(text):
            return lines[next(index for index, line in enumerate(lines) if text in line) - 1]

        def hook(kind, number, value="0u"):
            return instrument.HOOK.format(kind << 28 | number, value).strip()

        self.assertEqual(lines[lines.index("{") + 1], hook(FUNCTION, 1))
        self.assertEqual(before("MKW_TRANSLATED_BODY(func_callee)"), hook(CALLED, 1, f"0x{CALLEE:08X}u"))
        self.assertEqual(after("if (MkwStateFreeAbiEnabled"), hook(TAKEN, 3, "1u"))
        self.assertEqual(after("} else {"), hook(DECLINED, 3))
        self.assertEqual(before("MKW_TRANSLATED_BODY(func_free), ctx"), hook(CALLED, 4, f"0x{FREE:08X}u"))
        self.assertEqual(before("if (!TryInvokeResidentNativeCpu"), hook(RESIDENT, 5))
        # the declined arm of a native starts with its own hook, the call in it has another
        self.assertEqual(after("if (!TryInvokeResidentNativeCpu"), hook(DECLINED, 5))
        self.assertEqual(before("InvokeDirectCpu"), hook(CALLED, 6, f"0x{NATIVE_ADDRESS:08X}u"))
        self.assertEqual(before("InvokeIndirectCpu"), hook(CALLED, 7, "ctr & ~3u"))
        self.assertEqual(before("func_other(ctx);"), hook(CALLED, 8))
        self.assertEqual(before("InvokeIndirectJump"), hook(CALLED, 9, "ctr & ~3u"))

    def test_numbers_go_on_in_the_next_file(self):
        text = counted(CALLS, 7, 20)
        self.assertIn(f"0x{FUNCTION << 28 | 8:08X}u, 0u", text)
        self.assertIn(f"0x{CALLED << 28 | 21:08X}u", text)
        with self.assertRaises(NotRun):
            counted(CALLS, 0, instrument.LIMIT)

    def test_return_guard_calls_nothing_itself(self):
        known = f"KnownTranslatedCpuCall<0x{CALLEE:08X}u>"
        found = one([f"    if (const int32_t guard = {known}::kAvailable && IsBaseTranslatedCpuTargetActive<0x{CALLEE:08X}u>() "
                     "? MemoryInline::ProbeStackGuard8(r13 + -44, r1 - 32u, 40u) : 0) [[likely]] {", "        r3 = 0;", "    } else {",
                     f"        MKW_STATIC_TRANSLATED_CALL(0x{CALLEE:08X}u, MKW_TRANSLATED_BODY(func_callee), ctx);", "    }"])
        self.assertEqual([(site.construct, site.entry, site.active) for site in found.sites],
                         [("return_guard", "", [CALLEE]), ("static", "func_callee", [])])
        self.assertEqual([(kind, value) for _, kind, number, value in found.hooks if kind == TAKEN], [(TAKEN, "0u")])

    def test_the_else_of_an_inner_block_is_not_taken(self):
        body = guarded(FREE, "func_free_statefree")
        body[2:2] = ["        if (r3 == 0) {", "            r3 = 1;", "        } else {", "            r3 = 2;", "        }"]
        text = counted(function("func_a", body))
        hook = instrument.HOOK.format(DECLINED << 28 | 1, "0u")
        self.assertIn("    } else {\n" + hook + "        ctx->gpr[3] = r3;", text)
        self.assertEqual(text.count(hook), 1)

    def test_every_kind_of_function(self):
        profiled = ('#line 1 "func_p.cpp"\nMKW_TRANSLATED_ENTRY(func_p)\ntemplate <bool gqr_entry_profile>\n'
                    "MKW_PPC_NO_INLINE static void MKW_TRANSLATED_BODY_CALL func_p_gqr_impl(CpuContext* MKW_RESTRICT ctx)\n"
                    "{\n    return;\n}\n"
                    'extern "C" void MKW_TRANSLATED_BODY_CALL MKW_TRANSLATED_BODY(func_p)(CpuContext* MKW_RESTRICT ctx)\n{\n'
                    "    if (ctx->gqr[0u] == 0x00000000u)\n        func_p_gqr_impl<true>(ctx);\n"
                    "    else\n        func_p_gqr_impl<false>(ctx);\n}\n")
        clone = ('extern "C" MKW_PPC_NO_INLINE uint64_t MKW_STATE_FREE_CALL func_p_statefree(uint32_t r3);\n'
                 'extern "C" MKW_PPC_NO_INLINE uint64_t MKW_STATE_FREE_CALL func_p_statefree(uint32_t r3)\n{\n    return r3;\n}\n')
        alias = 'extern "C" void func_alias(CpuContext* MKW_RESTRICT ctx)\n{\n    func_p(ctx);\n}\n'
        found = instrument.scan(profiled + clone + alias)
        self.assertEqual(found.functions, ["func_p_gqr_impl", "func_p", "func_p_statefree"])
        self.assertEqual([value for _, _, _, value in found.hooks], ["gqr_entry_profile", "0u", "0u"])
        self.assertEqual(found.sites, [])
        self.assertIn(alias, counted(profiled + clone + alias))

    def test_a_function_that_can_land(self):
        body = ["    GuestJumpFrame jump_frame;", "guest_jump_entry:", "    try {",
                "    InvokeGuestLongjmp<0x80001500u>(ctx, &jump_frame);",
                "    } catch (const GuestJump& jump) {", "        jump_frame.Land(jump, ctx);", "    }"]
        text = counted(function("func_a", body))
        self.assertIn("    try {\n" + instrument.HOOK.format(FUNCTION << 28 | 1, "0u"), text)
        self.assertEqual([site.construct for site in one(body).sites], ["longjmp"])
        with self.assertRaises(NotRun):
            one(["    GuestJumpFrame other;", "    return;"])

    def test_forms_it_does_not_know_stop_it(self):
        for body in (["    InvokeDirectCpu<0x80001100u>(other);"], ["    InvokeIndirectCpu(NextTarget(), ctx);"],
                     ["    if (r3)", "        InvokeDirectCpu<0x80001100u>(ctx);"],
                     ["    r3 = TryInvokeResidentNativeCpu<0x80001100u>(&r3);"],
                     [f"    MKW_STATIC_TRANSLATED_GUARDED_CALL(0x{CALLEE:08X}u, MKW_TRANSLATED_BODY(func_callee), ctx);"],
                     guarded(FREE, "func_free_statefree")[:2] + ["    }"],
                     guarded(FREE, "other")):
            with self.subTest(body=body), self.assertRaises(NotRun):
                one(body)
        with self.assertRaises(NotRun):
            instrument.scan("no functions\n")


def write_game(folder, shard=CALLS):
    """a base game with one function its mod replaces."""
    shards = folder / "build_shards"
    rows = ["shared\tfunction\tbase_common/shard_a.cpp\tfunc_caller", "base\tregistration\tbase_registration/registration_0.cpp\t1",
            "base\tdispatch\tbase_dispatch/table.cpp\t2", "mod\tregistration\tmod_registration/registration_1.cpp\t3",
            "mod\tdispatch\tmod_dispatch/table.cpp\t3","mod\tfunction\tretro_mod/shard_m.cpp\tfunc_hook",
            "mod\tfunction\tretro_mod/shard_m.cpp\tfunc_new", "shared\tdsp\tdsp_programs.cpp\t-"]

    def row(address, name, kind, priority):
        return (f'    {{0x{address:08X}u, "{name}", &{name}, FunctionKind::{kind}, true, 0x00000000u, {priority}u, 0ull, false, '
                f"MKW_TRANSLATED_BODY_POINTER({name})}},\n")
    base = row(CALLER, "func_caller", "BaseTranslated", 0)
    hook = row(CALLER, "func_hook", "ModTranslated", 5)
    added = row(0x90001000, "func_new", "ModTranslated", 5)

    def table(name, more=""):
        return ("const RawDispatchRecord kEntries[] = {\n"
                f"    MKW_GUARDED_INDIRECT_RECORD(0x{CALLER:08X}u, {name}, 0xC0000000u),\n"
                f"    {{0x{MASKED:08X}u, &Host_HLE, 0xFFFFC000u, false}},\n{more}"
                "};\nconst StaticIndirectDispatchPage kPages_80[] = {\n    {0u, 3u, 0u},\n};\n")
    new = "    {0x90001000u, &func_new, 0x00000000u, false, MKW_TRANSLATED_BODY_POINTER(func_new)},\n"
    files = {"fastgen.tsv": "\n".join(["fastgen\t1", *rows]) + "\n", "base_common/shard_a.cpp": shard,
             "retro_mod/shard_m.cpp": function("func_hook", ["    return;"]) + function("func_new", ["    return;"]),
             "base_registration/registration_0.cpp": base, "mod_registration/registration_1.cpp": base + hook + added,
             "base_dispatch/table.cpp": table("func_caller"), "mod_dispatch/table.cpp": table("func_hook", new)}
    for name, text in files.items():
        path = shards / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8", newline="\n")
    (folder / "disabled_natives.txt").write_text("", encoding="utf-8")


class Folder(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.folder = Path(temp.name)

    def test_a_game_is_copied_with_its_hooks(self):
        write_game(self.folder / "game")
        instrument.instrument(self.folder / "game", self.folder / "counted", "mod")
        functions, sites, files = instrument.read(self.folder / "counted")
        self.assertEqual([row and row[0] for row in functions], [None, "func_caller", "func_hook", "func_new"])
        self.assertEqual([site and site.construct for site in sites], [None, *CONSTRUCTS])
        self.assertEqual(set(files[1:]), {"base_common/shard_a.cpp"})
        for name in ("fastgen.tsv", "mod_registration/registration_1.cpp"):
            self.assertEqual(*((self.folder / side / "build_shards" / name).read_bytes() for side in ("game", "counted")))
        with self.assertRaises(NotRun):     # never twice
            instrument.instrument(self.folder / "counted", self.folder / "again", "mod")

    def test_a_base_game_leaves_the_mod_alone(self):
        write_game(self.folder / "game")
        instrument.instrument(self.folder / "game", self.folder / "counted", "base")
        self.assertNotIn("0xFE", (self.folder / "counted/build_shards/retro_mod/shard_m.cpp").read_text(encoding="utf-8"))

    def test_functions_the_manifest_lacks(self):
        write_game(self.folder / "game", CALLS + function("func_extra", ["    return;"]))
        with self.assertRaises(NotRun):
            instrument.instrument(self.folder / "game", self.folder / "counted", "base")

    def test_the_broken_example_changes_one_guard(self):
        write_game(self.folder / "game")
        instrument.instrument(self.folder / "game", self.folder / "counted", "mod")
        file = self.folder / "counted/build_shards/base_common/shard_a.cpp"
        before = file.read_text(encoding="utf-8").splitlines()
        instrument.refuse(self.folder / "counted", 3, "base_common/shard_a.cpp")
        after = file.read_text(encoding="utf-8").splitlines()
        changed = [(old, new) for old, new in zip(before, after) if old != new]
        self.assertEqual((len(before), len(changed)), (len(after), 1))
        self.assertIn(f"&& !KnownTranslatedCpuCall<0x{FREE:08X}u>::kAvailable", changed[0][1])
        with self.assertRaises(NotRun):
            instrument.refuse(self.folder / "counted", 1, "base_common/shard_a.cpp")

    def test_mod_hooks_are_functions_in_the_games_own_code(self):
        write_game(self.folder / "game")
        functions = [None, ("func_caller", ""), ("func_hook", ""), ("func_new", "")]
        game = Game(self.folder / "game", "mod", functions, [None], ["Host_HLE"])
        self.assertEqual(game.winners, {CALLER: "func_hook", 0x90001000: "func_new", MASKED: "Host_HLE"})
        self.assertEqual(game.hooks(), {CALLER: "func_hook"})
        self.assertEqual(Game(self.folder / "game", "base", functions, [None], ["Host_HLE"]).hooks(), {})

    def test_the_dispatch_table_says_who_stands_in(self):
        write_game(self.folder / "game")
        for profile in ("base", "mod"):
            game = Game(self.folder / "game", profile, [None], [None], ["Host_HLE", "Unused_HLE"])
            self.assertEqual(game.stand_ins, {MASKED: "Host_HLE"})
            self.assertNotIn(MASKED, game.replaced)
        with self.assertRaises(NotRun):     # a name neither the game nor the runtime has
            Game(self.folder / "game", "base", [None], [None], ["Unused_HLE"])
        table = self.folder / "game/build_shards/base_dispatch/table.cpp"
        table.write_text(table.read_text(encoding="utf-8").replace("&Host_HLE", "Host_HLE"), encoding="utf-8")
        with self.assertRaises(NotRun):     # a row in another form
            Game(self.folder / "game", "base", [None], [None], ["Host_HLE"])

    def counts_file(self, events, names=((1, NATIVE_ADDRESS, b"Native"),), bits=6, lost=0, magic=b"WCCALLS1"):
        data = bytearray(HEADER.size + 8 * NAME.size + (16 << bits))
        HEADER.pack_into(data, 0, magic, bits, 8, lost)
        for number, address, name in names:
            NAME.pack_into(data, HEADER.size + number * NAME.size, address, name)
        for index, ((kind, site, value), count) in enumerate(events.items()):
            struct.pack_into("<QQ", data, HEADER.size + 8 * NAME.size + 16 * (index * 3 + 1), kind << 60 | site << 32 | value, count)
        path = self.folder / "file.counts"
        path.write_bytes(data)
        return path

    def test_reads_what_the_counter_wrote(self):
        events = {(FUNCTION, 0, 2): 1, (CALLED, 6, 0xFFFFFFFC): 1 << 40, (NATIVE, 6, 1): 3, (NATIVE, 5, counts.FIRST_KNOWN): 2}
        read = counts.read_counts(self.counts_file(events), ["GX__DrawDone"])
        self.assertEqual(read.events, Counter(events))
        self.assertEqual(read.natives, {1: (NATIVE_ADDRESS, "Native"), counts.FIRST_KNOWN: (0, "GX__DrawDone")})

    def test_a_bad_counts_file_is_no_result(self):
        good = {(FUNCTION, 0, 2): 1}
        for more in ({"lost": 1}, {"magic": b"WCCALLS2"}, {"events": {}}, {"events": {(CALLED, 1, 0): 1}},
                     {"events": {**good, (NATIVE, 1, 2): 1}}, {"events": {**good, (9, 1, 2): 1}}):
            with self.subTest(**more), self.assertRaises(NotRun):
                counts.read_counts(self.counts_file(**{"events": good, **more}), [])
        path = self.counts_file(good)
        path.write_bytes(path.read_bytes()[:-16])
        with self.assertRaises(NotRun):
            counts.read_counts(path, [])


FUNCTIONS = [None, *((name, "") for name in ("func_caller", "func_callee", "func_free", "func_free_statefree", "func_masked",
                                           "func_hook", "func_p_gqr_impl"))]
SITES = [None, Site("func_caller", 0, "static", CALLEE, "func_callee"),
         Site("func_caller", 1, "statefree", FREE, "func_free_statefree", [FREE]),
         Site("func_caller", 2, "resident", NATIVE_ADDRESS), Site("func_caller", 3, "direct", NATIVE_ADDRESS),
         Site("func_caller", 4, "indirect"), Site("func_caller", 5, "return_guard", HOOKED, "", [HOOKED])]
ROUTES = [None, "body", "dispatched", "native_typed", "native", "runtime", "dispatched"]


def start(name, variant=0):
    return next(index for index, row in enumerate(FUNCTIONS) if row and row[0] == name) << 1 | variant


def made_up_game():
    game = Game.__new__(Game)
    game.functions, game.sites, game.disabled, game.replaced = FUNCTIONS, SITES, set(), {HOOKED}
    game.owners = {row[0]: row[0] for row in FUNCTIONS[1:]} | {"func_alias": "func_callee"}
    game.stand_ins = {MASKED: "Host_HLE"}
    game.winners = {CALLER: "func_caller", CALLEE: "func_callee", FREE: "func_free", HOOKED: "func_hook", MASKED: "Host_HLE"}
    return game


def good_counts():
    return Counts(Counter({
        (FUNCTION, 0, start("func_caller")): 4,
        (CALLED, 1, CALLEE): 4, (FUNCTION, 1, start("func_callee")): 4,
        (TAKEN, 2, 0): 3, (DECLINED, 2, 0): 1, (FUNCTION, 2, start("func_free_statefree")): 3,
        (RESIDENT, 3, 0): 4, (PENDING, 3, 0): 1, (DECLINED, 3, 0): 1, (NATIVE, 3, 4096): 3,
        (CALLED, 4, NATIVE_ADDRESS): 1, (NATIVE, 4, 7): 1,
        (CALLED, 5, HOOKED): 2, (CALLED, 5, CALLEE): 1, (FUNCTION, 5, start("func_hook")): 2, (FUNCTION, 5, start("func_callee")): 1,
        (DECLINED, 6, 0): 4}), {7: (NATIVE_ADDRESS, "Native"), 4096: (0, "GX__DrawDone")})


class Compared(unittest.TestCase):
    def setUp(self):
        self.game = made_up_game()

    def changed(self, events):
        """good counts with a few more or less."""
        result = good_counts()
        for event, count in events.items():
            result.events[event] += count
        result.events = +result.events
        return result

    def test_the_same_calls(self):
        self.assertEqual(counts.differences(self.game, good_counts(), good_counts()), [])
        self.assertEqual(counts.rules(self.game, ROUTES, good_counts()), [])

    def test_natives_can_have_other_numbers(self):
        other = good_counts()
        other.natives[9] = other.natives.pop(7)
        other.events[NATIVE, 4, 9] = other.events.pop((NATIVE, 4, 7))
        self.assertEqual(counts.differences(self.game, good_counts(), other), [])
        # the same native registered twice counts together
        other.natives[8] = other.natives[9]
        other.events[NATIVE, 4, 8] = 1
        self.assertEqual(len(counts.differences(self.game, good_counts(), other)), 1)
        self.assertEqual(counts.by_name(other)[NATIVE, 4, (NATIVE_ADDRESS, "Native")], 2)

    def test_every_difference_names_its_call(self):
        for events, site, text in (
                ({(CALLED, 5, CALLEE): -1, (CALLED, 5, HOOKED): 1}, 5, "called 0x80001100: 1 and 0 times"),
                ({(TAKEN, 2, 0): -1, (DECLINED, 2, 0): 1}, 2, "call 1 (statefree 0x80001200): declined: 1 and 2 times"),
                ({(PENDING, 3, 0): 1}, 3, "interrupts due: 1 and 2 times"),
                ({(NATIVE, 4, 7): -1}, 4, "entered native Native: 1 and 0 times"),
                ({(FUNCTION, 0, start("func_caller")): 1}, 0, "the runtime: entered func_caller: 4 and 5 times")):
            with self.subTest(text=text):
                found = counts.differences(self.game, good_counts(), self.changed(events))
                self.assertEqual({number for number, _ in found}, {site})
                self.assertTrue(any(line.endswith(text) for _, line in found), found)

    def test_both_copies_of_a_profiled_function_have_a_name(self):
        self.assertEqual([self.game.function(start("func_p_gqr_impl", variant)) for variant in (1, 0)],
                         ["func_p_gqr_impl_true", "func_p_gqr_impl_false"])

    def test_rules_that_need_no_second_program(self):
        for name, events in {
                "another function": {(FUNCTION, 1, start("func_callee")): -1, (FUNCTION, 1, start("func_masked")): 1},
                "nothing started": {(FUNCTION, 1, start("func_callee")): -1},
                "a native on a body route": {(FUNCTION, 1, start("func_callee")): -1, (NATIVE, 1, 7): 1},
                "a function on a native route": {(NATIVE, 4, 7): -1, (FUNCTION, 4, start("func_callee")): 1},
                "the wrong clone": {(FUNCTION, 2, start("func_free_statefree")): -1, (FUNCTION, 2, start("func_free")): 1},
                "answered with interrupts due": {(DECLINED, 3, 0): -1, (NATIVE, 3, 4096): 1},
                "declined for nothing": {(DECLINED, 3, 0): 1, (NATIVE, 3, 4096): -1},
                "a replaced function was skipped": {(DECLINED, 6, 0): -1, (TAKEN, 6, 0): 1},
                "another address": {(CALLED, 5, CALLEE): -1, (CALLED, 5, HOOKED): 1}}.items():
            with self.subTest(name=name):
                broken = counts.rules(self.game, ROUTES, self.changed(events))
                self.assertTrue(broken)
                self.assertEqual(len({line.split(" (")[0] for line in broken}), 1)

    def test_rules_of_the_route(self):
        for number, route, broken in ((2, "never", 1), (2, "statefree", 1), (6, "never", 0), (3, "native_pure", 1), (3, "never", 1)):
            with self.subTest(number=number, route=route):
                routes = [*ROUTES[:number], route, *ROUTES[number + 1:]]
                self.assertEqual(len(counts.rules(self.game, routes, good_counts())), broken)

    def test_a_native_replaces_the_games_code_unless_it_is_disabled(self):
        played = good_counts()
        played.natives[8] = (FREE, "Free")
        self.assertEqual(len(counts.rules(self.game, ROUTES, played)), 1)
        self.game.disabled = {FREE}
        self.assertEqual(counts.rules(self.game, ROUTES, played), [])

    def test_a_stand_in_is_called_like_the_function_it_is_there_for(self):
        host, unused = 4097, 4098

        def broken(site, route, called, started):
            """the fourth call goes twice to an address."""
            self.game.sites = [*SITES[:4], site, *SITES[5:]]
            played = self.changed({(CALLED, 4, NATIVE_ADDRESS): -1, (NATIVE, 4, 7): -1, (CALLED, 4, called): 2})
            played.natives |= {host: (0, "Host_HLE"), unused: (0, "Unused_HLE")}
            played.events.update({(kind, 4, value): count for (kind, value), count in started.items()})
            return counts.rules(self.game, [*ROUTES[:4], route, *ROUTES[5:]], played)

        both = {(NATIVE, host): 2}
        for site in (Site("func_caller", 3, "direct", MASKED), Site("func_caller", 3, "static", MASKED, "Host_HLE")):
            for route in ("body", "body_guarded"):
                with self.subTest(construct=site.construct, route=route):
                    self.assertEqual(broken(site, route, MASKED, both), [])
                    self.assertTrue(broken(site, route, MASKED, {(NATIVE, host): 1}))
                    self.assertTrue(broken(site, route, MASKED, {(FUNCTION, start("func_masked")): 2}))
                    # any other function of the runtime, also one that stands in nowhere in this game
                    for other in (7, 4096, unused):
                        self.assertTrue(broken(site, route, MASKED, {(NATIVE, host): 1, (NATIVE, other): 1}))
            self.assertTrue(broken(site, "native", MASKED, both))
        self.assertEqual(broken(Site("func_caller", 3, "indirect"), "runtime", MASKED, both), [])
        # not where something else was called
        self.assertTrue(broken(Site("func_caller", 3, "indirect"), "runtime", CALLEE, both))
        self.assertTrue(broken(Site("func_caller", 3, "direct", CALLEE), "body", CALLEE, both))

    def test_a_clone_and_a_stand_in_never_replace_each_other(self):
        played = self.changed({(FUNCTION, 2, start("func_free_statefree")): -3, (NATIVE, 2, 4097): 3})
        played.natives[4097] = 0, "Host_HLE"
        self.assertEqual(len(counts.rules(self.game, ROUTES, played)), 1)
        self.game.stand_ins = {FREE: "Host_HLE"}
        self.assertEqual(len(counts.rules(self.game, ROUTES, good_counts())), 1)

    def test_a_call_by_another_name(self):
        self.game.sites = [*SITES[:1], Site("func_caller", 0, "static", CALLEE, "func_alias"), *SITES[2:]]
        self.assertEqual(counts.rules(self.game, ROUTES, good_counts()), [])

    def test_routes_belong_to_the_same_calls(self):
        sites = [None, Site("func_a", 0, "static", CALLEE), Site("func_a", 1, "indirect"), Site("func_p_gqr_impl", 0, "direct", FREE)]
        rows = ["func_a\t0\tstatic\t0x80001100\tbody", "func_a\t1\tindirect\t-\truntime",
                "func_p_gqr_impl_true\t0\tdirect\t0x80001200\tregistry", "func_p_gqr_impl_false\t0\tdirect\t0x80001200\tregistry"]
        self.assertEqual(counts.site_routes(sites, counts.read_routes("\n".join(rows))), [None, "body", "runtime", "registry"])
        for changed in (rows[:-1], [rows[0], *rows[2:]], [rows[0].replace("1100", "1104"), *rows[1:]],
                        [*rows, "func_b\t0\tindirect\t-\truntime"], [*rows[:-1], rows[-1].replace("registry", "native")]):
            with self.subTest(rows=changed), self.assertRaises(NotRun):
                counts.site_routes(sites, counts.read_routes("\n".join(changed)))

    def test_totals_and_hook_coverage(self):
        totals = Totals()
        totals.add(self.game, good_counts())
        totals.add(self.game, good_counts())
        self.assertEqual(totals.sites, {1, 2, 3, 4, 5, 6})
        self.assertEqual((totals.decisions["statefree taken"], totals.decisions["resident interrupts due"]), (6, 2))
        hooks = {HOOKED: "func_hook", MASKED: "func_masked", 0x80002000: "func_lost"}
        self.assertEqual(counts.hook_coverage(hooks, totals.functions, {"func_masked"}), {
            "total": 3, "replayed": 1, "direct": ["func_masked"], "missing": ["0x80002000 func_lost"]})


class Sources(unittest.TestCase):
    def test_every_known_native_is_wrapped(self):
        text = programs.NATIVES.read_text(encoding="utf-8")
        names = programs.known_natives(text)
        self.assertIn("OS__DisableInterrupts", names)
        self.assertIn("nw4r__lyt__detail__DrawQuad", names)
        self.assertEqual(len(names), len(set(names)))
        for name in names:
            self.assertRegex(text, rf'extern "C" [^;\n]*\b{name}\(')
        with self.assertRaises(NotRun):
            programs.known_natives("")

    def test_every_stand_in_is_found(self):
        texts = [path.read_text(encoding="utf-8") for path in sorted((programs.RUNTIME / "src").rglob("*.cpp"))]
        names = programs.stand_ins(texts)
        self.assertIn("PPCMfhid2_HLE", names)
        for name in names:      # count.cpp declares them like this
            self.assertTrue(any(f'extern "C" void {name}(CpuContext*' in text for text in texts), name)
        line = "REGISTER_TRANSLATED_FUNCTION(OS::Wait, Wait_HLE);\n"
        self.assertEqual(programs.stand_ins(["", line, "// " + line + line]), ["Wait_HLE"])
        with self.assertRaises(NotRun):
            programs.stand_ins(["REGISTER_TRANSLATED_FUNCTION(Wait,\n    Wait_HLE);\n"])

    def test_only_natives_get_another_address_in_the_registry(self):
        source = (HERE / "count.cpp").read_text(encoding="utf-8")
        self.assertIn("if (info.kind == FunctionKind::Native && info.rawCpuInvoker) {", source)
        self.assertEqual(source.count("std::exchange(info.rawCpuInvoker"), 1)
        self.assertEqual(source.count('#include "stand_ins.inc"'), 2)

    def test_both_sides_use_the_same_numbers(self):
        source = (HERE / "count.cpp").read_text(encoding="utf-8")
        self.assertIn("enum Kind : uint32_t { kFunction = 1, kCalled, kResident, kTaken, kDeclined, kPending, kNative };", source)
        self.assertEqual([FUNCTION, CALLED, RESIDENT, TAKEN, DECLINED, PENDING, NATIVE], list(range(1, 8)))
        self.assertIn(f"kFirstKnown = {counts.FIRST_KNOWN};", source)
        self.assertEqual((HEADER.size, NAME.size), (64, 128))
        for symbol in programs.WRAPPED:
            self.assertIn(f"__wrap_{symbol}(", source)


if __name__ == "__main__":
    unittest.main()
