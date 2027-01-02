using Translator.Core.Analysis;
using Translator.Core.Ir;
using Translator.Core.Translation;
using static Translator.Tests.FastgenPressureCorpus;

namespace Translator.Tests;

// loads and stores under controlled register pressure. every program brings its own pressure, so the
// operands of a transfer are in registers, or kept on the stack, for a known reason.
internal static class FastgenTransferCases
{
    internal const uint First = 0x80900000;
    internal const uint Step = 0x200;
    internal const int RowBudget = 1500;
    private const uint Fixed = 0x80502000;
    private const int Samples = 14;

    private enum Placement { Early, Middle, Late }
    private sealed record Scheme(string Name, Placement Placement, int Held, bool Leaf = false, bool Jump = false);
    private sealed record Form(string Name, int Width, bool Float)
    {
        public string Register => Float ? "f5" : "r5";
        public IrValue Value => IrValue.Register(Register);
    }

    // setup stays at the start. a late first load keeps its value through all of the pressure.
    private sealed record Body(string Name, IrInstruction[] Setup, IrInstruction[] Load, IrInstruction[] Rest,
        bool Shared = false, bool Float = false, int Middle = 2);

    private static readonly Form[] Forms =
        [new("i8", 1, false), new("i16", 2, false), new("i32", 4, false), new("f32", 4, true), new("f64", 8, true)];

    private static IrValue R(int index) => IrValue.Register($"r{index}");
    private static IrValue F(int index) => IrValue.Register($"f{index}");
    private static IrLoad Load(Form form, string register, int offset) => new(form.Register, new(register, offset), form.Width);
    private static IrStore Store(string register, int offset, IrValue value, int width) => new(new(register, offset), value, width);
    private static IrValue Constant(int width) => IrValue.Imm(width == 1 ? 0x5A : 0x1234);

    internal static IEnumerable<Plan> Plans()
    {
        uint pc = First;
        foreach (var (exercise, jump) in Exercises())
        {
            yield return new Plan(pc, exercise, 0, jump);
            pc += Step;
        }
    }

    private static IEnumerable<(Exercise Exercise, bool Jump)> Exercises()
    {
        foreach (bool shared in new[] { false, true })
        {
            var bodies = Forms.Where(form => form.Width >= 4).Select(form => Copies(form, shared))
                .Concat(Forms.Select(form => Values(form, shared)))
                .Concat(Forms.Where(form => !form.Float).Select(form => Constants(form, shared)))
                .Concat(Forms.Select(form => AfterRead(form, shared, false)))
                .Concat(Forms.Where(form => !form.Float).Select(form => AfterRead(form, shared, true)))
                .Concat(Forms.Where(form => form.Width >= 4).Select(form => RangeCopies(form, shared)))
                .Concat(Forms.Select(form => RangeValues(form, shared)))
                .Concat(Forms.Where(form => !form.Float).Select(form => RangeConstants(form, shared)));
            foreach (var body in bodies)
            foreach (var scheme in Schemes(body.Middle))
                yield return (Build(body, scheme), scheme.Jump);
        }

        foreach (var body in Runs())
        foreach (var scheme in Schemes(body.Middle).Where(s => !s.Jump && s.Held != 0 && s.Name != "early-14"))
            yield return (Build(body, scheme), false);

        // a page check needs both outcomes. the pointer is masked, so each program has a known one.
        foreach (int width in new[] { 1, 2, 4 })
        foreach (bool constant in new[] { false, true })
        foreach (bool resolved in new[] { false, true })
        foreach (bool crossing in new[] { false, true })
        {
            var body = new Body($"pages-{width}-{constant}-{resolved}-{crossing}", [], [],
                FastgenBackendCorpus.AscendingFill(resolved, 12, crossing, width, constant));
            foreach (int held in new[] { 0, 5 })
                yield return (Build(body, new($"middle-{held}", Placement.Middle, held)), false);
        }

        foreach (var (body, scheme) in Witnesses())
            yield return (Build(body, scheme), scheme.Jump);
    }

