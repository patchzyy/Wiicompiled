using Translator.Core;
using Translator.Core.Analysis;
using Translator.Core.CodeGen;
using Translator.Core.Ir;
using Translator.Core.Translation;
using static Translator.Core.Ir.IrValue;
using static Translator.Tests.FastgenPressureCorpus;

namespace Translator.Tests;

internal static class FastgenSelectCases
{
    internal const uint Start = 0x80F00000;
    private static IrValue R(int index) => Register($"r{index}");
    private static IrValue F(int index) => Register($"f{index}");

    internal static IEnumerable<Plan> Plans()
    {
        uint pc = Start;
        var programs = Comparisons().Concat(Carry()).Concat(Words()).Concat(Pairs()).Concat(Results())
            .Concat(Landings()).Concat(Rounding()).Concat(Moves()).Concat(ReadWindows());
        foreach (var (exercise, live, jump) in programs)
        {
            yield return new Plan(pc, exercise, live, jump);
            pc += 0x200;
        }
        foreach (var (exercise, live, jump) in SavedResults(pc).Concat(Accumulators()))
        {
            yield return new Plan(pc, exercise, live, jump);
            pc += 0x200;
        }
        foreach (var plan in DispatchAndResults(pc))
        {
            yield return plan;
            pc = plan.Address + 0x200;
        }
        yield return new Plan(pc, SampleCube(), 0, false);
        foreach (var (exercise, live, jump) in WordUpdates().Concat(StoredFields()))
        {
            pc += 0x200;
            yield return new Plan(pc, exercise, live, jump);
        }
    }

    private static IEnumerable<(Exercise, int, bool)> StoredFields()
    {
        // save the sample count and the three quantization formats together.
        IrInstruction[] formats = [
            new IrAssign("r0", Register("gqr5")),
            new IrStore(new("r4", 12), R(0), 4),
            new IrAssign("r0", Register("gqr6")),
            new IrStore(new("r4", 16), R(0), 4),
            new IrAssign("r0", Register("gqr7")),
            new IrStore(new("r4", 20), R(0), 4)
        ];
        yield return (new Exercise("save-formats", [
            new IrBinary("r6", R(6), Imm(3), "divu"),
            new IrStore(new("r4", 8), R(6), 4),
            .. formats
        ], StateFree: false), 0, false);
        var checksum = Fold(4).ToArray();
        yield return (new Exercise("format-checksum", [
            .. checksum[..4], .. formats, .. checksum[4..],
            new IrStore(new("r4", 24), R(6), 4)
        ], StateFree: false), 0, false);

        // retain the input, the remaining capacity and the unsigned carry.
        var capacity = new Exercise("remaining-capacity", [
            new IrStore(new("r4", 8), R(6), 4),
            new IrBinary("r7", Imm(31), R(6), "sub"),
            new IrCall("xer", "PPC_UpdateCarrySub", [Imm(31), R(6)]),
            new IrStore(new("r4", 12), R(7), 4)
        ]);
        yield return (capacity, 0, false);
        yield return (capacity, 0, true);
        yield return (capacity with
        {
            Name = "capacity-checksum",
            Ops = [.. capacity.Ops, .. checksum, new IrBinary("r6", R(6), R(7), "xor")]
        }, 0, false);

        // return the signed byte alongside the adjusted reduction.
        foreach (int live in new[] { 10, 12 })
            yield return (new Exercise("signed-delta", [
                new IrBinary("r7", R(5), Imm(8), "sext"),
                new IrBinary("r6", R(6), R(7), "add")
            ]), live, true);

        // different bases keep the arithmetic outside a shared write check.
        yield return (capacity with
        {
            Name = "remaining-capacity-separate",
            Ops = [.. capacity.Ops[..^1], new IrStore(new("r5", 12), R(7), 4)]
        }, 0, true);
    }

    private static IEnumerable<(Exercise, int, bool)> WordUpdates()
    {
        // keep the address across the checked read and mix it into the result.
        const string range = "guest_range_0";
        foreach (bool wrap in new[] { false, true })
            yield return (new Exercise($"keyed-word-{wrap}", [
                .. ReadBase(range, wrap),
                new IrResolvedLoad("r3", range, new("r4", 0), 0, 4),
                new IrBinary("r3", R(3), R(4), "xor")
            ]), 0, false);

        var reverse = Subtractions().Single(e => e.Name == "reverse");
        foreach (bool group in new[] { false, true })
        {
            var difference = Checked(reverse, group);
            yield return (difference with { Ops = [.. difference.Ops, .. Fold(4)] }, 0, false);

            // feed each stored word into the reduction while its inputs are still in registers.
            var first = new IrStore(new(group ? "r4" : "r5", 8), R(6), 4);
            var last = new IrStore(new("r4", 16), R(6), 4);
            yield return (new Exercise($"wrap-index-{group}", [
                first, new IrBinary("r6", R(6), Imm(12), "add"),
                new IrBinary("r6", R(6), Imm(255), "and"), last
            ], BeforePressure: true), 10, true);
            yield return (new Exercise($"rotate-index-{group}", [
                first, new IrBinary("r6", R(6), R(5), "rotl"), last
            ], StateFree: false, BeforePressure: true), 24, false);
        }

        yield return (new Exercise("masked-product", [
            new IrBinary("masked", R(4), R(5), "and"),
            new IrBinary("r6", R(6), Register("masked"), "mul")
        ], BeforePressure: true), 24, true);
        yield return (new Exercise("rotate-held", [
            .. Fold(10), new IrBinary("r7", R(4), R(5), "rotl")
        ], StateFree: false), 24, false);
        yield return (new Exercise("record-limit", [
            .. Fold(11), new IrAssign("r7", Imm(16)), new IrSetCrField(1, R(7), Imm(8), true)
        ]), 0, false);
        yield return (SampleCube(history: true), 0, false);
    }

