using Translator.Core.Ir;
using Translator.Core.Translation;
using static Translator.Tests.FastgenPressureCorpus;

namespace Translator.Tests;

// floating values that stay in registers, are kept in stack slots, or are held across other work.
internal static class FastgenFloatCases
{
    internal const uint Start = 0x80B00000;
    internal const uint Stride = 0x200;
    private const uint FixedSource = 0x80502000;

    private delegate IrInstruction Operation(string destination, IrValue a, IrValue b, IrValue c);
    private enum Source { Single, Double, Pair }
    private sealed record Family(string Name, Source Source, Operation[] First, Operation[] Second);
    private sealed record Held(Source First, Source Second, IrInstruction[] Ops, bool KeepsPair = false);

    private static IrValue R(int index) => IrValue.Register($"r{index}");
    private static IrValue F(int index) => IrValue.Register($"f{index}");

    private static Operation Call(string name, int operands) => (d, a, b, c) =>
        new IrCall(d, "PPC_" + name, new[] { a, b, c }[..operands]);
    private static Operation[] Calls(int operands, params string[] names) =>
        names.Select(name => Call(name, operands)).ToArray();
    private static Operation Binary(string op) => (d, a, b, _) => new IrBinary(d, a, b, op);
    private static Operation Unary(string op) => (d, a, _, _) => new IrBinary(d, a, IrValue.Imm(0), op);

    internal static IEnumerable<Plan> Plans()
    {
        uint pc = Start;
        foreach (var (exercise, live, jump) in Cases())
        {
            yield return new Plan(pc, exercise, live, jump);
            pc += Stride;
        }
    }

    private static IEnumerable<(Exercise Exercise, int Live, bool Jump)> Cases()
    {
        foreach (var family in Families())
        foreach (bool group in new[] { false, true })
        {
            // the number of saved integer registers decides whether a small body needs a frame.
            foreach (int live in new[] { 6, 7, 8 })
                yield return (Wide(family, 6, group), live, false);
            foreach (int count in new[] { 20, 32 })
            {
                yield return (Wide(family, count, group), 0, false);
                yield return (Wide(family, count, group), 0, true);
                yield return (Wide(family, count, group), 10, false);
            }
            yield return (Wide(family, 20, group), 24, false);
        }
        foreach (var family in Families())
        foreach (int count in new[] { 20, 32 })
            yield return (Wide(family, count, false, absolute: true), 0, false);

        foreach (int samples in new[] { 16, 32 })
        foreach (bool group in new[] { false, true })
        foreach (var exercise in Holds(samples, group))
            yield return (exercise, 0, false);

        foreach (bool group in new[] { false, true })
        {
            foreach (var exercise in Light(group))
            foreach (int live in new[] { 5, 6, 7, 8 })
                yield return (exercise, live, false);
            foreach (int live in new[] { 0, 6, 7, 10, 24 })
                yield return (Words(group), live, false);
        }

        foreach (var condition in new[] { "beq", "bne", "blt", "bge", "bgt", "ble" })
        foreach (int count in new[] { 16, 32 })
        foreach (bool jump in new[] { false, true })
            yield return (Compare(condition, count), 0, jump);

        // new programs go last, the addresses above stay as they are.
        foreach (bool storeFirst in new[] { false, true })
            yield return (SavedPointer(storeFirst), 5, false);
    }

