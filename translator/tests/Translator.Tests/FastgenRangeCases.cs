using Translator.Core.Ir;
using Translator.Core.Translation;
using static Translator.Tests.FastgenPressureCorpus;

namespace Translator.Tests;

internal static class FastgenRangeCases
{
    private const string Range = "guest_range_0";
    private static IrValue R(int index) => IrValue.Register($"r{index}");
    private static IrValue F(int index) => IrValue.Register($"f{index}");
    private static IrValue Zero => IrValue.Imm(0);

    internal static IEnumerable<Plan> Plans()
    {
        uint address = 0x80C00000;
        foreach (var (exercise, live) in Cases())
        {
            yield return new Plan(address, exercise, live, false);
            address += 0x200;
        }
    }

    private static IEnumerable<(Exercise, int)> WithPressure(IEnumerable<Exercise> exercises)
    {
        foreach (var exercise in exercises)
        {
            foreach (int live in new[] { 0, 10, 24 })
                yield return (exercise, live);
            yield return (exercise with { Name = exercise.Name + "-early", BeforePressure = true }, 24);
            foreach (int count in new[] { 4, 5, 6, 7 })
                yield return (Reuse(exercise, count), 0);
        }
    }

    private static IEnumerable<(Exercise, int)> Cases()
    {
        foreach (var example in WithPressure(HostRanges().Concat(Pairs())))
            yield return example;

        foreach (var exercise in HostRanges())
        {
            // put the pressure between the resolve and the access so the pointer can spill.
            int first = Array.FindIndex(exercise.Ops, op => op is IrResolveGuestMemoryRange) + 1;
            var delayed = Reuse(exercise with { Ops = exercise.Ops[first..] }, 10);
            var held = delayed with { Ops = [.. exercise.Ops[..first], .. delayed.Ops] };
            yield return (held, 0);
            yield return (held with { BeforePressure = true }, 24);
        }

        var guard = new Exercise("single-guard", [new IrStore(new IrAddress("r3", 96), IrValue.Imm(1), 1)]);
        foreach (int live in new[] { 0, 6, 10, 24 })
            yield return (guard, live);
        yield return (guard with { BeforePressure = true, Name = "single-guard-early" }, 24);

        foreach (int count in new[] { 12, 28 })
            yield return (Independent(count), 0);

        foreach (var exercise in StackWords())
        {
            foreach (int live in new[] { 0, 6, 10, 24 })
                yield return (exercise, live);
            yield return (exercise with { Name = exercise.Name + "-early", BeforePressure = true }, 24);
        }

        foreach (bool grouped in new[] { false, true })
        foreach (bool wrap in new[] { false, true })
        foreach (int offset in new[] { 0, 16 })
        {
            var pair = Words(2, offset, true, wrap, false, grouped);
            yield return (Reuse(pair, 5), 0);
            yield return (Reuse(pair, 5) with { BeforePressure = true }, 24);
            foreach (int count in new[] { 10, 24 })
            {
                var reduction = Reuse(new Exercise("reduce", []), count);
                yield return (pair with
                {
                    Name = $"{pair.Name}-held-{count}",
                    Ops = [.. pair.Ops, .. reduction.Ops, new IrBinary("r31", R(31), R(6), "xor")]
                }, 0);
            }
        }

        foreach (bool grouped in new[] { false, true })
        foreach (int samples in new[] { 0, 16, 32 })
        {
            var save = SaveFloats(grouped, samples);
            yield return (save, 0);
            yield return (save, 24);
            if (samples == 0)
                foreach (int count in new[] { 4, 5, 6, 7 })
                    yield return (Reuse(save, count), 0);
        }

        foreach (int count in new[] { 15, 32 })
        {
            yield return (HeldPairs(count, true), 0);
            yield return (HeldPairs(count, false), 0);
        }

        foreach (bool wrap in new[] { false, true })
            yield return (TemporaryStack(wrap), 24);

        // six reused products and their accumulator need one saved register. keep the addresses
        // out of that interval so the individual checks run without spilling.
        var pressure = Reuse(new Exercise("reduce", []), 6).Ops;
        yield return (new Exercise("early-pair-copy", [LoadPair(R(2)), StorePair(R(1), F(1)), .. pressure]), 0);
        yield return (new Exercise("early-scalar-pair", [StorePair(R(1), F(5)), .. pressure]), 0);

        foreach (int offset in new[] { 0, 16 })
        {
            var store = Words(2, offset, load: false, wrap: false, computed: false, grouped: false);
            yield return (store with { Name = $"early-stack-store-{offset}", BeforePressure = true }, 10);
        }

        foreach (var example in WithPressure(DisplacedPairs(stack: false)))
            yield return example;
        foreach (var exercise in StackPsq())
            yield return (exercise, 0);
    }