    // unpack a 2x2x2 block of biased four-bit samples. the eight outputs stay
    // live across the carry test, but only the unpacking runs in the inner loop.
    private static Exercise SampleCube(bool history = false)
    {
        static IrInstruction[] Repeat(int counter, string loop, string done) => [
            new IrBinary($"r{counter}", R(counter), Imm(-1), "add"),
            new IrSetCrField(0, R(counter), Imm(0), false),
            new IrBranch("bne", loop, done)
        ];

        var sample = new List<IrInstruction>
        {
            new IrBinary("r5", R(4), Imm(15), "and"),
            new IrBinary("r5", R(5), Imm(-8), "add"),
            new IrBinary("r4", R(4), Imm(4), "rotl"),
            new IrBinary("r3", R(3), R(5), "add")
        };
        // retain the previous fifteen samples as well when updating a longer history.
        int last = history ? 31 : 21;
        for (int i = history ? 9 : 14; i < last; i++)
            sample.Add(new IrAssign($"r{i}", R(i + 1)));
        sample.Add(new IrAssign($"r{last}", R(5)));
        sample.AddRange(Repeat(8, "sample", "next_row"));

        return new Exercise(history ? "sample-history" : "sample-cube", [], StateFree: false, Blocks: [
            new("entry", [new IrAssign("r3", Imm(0)), new IrAssign("r6", Imm(2)), new IrJump("plane")]),
            new("plane", [new IrAssign("r7", Imm(2)), new IrJump("row")]),
            new("row", [new IrAssign("r8", Imm(2)), new IrJump("sample")]),
            new("sample", sample),
            new("next_row", Repeat(7, "row", "next_plane")),
            new("next_plane", Repeat(6, "plane", "average")),
            new("average", [
                new IrCall("xer", "PPC_UpdateCarryShiftRight", [R(3), Imm(3)]),
                new IrBinary("r3", R(3), Imm(3), "sar"),
                new IrReturn(null)
            ])
        ]);
    }

    // two uses per rotation compete with operands needed on both edges of a branch.
    // a division also keeps the rotations live across a helper call.
    private static IEnumerable<IrInstruction> Fold(int count, bool divide = false)
    {
        for (int i = 0; i < count; i++)
            yield return new IrBinary($"lane{i}", R(6), Imm(1 + 2 * i), "rotl");
        if (divide) yield return new IrBinary("r6", R(6), Imm(13), "divu");
        for (int i = 0; i < count; i++)
        {
            var lane = Register($"lane{i}");
            yield return new IrBinary("r6", R(6), lane, "add");
            yield return new IrBinary("r6", R(6), lane, "xor");
        }
    }

    private static IEnumerable<(Exercise, int, bool)> Comparisons()
    {
        foreach (var (count, divide) in new[] { (6, true), (10, false), (13, false) })
        {
            var prefix = Fold(count, divide).ToArray();
            foreach (bool unsigned in new[] { true, false })
            foreach (var limit in new[] { R(5), Imm(7) })
            foreach (string condition in new[] { "blt", "bgt", "bge", "ble" })
            {
                var name = $"compare-{condition}-{(unsigned ? "unsigned" : "signed")}-{limit.Kind}-{count}";
                var compare = new IrSetCrField(0, R(4), limit, unsigned);
                var branch = new Exercise(name, [.. prefix, compare], StateFree: false, Condition: condition, PreserveCr: true);
                yield return (branch, 0, false);
                yield return (branch, 24, false);
            }

            var field = new Exercise($"record-{count}", [.. prefix, new IrSetCrField(2, R(4), Imm(128), true)]);
            yield return (field, 0, false);
            yield return (field, 5, false);

            foreach (string condition in new[] { "beq", "bne" })
            {
                var bits = new Exercise($"bits-{condition}-{count}", prefix, Condition: condition);
                yield return (bits, 0, false);
                yield return (bits, 0, true);
                yield return (bits, 24, true);
            }
        }

        // the quotient store is observable and both floating inputs must survive the helper.
        foreach (string condition in new[] { "blt", "bgt", "bge", "ble", "beq", "bne" })
        {
            var branch = new Exercise("double-" + condition, [
                new IrBinary("r3", R(4), Imm(5), "divu"),
                new IrStore(new IrAddress("r5", 12), R(3), 4),
                new IrSetCrField(0, F(1), F(2), false)], Condition: condition);
            yield return (branch, 0, false);
        }

        // a known bound sets another field while the branch still tests a runtime value.
        foreach (int live in new[] { 0, 8, 24 })
            yield return (new Exercise("bounds", [
                new IrAssign("r7", Imm(16)),
                new IrSetCrField(1, R(7), Imm(8), true),
                new IrSetCrField(0, R(4), Imm(16), true)], Condition: "bge"), live, true);
    }