    private static IEnumerable<Family> Families()
    {
        var singles = Calls(2, "Fadds", "Fsubs", "Fmuls", "Fdivs");
        Operation[] doubles = [Binary("add"), Binary("sub"), Binary("mul"), Binary("fdiv")];
        yield return new("double", Source.Double, doubles, doubles);
        yield return new("single", Source.Single, singles, singles);
        // the second round reads the results as singles, which keeps the first ones native.
        yield return new("rounded", Source.Double, [.. singles, Unary("frsp")], Calls(2, "Fadds", "Fmuls"));
        yield return new("sign", Source.Single,
            [Unary("fneg"), Unary("fabs"), (d, a, _, _) => new IrAssign(d, a)], Calls(2, "Fadds", "Fsubs"));
        var fused = Calls(3, "Fmadds", "Fmsubs", "Fnmadds", "Fnmsubs");
        yield return new("fused", Source.Single, fused, fused);
        var pairs = Calls(2, "PsAdd", "PsSub", "PsMul", "PsDiv", "PsMuls0", "PsMuls1");
        yield return new("pair", Source.Pair, pairs, pairs);
        var merges = Calls(2, "PsMerge00", "PsMerge01", "PsMerge10", "PsMerge11");
        yield return new("merge", Source.Pair, merges, merges);
        var pairFused = Calls(3, "PsMadd", "PsMsub", "PsNmadd", "PsNmsub", "PsMadds0", "PsMadds1");
        yield return new("pair-fused", Source.Pair, pairFused, pairFused);
        yield return new("pair-sign", Source.Pair, Calls(1, "PsNeg", "PsAbs"), Calls(2, "PsAdd", "PsMerge10"));
        // a double stored as a single converts its bits. the stack needs no check of its own.
        yield return new("narrow", Source.Double, [], []);
    }

    private static IrInstruction[] Load(Source source, int register, int offset)
    {
        if (source != Source.Pair)
            return [new IrLoad($"f{register}", new IrAddress("r4", offset), source == Source.Single ? 4 : 8)];
        var zero = IrValue.Imm(0);
        var load = new IrCall($"f{register}", "PPC_PsqLKnown_00000000",
            [offset == 0 ? R(4) : IrValue.Register("pair_source"), zero, zero]);
        return offset == 0 ? [load] : [new IrBinary("pair_source", R(4), IrValue.Imm(offset), "add"), load];
    }

    private static IrInstruction Single(int slot, int register) =>
        new IrStore(new IrAddress("r1", 16 + slot * 4), F(register), 4);

    private static IrInstruction[] Pair(int slot, int register) =>
    [
        new IrBinary("pair_slot", R(1), IrValue.Imm(16 + slot * 8), "add"),
        new IrCall("", "PPC_PsqStKnown_00000000",
            [IrValue.Register("pair_slot"), F(register), IrValue.Imm(0), IrValue.Imm(0)])
    ];

    private static IrInstruction Marker(int index) =>
        new IrStore(new IrAddress("r3", 96 + index * 4), IrValue.Imm(index + 1), 1);

    // neighbouring guest stores share one check, which copies the work between them. the other
    // program has a single store, so the same work and the same store also run on their own.
    private static IrInstruction[] Guarded(IReadOnlyList<IrInstruction> work, bool group)
    {
        if (!group) return [.. work, Marker(0)];
        var instructions = new List<IrInstruction>();
        int markers = 0;
        for (int i = 0; i < work.Count; i++)
        {
            if (i % 8 == 0) instructions.Add(Marker(markers++));
            instructions.Add(work[i]);
        }
        instructions.Add(Marker(markers));
        return instructions.ToArray();
    }

    // every register is live at once and reaches the caller, so no result can be dropped.
    private static Exercise Wide(Family family, int count, bool group, bool absolute = false)
    {
        var instructions = new List<IrInstruction>();
        if (absolute) instructions.Add(new IrAssign("r4", IrValue.Imm(FixedSource)));
        int size = family.Source == Source.Single ? 4 : 8;
        for (int i = 0; i < count; i++) instructions.AddRange(Load(family.Source, i, i * size));

        var work = new List<IrInstruction>();
        if (family.First.Length == 0)
            work.AddRange(Enumerable.Range(0, count).Select(i => Single(i, i)));
        else
        {
            // rounding starts from doubles only, so its last register is never replaced.
            int last = family.Name == "rounded" ? count - 1 : count;
            AddRound(work, family.First, 0, last, count, 0);
            AddRound(work, family.Second, 0, last == count ? count : last - 1, count, count);
        }
        instructions.AddRange(Guarded(work, group));
        var name = $"wide-{family.Name}-{count}-{(absolute ? "absolute" : "base")}-{group}";
        return new(name, instructions.ToArray(), StateFree: false);
    }