    // restore r1 before the products so the checked stores can use a register even in a large frame.
    private static Exercise TemporaryStack(bool wrap) => new($"temporary-stack-{wrap}", [
        new IrAssign("saved_stack", R(1)),
        new IrAssign("r1", IrValue.Imm(wrap ? -8L : 0x80502000L)),
        new IrResolveGuestMemoryRange(Range, R(1), 0, 16, true, true),
        new IrResolvedStorePair(Range, new IrAddress("r1", 0), new IrAddress("r1", 4), 0, R(30), R(31), 4),
        new IrResolvedLoad("f1", Range, new IrAddress("r1", 8), 8, 8),
        new IrAssign("r1", IrValue.Register("saved_stack"))
    ], BeforePressure: true);

    // two consumers make these values worth keeping in callee-saved registers.
    private static Exercise Reuse(Exercise exercise, int count)
    {
        var ops = new List<IrInstruction>();
        for (int i = 0; i < count; i++)
            ops.Add(new IrBinary($"factor{i}", R(6), IrValue.Imm(3 + 2 * i), "mul"));
        ops.AddRange(exercise.Ops);
        for (int i = 0; i < count; i++)
        {
            var factor = IrValue.Register($"factor{i}");
            ops.Add(new IrBinary("r6", R(6), factor, "add"));
            ops.Add(new IrBinary("r6", R(6), factor, "xor"));
        }
        return exercise with { Ops = ops.ToArray(), Name = $"{exercise.Name}-reuse-{count}" };
    }

    private static IEnumerable<Exercise> HostRanges()
    {
        foreach (string mode in new[] { "absolute", "base", "offset" })
        foreach (bool wrap in new[] { false, true })
        {
            int start = mode == "offset" ? 16 : 0;
            // only the span wraps. both ends still hold an aligned word.
            long origin = (wrap ? -8L : 0x80502000L) - start;
            IrInstruction[] setup = mode == "absolute"
                ? [new IrAssign("r4", IrValue.Imm(origin))]
                : [new IrBinary("r4", R(4), IrValue.Imm(4), "and"),
                   new IrBinary("r4", R(4), IrValue.Imm(origin), "or")];
            var resolve = new IrResolveGuestMemoryRange(Range, R(4), start, 16, false, true);
            var first = new IrResolvedStore(Range, new IrAddress("r4", start), 0, R(3), 4);
            var last = new IrResolvedStore(Range, new IrAddress("r4", start + 12), 12, R(5), 4);
            var name = $"host-{mode}-{wrap}";
            yield return new(name + "-single", [.. setup, resolve, first]);
            yield return new(name + "-shared", [.. setup, resolve, first, last]);
            if (mode == "base")
                yield return new(name + "-pair", [.. setup, resolve,
                    new IrResolvedStorePair(Range, first.OriginalAddress, new IrAddress("r4", 4), 0, R(3), R(5), 4)]);
        }
    }