    private static IEnumerable<Exercise> Subtractions()
    {
        foreach (var (name, left, right) in new[] { ("subtract", R(4), R(5)), ("decrement", R(4), Imm(3)),
                     ("reverse", Imm(31), R(4)) })
            yield return new(name, [
                new IrBinary("r7", left, right, "sub"),
                new IrCall("xer", "PPC_UpdateCarrySub", [left, right])]);
    }

    // a second base lets the individual checks run without requiring a failing group guard.
    private static Exercise Checked(Exercise work, bool group) =>
        work with
        {
            Name = work.Name + (group ? "-group" : "-separate"),
            Ops = [
                new IrStore(new IrAddress(group ? "r3" : "r5", 8), R(3), 4),
                .. work.Ops,
                new IrStore(new IrAddress("r3", 16), R(7), 4)]
        };

    private static IEnumerable<(Exercise, int, bool)> Carry()
    {
        foreach (var subtract in Subtractions())
        {
            yield return (subtract, 0, false);
            foreach (var (count, divide) in new[] { (6, true), (10, false), (13, false) })
            {
                var pressure = Fold(count, divide).ToArray();
                var held = subtract with { Name = subtract.Name + "-" + count, Ops = [.. pressure, .. subtract.Ops] };
                yield return (held, 0, true);
                yield return (held, 0, false);
                yield return (held with { StateFree = false }, 24, false);

                foreach (bool group in new[] { false, true })
                {
                    var checks = Checked(subtract, group);
                    var delayed = checks with { Name = checks.Name + "-" + count, Ops = [.. pressure, .. checks.Ops] };
                    yield return (delayed, 0, false);
                    yield return (delayed with { StateFree = false }, 24, false);
                }
            }
        }

        foreach (int count in new[] { 6, 11, 14 })
        {
            var prefix = Fold(count, divide: count == 6).ToArray();
            foreach (var amount in new[] { Imm(9), R(5) })
                yield return (new Exercise($"shift-carry-{amount.Kind}-{count}", [
                    .. prefix,
                    new IrCall("xer", "PPC_UpdateCarryShiftRight", [R(4), amount]),
                    new IrBinary("r7", R(4), amount, amount.Constant.HasValue ? "sar" : "ppc_sraw")]), 0, false);

            yield return (new Exercise($"decrement-extended-{count}", [
                .. prefix,
                new IrCall("carry", "PPC_GetCarry", []),
                new IrBinary("r7", R(4), Imm(-1), "add"),
                new IrBinary("r7", R(7), Register("carry"), "add"),
                new IrCall("xer", "PPC_UpdateCarryAdd", [R(4), Imm(-1), Register("carry")])]), 0, false);
        }
    }

    private static IEnumerable<(Exercise, int, bool)> Words()
    {
        var rotate = new Exercise("rotate", [new IrBinary("r7", R(4), R(5), "rotl")]);
        var combine = new Exercise("combine", [
            new IrBinary("r7", R(4), Imm(12), "add"),
            new IrBinary("r7", R(7), R(5), "or")]);
        var shift = new Exercise("shift", [new IrBinary("r7", R(4), R(5), "ppc_slw")]);
        foreach (bool group in new[] { false, true })
        {
            yield return (Checked(rotate, group), 0, false);
            foreach (var operation in new[] { combine, shift })
                yield return (Checked(operation, group) with { BeforePressure = true }, 24, true);

            // keep the truncated word until the return, past a second use of the address.
            foreach (int count in new[] { 6, 11 })
            {
                var product = new Exercise($"high-{count}", [
                    new IrStore(new IrAddress(group ? "r3" : "r5", 8), R(3), 4),
                    new IrBinary("r7", R(4), R(5), "mulhwu"),
                    new IrStore(new IrAddress("r3", 16), R(5), 4),
                    .. Fold(count, divide: count == 6)]);
                yield return (product with { Name = product.Name + (group ? "-group" : "-separate") }, 0, false);
            }
        }
        yield return (shift with { BeforePressure = true }, 24, true);

        // the individual version of a checked store needs a valid address in each frame.
        var store = new Exercise("store-word", [new IrStore(new IrAddress("r3", 16), R(4), 4)]);
        yield return (store, 0, false);
        yield return (store, 24, false);
        yield return (store with { BeforePressure = true }, 24, true);
        yield return (store with { Name = "store-word-held", Ops = [.. Fold(11), .. store.Ops] }, 0, false);
    }

    // use the inputs before the call so the lookup can keep them in saved registers.
    private static IEnumerable<(Exercise, int, bool)> Results()
    {
        static Exercise Call(string symbol, string pointer, params IrInstruction[] setup)
        {
            uint target = FastgenCallCorpus.Variants.Single(v => v.Symbol == symbol).Address;
            return new Exercise("result-" + symbol, [
                .. setup,
                new IrStore(new IrAddress(pointer, 8), Register("word"), 4),
                new IrCall("", $"func_{target:X8}", []),
                new IrBinary("r3", R(3), R(4), "xor")], StateFree: false);
        }

        yield return (Call("increment_three", "r3", new IrBinary("word", R(4), R(5), "xor")), 0, false);
        yield return (Call("update_flags", "r3", new IrAssign("xer", Imm(0)),
            new IrBinary("word", Register("cr"), R(4), "and")), 0, false);
        yield return (Call("read_status", "r6", new IrAssign("ctr", Imm(4)),
            new IrBinary("word", Register("cr"), Register("xer"), "xor")), 0, false);
    }