    private static void AddRound(List<IrInstruction> work, Operation[] operations, int first, int end, int count, int turn)
    {
        int Wrap(int register) => register < count ? register : first + register - count;
        for (int i = first; i < end; i++)
            work.Add(operations[(i + turn) % operations.Length]($"f{i}", F(i), F(Wrap(i + 1)), F(Wrap(i + 2))));
    }

    // one value waits while all samples are loaded and reduced. it is the longest and least used
    // one, so it gets a stack slot even in a clone that may only return two registers.
    private static IEnumerable<Exercise> Holds(int samples, bool group)
    {
        Held Two(Source first, Source second, string op, bool swap = false, bool pair = false) =>
            new(first, second, [Call(op, 2)("f1", swap ? F(2) : F(1), swap ? F(1) : F(2), F(1))], pair);
        Held Rounded(string op, bool swap = false)
        {
            var held = Two(Source.Double, Source.Double, op, swap);
            return held with { Ops = [.. held.Ops, .. Load(Source.Single, 2, 4), Call("Fadds", 2)("f1", F(1), F(2), F(1))] };
        }
        Held Sign(string op) => new(Source.Single, Source.Single,
            [Unary(op)("f1", F(1), F(2), F(1)), Call("Fadds", 2)("f1", F(1), F(2), F(1))]);
        Held Paired(string op) => Two(Source.Pair, Source.Pair, op, pair: true);

        var programs = new List<(string Name, Held[] Steps)>();
        programs.Add(("single", new[] { "Fadds", "Fsubs", "Fmuls", "Fdivs" }
            .Select(op => Two(Source.Single, Source.Single, op)).ToArray()));
        programs.Add(("rounded", [Rounded("Fadds"), Rounded("Fsubs"), Rounded("Fmuls"), Rounded("Fdivs")]));
        programs.Add(("multiplier", [Rounded("Fmuls", swap: true), Sign("fneg"), Sign("fabs"), new(Source.Double,
            Source.Single, [Unary("frsp")("f1", F(1), F(2), F(1)), Call("Fadds", 2)("f1", F(1), F(2), F(1))])]));
        programs.Add(("fused", new[] { "Fmadds", "Fmsubs", "Fnmadds", "Fnmsubs" }.Select(op =>
            new Held(Source.Single, Source.Single, [Call(op, 3)("f1", F(1), F(2), F(1))])).ToArray()));
        programs.Add(("pair", [Paired("PsAdd"), Paired("PsSub"), Paired("PsMul"), Paired("PsDiv")]));
        programs.Add(("broadcast", [Two(Source.Pair, Source.Pair, "PsMuls0", swap: true, pair: true),
            Two(Source.Pair, Source.Pair, "PsMuls1", swap: true, pair: true)]));
        programs.Add(("merge", [Paired("PsMerge00"), Paired("PsMerge01"), Paired("PsMerge10"), Paired("PsMerge11")]));
        programs.Add(("pair-fused", new[] { "PsMadd", "PsMsub", "PsNmadd", "PsNmsub" }.Select(op =>
            new Held(Source.Pair, Source.Pair, [Call(op, 3)("f1", F(1), F(2), F(1))], true)).ToArray()));
        programs.Add(("pair-sign", new[] { "PsNeg", "PsAbs" }.Select(op =>
            new Held(Source.Pair, Source.Pair, [Call(op, 1)("f1", F(1), F(2), F(1))], true)).ToArray()));

        foreach (var (name, steps) in programs)
        {
            var instructions = new List<IrInstruction>();
            for (int step = 0; step < steps.Length; step++)
            {
                var (first, second, ops, keepsPair) = steps[step];
                instructions.AddRange(Load(first, 1, step * 8));
                for (int i = 0; i < samples; i++)
                {
                    instructions.Add(new IrLoad("f2", new IrAddress("r4", i * 8), 8));
                    instructions.Add(new IrAssign($"sample{step}_{i}", F(2)));
                }
                // oldest first, every sample then lives equally long.
                for (int i = 0; i < samples; i++)
                    instructions.Add(new IrBinary("f2", F(2), IrValue.Register($"sample{step}_{i}"), "add"));
                if (step > 0) instructions.Add(new IrBinary("f2", F(2), IrValue.Register($"total{step - 1}"), "add"));
                instructions.Add(new IrAssign($"total{step}", F(2)));
                instructions.AddRange(Load(second, 2, step * 8 + 8));
                if (group) instructions.Add(Marker(step * 2));
                instructions.AddRange(ops);
                // the stored pair keeps both lanes of the result alive.
                if (keepsPair) instructions.AddRange(Pair(step, 1));
                else instructions.Add(Single(step, 1));
                if (group) instructions.Add(Marker(step * 2 + 1));
            }
            instructions.Add(new IrBinary("f1", F(1), IrValue.Register($"total{steps.Length - 1}"), "add"));
            if (!group) instructions.Add(Marker(0));
            yield return new($"hold-{name}-{samples}-{group}", instructions.ToArray());
        }
    }