    // the copy behind a failed shared check only proves what ran in it. these programs reach the same
    // code without a shared check, or make the check fail for a known reason, in the same kind of frame.
    private static IEnumerable<(Body Body, Scheme Scheme)> Witnesses()
    {
        // right after a jump returns the operands are still in registers.
        foreach (var body in new[] { Copies(Forms[2], false), Constants(Forms[0], false) }
                     .Concat(Forms.Where(form => !form.Float).Select(form => Values(form, false))))
        {
            yield return (body, new("early-14", Placement.Early, 14, Jump: true));
            yield return (body, new("early-30", Placement.Early, 30, Jump: true));
        }

        var alone = Forms.Where(form => !form.Float).SelectMany(form => new[]
            { Alone(form, false), Alone(form, true), AloneInRange(form) }).Append(Refused());
        foreach (var body in alone.Append(CrossingBytes()))
        // one of two neighbouring counts saves an odd number of registers, the third allows for a value more or less.
        foreach (int held in new[] { 3, 4, 5 })
            yield return (body, new($"middle-{held}", Placement.Middle, held, Leaf: true));
        yield return (CrossingBytes(), new("early-30", Placement.Early, 30));
    }

    // a second use of both pointers makes them worth a saved register. nothing else stays live.
    private static IrInstruction[] Mix(string first, string second) =>
    [
        new IrBinary("r6", R(6), IrValue.Register(first), "xor"),
        new IrBinary("r6", R(6), IrValue.Register(second), "xor")
    ];

    private static Body Alone(Form form, bool constant)
    {
        var value = constant ? Constant(form.Width) : form.Value;
        return new($"alone-{form.Name}-{constant}", [], [],
            [.. Mix("r3", "r7"), Store("r3", 0, value, form.Width), Store("r7", 12, value, form.Width)]);
    }

    // each range is resolved right before its only store, so its pointer is never spilled.
    private static Body AloneInRange(Form form)
    {
        var (resolve, write) = Ranges(form, false);
        var value = Constant(form.Width);
        return new($"alone-range-{form.Name}", [], [],
            [.. Mix("r3", "r7"), resolve[0], write(0, value), resolve[1], write(1, value)]);
    }

    // both words are aligned, but the span wraps around zero and never gets a pointer.
    private static Body Refused() => new("refused-fixed", [], [], [
        .. Mix("r3", "r5"),
        new IrAssign("r4", IrValue.Imm(-8)),
        new IrResolveGuestMemoryRange("guest_range_0", R(4), 0, 16, false, true),
        new IrResolvedStore("guest_range_0", new("r4", 0), 0, R(3), 4),
        new IrResolvedStore("guest_range_0", new("r4", 12), 12, R(5), 4)
    ]);

    // the pointer ends with the run, otherwise it would be spilled for its use after the pressure.
    private static Body CrossingBytes() => new("crossing-bytes", [], [],
        [.. FastgenBackendCorpus.AscendingFill(true, 12, true, 1, true), new IrAssign("r3", IrValue.Imm(0))]);

    private static IEnumerable<Scheme> Schemes(int middle)
    {
        yield return new("plain", Placement.Middle, 0, Leaf: true);
        // neighbouring counts save an odd and an even number of registers: only the even one needs padding.
        yield return new($"middle-{middle}", Placement.Middle, middle, Leaf: true);
        yield return new($"middle-{middle + 1}", Placement.Middle, middle + 1, Leaf: true);
        yield return new("early-14", Placement.Early, 14);
        yield return new("early-30", Placement.Early, 30);
        yield return new("late-14", Placement.Late, 14, Leaf: true);
        yield return new("late-30", Placement.Late, 30);
        yield return new("late-14", Placement.Late, 14, Jump: true);
        yield return new("late-30", Placement.Late, 30, Jump: true);
    }