    // each pointer must survive until the last resolve, but has only one use.
    private static Exercise Independent(int count)
    {
        var ops = new List<IrInstruction>();
        for (int i = 0; i < count; i++)
            ops.Add(new IrResolveGuestMemoryRange($"guest_range_{i}", R(2), i * 8, 4, false, true));
        for (int i = 0; i < count; i++)
            ops.Add(new IrResolvedStore($"guest_range_{i}", new IrAddress("r2", i * 8), 0, R(5), 4));
        return new($"host-independent-{count}", ops.ToArray());
    }

    private static IEnumerable<Exercise> StackWords()
    {
        foreach (int count in new[] { 2, 4, 8 })
        foreach (int offset in new[] { 0, 16 })
        foreach (bool load in new[] { false, true })
        foreach (bool wrap in new[] { false, true })
        {
            yield return Words(count, offset, load, wrap, false, false);
            if (count == 2)
                yield return Words(count, offset, load, wrap, false, true);
            else
                yield return Words(count, offset, load, wrap, true, false);
        }
    }

    private static Exercise Words(int count, int offset, bool load, bool wrap, bool computed, bool grouped)
    {
        var ops = new List<IrInstruction>();
        // hosts without a wrap alias must replay the original accesses here.
        if (wrap) ops.Add(new IrAssign("r1", IrValue.Imm(-4)));

        // computing one member prevents the direct transfer to or from the context.
        var mix = new IrBinary("r31", R(31), R(5), "xor");
        if (computed && !load) ops.Add(mix);
        if (grouped) ops.Add(new IrStore(new IrAddress("r3", 96), IrValue.Imm(1), 1));
        ops.Add(new IrResolveGuestMemoryRange(Range, R(1), 0, offset + count * 4, load, !load));
        for (int i = 0; i < count; i += 2)
        {
            int register = 32 - count + i;
            int at = offset + i * 4;
            var first = new IrAddress("r1", at);
            var second = new IrAddress("r1", at + 4);
            ops.Add(load
                ? new IrResolvedLoadPair($"r{register}", $"r{register + 1}", Range, first, second, at, 4)
                : new IrResolvedStorePair(Range, first, second, at, R(register), R(register + 1), 4));
        }
        if (grouped) ops.Add(new IrStore(new IrAddress("r3", 104), IrValue.Imm(2), 1));
        if (computed && load) ops.Add(mix);
        return new($"words-{count}-{offset}-{load}-{wrap}-{computed}-{grouped}", ops.ToArray(), StateFree: count == 2);
    }

    private static IrCall LoadPair(IrValue address) =>
        new("f1", "PPC_PsqLKnown_00000000", [address, Zero, Zero]);

    private static IrCall StorePair(IrValue address, IrValue source) =>
        new("", "PPC_PsqStKnown_00000000", [address, source, Zero, Zero]);

    private static IEnumerable<Exercise> Pairs()
    {
        foreach (bool absolute in new[] { false, true })
        {
            IrInstruction[] setup = absolute ? [new IrAssign("r3", IrValue.Imm(0x80502000))] : [];
            var at = absolute ? R(3) : R(1);
            yield return new($"pair-load-{absolute}", [.. setup, LoadPair(at)]);
            yield return new($"pair-copy-{absolute}", [.. setup, LoadPair(R(2)), StorePair(at, F(1))]);
            yield return new($"pair-scalar-{absolute}", [.. setup, StorePair(at, F(5))]);
        }
        yield return new("pair-shared", [LoadPair(R(1)), StorePair(R(1), F(1)), StorePair(R(1), F(5))]);
        yield return new("pair-scalars", [StorePair(R(1), F(5)), StorePair(R(1), F(4))]);

        foreach (var example in DisplacedPairs(stack: true))
            yield return example;
    }