    // only f1 and the reduced products return, so integer pressure can be used in a clone as well.
    private static IEnumerable<Exercise> Light(bool group)
    {
        IrInstruction Self(string op) => Call(op, 2)("f1", F(1), F(1), F(1));
        var rounded = new List<IrInstruction>();
        var operations = new[] { "Fadds", "Fsubs", "Fmuls", "Fdivs" };
        for (int i = 0; i < operations.Length; i++)
        {
            rounded.AddRange(Load(Source.Double, 1, i * 8));
            rounded.Add(Call(operations[i], 2)("f1", F(1), F(2), F(1)));
            rounded.Add(Single(i, 1));
        }
        var programs = new (string Name, IrInstruction[] Work)[]
        {
            ("rounded", rounded.ToArray()),
            ("single", [.. Load(Source.Single, 1, 0), Self("Fadds"), Self("Fmuls"), Single(0, 1),
                Unary("fneg")("f1", F(1), F(1), F(1)), Single(1, 1), Self("Fsubs"), Single(2, 1)]),
            ("double", Doubles()),
            ("pair", [.. Load(Source.Pair, 1, 0), Self("PsAdd"), Self("PsMul"), Self("PsMerge10"), .. Pair(0, 1)])
        };
        foreach (var (name, work) in programs)
            yield return new($"light-{name}-{group}", Guarded(work, group));
    }

    private static IrInstruction[] Doubles() =>
        new[] { "sub", "mul", "add", "fdiv" }.Select(op => Binary(op)("f1", F(1), F(2), F(1))).ToArray();

    // a pointer with a single use gets a stack slot, and the slot brings a frame. the second use
    // makes it worth a saved register, as in the grouped program, but its store is still alone.
    private static Exercise SavedPointer(bool storeFirst)
    {
        var use = new IrBinary("r6", R(6), R(3), "xor");
        return new($"light-double-pointer-{(storeFirst ? "first" : "last")}",
            storeFirst ? [Marker(0), .. Doubles(), use] : [.. Doubles(), Marker(0), use]);
    }

    private static Exercise Words(bool group) =>
        new($"words-{group}", Guarded([new IrBinary("f1", R(5), R(4), "fpr_words")], group));

    // the compared values wait for two rounds over all the others.
    private static Exercise Compare(string condition, int count)
    {
        var instructions = new List<IrInstruction>();
        for (int i = 0; i < count; i++) instructions.AddRange(Load(Source.Double, i, i * 8));
        Operation[] operations = [Binary("add"), Binary("sub"), Binary("mul")];
        AddRound(instructions, operations, 2, count, count, 0);
        AddRound(instructions, operations, 2, count, count, 1);
        instructions.Add(new IrSetCrField(0, F(0), F(1), false));
        return new($"compare-{condition}-{count}", instructions.ToArray(), StateFree: false, Condition: condition);
    }
}