    private static Exercise Build(Body body, Scheme scheme)
    {
        var (define, reduce) = Pressure(scheme.Held);
        bool late = scheme.Placement == Placement.Late;
        // general registers alone never push a float out of its register.
        bool floats = late && body.Float && body.Load.Length != 0;
        if (floats)
        {
            var (load, sum) = FloatPressure();
            define = [.. load, .. define];
            reduce = [.. reduce, .. sum];
        }
        IrInstruction[] ops = scheme.Placement switch
        {
            Placement.Early => [.. body.Setup, .. Group(body, [.. body.Load, .. body.Rest]), .. define, .. reduce],
            Placement.Middle => [.. body.Setup, .. define, .. Group(body, [.. body.Load, .. body.Rest]), .. reduce],
            _ => [.. body.Setup, .. Group(body, body.Load), .. define, .. reduce, .. Group(body, body.Rest)]
        };
        // the float samples write a second fpr, which a leaf cannot return next to the others.
        return new($"{body.Name}-{scheme.Name}", ops, StateFree: scheme.Leaf && !floats);
    }

    // each held value has two uses, which is what makes a saved register worth it.
    private static (IrInstruction[] Define, IrInstruction[] Reduce) Pressure(int count) => (
        Enumerable.Range(0, count).Select(i =>
            (IrInstruction)new IrBinary($"held{i}", R(6), IrValue.Imm(3 + 2 * i), "mul")).ToArray(),
        Enumerable.Range(0, count).SelectMany(i => new IrInstruction[]
        {
            new IrBinary("r6", R(6), IrValue.Register($"held{i}"), "xor"),
            new IrBinary("r6", R(6), IrValue.Register($"held{i}"), "add")
        }).ToArray());

    // two pointers with seven loads each stay below the count where loads become a range.
    private static (IrInstruction[] Load, IrInstruction[] Sum) FloatPressure() => (
        Enumerable.Range(0, Samples).SelectMany(i => new IrInstruction[]
        {
            new IrLoad("f1", new(i < Samples / 2 ? "r10" : "r11", i % (Samples / 2) * 8), 8),
            new IrAssign($"wide{i}", F(1))
        }).ToArray(),
        Enumerable.Range(0, Samples * 2).Select(i =>
            (IrInstruction)new IrBinary("f1", F(1), IrValue.Register($"wide{i % Samples}"), "add")).ToArray());

    // two stores on r3 around the transfers make them share one check.
    private static IrInstruction[] Group(Body body, IrInstruction[] ops) => !body.Shared || ops.Length == 0 ? ops :
        [Store("r3", 96, IrValue.Imm(1), 1), .. ops, Store("r3", 104, IrValue.Imm(2), 1)];

    // storing the incoming value first separates it from the loaded ones, as in a register that is reused.
    private static IrInstruction[] Incoming(Form form) =>
        [new IrAssign("r8", IrValue.Imm(Fixed)), Store("r4", 64, form.Value, form.Width)];

    // one load and one store per value, so it can stay in guest byte order.
    // without sharing, r3, r4 and r7 each have exactly one store and keep their own check.
    private static Body Copies(Form form, bool shared)
    {
        string other = shared ? "r3" : "r7";
        IrStore To(string register, int offset) => Store(register, offset, form.Value, form.Width);
        return new($"copy-{form.Name}-{shared}", Incoming(form), [Load(form, "r8", 0)], [
            To("r8", 16),
            Load(form, "r4", 0), To("r3", 0),
            Load(form, "r4", 12), To(other, 12),
            Load(form, other, 32), To("r1", 0),
            Load(form, "r3", 48), To("r1", 16),
            Load(form, "r4", 24)
        ], shared, form.Float);
    }

    // a second store of every value rules the copy out.
    private static Body Values(Form form, bool shared)
    {
        string other = shared ? "r3" : "r7";
        IrStore To(string register, int offset) => Store(register, offset, form.Value, form.Width);
        return new($"value-{form.Name}-{shared}", Incoming(form), [Load(form, "r8", 0)], [
            To("r8", 16), To("r8", 32),
            Load(form, "r4", 0), To("r3", 0), To("r1", 0),
            Load(form, other, 32), To(other, 12), To("r1", 16),
            Load(form, "r3", 48)
        ], shared, form.Float);
    }