    private static IEnumerable<(Exercise, int, bool)> Pairs()
    {
        var pack = new IrBinary("f1", R(4), R(5), "fpr_words");
        yield return (new Exercise("pack", [pack]), 0, false);
        foreach (int count in new[] { 0, 5, 6, 7, 8 })
        {
            foreach (bool group in new[] { false, true })
            {
                var first = new IrStore(new IrAddress(group ? "r3" : "r5", 8), R(3), 4);
                var last = new IrStore(new IrAddress("r3", 16), R(4), 4);
                yield return (new Exercise($"pack-{group}-{count}", [first, pack, last, .. Fold(count)]), 0, false);
            }
            yield return (new Exercise($"broadcast-{count}", [
                new IrCall("f1", "PPC_PsqLKnown_00000000", [R(4), Imm(0), Imm(0)]),
                new IrCall("f1", "PPC_PsMuls0", [F(1), F(1)]),
                new IrCall("", "PPC_PsqStKnown_00000000", [R(1), F(1), Imm(0), Imm(0)]),
                .. Fold(count)]), 0, false);
        }
    }

    private static IEnumerable<(Exercise, int, bool)> Landings()
    {
        // the jump frame is already live while the argument is being prepared.
        foreach (int count in new[] { 4, 6, 10 })
        {
            IrInstruction[] prepare = [.. Fold(count, divide: true), new IrStore(new("r1", -8), R(6), 4)];
            foreach (string condition in new[] { "bge", "blt" })
            {
                var branch = new Exercise($"landing-{condition}-{count}", [
                    new IrBinary("r7", R(4), R(5), "xor"),
                    new IrSetCrField(0, R(7), Imm(48), true)
                ], Condition: condition, BeforeJump: prepare);
                yield return (branch, 0, true);
                yield return (branch, 24, true);
            }
        }
    }

    private static IEnumerable<(Exercise, int, bool)> Rounding()
    {
        // feed the discarded low bits back into the quotient, as in division toward zero.
        foreach (int count in new[] { 5, 7, 9, 11, 13 })
        foreach (bool divide in new[] { false, true })
        {
            var fold = Fold(count, divide).ToArray();
            var carry = Register("round");
            IrInstruction[] round = [
                new IrCall("xer", "PPC_UpdateCarryShiftRight", [R(4), Imm(3)]),
                new IrBinary("r7", R(4), Imm(3), "sar"),
                new IrCall("round", "PPC_GetCarry", []),
                new IrBinary("r8", R(7), carry, "add"),
                new IrCall("xer", "PPC_UpdateCarryAdd", [R(7), Imm(0), carry])
            ];
            foreach (int at in new[] { count, fold.Length })
            {
                string name = $"round-{count}-{divide}-{at}";
                yield return (new Exercise(name, [.. fold[..at], .. round, .. fold[at..]], StateFree: false), 0, false);
            }
            foreach (var value in new[] { Imm(-1), R(5) })
            {
                var sum = new Exercise($"sum-{value.Kind}-{count}-{divide}", [
                    .. fold,
                    new IrBinary("r7", R(4), value, "add"),
                    new IrCall("xer", "PPC_UpdateCarryAdd", [R(4), value, Imm(0)])], StateFree: false);
                yield return (sum, 0, false);
            }
        }
    }

    private static IEnumerable<(Exercise, int, bool)> Moves()
    {
        foreach (bool group in new[] { false, true })
        {
            var first = new IrStore(new(group ? "r3" : "r5", 8), R(4), 4);
            var last = new IrStore(new("r3", 16), R(4), 4);
            var restore = new Exercise($"restore-link-{group}", [
                first, new IrAssign("lr", R(4)), last
            ], StateFree: false, BeforePressure: true);
            var transfer = new Exercise($"extract-{group}", [
                first, new IrBinary("r7", F(1), Imm(0), "fpr_low_word"),
                new IrStore(new("r3", 16), R(7), 4)
            ], StateFree: false, BeforePressure: true);
            foreach (int live in new[] { 0, 7, 10, 24 })
            {
                yield return (restore, live, false);
                yield return (transfer, live, false);
            }

            // the branch separates the literal from its use in the return value.
            foreach (int count in new[] { 4, 6, 8, 10 })
            {
                var literal = new Exercise($"literal-{group}-{count}", [
                    first, new IrAssign("r7", Imm(37)), last,
                    .. Fold(count, divide: true),
                    new IrSetCrField(0, R(6), Imm(37), true)
                ], Condition: "blt");
                yield return (literal, 0, false);
            }
        }
    }

    private static IrInstruction[] ReadBase(string range, bool wrap) => [
        new IrBinary("r4", R(4), Imm(4), "and"),
        new IrBinary("r4", R(4), Imm(wrap ? -8L : 0x80502000L), "or"),
        new IrResolveGuestMemoryRange(range, R(4), 0, 16, true, false)
    ];