    private static IEnumerable<Exercise> DisplacedPairs(bool stack)
    {
        var pointer = stack ? R(1) : R(3);
        var name = stack ? "pair-displaced" : "guest-pair-displaced";
        foreach (bool grouped in new[] { false, true })
        {
            var ops = new List<IrInstruction>();
            // a known, non-wrapping read range keeps the displacement on both hosts.
            if (!stack) ops.Add(new IrAssign("r3", IrValue.Imm(0x80502000)));
            ops.Add(new IrResolveGuestMemoryRange(Range, pointer, 0, 24, true, false));
            ops.Add(new IrBinary("next_pair", pointer, IrValue.Imm(16), "add"));
            if (grouped)
                ops.Add(new IrResolvedPsqLoad("f2", Range, pointer, 0, 0, 0, 0));
            ops.Add(new IrResolvedPsqLoad("f1", Range, IrValue.Register("next_pair"), 16, 0, 0, 0));
            yield return new($"{name}-{grouped}", ops.ToArray(), StateFree: false);
        }
    }

    private static IEnumerable<Exercise> StackPsq()
    {
        foreach (uint? type in new uint?[] { 0, 4, 5, 6, 7, null })
        foreach (uint w in new uint[] { 0, 1 })
        foreach (bool load in new[] { true, false })
        foreach (bool wrap in new[] { false, true })
        {
            // allow the widest format for a runtime gqr. a byte lands just beyond the boundary.
            int element = type switch { 4 or 6 => 1, 5 or 7 => 2, _ => 4 };
            int bytes = w == 0 ? element * 2 : element;
            int offset = 12 - bytes / 2;
            uint? gqr = type << (load ? 16 : 0);
            var address = IrValue.Register("psq_address");
            var ops = new List<IrInstruction>
            {
                new IrAssign("saved_stack", R(1)),
                new IrAssign("r1", IrValue.Imm(wrap ? -20L : 0x80502000L)),
                new IrResolveGuestMemoryRange(Range, R(1), 8, 32, load, !load),
                new IrBinary("psq_address", R(1), IrValue.Imm(8 + offset), "add")
            };
            // transfer both lanes to or from independent memory so the second lane is observable.
            if (load)
            {
                ops.Add(new IrResolvedPsqLoad("f1", Range, address, offset, w, 6, gqr));
                ops.Add(StorePair(R(2), F(1)));
            }
            else
            {
                ops.Add(LoadPair(R(2)));
                ops.Add(new IrResolvedPsqStore(Range, address, offset, F(1), w, 6, gqr));
            }
            ops.Add(new IrAssign("r1", IrValue.Register("saved_stack")));
            var format = type?.ToString() ?? "runtime";
            yield return new($"stack-psq-{format}-{w}-{(load ? "load" : "store")}-{wrap}", ops.ToArray(),
                StateFree: false);
        }
    }

    private static Exercise HeldPairs(int count, bool absolute)
    {
        // keep the first pair alive across the scalar loads, and consume both lanes afterwards.
        var ops = new List<IrInstruction>();
        ops.Add(LoadPair(absolute ? IrValue.Imm(0x80502000) : R(1)));
        for (int i = 0; i < count; i++)
        {
            ops.Add(new IrLoad("f2", new IrAddress("r1", 64 + 8 * i), 8));
            ops.Add(new IrAssign($"sample{i}", F(2)));
        }
        for (int i = 0; i < count; i++)
            ops.Add(new IrBinary("f2", F(2), IrValue.Register($"sample{i}"), "add"));
        ops.Add(StorePair(R(1), F(1)));
        return new($"held-pair-{count}-{absolute}", ops.ToArray());
    }