    private static Body Constants(Form form, bool shared)
    {
        string other = shared ? "r3" : "r7";
        IrStore To(string register, int offset) => Store(register, offset, Constant(form.Width), form.Width);
        return new($"constant-{form.Name}-{shared}", [new IrAssign("r8", IrValue.Imm(Fixed))], [], [
            To("r8", 16), To("r3", 0), To(other, 12), To("r1", 0), To("r1", 16),
            Load(form, other, 32), Load(form, "r3", 48)
        ], shared);
    }

    // an integer load of the same address already proves the store.
    private static Body AfterRead(Form form, bool shared, bool constant)
    {
        var value = constant ? Constant(form.Width) : form.Float ? form.Value : R(6);
        int read = Math.Min(form.Width, 4);
        return new($"read-{form.Name}-{shared}-{constant}", [], [], [
            new IrLoad("r5", new("r4", 0), read), Store("r4", 0, value, form.Width),
            new IrLoad("r5", new("r7", 12), read), Store("r7", 12, value, form.Width)
        ], shared, Middle: 4);
    }

    // one range for both stores shares the check, a range for each does not.
    private static (IrInstruction[] Resolve, Func<int, IrValue, IrInstruction> Write) Ranges(Form form, bool shared)
    {
        if (shared)
            return ([new IrResolveGuestMemoryRange("guest_range_0", R(3), 0, 32, false, true)],
                (i, value) => new IrResolvedStore("guest_range_0", new("r3", i * 16), i * 16, value, form.Width));
        string[] bases = ["r3", "r7"];
        return ([
            new IrResolveGuestMemoryRange("guest_range_0", R(3), 0, form.Width, false, true),
            new IrResolveGuestMemoryRange("guest_range_1", R(7), 0, form.Width, false, true)
        ], (i, value) => new IrResolvedStore($"guest_range_{i}", new(bases[i], 0), 0, value, form.Width));
    }

    private static Body RangeCopies(Form form, bool shared)
    {
        var (resolve, write) = Ranges(form, shared);
        return new($"range-copy-{form.Name}-{shared}", [.. Incoming(form), .. resolve], [Load(form, "r8", 0)], [
            write(0, form.Value),
            Load(form, "r4", 0), write(1, form.Value),
            Load(form, "r4", 12)
        ], Float: form.Float);
    }

    private static Body RangeValues(Form form, bool shared)
    {
        var (resolve, write) = Ranges(form, shared);
        return new($"range-value-{form.Name}-{shared}", [.. Incoming(form), .. resolve], [Load(form, "r8", 0)], [
            write(0, form.Value), write(1, form.Value),
            Load(form, "r4", 0), Load(form, "r4", 12)
        ], Float: form.Float);
    }

    private static Body RangeConstants(Form form, bool shared)
    {
        var (resolve, write) = Ranges(form, shared);
        return new($"range-constant-{form.Name}-{shared}", resolve, [], [
            write(0, Constant(form.Width)), write(1, Constant(form.Width)),
            Load(form, "r4", 0), Load(form, "r4", 12)
        ], Middle: 4);
    }

    // short rising runs never check for a page. only a fixed address can use wide stores without one.
    private static IEnumerable<Body> Runs()
    {
        foreach (int width in new[] { 1, 2, 4 })
        foreach (bool constant in new[] { false, true })
        foreach (var (mode, register, count) in new[] { ("guest", "r3", 6), ("stack", "r1", 6), ("range", "r3", 6),
                     ("fixed", "r8", 6), ("fixed-long", "r8", 12) })
        {
            var value = constant ? Constant(width) : R(5);
            var setup = new List<IrInstruction>();
            if (register == "r8") setup.Add(new IrAssign("r8", IrValue.Imm(Fixed)));
            if (mode == "range")
                setup.Add(new IrResolveGuestMemoryRange("guest_range_0", R(3), 0, count * width, false, true));
            var ops = new List<IrInstruction>();
            for (int i = 0; i < count; i++)
            {
                if (mode != "range")
                {
                    ops.Add(Store(register, i * width, value, width));
                    continue;
                }
                // the live product keeps neighbours from becoming one pair write.
                if (i != 0) ops.Add(new IrBinary("r6", R(6), IrValue.Imm(i + 2), "mul"));
                ops.Add(new IrResolvedStore("guest_range_0", new("r3", i * width), i * width, value, width));
            }
            yield return new($"rising-{mode}-{width}-{constant}", setup.ToArray(), [], ops.ToArray(), Middle: 4);
        }
    }
}