[Collection(nameof(GuestSaveRestoreThunkOverride))]
public sealed class FastgenFloatCasesTests
{
    private static string[] Lower(Plan plan) =>
        Translate(new FunctionTranslator(TranslatorCppTestHarness.CreateImage((plan.Address, 0x4E800020u))),
            new TranslationOptions(EnableLeafInlining: false), plan).Select(body => body.Code).ToArray();

    [Fact]
    public void PlansAreDistinctAndStayInsideTheirBand()
    {
        var names = new HashSet<(string, int, bool)>();
        int rows = 0;
        uint expected = FastgenFloatCases.Start;
        foreach (var plan in FastgenFloatCases.Plans())
        {
            Assert.Equal(expected, plan.Address);
            Assert.InRange(plan.Caller, FastgenFloatCases.Start, 0x80BFFFFFu);
            Assert.True(names.Add((plan.Exercise.Name, plan.Live, plan.Jump)));
            rows += plan.StateFree ? 3 : 1;
            expected += FastgenFloatCases.Stride;
        }
        Assert.InRange(rows, 1, 1500);
    }

    [Theory]
    [InlineData("wide-double-32-base-False", "PpcFaddInline(", "PpcFsubInline(", "PpcFmulInline(", "PpcFdivInline(")]
    [InlineData("wide-single-32-base-True", "PpcFaddsSingleInline(", "PpcFsubsSingleInline(", "PpcFmulsSingleInline(", "PpcFdivsSingleInline(")]
    [InlineData("wide-rounded-20-base-True", "PpcRoundedFaddInline(", "PpcRoundedFmulInline(", "PpcForce25BitInline(", "PpcForceSingleValueInline(")]
    [InlineData("wide-fused-20-base-False", "PpcMaddSingleInline<false, false>(", "PpcMaddSingleInline<true, true>(")]
    [InlineData("wide-pair-32-base-False", "PpcAddPairInline(", "PpcSubPairInline(", "PpcMulPairInline(", "PpcBroadcastPs1Inline(")]
    [InlineData("wide-merge-32-absolute-False", "PpcMergePairInline<0, 0>(", "PpcMergePairInline<1, 1>(")]
    [InlineData("wide-pair-sign-20-base-True", "PpcNegPairInline(", "PpcAbsPairInline(")]
    [InlineData("hold-single-16-False", "PpcFaddsSingleInline(", "PpcFdivsSingleInline(")]
    [InlineData("hold-multiplier-16-True", "PpcForce25BitInline(", "PpcRoundedFmulInline(", "PpcForceSingleValueInline(")]
    [InlineData("hold-fused-32-True", "PpcMaddSingleInline<true, false>(", "PpcMaddSingleInline<false, true>(")]
    [InlineData("hold-merge-32-False", "PpcMergePairInline<0, 1>(", "PpcMergePairInline<1, 0>(")]
    [InlineData("light-rounded-False", "PpcRoundedFsubInline(", "PpcRoundedFdivInline(")]
    [InlineData("words-True", "PpcPackPairedBitsInline(")]
    public void ProgramsKeepTheirOperation(string name, params string[] expected)
    {
        var plan = FastgenFloatCases.Plans().First(p => p.Exercise.Name == name && !p.Jump);
        var code = Lower(plan)[0];
        foreach (var text in expected) Assert.Contains(text, code, StringComparison.Ordinal);
    }

    [Fact]
    public void EveryCloneHasATranslatedCaller()
    {
        var plans = FastgenFloatCases.Plans().Where(p => p.StateFree).ToArray();
        Assert.NotEmpty(plans);
        foreach (var plan in plans)
        {
            var bodies = Lower(plan);
            Assert.Equal(2, bodies.Length);
            Assert.Contains($"func_{plan.Address:X8}_statefree(", bodies[1], StringComparison.Ordinal);
        }
    }