    private static Exercise SaveFloats(bool grouped, int samples)
    {
        var ops = new List<IrInstruction>();
        if (samples != 0)
        {
            ops.Add(new IrLoad("f31", new IrAddress("r1", 64), 8));
            ops.Add(new IrLoad("f30", new IrAddress("r1", 72), 8));
            for (int i = 0; i < samples; i++)
            {
                ops.Add(new IrLoad("f2", new IrAddress("r1", 80 + i * 8), 8));
                ops.Add(new IrAssign($"saved{i}", F(2)));
            }
        }
        for (int i = 1; i >= 0; i--)
        {
            int at = 16 + i * 16;
            var value = F(30 + i);
            ops.Add(new IrStore(new IrAddress("r1", at), value, 8));
            ops.Add(new IrBinary($"pair_address{i}", R(1), IrValue.Imm(at + 8), "add"));
            ops.Add(StorePair(IrValue.Register($"pair_address{i}"), value));
            if (!grouped)
                ops.Add(new IrBinary("r5", R(5), IrValue.Imm(3), "mul"));
        }
        for (int i = 0; i < samples; i++)
            ops.Add(new IrBinary("f2", F(2), IrValue.Register($"saved{i}"), "add"));
        return new($"save-floats-{grouped}-{samples}", ops.ToArray(), StateFree: false);
    }
}

[Collection(nameof(GuestSaveRestoreThunkOverride))]
public sealed class FastgenRangeTests
{
    [Fact]
    public void EntriesReserveTheirCallerAndStayWithinTheExportBudget()
    {
        var cases = FastgenRangeCases.Plans().ToArray();
        var names = new HashSet<(string, int, bool)>();
        uint address = 0x80C00000;
        foreach (var plan in cases)
        {
            Assert.True(names.Add((plan.Exercise.Name, plan.Live, plan.Jump)));
            Assert.Equal(address, plan.Address);
            Assert.Equal(address + 0x100, plan.Caller);
            address += 0x200;
        }
        Assert.InRange(cases.Sum(p => p.StateFree ? 3 : 1), 1, 1500);
    }

    [Theory]
    [InlineData("host-absolute-True-shared", "ResolveRangeHost(r4, 0, 16u, false, true)")]
    [InlineData("host-offset-False-shared", "ResolveRangeHost((r4 + 16), 0, 16u, false, true)")]
    [InlineData("host-base-False-pair", "WriteResolvedPair32(guest_range_0, 0u,")]
    [InlineData("words-4-16-True-False-True-False", "ReadStackGprs(guest_range_0 + 16u)")]
    [InlineData("words-8-16-False-False-False-False", "WriteStackGprs<8>(guest_range_0 + 16u,")]
    [InlineData("pair-displaced-True", "PPC_PsqLKnownResolvedInline<0u, 0u, 0x00000000u>(ctx, guest_range_0, 16u,")]
    [InlineData("guest-pair-displaced-False", "MemoryInline::ResolveRangeHost(")]
    [InlineData("guest-pair-displaced-True", "PPC_PsqLKnownResolvedInline<0u, 0u, 0x00000000u>(ctx, guest_range_0, 16u,")]
    [InlineData("stack-psq-0-0-load-True", "ResolveStackRangeHost((r1 + 8), 32u)")]
    [InlineData("stack-psq-5-1-load-True", "PPC_PsqLKnownResolvedInline<1u, 6u, 0x00050000u>(ctx, guest_range_0, 11u,")]
    [InlineData("stack-psq-6-0-store-True", "PPC_PsqStKnownResolvedInline<0u, 6u, 0x00000006u>(ctx, guest_range_0, 11u,")]
    [InlineData("stack-psq-runtime-1-store-True", "PPC_PsqStResolvedGqrInline<1u, 6u>")]
    [InlineData("save-floats-True-0", "PpcSaveStackFprsInline(")]
    public void LoweringKeepsTheIntendedAccess(string name, string expected)
    {
        var plan = FastgenRangeCases.Plans().Single(p => p.Exercise.Name == name && p.Live == 0);
        var translator = new FunctionTranslator(TranslatorCppTestHarness.CreateImage((plan.Address, 0x4E800020u)));
        var bodies = Translate(translator, new TranslationOptions(EnableLeafInlining: false), plan).ToArray();
        Assert.Contains(expected, bodies[0].Code);
        if (plan.StateFree) Assert.Equal(plan.Caller, bodies[1].Address);
    }