[Collection(nameof(GuestSaveRestoreThunkOverride))]
public sealed class FastgenTransferCasesTests
{
    private static Exercise Find(string name) =>
        FastgenTransferCases.Plans().Single(p => p.Exercise.Name == name && !p.Jump).Exercise;

    // the corpus export names the guest's setjmp before it translates. without a name it is an ordinary call.
    private static void WithGuestJumps(Action<FunctionTranslator> check)
    {
        var previous = GuestJumps.Current;
        try
        {
            GuestJumps.Current = new GuestJumps([0x80004040], [], []);
            check(new FunctionTranslator(TranslatorCppTestHarness.CreateImage((FastgenTransferCases.First, 0x4E800020u))));
        }
        finally
        {
            GuestJumps.Current = previous;
        }
    }

    private static (uint Address, string Code)[] Bodies(FunctionTranslator translator, Plan plan) =>
        Translate(translator, new TranslationOptions(EnableLeafInlining: false), plan).ToArray();

    [Fact]
    public void PlansStayInsideTheirAddressesAndBudget()
    {
        var plans = FastgenTransferCases.Plans().ToArray();
        Assert.Equal(plans.Length, plans.Select(p => (p.Exercise.Name, p.Jump)).Distinct().Count());
        Assert.Equal(Enumerable.Range(0, plans.Length).Select(i =>
            FastgenTransferCases.First + (uint)i * FastgenTransferCases.Step), plans.Select(p => p.Address));
        Assert.All(plans, p => Assert.Equal(p.Address + 0x100, p.Caller));
        Assert.InRange(plans.Sum(p => p.StateFree ? 3 : 1), 1, FastgenTransferCases.RowBudget);

        var others = FastgenPressureCorpus.Plans().Where(p => p.Address < FastgenTransferCases.First).ToArray();
        Assert.All(others, p => Assert.True(p.Caller < FastgenTransferCases.First));
        Assert.Empty(others.Select(p => p.Exercise.Name).Intersect(plans.Select(p => p.Exercise.Name)));
    }

    [Fact]
    public void EveryPlanTranslates() => WithGuestJumps(translator =>
    {
        foreach (var plan in FastgenTransferCases.Plans())
        {
            var bodies = Bodies(translator, plan);
            Assert.Equal(plan.StateFree ? new[] { plan.Address, plan.Caller } : [plan.Address], bodies.Select(b => b.Address));
            Assert.All(bodies, b => Assert.Equal(plan.Jump, b.Code.Contains("GuestJumpFrame jump_frame;", StringComparison.Ordinal)));
        }
    });

    [Fact]
    public void JumpProgramsLandBeforeTheirTransfers() => WithGuestJumps(translator =>
    {
        var jumps = FastgenTransferCases.Plans().Where(p => p.Jump).ToArray();
        Assert.NotEmpty(jumps);
        foreach (var plan in jumps)
        {
            var code = Assert.Single(Bodies(translator, plan)).Code;
            var label = $"guest_jump_{plan.Address + 4:X8}";
            Assert.Contains($"case 0x{plan.Address + 4:X8}u: goto {label};", code, StringComparison.Ordinal);
            int mark = code.IndexOf("jump_frame.Mark(ctx);", StringComparison.Ordinal);
            int landing = code.IndexOf(label + ": ;", StringComparison.Ordinal);
            int transfer = code.IndexOf("MemoryInline::", StringComparison.Ordinal);
            Assert.True(mark >= 0 && mark < landing && landing < transfer, plan.Exercise.Name);
        }
    });