    private static IEnumerable<(Exercise, int, bool)> ReadWindows()
    {
        const string range = "guest_range_0";
        // the known range can supply both single-precision words without branching.
        foreach (bool group in new[] { false, true })
        foreach (bool held in new[] { false, true })
        {
            IrInstruction[] wait = held ? [new IrBinary("r6", R(6), Imm(5), "divu")] : [];
            var pair = new Exercise($"sample-pair-{group}-{held}", [
                new IrAssign("r4", Imm(0x80502000u)),
                new IrResolveGuestMemoryRange(range, R(4), 0, 16, true, false),
                new IrStore(new(group ? "r3" : "r5", 8), R(6), 4),
                new IrResolvedLoadPair("f1", "f2", range, new("r4", 0), new("r4", 4), 0, 4),
                new IrStore(new("r3", 16), R(6), 4),
                .. wait,
                new IrCall("f1", "PPC_Fadds", [F(1), F(2)]),
                new IrStore(new("r1", 16), F(1), 4)
            ], StateFree: false, BeforePressure: true);
            foreach (int live in new[] { 0, 8, 24 })
                yield return (pair, live, false);
        }

        foreach (bool wrap in new[] { false, true })
        {
            // these two bases exercise the resolved read and its checked fallback.
            var setup = ReadBase(range, wrap);
            var single = new IrResolvedLoad("f1", range, new("r4", 0), 0, 4);
            yield return (new Exercise($"sample-{wrap}", [.. setup, single], StateFree: false), 0, false);
            yield return (new Exercise($"word-{wrap}", [
                .. setup, new IrResolvedLoad("r3", range, new("r4", 0), 0, 4)
            ], StateFree: false), 0, false);

            foreach (bool group in new[] { false, true })
            {
                var first = new IrStore(new(group ? "r3" : "r5", 8), R(6), 4);
                var last = new IrStore(new("r3", 16), R(6), 4);
                var read = new Exercise($"read-single-{wrap}-{group}", [
                    .. setup, first, single, last
                ], StateFree: false, BeforePressure: true);
                foreach (int live in new[] { 0, 8, 24 })
                    yield return (read, live, false);
                yield return (read with
                {
                    Name = read.Name + "-held",
                    Ops = [.. read.Ops, new IrBinary("r6", R(6), Imm(5), "divu")]
                }, 0, false);
            }
        }
    }

    private static IEnumerable<(Exercise, int, bool)> SavedResults(uint target)
    {
        // the inner leaf returns a double in an integer register. keep that result
        // alive across the division before writing the sample and the quotient.
        yield return (new Exercise("fetch-sample", [new IrLoad("f1", new("r4", 8), 8)]), 0, false);
        foreach (int live in new[] { 0, 5, 8 })
        {
            var call = new Exercise("save-sample", [
                new IrCall("", $"func_{target:X8}", []),
                new IrBinary("r6", R(6), Imm(13), "divu"),
                new IrStore(new("r1", 16), F(1), 8),
                new IrStore(new("r1", 24), R(6), 4)
            ]);
            yield return (call, live, false);
        }
    }

    private static IEnumerable<Plan> DispatchAndResults(uint pc)
    {
        // four distinct return points make the landing switch split at its midpoint.
        const uint save = 0x80004040;
        var checks = new List<IrInstruction>();
        for (uint i = 2; i <= 4; i++)
        {
            checks.Add(new IrBinary("r3", R(1), Imm(-256 * (int)i), "add"));
            checks.Add(new IrAssign("lr", Imm(pc + i * 4)));
            checks.Add(new IrCall("", $"func_{save:X8}", []));
        }
        checks.Add(new IrBinary("r3", R(3), R(6), "xor"));
        yield return new Plan(pc, new Exercise("resume-four", [.. checks], BeforePressure: true), 24, true);
        pc += 0x200;

        // one argument feeds four outputs. the final two share a 64-bit return register.
        var unpack = new Exercise("unpack-pixel", [
            new IrBinary("r6", R(3), Imm(24), "shr"),
            new IrBinary("r5", R(3), Imm(16), "shr"),
            new IrBinary("r5", R(5), Imm(255), "and"),
            new IrBinary("r4", R(3), Imm(8), "shr"),
            new IrBinary("r4", R(4), Imm(255), "and"),
            new IrBinary("r3", R(3), Imm(255), "and")
        ]);
        yield return new Plan(pc, unpack, 0, false);
        var call = new IrCall("", $"func_{pc:X8}", []);
        var saved = Register("pixel");
        foreach (var wrapper in new Exercise[]
        {
            new("store-pixel", [new IrStore(new("r1", 8), R(3), 4), call]),
            new("blend-pixel", [
                new IrBinary("pixel", R(3), Imm(8), "rotl"), call,
                new IrBinary("r3", R(3), saved, "add"),
                new IrBinary("r3", R(3), saved, "xor")
            ]),
            new("split-pixel", [
                new IrBinary("r3", R(4), R(5), "xor"),
                new IrStore(new("r1", 8), R(3), 4), call
            ])
        })
        {
            pc += 0x200;
            yield return new Plan(pc, wrapper, 0, false);
        }
    }