    [Fact]
    public void RefusedSpansHaveValidStandaloneStores()
    {
        var plans = FastgenRangeCases.Plans().Where(p => p.Live == 0).ToArray();
        foreach (string form in new[] { "absolute", "base", "offset" })
        {
            var shared = plans.Single(p => p.Exercise.Name == $"host-{form}-True-shared");
            var single = plans.Single(p => p.Exercise.Name == $"host-{form}-False-single");
            var range = Assert.Single(shared.Exercise.Ops.OfType<IrResolveGuestMemoryRange>());
            var origin = shared.Exercise.Ops[0] is IrAssign absolute
                ? absolute.Value.Constant
                : Assert.IsType<IrBinary>(shared.Exercise.Ops[1]).Right.Constant;
            Assert.Equal(-8L, origin!.Value + range.MinOffset);
            var stores = shared.Exercise.Ops.OfType<IrResolvedStore>().ToArray();
            Assert.Equal(new[] { 0, 12 }, stores.Select(s => s.RangeOffset));
            Assert.Equal(stores[0], Assert.Single(single.Exercise.Ops.OfType<IrResolvedStore>()));
            foreach (var store in stores)
            {
                Assert.Equal(range.MinOffset + store.RangeOffset, store.OriginalAddress.Offset);
                Assert.InRange(store.RangeOffset, 0, range.Length - store.SizeBytes);
                Assert.Equal(0, store.OriginalAddress.Offset % store.SizeBytes);
            }
        }
    }

    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public void TemporaryStackRestoresThePointerBeforePressure(bool wrap)
    {
        var plan = FastgenRangeCases.Plans().Single(p => p.Exercise.Name == $"temporary-stack-{wrap}");
        Assert.True(plan.StateFree && plan.Exercise.BeforePressure);
        Assert.Equal(24, plan.Live);
        var ops = plan.Exercise.Ops;
        var start = unchecked((uint)Assert.IsType<IrAssign>(ops[1]).Value.Constant!.Value);
        var range = Assert.Single(ops.OfType<IrResolveGuestMemoryRange>());
        Assert.Equal(wrap, (long)start + range.Length - 1 > uint.MaxValue);
        Assert.Equal(0u, start % 8);
        var saved = Assert.IsType<IrAssign>(ops[0]);
        var restored = Assert.IsType<IrAssign>(ops[^1]);
        Assert.Equal(saved.Value.RegisterName, restored.Destination);
        Assert.Equal(saved.Destination, restored.Value.RegisterName);

        var translator = new FunctionTranslator(TranslatorCppTestHarness.CreateImage((plan.Address, 0x4E800020u)));
        var bodies = Translate(translator, new TranslationOptions(EnableLeafInlining: false), plan).ToArray();
        Assert.Equal(plan.Caller, bodies[1].Address);
        Assert.Contains("ResolveStackRangeHost(cached_r1, 16u)", bodies[0].Code);
        Assert.Contains("WriteResolvedPair32(guest_range_0, 0u,", bodies[0].Code);
        Assert.Contains("ReadResolvedFloat64(guest_range_0, 8u,", bodies[0].Code);
    }