    [Fact]
    public void JumpProgramsRepeatAnOrdinaryOne()
    {
        var plans = FastgenTransferCases.Plans().ToArray();
        var ordinary = plans.Where(p => !p.Jump).ToDictionary(p => p.Exercise.Name, p => p.Exercise.Ops);
        foreach (var plan in plans.Where(p => p.Jump))
        {
            Assert.False(plan.StateFree);
            Assert.Equal(ordinary[plan.Exercise.Name], plan.Exercise.Ops);
        }
    }

    [Fact]
    public void WitnessesKeepTheirOwnChecks()
    {
        foreach (int held in new[] { 3, 4, 5 })
        foreach (int bits in new[] { 8, 16, 32 })
        {
            foreach (bool constant in new[] { false, true })
            {
                var stores = Find($"alone-i{bits}-{constant}-middle-{held}").Ops.OfType<IrStore>().ToArray();
                Assert.Equal(new[] { "r3", "r7" }, stores.Select(s => s.Address.Base));
                Assert.Equal(new[] { 0, 12 }, stores.Select(s => s.Address.Offset));
                Assert.All(stores, s => Assert.Equal((bits / 8, constant ? "const" : "register"), (s.SizeBytes, s.Source.Kind)));
            }
            var ops = Find($"alone-range-i{bits}-middle-{held}").Ops;
            var ranges = ops.OfType<IrResolveGuestMemoryRange>().ToArray();
            Assert.Equal(2, ranges.Length);
            foreach (var range in ranges)
            {
                var store = Assert.Single(ops.OfType<IrResolvedStore>(), s => s.Range == range.Destination);
                Assert.Same(store, ops[Array.IndexOf(ops, range) + 1]);
                Assert.Equal((bits / 8, "const"), (store.SizeBytes, store.Source.Kind));
            }
        }
    }

    [Fact]
    public void RefusedRangeWrapsAroundZero()
    {
        var ops = Find("refused-fixed-middle-4").Ops;
        var range = Assert.Single(ops.OfType<IrResolveGuestMemoryRange>());
        var start = Assert.Single(ops.OfType<IrAssign>(), a => a.Destination == range.Base.RegisterName).Value.Constant!.Value;
        Assert.True(start < 0 && start + range.Length > 0);
        Assert.All(ops.OfType<IrResolvedStore>(), s =>
        {
            Assert.Equal(0L, (start + s.RangeOffset) % s.SizeBytes);
            Assert.True(start + s.RangeOffset + s.SizeBytes <= 0 || start + s.RangeOffset >= 0);
        });
    }

    [Theory]
    [InlineData("crossing-bytes-middle-3")]
    [InlineData("crossing-bytes-middle-4")]
    [InlineData("crossing-bytes-early-30")]
    public void CrossingBytesReachTheNextPage(string name)
    {
        var ops = Find(name).Ops;
        long start = Assert.Single(ops.OfType<IrBinary>(), op => op.Destination == "r3" && op.Op == "or").Right.Constant!.Value & 4095;
        var stores = ops.OfType<IrResolvedStore>().ToArray();
        Assert.Equal(Enumerable.Range(0, 12), stores.Select(s => s.RangeOffset));
        Assert.All(stores, s => Assert.Equal((1, "const"), (s.SizeBytes, s.Source.Kind)));
        Assert.True(start < 4096 && start + stores.Length > 4096);
        // nothing keeps the pointer alive afterwards.
        int last = Array.FindLastIndex(ops, op => op is IrResolvedStore);
        Assert.Equal("r3", Assert.IsType<IrAssign>(ops[last + 1]).Destination);
        Assert.DoesNotContain(ops[(last + 2)..], op => op is IrBinary { Left.RegisterName: "r3" } or IrBinary { Right.RegisterName: "r3" });
    }