    // reuse the same working registers for two passes. short chains in the first
    // pass compete with the carry temporaries while the second pass is live.
    private static IEnumerable<(Exercise, int, bool)> Accumulators()
    {
        foreach (int rounds in new[] { 4, 8, 12 })
        {
            var mix = new List<IrInstruction>();
            var finish = new List<IrInstruction>();
            for (int i = 0; i < 10; i++)
            {
                string dest = $"r{14 + i}";
                var value = R(14 + i);
                mix.Add(new IrBinary(dest, R(6), Imm(2 * i + 1), "rotl"));
                for (int j = 0; j < rounds; j++)
                    mix.Add(new IrBinary(dest, value, j % 3 == 2 ? R(6) : value, j % 3 == 2 ? "xor" : "add"));
                mix.Add(new IrBinary("r6", R(6), value, "xor"));
                finish.Add(new IrBinary("r6", R(6), value, "add"));
            }
            for (int i = 0; i < 10; i++)
                mix.Add(new IrBinary($"r{14 + i}", R(6), Imm(2 * i + 3), "mul"));

            yield return (new Exercise($"add-wide-{rounds}", [
                .. mix,
                new IrBinary("r7", R(4), R(5), "add"),
                new IrCall("xer", "PPC_UpdateCarryAdd", [R(4), R(5), Imm(0)]),
                .. finish
            ], StateFree: false), 0, false);
            foreach (var shift in new[] { Imm(3), R(5) })
                yield return (new Exercise($"shift-wide-{rounds}-{shift.Kind}", [
                    .. mix,
                    new IrCall("xer", "PPC_UpdateCarryShiftRight", [R(4), shift]),
                    new IrBinary("r7", R(4), shift, shift.Constant.HasValue ? "sar" : "ppc_sraw"),
                    .. finish
                ], StateFree: false), 0, false);
        }
    }
}

[Collection(nameof(GuestSaveRestoreThunkOverride))]
public sealed class FastgenSelectCasesTests
{
    private static Plan Find(string name, int live = 0) =>
        FastgenSelectCases.Plans().Single(p => p.Exercise.Name == name && p.Live == live && !p.Jump);

    private static string Lower(Plan plan)
    {
        var translator = new FunctionTranslator(TranslatorCppTestHarness.CreateImage((plan.Address, 0x4E800020u)));
        var code = Translate(translator, new TranslationOptions(EnableLeafInlining: false), plan).ToArray();
        if (plan.StateFree)
            Assert.Contains($"func_{plan.Address:X8}_statefree(", code[1].Code, StringComparison.Ordinal);
        return code[0].Code;
    }

    [Theory]
    [InlineData("compare-blt-signed-register-10", "int32_t", ">", "r5", "4u")]
    [InlineData("compare-bgt-unsigned-const-6", "uint32_t", "<", "7", "8u")]
    public void LiveFieldUsesTheOtherComparison(string name, string type, string op, string right, string bits)
    {
        var code = Lower(Find(name, 24));
        Assert.Contains($"static_cast<{type}>(r4) {op} static_cast<{type}>({right}) ? {bits} : 2u", code);
    }

    [Fact]
    public void FormatReadsStayBetweenStoresToTheSameBase()
    {
        string code = Lower(Find("save-formats"));
        int first = code.IndexOf("FlatWrite32D<12>(r4, r0);", StringComparison.Ordinal);
        int read = code.IndexOf("ctx->gqr[6]", StringComparison.Ordinal);
        int next = code.IndexOf("FlatWrite32D<16>(r4, r0);", StringComparison.Ordinal);
        Assert.True(first >= 0 && read > first && next > read);
    }

    [Fact]
    public void BothUsesOfEveryRotationFollowTheDivision()
    {
        var ops = Find("subtract-group-6", 24).Exercise.Ops;
        int divide = Array.FindIndex(ops, i => i is IrBinary { Op: "divu" });
        Assert.Equal(6, divide);
        foreach (var rotation in ops[..divide].OfType<IrBinary>())
        {
            Assert.Equal("rotl", rotation.Op);
            var uses = ops[(divide + 1)..].OfType<IrBinary>().Where(b => b.Right.RegisterName == rotation.Destination);
            Assert.Equal(new[] { "add", "xor" }, uses.Select(b => b.Op));
        }
    }

    [Theory]
    [InlineData("group", "r3")]
    [InlineData("separate", "r5")]
    public void CarryIsSelectedBetweenBothStores(string form, string firstBase)
    {
        var code = Lower(Find($"subtract-{form}-10", 24));
        int first = code.IndexOf($"FlatWrite32D<8>({firstBase}, r3);", StringComparison.Ordinal);
        int carry = code.IndexOf("static_cast<uint32_t>(r4) >= static_cast<uint32_t>(r5) ? 1u : 0u", StringComparison.Ordinal);
        int last = code.IndexOf("FlatWrite32D<16>(r3, r7);", StringComparison.Ordinal);
        Assert.True(first >= 0 && carry > first && last > carry);
    }

    [Theory]
    [InlineData("pack", "PpcPackPairedBitsInline(")]
    [InlineData("broadcast-6", "PpcBroadcastPs0Inline(")]
    [InlineData("double-bgt", "PPC_Divwu(")]
    [InlineData("record-10", "static_cast<uint32_t>(128)")]
    public void StateFreeBodiesKeepTheirOperation(string name, string expected)
    {
        var plan = Find(name);
        Assert.True(plan.StateFree);
        Assert.Contains(expected, Lower(plan), StringComparison.Ordinal);
    }