    [Theory]
    [InlineData("early-pair-copy", "PPC_PsqStKnownStackInline<")]
    [InlineData("early-scalar-pair", "PPC_PsqStKnownStackScalarInline<")]
    public void IndependentPairsFinishBeforeTheReusedProducts(string name, string helper)
    {
        var plan = FastgenRangeCases.Plans().Single(p => p.Exercise.Name == name);
        var ops = plan.Exercise.Ops;
        string[] addresses = name == "early-pair-copy" ? ["r2", "r1"] : ["r1"];
        Assert.Equal(addresses, ops[..addresses.Length].OfType<IrCall>().Select(c => c.Arguments[0].RegisterName));
        Assert.Empty(ops[addresses.Length..].OfType<IrCall>());
        Assert.Equal(6, ops.OfType<IrBinary>().Count(op => op.Op == "mul"));
        var translator = new FunctionTranslator(TranslatorCppTestHarness.CreateImage((plan.Address, 0x4E800020u)));
        var bodies = Translate(translator, new TranslationOptions(EnableLeafInlining: false), plan).ToArray();
        Assert.Contains(helper, bodies[0].Code);
        Assert.Equal(plan.Caller, bodies[1].Address);
    }

    [Theory]
    [InlineData(0)]
    [InlineData(16)]
    public void StackWordStoresHaveAnIndependentSmallFrameCase(int offset)
    {
        var plan = FastgenRangeCases.Plans().Single(p => p.Exercise.Name == $"early-stack-store-{offset}");
        Assert.True(plan.StateFree && plan.Exercise.BeforePressure);
        Assert.Equal(10, plan.Live);
        Assert.Empty(plan.Exercise.Ops.OfType<IrStore>());
        var store = Assert.Single(plan.Exercise.Ops.OfType<IrResolvedStorePair>());
        Assert.Equal(offset, store.RangeOffset);
        Assert.Equal(4, store.ElementSizeBytes);
    }

    [Theory]
    [InlineData(0, 8)]
    [InlineData(4, 2)]
    [InlineData(5, 4)]
    [InlineData(6, 2)]
    [InlineData(7, 4)]
    [InlineData(null, 8)]
    public void StackPsqUsesTheSameBytesWithOrWithoutAResolvedPointer(int? type, int pairBytes)
    {
        var format = type?.ToString() ?? "runtime";
        var plans = FastgenRangeCases.Plans().Where(p => p.Exercise.Name.StartsWith($"stack-psq-{format}-",
            StringComparison.Ordinal)).ToDictionary(p => p.Exercise.Name);
        foreach (uint w in new uint[] { 0, 1 })
        foreach (bool load in new[] { true, false })
        foreach (bool wrap in new[] { false, true })
        {
            var ops = plans[$"stack-psq-{format}-{w}-{(load ? "load" : "store")}-{wrap}"].Exercise.Ops;
            var span = Assert.Single(ops.OfType<IrResolveGuestMemoryRange>());
            Assert.Equal("r1", span.Base.RegisterName);
            Assert.Equal((load, !load), (span.NeedsReadAccess, span.NeedsWriteAccess));
            var add = Assert.Single(ops.OfType<IrBinary>());
            Assert.Equal("add", add.Op);
            Assert.Equal(span.Base, add.Left);
            var address = IrValue.Register(add.Destination);
            int offset = checked((int)add.Right.Constant!.Value - span.MinOffset);
            Assert.InRange(offset, 0, span.Length - 8);
            uint? gqr = (uint?)type << (load ? 16 : 0);
            if (load)
                Assert.Equal(new IrResolvedPsqLoad("f1", span.Destination, address, offset, w, 6, gqr),
                    Assert.Single(ops.OfType<IrResolvedPsqLoad>()));
            else
                Assert.Equal(new IrResolvedPsqStore(span.Destination, address, offset, IrValue.Register("f1"), w, 6, gqr),
                    Assert.Single(ops.OfType<IrResolvedPsqStore>()));

            var origin = Assert.Single(ops.OfType<IrAssign>(), op => op.Destination == "r1" && op.Value.Constant.HasValue);
            long start = origin.Value.Constant!.Value + span.MinOffset;
            Assert.Equal(wrap, start < 0 && start + span.Length > 0);
            long bytes = w == 0 ? pairBytes : pairBytes / 2;
            if (wrap) Assert.Equal(-(bytes / 2), start + offset);
        }
    }
}