    [Theory]
    [InlineData("copy-i32")]
    [InlineData("value-i8")]
    [InlineData("value-i16")]
    [InlineData("value-i32")]
    [InlineData("constant-i8")]
    public void JumpProgramsAlsoTransferBeforeThePressure(string name)
    {
        foreach (int held in new[] { 14, 30 })
        {
            var ops = Assert.Single(FastgenTransferCases.Plans(), p => p.Jump && p.Exercise.Name == $"{name}-False-early-{held}").Exercise.Ops;
            int first = Array.FindIndex(ops, op => op is IrBinary { Destination: "held0" });
            Assert.True(first > Array.FindLastIndex(ops, op => op is IrStore or IrLoad));
        }
    }

    [Fact]
    public void HeldValuesAreAllConsumedTwice()
    {
        foreach (var plan in FastgenTransferCases.Plans())
        {
            var ops = plan.Exercise.Ops.OfType<IrBinary>().ToArray();
            foreach (var held in ops.Where(op => op.Destination.StartsWith("held", StringComparison.Ordinal)))
                Assert.Equal(2, ops.Count(op => op.Right.RegisterName == held.Destination));
        }
    }

    [Theory]
    [InlineData("copy-i32")]
    [InlineData("copy-f64")]
    [InlineData("value-i8")]
    [InlineData("constant-i16")]
    public void OnlySharedProgramsRepeatACheckedBase(string name)
    {
        int Most(bool shared) => Find($"{name}-{shared}-plain").Ops.OfType<IrStore>()
            .Where(s => s.Address.Base is not ("r1" or "r8")).GroupBy(s => s.Address.Base).Max(g => g.Count());
        Assert.Equal(1, Most(false));
        Assert.True(Most(true) >= 4);
    }

    [Fact]
    public void CopiesStoreEveryLoadedValueOnce()
    {
        foreach (var (name, stores) in new[] { ("copy-i32", 1), ("copy-f32", 1), ("value-i32", 2), ("value-f64", 2) })
        {
            var register = name.Contains("-f", StringComparison.Ordinal) ? "f5" : "r5";
            var counts = new List<int>();
            foreach (var op in Find(name + "-False-plain").Ops)
            {
                if (op is IrLoad load && load.Destination == register) counts.Add(0);
                else if (op is IrStore store && store.Source.RegisterName == register && counts.Count != 0) counts[^1]++;
            }
            // the last load only replaces the value.
            Assert.Equal(0, counts[^1]);
            Assert.All(counts.SkipLast(1), count => Assert.Equal(stores, count));
        }
    }

    [Theory]
    [InlineData("copy-i32-False-late-14")]
    [InlineData("value-f64-True-late-30")]
    [InlineData("range-copy-f32-False-late-14")]
    public void LateProgramsHoldTheFirstValueAcrossThePressure(string name)
    {
        var ops = Find(name).Ops;
        int load = Array.FindIndex(ops, op => op is IrLoad { Address.Base: "r8" });
        int first = Array.FindIndex(ops, op => op is IrBinary { Destination: "held0" });
        int last = Array.FindLastIndex(ops, op => op is IrBinary { Destination: "r6" });
        int store = Array.FindIndex(ops, last, op => op is IrStore { Source.Kind: "register" } or IrResolvedStore);
        Assert.True(load >= 0 && load < first && first < last && last < store);
        var register = ((IrLoad)ops[load]).Destination;
        Assert.DoesNotContain(ops[(load + 1)..store], op => op is IrLoad other && other.Destination == register);
    }

    [Fact]
    public void RunsRiseWithoutGaps()
    {
        foreach (int width in new[] { 1, 2, 4 })
        foreach (var (mode, count) in new[] { ("guest", 6), ("stack", 6), ("range", 6), ("fixed", 6), ("fixed-long", 12) })
        foreach (bool constant in new[] { false, true })
        {
            var ops = Find($"rising-{mode}-{width}-{constant}-late-14").Ops;
            var offsets = mode == "range"
                ? ops.OfType<IrResolvedStore>().Select(s => s.RangeOffset)
                : ops.OfType<IrStore>().Select(s => s.Address.Offset);
            Assert.Equal(Enumerable.Range(0, count).Select(i => i * width), offsets);
        }
    }
}