    [Theory]
    [InlineData("extract-True", "r3")]
    [InlineData("extract-False", "r5")]
    public void WordExtractionHasAnIndependentCheckedCopy(string name, string firstBase)
    {
        string code = Lower(Find(name, 24));
        int start = code.IndexOf($"FlatWrite32D<8>({firstBase}, r4);", StringComparison.Ordinal);
        int word = code.IndexOf("PPC_FprLowWordInline(f1.d)", StringComparison.Ordinal);
        int end = code.IndexOf("FlatWrite32D<16>(r3, r7);", StringComparison.Ordinal);
        Assert.True(start >= 0 && word > start && end > word);
    }

    [Fact]
    public void ShiftCarryFeedsTheRoundedQuotient()
    {
        string code = Lower(Find("round-7-True-7"));
        int shift = code.IndexOf("const uint32_t ppcCarryShift", StringComparison.Ordinal);
        int carry = code.IndexOf("(ppcCarry << 29)", StringComparison.Ordinal);
        int add = code.IndexOf("const uint64_t ppcCarryWide", StringComparison.Ordinal);
        Assert.True(shift >= 0 && carry > shift && add > carry);
    }

    private const uint SaveJump = 0x80004040;

    private static string LowerJump(Plan plan)
    {
        Assert.True(plan.Jump);
        var previous = GuestJumps.Current;
        try
        {
            // identify the same setjmp entry as the corpus export.
            GuestJumps.Current = new GuestJumps([SaveJump], [], []);
            return Lower(plan);
        }
        finally
        {
            GuestJumps.Current = previous;
        }
    }

    [Theory]
    [InlineData("bge", 0)]
    [InlineData("bge", 24)]
    [InlineData("blt", 0)]
    [InlineData("blt", 24)]
    public void JumpArgumentIsPreparedBeforeTheMark(string condition, int live)
    {
        var plan = FastgenSelectCases.Plans().Single(p => p.Exercise.Name == $"landing-{condition}-6" && p.Live == live);
        string code = LowerJump(plan);
        int landing = code.IndexOf($"jump_frame.TakeLanding(ctx, 0x{plan.Address:X8}u)", StringComparison.Ordinal);
        int division = code.IndexOf("PPC_Divwu(", StringComparison.Ordinal);
        int store = code.IndexOf("FlatWriteRam32D<-8>(r1, r6);", StringComparison.Ordinal);
        int mark = code.IndexOf("jump_frame.Mark(ctx);", StringComparison.Ordinal);
        int call = code.IndexOf($"InvokeDirectCpu<0x{SaveJump:X8}u>(ctx);", StringComparison.Ordinal);
        int resume = code.IndexOf($"guest_jump_{plan.Address + 4:X8}:", StringComparison.Ordinal);
        Assert.True(landing >= 0 && division > landing && store > division && mark > store);
        Assert.True(call > mark && resume > call);
        Assert.Contains("static_cast<uint32_t>(48)", code[resume..]);
    }

    [Fact]
    public void EachSavedFrameHasItsOwnContinuation()
    {
        var plan = FastgenSelectCases.Plans().Single(p => p.Exercise.Name == "resume-four");
        string code = LowerJump(plan);
        int position = 0;
        for (uint i = 1; i <= 4; i++)
        {
            uint resume = plan.Address + i * 4;
            Assert.Contains($"case 0x{resume:X8}u: goto guest_jump_{resume:X8};", code);
            int mark = code.IndexOf("jump_frame.Mark(ctx);", position, StringComparison.Ordinal);
            int call = code.IndexOf($"InvokeDirectCpu<0x{SaveJump:X8}u>(ctx);", position, StringComparison.Ordinal);
            int label = code.IndexOf($"guest_jump_{resume:X8}:", StringComparison.Ordinal);
            Assert.True(mark >= position && call > mark && label > call);
            position = label;
        }
    }

    [Theory]
    [InlineData("store-pixel")]
    [InlineData("blend-pixel")]
    [InlineData("split-pixel")]
    public void PixelCallConsumesAllFourChannels(string name)
    {
        var unpack = Find("unpack-pixel");
        var wrapper = Find(name);
        var translator = new FunctionTranslator(TranslatorCppTestHarness.CreateImage(
            (unpack.Address, 0x4E800020u), (wrapper.Address, 0x4E800020u)));
        var region = new Dictionary<uint, GuestStateFreeEmissionFacts>();
        var options = new TranslationOptions(EnableLeafInlining: false);
        var bodies = new[] { unpack, wrapper }.SelectMany(p => Translate(translator, options, p, region)).ToArray();
        var source = bodies.Single(b => b.Address == wrapper.Address).Code;
        var callee = region[unpack.Address];
        Assert.Equal(1u << 3, callee.Contract.GprReadBeforeWriteMask);
        Assert.Equal(0x78u, callee.Contract.GprPossibleWriteMask);
        Assert.Contains($" = {callee.Symbol}(r3);", source);
        for (int i = 3; i <= 6; i++)
            Assert.Contains($".r{i});", source);
    }