    [Fact]
    public void SharedChecksHaveATwinWithOneStore()
    {
        var programs = FastgenFloatCases.Plans().Select(p => p.Exercise).DistinctBy(e => e.Name).ToDictionary(e => e.Name);
        static IrStore[] Checked(IEnumerable<IrInstruction> ops) =>
            ops.OfType<IrStore>().Where(s => s.Address.Base == "r3").ToArray();
        int groups = 0;
        foreach (var (name, exercise) in programs.Where(p => p.Key.EndsWith("-True", StringComparison.Ordinal)))
        {
            groups++;
            var twin = programs[name[..^"True".Length] + "False"];
            var shared = Checked(exercise.Ops);
            var store = Assert.Single(Checked(twin.Ops));
            Assert.True(shared.Length > 1);
            Assert.All(shared, s =>
            {
                Assert.Equal(store.SizeBytes, s.SizeBytes);
                Assert.True(s.Address.Offset != 0 && s.Source.Constant.HasValue);
            });
            // the work itself is the same in both.
            Assert.Equal(twin.Ops.Length - 1, exercise.Ops.Length - shared.Length);
        }
        Assert.True(groups > 0);
    }

    [Theory]
    [InlineData("light-double-pointer-first")]
    [InlineData("light-double-pointer-last")]
    public void SavedPointersRepeatTheGroupedWorkWithoutASharedCheck(string name)
    {
        var plan = Assert.Single(FastgenFloatCases.Plans(), p => p.Exercise.Name == name);
        var grouped = Assert.Single(FastgenFloatCases.Plans(), p =>
            p.Exercise.Name == "light-double-True" && p.Live == plan.Live);
        Assert.True(plan.StateFree && grouped.StateFree);
        static IrInstruction[] Work(Plan p) =>
            p.Exercise.Ops.Where(op => op is IrBinary { Destination: "f1" }).ToArray();
        Assert.Equal(4, Work(plan).Length);
        Assert.Equal(Work(grouped), Work(plan));

        // both pointers have two uses, but only the grouped one has two stores to check together.
        var stores = grouped.Exercise.Ops.OfType<IrStore>().ToArray();
        Assert.Equal(2, stores.Length);
        Assert.Equal(stores[0], Assert.Single(plan.Exercise.Ops.OfType<IrStore>()));
        var use = Assert.IsType<IrBinary>(plan.Exercise.Ops[^1]);
        Assert.Equal("r3", use.Right.RegisterName);

        var code = Lower(plan)[0];
        var clone = code[code.IndexOf($"func_{plan.Address:X8}_statefree(", StringComparison.Ordinal)..];
        Assert.Contains("FlatWrite8D<96>(cached_r3, ", clone, StringComparison.Ordinal);
        Assert.Contains("(cached_r6 ^ cached_r3)", clone, StringComparison.Ordinal);
        foreach (var op in new[] { "Fsub", "Fmul", "Fadd", "Fdiv" })
            Assert.Contains($"Ppc{op}Inline(cached_f1.d, cached_f2.d)", clone, StringComparison.Ordinal);
    }

    [Fact]
    public void HeldValuesWaitForEverySample()
    {
        foreach (int samples in new[] { 16, 32 })
        {
            var ops = FastgenFloatCases.Plans().First(p => p.Exercise.Name == $"hold-single-{samples}-False").Exercise.Ops;
            int held = Array.FindIndex(ops, op => op is IrLoad { Destination: "f1" });
            int used = Array.FindIndex(ops, op => op is IrCall { Target: "PPC_Fadds" });
            var between = ops[(held + 1)..used];
            Assert.DoesNotContain(between, op => op is IrLoad { Destination: "f1" });
            var saved = between.OfType<IrAssign>().Select(op => op.Destination)
                .Where(name => name.StartsWith("sample", StringComparison.Ordinal)).ToArray();
            Assert.Equal(samples, saved.Length);
            Assert.Equal(saved, between.OfType<IrBinary>().Select(op => op.Right.RegisterName));
        }
    }
}