    [Theory]
    [InlineData("add-wide-8", "const uint64_t ppcCarryWide")]
    [InlineData("shift-wide-8-const", "const uint32_t ppcCarryShift")]
    public void CarrySeparatesTheTwoUsesOfTheWorkingRegisters(string name, string operation)
    {
        string code = Lower(Find(name));
        int carry = code.IndexOf(operation, StringComparison.Ordinal);
        Assert.True(carry > 0);
        for (int i = 14; i < 24; i++)
        {
            Assert.Contains($"r6 = (r6 ^ r{i});", code[..carry]);
            Assert.Contains($"r6 = (r6 + r{i});", code[carry..]);
        }
    }

    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public void KeyedWordKeepsTheReadAlignedEvenWhenTheRangeWraps(bool wrap)
    {
        var plan = Find($"keyed-word-{wrap}");
        Assert.True(plan.StateFree);
        var ops = plan.Exercise.Ops;
        var mask = Assert.IsType<IrBinary>(ops[0]);
        var origin = Assert.IsType<IrBinary>(ops[1]);
        Assert.Equal(4L, mask.Right.Constant);
        var span = Assert.Single(ops.OfType<IrResolveGuestMemoryRange>());
        var read = Assert.Single(ops.OfType<IrResolvedLoad>());
        foreach (uint bit in new uint[] { 0, 4 })
        {
            uint start = unchecked((uint)origin.Right.Constant!.Value) | bit;
            Assert.Equal(wrap, (long)start + span.Length - 1 > uint.MaxValue);
            Assert.Equal(0u, start % 4);
            Assert.True((long)start + read.SizeBytes - 1 <= uint.MaxValue);
        }
        string code = Lower(plan);
        Assert.Contains("ResolveRangeHost(r4, 0, 16u, true, false)", code);
        Assert.Contains("ReadResolved32(guest_range_0, 0u, r4)", code);
    }

    [Fact]
    public void SampleCubePreservesItsThreeBoundedLoopsThroughSsa()
    {
        var plan = Find("sample-cube");
        Assert.Empty(plan.Exercise.Ops);
        var blocks = Function(plan).Blocks.ToDictionary(b => b.Label, b => b.Instructions);
        CheckLoop("entry", 6, "plane", "next_plane", "average");
        CheckLoop("plane", 7, "row", "next_row", "next_plane");
        CheckLoop("row", 8, "sample", "sample", "next_row");

        void CheckLoop(string setup, int counter, string loop, string tail, string done)
        {
            var start = Assert.IsType<IrAssign>(blocks[setup][^2]);
            Assert.Equal($"r{counter}", RegisterNameUtils.StripNumericSuffix(start.Destination));
            Assert.Equal(2L, start.Value.Constant);
            Assert.Equal(new IrJump(loop), blocks[setup][^1]);
            var end = blocks[tail];
            var step = Assert.IsType<IrBinary>(end[^3]);
            Assert.Equal($"r{counter}", RegisterNameUtils.StripNumericSuffix(step.Destination));
            Assert.Equal("add", step.Op);
            Assert.Equal(-1L, step.Right.Constant);
            var compare = Assert.IsType<IrSetCrField>(end[^2]);
            Assert.Equal(step.Destination, compare.Left.RegisterName);
            Assert.Equal(0L, compare.Right.Constant);
            var branch = Assert.IsType<IrBranch>(end[^1]);
            Assert.Equal($"cr{compare.FieldIndex}", RegisterNameUtils.StripNumericSuffix(branch.ConditionRegister));
            Assert.Equal(("bne", loop, done), (branch.Condition, branch.TrueLabel, branch.FalseLabel));
        }
    }

    [Fact]
    public void SampleCubeKeepsTheUnpackedValuesAcrossTheCarryTest()
    {
        string code = Lower(Find("sample-cube"));
        int backEdge = code.IndexOf("goto loc_plane;", StringComparison.Ordinal);
        int average = code.IndexOf("loc_average:", StringComparison.Ordinal);
        int carry = code.IndexOf("const bool ppcCarryNegative", StringComparison.Ordinal);
        Assert.True(backEdge >= 0 && average > backEdge && carry > average);
        Assert.Contains("ppcCarryNegative && (ppcCarryValue &", code[carry..]);
        for (int i = 14; i <= 21; i++)
            Assert.Contains($"ctx->gpr[{i}] = r{i};", code[carry..]);
    }

    [Fact]
    public void SampleCallUsesTheEmittedFloatingResultBeforeDivision()
    {
        var read = Find("fetch-sample");
        var save = Find("save-sample", 5);
        var translator = new FunctionTranslator(TranslatorCppTestHarness.CreateImage(
            (read.Address, 0x4E800020u), (save.Address, 0x4E800020u)));
        var options = new TranslationOptions(EnableLeafInlining: false);
        var region = new Dictionary<uint, GuestStateFreeEmissionFacts>();
        var bodies = new[] { read, save }.SelectMany(p => Translate(translator, options, p, region)).ToArray();
        var code = bodies.Single(b => b.Address == save.Address).Code;
        int call = code.IndexOf(" = " + region[read.Address].Symbol + "(", StringComparison.Ordinal);
        int division = code.IndexOf("PPC_Divwu(", StringComparison.Ordinal);
        Assert.True(call >= 0 && division > call);
    }
}
