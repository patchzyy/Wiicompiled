using Translator.Core.Analysis;
using Translator.Core.CodeGen;
using Translator.Core.Ir;
using Translator.Core.Translation;
using static Translator.Tests.FastgenPressureCorpus;

namespace Translator.Tests;

// floating work in leaves without a frame, and on operands that wait in a stack slot.
internal static class FastgenSingleCases
{
    internal const uint Start = 0x81000000;
    internal const uint Last = 0x810FFFFF;
    internal const uint Stride = 0x200;
    internal const int RowBudget = 1250;
    // thirteen floats fit in registers. the first count needs a small frame, the second a large one.
    internal const int Few = 16;
    internal const int Many = 35;
    private const int Rounds = 3;
    private const uint Fixed = 0x80502000;

    private enum Placement { Near, Early, Late }
    private sealed record Scheme(string Name, Placement Placement, int Held = 0, int Samples = 0);

    // before loads the operands and work uses them. a late scheme puts the pressure between the two.
    private sealed record Body(string Name, IrInstruction[] Before, IrInstruction[] Work)
    {
        public IrInstruction[] Setup { get; init; } = [];
        public IrInstruction[] After { get; init; } = [];
        public bool Marked { get; init; }
        public bool Shared { get; init; }
        public bool Leaf { get; init; } = true;
        public bool Integer { get; init; }
        public int Rounds { get; init; } = FastgenSingleCases.Rounds;
    }

    private sealed record Step(IrInstruction[] Before, IrInstruction[] Work);
    private sealed record Chain(string Name, Step[] Steps, bool OwnStores = false)
    {
        public IrInstruction[] Setup { get; init; } = [];
        public bool Leaf { get; init; } = true;
    }

    private static readonly string[] Arithmetic = ["Fadds", "Fsubs", "Fmuls", "Fdivs"];
    private static readonly string[] Fused = ["Fmadds", "Fmsubs", "Fnmadds", "Fnmsubs"];

    private static IrValue R(int index) => IrValue.Register($"r{index}");
    private static IrValue F(int index) => IrValue.Register($"f{index}");
    private static IrInstruction Call(string name, int destination, params int[] sources) =>
        new IrCall($"f{destination}", "PPC_" + name, sources.Select(F).ToArray());
    private static IrInstruction Binary(string op, int destination, int left, int right) =>
        new IrBinary($"f{destination}", F(left), F(right), op);
    private static IrInstruction Unary(string op, int destination, int source) =>
        new IrBinary($"f{destination}", F(source), IrValue.Imm(0), op);
    private static IrInstruction Move(int destination, int source) => new IrAssign($"f{destination}", F(source));
    private static IrInstruction Load(int register, string pointer, int offset, int width) =>
        new IrLoad($"f{register}", new IrAddress(pointer, offset), width);
    private static IrInstruction Store(int register, string pointer, int offset, int width) =>
        new IrStore(new IrAddress(pointer, offset), F(register), width);
    private static IrInstruction Stack(int slot, int register, int width) => Store(register, "r1", 16 + slot * 8, width);
    private static IrInstruction Spot() => new IrAssign("spot", IrValue.Imm(Fixed));
    private static IrInstruction Marker(int index, string pointer = "r3") =>
        new IrStore(new IrAddress(pointer, 96 + index * 4), IrValue.Imm(index + 1), 1);

    private static IrInstruction[] LoadPair(int register, string pointer, int offset) =>
    [
        new IrBinary("pair_source", IrValue.Register(pointer), IrValue.Imm(offset), "add"),
        new IrCall($"f{register}", "PPC_PsqLKnown_00000000",
            [IrValue.Register("pair_source"), IrValue.Imm(0), IrValue.Imm(0)])
    ];

    private static IrInstruction StorePair(int register, IrValue address) =>
        new IrCall("", "PPC_PsqStKnown_00000000", [address, F(register), IrValue.Imm(0), IrValue.Imm(0)]);

    private static IrInstruction[] StackPair(int slot, int register) =>
    [
        new IrBinary("pair_slot", R(1), IrValue.Imm(16 + slot * 8), "add"),
        StorePair(register, IrValue.Register("pair_slot"))
    ];

    internal static IEnumerable<Plan> Plans()
    {
        uint pc = Start;
        foreach (var exercise in Exercises())
        {
            yield return new Plan(pc, exercise, 0, false);
            pc += Stride;
        }

        // the leaf comes first, its caller needs the signature.
        uint leaf = pc;
        yield return new Plan(pc, new("give-double", [Marker(0), Load(1, "r4", 0, 8)]), 0, false);
        yield return new Plan(pc + Stride, Waiting(Returned(pc), Few, shared: false), 0, false);
        pc += 2 * Stride;

        foreach (var exercise in Zeros().Concat(StackRanges()))
        {
            yield return new Plan(pc, exercise, 0, false);
            pc += Stride;
        }

        foreach (var exercise in SharedWork().Append(BusyResult(leaf, 0)).Append(BusyResult(leaf, Many)))
        {
            yield return new Plan(pc, exercise, 0, false);
            pc += Stride;
        }

        yield return new Plan(pc, new("merge-loaded-pairs", [
            .. LoadPair(1, "r1", 16), .. LoadPair(2, "r1", 24),
            Call("PsMerge10", 1, 1, 2), .. StackPair(2, 1)
        ], StateFree: false), 0, false);

        foreach (var exercise in PairCopies())
        {
            pc += Stride;
            yield return new Plan(pc, exercise, 0, false);
        }
    }

    private static IEnumerable<Exercise> PairCopies()
    {
        // take lane zero in both orders before either store can overwrite the inputs.
        var merge = new Body("merge-scalars", [Load(2, "r4", 0, 4), Load(0, "r4", 4, 4)],
        [
            Call("PsMerge00", 1, 0, 2), Call("PsMerge00", 0, 2, 0),
            StorePair(1, R(3)), new IrBinary("second_pair", R(3), IrValue.Imm(16), "add"),
            StorePair(0, IrValue.Register("second_pair"))
        ]) { Leaf = false };
        var copy = new Body("copy-fixed-pair", LoadPair(1, "spot", 0), [StorePair(1, R(4))])
            { Setup = [Spot()], Marked = true, Shared = true, Leaf = false };

        foreach (int held in new[] { 3, 4 })
        {
            var scheme = new Scheme($"held-{held}", Placement.Near, Held: held);
            yield return Build(merge, scheme);
            yield return Build(copy, scheme);
        }
        yield return Build(copy, new($"late-{Few}", Placement.Late, Samples: Few));

        // repeat the fixed reads without the enclosing shared store.
        var separate = copy with { Name = "copy-fixed-separate", Shared = false };
        foreach (int held in new[] { 3, 4 })
            yield return Build(separate, new($"held-{held}", Placement.Near, Held: held));
        yield return Build(separate, new($"late-{Few}", Placement.Late, Samples: Few));
    }

    private static IEnumerable<Exercise> SharedWork()
    {
        // the two counts differ by one saved register, so one of them needs no padding.
        Scheme[] held = [new("held-3", Placement.Near, Held: 3), new("held-4", Placement.Near, Held: 4)];
        foreach (bool shared in new[] { false, true })
        {
            foreach (var scheme in held.Prepend(Near).Append(new Scheme($"late-{Few}", Placement.Late, Samples: Few)).Append(Late))
                yield return Build(FixedPair(1, shared), scheme);
            // only the register of the samples keeps its place next to them.
            yield return Build(FixedPair(2, shared), Early);
            yield return Build(new($"negate-{shared}", [], [.. LoadPair(1, "r4", 0), Call("PsNeg", 1, 1), .. StackPair(0, 1)])
                { Marked = true, Shared = shared }, Near);
            yield return Build(new($"order-{shared}", [Load(1, "r4", 0, 8), Load(2, "r4", 8, 8)], [Order()])
                { Marked = true, Shared = shared, Leaf = false }, Near);
            yield return Waiting(HeldNarrow(), Few, shared);
            yield return Waiting(HeldOrder(), Few, shared);
        }
        yield return new("bare-merge", [Call("PsMerge10", 1, 1, 2)], StateFree: false);
    }

    private static IrInstruction Order() => new IrSetCrField(0, F(1), F(2), false);

    // the load and both stores have a fixed address. nothing here pairs f5, so it is stored as a scalar.
    private static Body FixedPair(int register, bool shared) => new($"fixed-pair-{shared}",
        [new IrCall($"f{register}", "PPC_PsqLKnown_00000000", [R(8), IrValue.Imm(0), IrValue.Imm(0)])],
        [Call("PsAdd", register, register, register), StorePair(register, R(8)), StorePair(5, R(9))])
        {
            Setup = [new IrAssign("r8", IrValue.Imm(Fixed)), new IrAssign("r9", IrValue.Imm(Fixed + 16))],
            Marked = true, Shared = shared, Leaf = false
        };

    // the result is used far more often than a sample, so it stays in a register across the call.
    private static Exercise BusyResult(uint leaf, int samples) => new($"busy-result-{samples}",
    [
        new IrCall("", $"func_{leaf:X8}", []),
        .. Enumerable.Range(0, 40).Select(_ => Binary("add", 1, 1, 2)), .. Samples(0, samples, Rounds)
    ]);

    // a double zero that is stored and returned, without and with a store that needs a frame.
    private static IEnumerable<Exercise> Zeros()
    {
        IrInstruction[] zero = [new IrAssign("f1", IrValue.Imm(0)), Stack(0, 1, 8)];
        yield return new("zero-bare", zero);
        yield return new("zero-checked", [.. zero, Marker(0)]);
    }

    private static IEnumerable<Exercise> StackRanges()
    {
        foreach (bool wrap in new[] { false, true })
        foreach (var scheme in Schemes())
            yield return Build(StackRange(wrap, scheme.Placement == Placement.Late ? 3 : 2), scheme);
    }

    private static IEnumerable<Exercise> Exercises()
    {
        foreach (var body in new[] { false, true }.SelectMany(Direct))
        foreach (var scheme in Schemes().Where(s => s.Placement != Placement.Late))
            // the sampled float and an integer do not both fit in the result of a leaf that also returns f1.
            if (!body.Integer || scheme.Placement == Placement.Near)
                yield return Build(body, scheme);

        foreach (var body in Transfers())
        foreach (var scheme in Schemes())
            yield return Build(body, scheme);

        foreach (var chain in Chains())
        foreach (int samples in new[] { Few, Many })
        foreach (bool shared in new[] { false, true })
            yield return Waiting(chain, samples, shared);

        foreach (var condition in new[] { "beq", "bne", "blt", "bge", "bgt", "ble" })
        foreach (int samples in new[] { Few, Many })
            yield return Compare(condition, samples);

        foreach (bool crossing in new[] { false, true })
            yield return Page(crossing);
        yield return BareSigns();
        yield return BareWords();

        // new programs go last, the addresses above stay as they are.
        foreach (var scheme in Schemes().Where(s => s.Samples == Many))
            yield return Build(AloneWords(), scheme);

        foreach (bool shared in new[] { false, true })
        {
            yield return Waiting(HeldSingle(), Few, shared);
            yield return Waiting(HeldWords(), Few, shared);
            yield return Build(Direct(shared).Single(body => body.Integer), Early);
            foreach (var scheme in new[] { Near, Early })
                yield return Build(WordPairs($"word-pairs-{shared}") with { Marked = true, Shared = shared }, scheme);
        }
        // without a checked store there is no frame.
        yield return Build(WordPairs("bare-word-pairs"), Near);
        yield return Waiting(HeldFixed(), Few, shared: false);

        foreach (bool crossing in new[] { false, true })
        foreach (var scheme in new[] { Early, Late })
            yield return Build(ProvenPage(crossing), scheme);
    }

    private static readonly Scheme Near = new("plain", Placement.Near);
    private static readonly Scheme Early = new($"early-{Many}", Placement.Early, Samples: Many);
    private static readonly Scheme Late = new($"late-{Many}", Placement.Late, Samples: Many);

    private static IEnumerable<Scheme> Schemes()
    {
        yield return new("plain", Placement.Near);
        // an odd number of saved registers needs no padding, and without slots there is no frame at all.
        for (int held = 1; held <= 5; held++) yield return new($"held-{held}", Placement.Near, Held: held);
        yield return new($"early-{Many}", Placement.Early, Samples: Many);
        yield return new($"late-{Few}", Placement.Late, Samples: Few);
        yield return new($"late-{Many}", Placement.Late, Samples: Many);
    }

    private static Exercise Build(Body body, Scheme scheme)
    {
        int markers = 0;
        IrInstruction[] Group(IrInstruction[] ops)
        {
            if (!body.Marked || ops.Length == 0) return ops;
            // one store keeps its own check, so the same work also runs outside a shared one.
            if (!body.Shared) return [.. ops, Marker(markers++)];
            var grouped = new List<IrInstruction>();
            for (int i = 0; i < ops.Length; i++)
            {
                if (i % 8 == 0) grouped.Add(Marker(markers++));
                grouped.Add(ops[i]);
            }
            return [.. grouped, Marker(markers++)];
        }

        IrInstruction[] near = [.. body.Before, .. body.Work];
        IrInstruction[] ops = scheme.Placement switch
        {
            Placement.Early => [.. body.Setup, .. Group(near), .. body.After, .. Samples(0, scheme.Samples, body.Rounds)],
            Placement.Late => [.. body.Setup, .. Group(body.Before), .. Samples(0, scheme.Samples, body.Rounds),
                .. Group(body.Work), .. body.After],
            _ => [.. body.Setup, .. Define(scheme.Held), .. Group(near), .. body.After, .. Reduce(scheme.Held)]
        };
        bool leaf = body.Leaf && !(body.Integer && scheme.Placement != Placement.Near);
        return new($"{body.Name}-{scheme.Name}", ops, StateFree: leaf);
    }

    private static IEnumerable<IrInstruction> Define(int count) => Enumerable.Range(0, count).Select(i =>
        new IrBinary($"held{i}", R(6), IrValue.Imm(3 + 2 * i), "mul"));

    // a second use makes a value, and both pointers, worth a saved register.
    private static IEnumerable<IrInstruction> Reduce(int count)
    {
        if (count == 0) yield break;
        for (int i = 0; i < count; i++)
        {
            yield return new IrBinary("r6", R(6), IrValue.Register($"held{i}"), "xor");
            yield return new IrBinary("r6", R(6), IrValue.Register($"held{i}"), "add");
        }
        yield return new IrBinary("r6", R(6), R(3), "xor");
        yield return new IrBinary("r6", R(6), R(4), "xor");
    }

    // every sample is used in each round, so a value that only waits has the lowest priority.
    // seven loads from one pointer stay below the count where loads become a range. an exclusive or
    // gives a pointer of its own, an addition would be traced back to the first one. the samples lie
    // behind the operands of the same pointer: a paired store adds lr to the six inputs of a leaf.
    private static IrInstruction[] Samples(int step, int count, int rounds)
    {
        var ops = new List<IrInstruction>();
        for (int i = 0; i < count; i++)
        {
            var pointer = $"near{step}x{i / 7}";
            if (i % 7 == 0) ops.Add(new IrBinary(pointer, R(4), IrValue.Imm(256 + i / 7 * 64), "xor"));
            ops.Add(Load(2, pointer, i % 7 * 8, 8));
            ops.Add(new IrAssign($"sample{step}x{i}", F(2)));
        }
        for (int round = 0; round < rounds; round++)
        for (int i = 0; i < count; i++)
            ops.Add(new IrBinary("f2", F(2), IrValue.Register($"sample{step}x{i}"), "add"));
        return ops.ToArray();
    }

    // the leaves only write f1, which leaves room for integers in their result.
    private static IEnumerable<Body> Direct(bool shared)
    {
        Body Marked(string name, IrInstruction[] work) => new($"{name}-{shared}", [], work) { Marked = true, Shared = shared };

        yield return Marked("single", Arithmetic.SelectMany((op, i) => new[]
            { Load(1, "r4", i * 4, 4), Call(op, 1, 1, 1), Stack(i, 1, 4) }).ToArray());
        yield return Marked("fused", Fused.SelectMany((op, i) => new[]
            { Load(1, "r4", i * 4, 4), Call(op, 1, 1, 1, 1), Stack(i, 1, 4) }).ToArray());
        yield return Marked("rounded", Arithmetic.SelectMany((op, i) => new[]
            { Load(1, "r4", i * 8, 8), Call(op, 1, 1, 2), Stack(i, 1, 4) }).ToArray());
        yield return Marked("sign",
        [
            Load(1, "r4", 0, 4), Unary("fneg", 1, 1), Call("Fadds", 1, 1, 1), Stack(0, 1, 4),
            Load(1, "r4", 4, 4), Unary("fabs", 1, 1), Call("Fmuls", 1, 1, 1), Stack(1, 1, 4)
        ]);
        // one value is rounded, one only loaded. both are stored as a single and then used as a double.
        yield return Marked("convert",
        [
            Load(1, "r4", 0, 4), Call("Fadds", 1, 1, 1), Stack(0, 1, 4), Binary("add", 1, 1, 2), Stack(1, 1, 8),
            Load(1, "r4", 4, 4), Stack(2, 1, 4), Binary("mul", 1, 1, 2), Stack(3, 1, 8),
            Load(1, "r4", 8, 8), Unary("frsp", 1, 1), Stack(4, 1, 4)
        ]);
        yield return Marked("double",
        [
            Load(1, "r4", 0, 8), Binary("sub", 1, 1, 2), Binary("mul", 1, 1, 2), Stack(0, 1, 8),
            Binary("add", 1, 1, 2), Binary("fdiv", 1, 1, 2), Unary("fneg", 1, 1), Stack(1, 1, 8),
            Move(1, 2), Binary("mul", 1, 1, 2), Unary("fabs", 1, 1), Stack(2, 1, 8)
        ]);
        yield return Marked("pair",
        [
            .. LoadPair(1, "r4", 0), Call("PsAdd", 1, 1, 1), Call("PsMul", 1, 1, 1), Call("PsMuls0", 1, 1, 1),
            Call("PsMerge01", 1, 1, 1), Call("PsMadd", 1, 1, 1, 1), Call("PsMerge10", 1, 1, 1), Call("PsMsub", 1, 1, 1, 1),
            .. StackPair(0, 1), Call("Fadds", 1, 1, 1), Stack(1, 1, 4)
        ]);
        yield return Marked("pair-fixed",
        [
            new IrAssign("r8", IrValue.Imm(Fixed)), .. LoadPair(1, "r4", 0), Call("PsAdd", 1, 1, 1), StorePair(1, R(8))
        ]) with { Leaf = false };
        // a scalar load only replaces the first lane.
        yield return Marked("pack",
        [
            .. LoadPair(1, "r4", 0), Call("PsAdd", 1, 1, 1), Load(1, "r4", 16, 8), Call("PsAdd", 1, 1, 1), .. StackPair(0, 1)
        ]);
        yield return Marked("words",
        [
            new IrBinary("f1", R(4), R(6), "fpr_words"), Stack(0, 1, 8),
            new IrBinary("r5", F(2), IrValue.Imm(0), "fpr_low_word")
        ]) with { Integer = true };
        // both registers are used again, so the move can not disappear.
        yield return Marked("move",
        [
            Load(1, "r4", 0, 4), Move(2, 1), Call("Fadds", 1, 1, 1), Call("Fmuls", 2, 2, 1), Stack(0, 2, 4), Stack(1, 1, 4)
        ]) with { Leaf = false };
    }

    private static IrInstruction Range(int index, string pointer, int length) =>
        new IrResolveGuestMemoryRange($"guest_range_{index}", IrValue.Register(pointer), 0, length, false, true);
    private static IrInstruction InRange(int index, string pointer, int offset, IrValue value, int width = 4) =>
        new IrResolvedStore($"guest_range_{index}", new IrAddress(pointer, offset), offset, value, width);

    // a stack range across the end of the address space has no single host pointer on linux, every store
    // then checks its own address. the twin keeps its pointer. f2 carries the samples, so a double
    // that waits for them needs another register. two stores of each value keep it from being a raw copy.
    private static Body StackRange(bool wrap, int wide) => new($"stack-range-{wrap}",
        [Load(1, "r4", 0, 4), Load(wide, "r4", 8, 8)],
        [
            InRange(0, "r1", 0, F(1)), InRange(0, "r1", 16, F(wide), 8),
            InRange(0, "r1", 12, F(1)), InRange(0, "r1", 24, F(wide), 8)
        ])
        {
            Setup =
            [
                .. wrap
                    ? new IrInstruction[]
                    {
                        new IrBinary("r1", R(1), IrValue.Imm(4), "and"),
                        new IrBinary("r1", R(1), IrValue.Imm(-8), "or")
                    }
                    : [],
                Range(0, "r1", 32)
            ],
            After = [Load(1, "r4", 64, 8)], Rounds = 10, Leaf = false
        };

    private static IEnumerable<Body> Transfers()
    {
        IrInstruction[] replaced = [Load(1, "r4", 64, 8)];

        // one load and one store in the whole program keep a single in guest byte order. replacing the
        // register with a double afterwards means the single is not needed for the exit either.
        foreach (bool shared in new[] { false, true })
        {
            foreach (int offset in new[] { 0, 12 })
                yield return new($"copy-{offset}-{shared}", [Load(1, "r4", 12 - offset, 4)], [Store(1, "r3", offset, 4)])
                    { After = replaced, Marked = shared, Shared = shared };
            yield return new($"copy-range-{shared}", [Load(1, "r4", 12, 4)], shared
                ? [InRange(0, "r3", 16, IrValue.Imm(0x1234)), InRange(0, "r3", 0, F(1)), InRange(0, "r3", 24, IrValue.Imm(0x5678))]
                : [InRange(0, "r3", 0, F(1))])
                { Setup = [Range(0, "r3", shared ? 32 : 4)], After = replaced };

            var other = shared ? "r3" : "r7";
            // f2 carries the samples, so it can not wait for them.
            IrInstruction[] every = new[] { 1, 3, 4, 5, 6 }.Select(i => Load(i, "r9", i * 8, 8)).ToArray();
            yield return new($"copies-{shared}",
                [Load(1, "r8", 0, 4), Load(3, "r4", 0, 4), Load(4, "r4", 12, 4), Load(5, "r4", 32, 4), Load(6, "r4", 24, 4)],
                [Store(1, "r1", 0, 4), Store(3, "r3", 0, 4), Store(4, other, 12, 4), Store(5, "r8", 16, 4), Store(6, "r1", 16, 4)])
                { Setup = [new IrAssign("r8", IrValue.Imm(Fixed))], After = every, Marked = shared, Shared = shared, Leaf = false };
        }

        // six stores of one value. a single guest store on each pointer repeats them without sharing.
        IrInstruction[] value = [Load(1, "r4", 0, 4)];
        const int run = 6;
        yield return new("run-stack", value, Rising("r1", run)) { After = replaced, Rounds = 10 };
        yield return new("run-guest", value, Rising("r3", run)) { After = replaced, Rounds = 10 };
        // the product in between keeps neighbours from becoming one pair write.
        yield return new("run-range", value, Enumerable.Range(0, run).SelectMany(i => new[]
                { InRange(0, "r3", i * 4, F(1)), new IrBinary("r6", R(6), IrValue.Imm(i + 2), "mul") }).ToArray())
            { Setup = [Range(0, "r3", run * 4)], After = replaced, Rounds = 10, Integer = true };
        yield return new("alone-guest", value, [Store(1, "r3", 0, 4), Store(1, "r7", 12, 4)]) { After = replaced };
        yield return new("alone-range", value, [InRange(0, "r3", 0, F(1)), InRange(1, "r7", 0, F(1))])
            { Setup = [Range(0, "r3", 4), Range(1, "r7", 4)], After = replaced };
    }

    // the constants of the shared range copy. a valid pointer never reaches their own checks there,
    // so each of them gets a range with a single store.
    private static Body AloneWords() => new("alone-words", [],
        [InRange(0, "r3", 16, IrValue.Imm(0x1234)), InRange(1, "r7", 24, IrValue.Imm(0x5678))])
        { Setup = [Range(0, "r3", 32), Range(1, "r7", 32)] };

    // the host address of a fixed range is always known, so a pair of its words needs no branch.
    private static IrInstruction[] FixedRange() =>
        [Spot(), new IrResolveGuestMemoryRange("guest_range_0", IrValue.Register("spot"), 0, 16, true, false)];
    private static IrInstruction WordPair(int offset) => new IrResolvedLoadPair("f1", "f2", "guest_range_0",
        new IrAddress("spot", offset), new IrAddress("spot", offset + 4), offset, 4);

    private static Body WordPairs(string name) => new(name, [],
        [
            WordPair(0), Call("Fadds", 1, 1, 2), Stack(0, 1, 4),
            WordPair(8), Call("Fmuls", 1, 1, 2), Stack(1, 1, 4)
        ]) { Setup = FixedRange(), Leaf = false };

    // the reads prove the address, so the twelve stores need no check of their own.
    // more rounds keep the single below the samples, it is stored twelve times.
    private static Body ProvenPage(bool crossing) => new($"page-proven-{crossing}",
        [
            .. Enumerable.Range(0, 12).SelectMany(i => new IrInstruction[]
                { new IrLoad("r5", new IrAddress("r3", i * 4), 4), new IrBinary("r6", R(6), R(5), "xor") }),
            Load(1, "r4", 0, 4)
        ], Rising("r3", 12))
        { Setup = PagePointer(crossing), After = [Load(1, "r4", 64, 8)], Rounds = 24, Leaf = false };

    private static IrInstruction[] Rising(string pointer, int count) =>
        Enumerable.Range(0, count).Select(i => Store(1, pointer, i * 4, 4)).ToArray();

    // f1 waits for the samples in every step. f2 carries the samples, and then the second operand.
    private static IEnumerable<Chain> Chains()
    {
        IrInstruction First(int step, int width) => Load(1, From(step), 0, width);
        IrInstruction Second(int step, int width) => Load(2, From(step), 8, width);
        Step[] Each(string[] names, Func<string, int, Step> make) => names.Select(make).ToArray();

        yield return new("single", Each(Arithmetic, (op, i) =>
            new([First(i, 4)], [Second(i, 4), Call(op, 2, 1, 2), Stack(i, 2, 4)])));
        yield return new("fused", Each(Fused, (op, i) =>
            new([First(i, 4)], [Second(i, 4), Call(op, 2, 1, 2, 1), Stack(i, 2, 4)])));
        yield return new("rounded",
        [
            .. Each(Arithmetic, (op, i) => new([First(i, 8)], [Second(i, 8), Call(op, 2, 1, 2), Stack(i, 2, 4)])),
            // only the second factor is cut to 25 bits.
            new([First(4, 8)], [Second(4, 8), Call("Fmuls", 2, 2, 1), Stack(4, 2, 4)])
        ]);
        yield return new("sign",
        [
            new([First(0, 4)], [Unary("fneg", 2, 1), Stack(0, 2, 4)]),
            new([First(1, 4)], [Unary("fabs", 2, 1), Stack(1, 2, 4)]),
            new([First(2, 4)], [Move(2, 1), Call("Fadds", 2, 2, 2), Stack(2, 2, 4), Stack(3, 1, 4)])
        ]);
        yield return new("convert",
        [
            new([First(0, 4)], [Stack(0, 1, 4), Binary("add", 2, 1, 2), Stack(1, 2, 8)]),
            new([First(1, 4), Call("Fadds", 1, 1, 1)], [Stack(2, 1, 4), Binary("mul", 2, 1, 2), Stack(3, 2, 8)]),
            new([First(2, 8)], [Unary("frsp", 2, 1), Stack(4, 2, 4)])
        ]);
        yield return new("double", Each(["sub", "mul", "add", "fdiv"], (op, i) =>
            new([First(i, 8)], [Second(i, 8), Binary(op, 2, 1, 2), Stack(i, 2, 8)])));
        yield return new("double-sign",
        [
            new([First(0, 8)], [Unary("fneg", 2, 1), Stack(0, 2, 8)]),
            new([First(1, 8)], [Unary("fabs", 2, 1), Stack(1, 2, 8)]),
            new([First(2, 8)], [Move(2, 1), Binary("add", 2, 2, 2), Stack(2, 2, 8), Stack(3, 1, 8)])
        ]);
        yield return new("pair",
        [
            .. Each(["PsAdd", "PsMul", "PsMerge01", "PsMerge10"], (op, i) =>
                new(LoadPair(1, From(i), 0), [.. LoadPair(2, From(i), 8), Call(op, 2, 1, 2), .. StackPair(i, 2)])),
            // the waiting value is the one that is spread over both lanes.
            new(LoadPair(1, From(4), 8), [.. LoadPair(2, From(4), 0), Call("PsMuls0", 2, 2, 1), .. StackPair(4, 2)])
        ]);
        yield return new("pair-fused", Each(["PsMadd", "PsMsub", "PsNmadd", "PsNmsub"], (op, i) =>
            new(LoadPair(1, From(i), 0), [.. LoadPair(2, From(i), 8), Call(op, 2, 1, 2, 1), .. StackPair(i, 2)])));
        yield return new("lanes",
        [
            new(LoadPair(1, From(0), 0), [Call("Fadds", 2, 1, 1), Stack(0, 2, 4), .. StackPair(1, 1)]),
            new(LoadPair(1, From(1), 0), [Load(1, From(1), 16, 8), Call("PsAdd", 2, 1, 1), .. StackPair(2, 2)])
        ]);
        // f1 comes from the caller and is never written, so there is room for an integer result.
        yield return new("low-word", [new([], [new IrBinary("r5", F(1), IrValue.Imm(0), "fpr_low_word")])]);
        yield return new("transfer",
        [
            new([Spot(), Load(1, "spot", 0, 4)], [Store(1, "spot", 16, 4), Store(1, Mark(0), 0, 4)]),
            new([Load(1, "spot", 8, 8)], [Store(1, "spot", 24, 8), Store(1, Mark(1), 8, 8)]),
            new(LoadPair(1, From(2), 8), [StorePair(1, IrValue.Register(Mark(2)))])
        ], OwnStores: true);
    }

    // the single waits for a store at the stack pointer and for one behind a guest pointer.
    private static Chain HeldSingle() => new("held-single",
        [new([Load(1, From(0), 0, 4)], [Store(1, "r1", 0, 4), Store(1, Mark(0), 12, 4)])], OwnStores: true);

    private static Chain HeldFixed() => new("held-fixed",
        [new([Spot(), Load(1, "spot", 8, 8)], [Load(2, From(0), 8, 8), Binary("add", 2, 1, 2), Stack(0, 2, 8)])]);

    private static Chain HeldWords() => new("held-words",
        [new([WordPair(0), Stack(0, 2, 4)], [Load(2, From(0), 8, 4), Call("Fadds", 2, 1, 2), Stack(1, 2, 4)])])
        { Setup = FixedRange(), Leaf = false };

    // the double only becomes a single when it is stored.
    private static Chain HeldNarrow() => new("held-narrow", [new([Load(1, From(0), 0, 8)], [Stack(0, 1, 4)])]);

    private static Chain HeldOrder() => new("held-order", [new([Load(1, From(0), 0, 8)], [Order()])]) { Leaf = false };

    // f1 is the result of another leaf.
    private static Chain Returned(uint leaf) => new("returned",
        [new([new IrCall("", $"func_{leaf:X8}", [])], [Load(2, From(0), 8, 8), Binary("add", 2, 1, 2), Stack(0, 2, 8)])]);

    private static string From(int step) => $"from{step}";
    private static string Mark(int step) => $"mark{step}";

    private static Exercise Waiting(Chain chain, int samples, bool shared)
    {
        var ops = new List<IrInstruction>(chain.Setup);
        void Group(int step, int first, IrInstruction[] part)
        {
            if (part.Length == 0) return;
            if (shared) ops.Add(Marker(first, Mark(step)));
            ops.AddRange(part);
            if (shared) ops.Add(Marker(first + 1, Mark(step)));
        }
        for (int step = 0; step < chain.Steps.Length; step++)
        {
            // pointers for every step keep its loads and stores below the count that becomes a range.
            if (chain.Name != "low-word")
                ops.Add(new IrBinary(From(step), R(4), IrValue.Imm(32 * step + 32), "xor"));
            if (shared || chain.OwnStores)
                ops.Add(new IrBinary(Mark(step), R(3), IrValue.Imm(128 * step + 128), "xor"));
            Group(step, 0, chain.Steps[step].Before);
            ops.AddRange(Samples(step, samples, Rounds));
            if (step > 0) ops.Add(new IrBinary("f2", F(2), IrValue.Register($"total{step - 1}"), "add"));
            ops.Add(new IrAssign($"total{step}", F(2)));
            Group(step, 2, chain.Steps[step].Work);
        }
        ops.Add(new IrAssign("f2", IrValue.Register($"total{chain.Steps.Length - 1}")));
        if (!shared && !chain.OwnStores) ops.Add(Marker(0));
        return new($"wait-{chain.Name}-{samples}-{shared}", ops.ToArray(), StateFree: chain.Leaf);
    }

    // a leaf that returns r3 and a condition has no room for a float. all samples are locals,
    // and f3 waits for them without being written.
    private static Exercise Compare(string condition, int samples)
    {
        var ops = new List<IrInstruction>();
        IrValue Sample(int i) => IrValue.Register($"sample{i}");
        for (int i = 0; i < samples; i++)
            ops.Add(new IrBinary($"sample{i}", i == 0 ? F(1) : Sample(i - 1), F(1 + (i + 1) % 2), "fdiv"));
        for (int i = 0; i < samples; i++)
            ops.Add(new IrBinary($"total{i}", i == 0 ? F(2) : IrValue.Register($"total{i - 1}"), Sample(i), "fdiv"));
        ops.Add(new IrSetCrField(0, F(3), IrValue.Register($"total{samples - 1}"), false));
        return new($"compare-{condition}-{samples}", ops.ToArray(), Condition: condition);
    }

    // the masked pointer decides whether the twelve stores cross a page.
    private static IrInstruction[] PagePointer(bool crossing) =>
    [
        new IrBinary("r3", R(3), IrValue.Imm(0x000FF000), "and"),
        new IrBinary("r3", R(3), IrValue.Imm(crossing ? 0x80600FF8 : 0x80600000), "or")
    ];

    private static Exercise Page(bool crossing) => new($"page-{crossing}",
    [
        .. PagePointer(crossing),
        Load(1, "r4", 0, 4), .. Rising("r3", 12),
        // reading back a word keeps the stores out of automatic range lowering.
        new IrLoad("r5", new IrAddress("r3", 0), 4)
    ], StateFree: false);

    // nothing in these can call the runtime, so they need no frame even without held values.
    private static Exercise BareSigns() => new("bare-signs",
    [
        Load(1, "r4", 0, 4), Move(2, 1), Unary("fneg", 1, 1), Stack(0, 1, 4), Stack(1, 2, 4),
        Load(1, "r4", 4, 4), Unary("fabs", 1, 1), Stack(2, 1, 4), Load(1, "r4", 8, 8), Load(2, "r4", 16, 8)
    ]);

    private static Exercise BareWords() => new("bare-words",
    [
        new IrBinary("r5", F(2), IrValue.Imm(0), "fpr_low_word"), new IrBinary("f1", R(4), R(3), "fpr_words")
    ]);
}

[Collection(nameof(GuestSaveRestoreThunkOverride))]
public sealed class FastgenSingleCasesTests
{
    private static string[] Lower(Plan plan)
    {
        var region = new Dictionary<uint, GuestStateFreeEmissionFacts>();
        string[] One(Plan part) =>
            Translate(new FunctionTranslator(TranslatorCppTestHarness.CreateImage((part.Address, 0x4E800020u))),
                new TranslationOptions(EnableLeafInlining: false), part, region).Select(body => body.Code).ToArray();
        // a called leaf has to be emitted first.
        foreach (var call in plan.Exercise.Ops.OfType<IrCall>().Where(op => op.Target.StartsWith("func_", StringComparison.Ordinal)))
            One(Assert.Single(FastgenSingleCases.Plans(), p => $"func_{p.Address:X8}" == call.Target));
        return One(plan);
    }

    private static Plan Find(string name) =>
        Assert.Single(FastgenSingleCases.Plans(), p => p.Exercise.Name == name);

    [Fact]
    public void PlansAreDistinctAndStayInsideTheirBand()
    {
        var plans = FastgenSingleCases.Plans().ToArray();
        Assert.Equal(plans.Length, plans.Select(p => (p.Exercise.Name, p.Live, p.Jump)).Distinct().Count());
        Assert.Equal(Enumerable.Range(0, plans.Length).Select(i =>
            FastgenSingleCases.Start + (uint)i * FastgenSingleCases.Stride), plans.Select(p => p.Address));
        Assert.All(plans, p => Assert.InRange(p.Caller, FastgenSingleCases.Start, FastgenSingleCases.Last));
        Assert.InRange(plans.Sum(p => p.StateFree ? 3 : 1), 1, FastgenSingleCases.RowBudget);
    }

    [Fact]
    public void EveryPlanTranslatesAndEveryCloneIsCalled()
    {
        foreach (var plan in FastgenSingleCases.Plans())
        {
            var bodies = Lower(plan);
            Assert.Equal(plan.StateFree ? 2 : 1, bodies.Length);
            if (plan.StateFree)
                Assert.Contains($"func_{plan.Address:X8}_statefree(", bodies[1], StringComparison.Ordinal);
        }
    }

    // a name that ends in an underscore and digits is merged with its neighbours by the ssa form.
    [Fact]
    public void LocalsStaySeparateValues()
    {
        foreach (var plan in FastgenSingleCases.Plans())
        foreach (var op in plan.Exercise.Ops)
        {
            var name = op switch
            {
                IrAssign assign => assign.Destination,
                IrBinary binary => binary.Destination,
                IrLoad load => load.Destination,
                _ => ""
            };
            Assert.DoesNotMatch(@"_\d+$", name);
        }
    }

    [Theory]
    [InlineData("single-True-held-4", "PpcFaddsSingleInline(", "PpcFsubsSingleInline(", "PpcFmulsSingleInline(", "PpcFdivsSingleInline(")]
    [InlineData("fused-False-held-3", "PpcMaddSingleInline<false, false>(", "PpcMaddSingleInline<true, true>(")]
    [InlineData("rounded-True-held-4", "PpcRoundedFaddInline(", "PpcRoundedFdivInline(", "PpcForce25BitInline(")]
    [InlineData("convert-False-held-4", "PpcWidenSingleInline(", "static_cast<double>(", "PpcForceSingleValueInline(")]
    [InlineData("double-True-early-35", "PpcFsubInline(", "PpcFdivInline(")]
    [InlineData("pair-False-held-4", "PpcMergePairInline<0, 1>(", "PpcMergePairInline<1, 0>(", "PpcGetPs0Inline(")]
    [InlineData("pack-False-plain", "PpcPackPairedInline(")]
    [InlineData("words-True-held-4", "PpcPackPairedBitsInline(", "PPC_FprLowWordInline(")]
    [InlineData("bare-words", "PpcPackPairedBitsInline(", "PPC_FprLowWordInline(")]
    [InlineData("merge-loaded-pairs", "PpcMergePairInline<1, 0>(")]
    [InlineData("merge-scalars-held-3", "PpcMergePairInline<0, 0>(")]
    [InlineData("merge-scalars-held-4", "PpcMergePairInline<0, 0>(")]
    [InlineData("copy-fixed-pair-held-3", "PPC_PsqLKnownInline<", "PPC_PsqStKnownInline<")]
    [InlineData("copy-fixed-pair-held-4", "PPC_PsqLKnownInline<", "PPC_PsqStKnownInline<")]
    [InlineData("copy-fixed-pair-late-16", "PPC_PsqLKnownInline<", "PPC_PsqStKnownInline<")]
    [InlineData("wait-single-16-False", "PpcFaddsSingleInline(", "PpcFdivsSingleInline(")]
    [InlineData("wait-rounded-35-True", "PpcRoundedFsubInline(", "PpcForce25BitInline(")]
    [InlineData("wait-convert-16-False", "PpcWidenSingleInline(", "static_cast<double>(")]
    [InlineData("wait-lanes-35-False", "PpcGetPs0Inline(", "PpcPackPairedInline(")]
    [InlineData("wait-low-word-16-True", "PPC_FprLowWordInline(")]
    [InlineData("words-True-early-35", "PpcPackPairedBitsInline(", "PPC_FprLowWordInline(")]
    [InlineData("word-pairs-True-early-35", "PpcBitCastToFloatInline(resolved_pair.first)", "PpcBitCastToFloatInline(resolved_pair.second)")]
    [InlineData("bare-word-pairs-plain", "PpcBitCastToFloatInline(resolved_pair.first)", "PpcBitCastToFloatInline(resolved_pair.second)")]
    [InlineData("wait-held-words-16-True", "PpcBitCastToFloatInline(resolved_pair.first)", "PpcFaddsSingleInline(")]
    public void ProgramsKeepTheirOperation(string name, params string[] expected)
    {
        var code = Lower(Find(name))[0];
        foreach (var text in expected) Assert.Contains(text, code, StringComparison.Ordinal);
    }

    // a call without a result counts as a use of lr, so these have one input more than their registers.
    [Fact]
    public void PairedStoresLeaveRoomForTheLinkRegister()
    {
        static bool Pairs(IrInstruction op) => op is IrCall { Destination: "" };
        var plans = FastgenSingleCases.Plans().Where(p => p.StateFree).ToArray();
        foreach (var (prefix, count) in new[] { ("wait-pair-", 8), ("wait-lanes-", 4), ("wait-transfer-", 4) })
            Assert.Equal(count, plans.Count(p => p.Exercise.Name.StartsWith(prefix, StringComparison.Ordinal) && p.Exercise.Ops.Any(Pairs)));
        foreach (var name in new[] { "pair-False-early-35", "pair-True-early-35", "pack-False-early-35", "pack-True-early-35" })
            Assert.Contains(plans, p => p.Exercise.Name == name && p.Exercise.Ops.Any(Pairs));
        foreach (var plan in plans)
        {
            var code = Lower(plan)[0];
            var symbol = $"func_{plan.Address:X8}_statefree(";
            int start = code.IndexOf(symbol, StringComparison.Ordinal) + symbol.Length;
            var inputs = code[start..code.IndexOf(')', start)].Split(", ");
            Assert.InRange(inputs.Length, 1, 6);
            Assert.Equal(plan.Exercise.Ops.Any(Pairs), inputs.Contains("uint32_t native_lr"));
        }
    }

    [Theory]
    [InlineData("early-35")]
    [InlineData("late-35")]
    public void ConstantsInASharedRangeAlsoHaveTheirOwn(string scheme)
    {
        static IrResolvedStore[] Words(Plan plan) => plan.Exercise.Ops.OfType<IrResolvedStore>()
            .Where(op => op.Source.Constant.HasValue).ToArray();
        static IrAssign[] Waiting(Plan plan) => plan.Exercise.Ops.OfType<IrAssign>().ToArray();
        var (alone, shared) = (Find($"alone-words-{scheme}"), Find($"copy-range-True-{scheme}"));
        Assert.True(alone.StateFree && shared.StateFree);
        var (own, grouped) = (Words(alone), Words(shared));
        Assert.Equal(2, own.Length);
        Assert.Equal(grouped.Select(op => (op.Source, op.RangeOffset, op.SizeBytes)),
            own.Select(op => (op.Source, op.RangeOffset, op.SizeBytes)));
        // one range shares a check, two ranges with one store each can not.
        Assert.Single(grouped.Select(op => op.Range).Distinct());
        Assert.Equal(2, own.Select(op => op.Range).Distinct().Count());
        Assert.Equal(2, alone.Exercise.Ops.OfType<IrResolveGuestMemoryRange>().Select(op => op.Base.RegisterName).Distinct().Count());
        // the same samples bring the same kind of frame.
        Assert.Equal(FastgenSingleCases.Many, Waiting(alone).Length);
        Assert.Equal(Waiting(shared), Waiting(alone));

        // both the entry and the clone write them directly.
        var code = Lower(alone)[0];
        foreach (var store in own)
            Assert.Equal(2, code.Split($"WriteResolved32({store.Range}, {store.RangeOffset}u, ").Length - 1);
    }

    [Theory]
    [InlineData("copies-False-plain", 1, 3, 4, 5, 6)]
    [InlineData("copies-True-late-35", 1, 3, 4, 5, 6)]
    [InlineData("copy-12-False-held-4", 1)]
    [InlineData("copy-range-True-late-16", 1)]
    public void CopiedSinglesHaveOneLoadOneStoreAndNoOtherUse(string name, params int[] registers)
    {
        var code = Lower(Find(name))[0];
        int clone = code.IndexOf("_statefree(", StringComparison.Ordinal);
        if (clone >= 0) code = code[..clone];
        foreach (int register in registers)
        {
            // the only other line is the declaration.
            var lines = code.Split('\n').Where(line => line.Contains($"fpr_single_{register}", StringComparison.Ordinal)).ToArray();
            Assert.Equal(3, lines.Length);
            Assert.Single(lines, line => line.Contains("FlatRead32", StringComparison.Ordinal));
            Assert.Single(lines, line => line.Contains("Float32Native", StringComparison.Ordinal));
        }
    }

    [Fact]
    public void WaitingValuesAreNotTouchedByTheSamples()
    {
        foreach (var plan in FastgenSingleCases.Plans().Where(p => p.Exercise.Name.StartsWith("wait-", StringComparison.Ordinal)))
        {
            var ops = plan.Exercise.Ops;
            int samples = plan.Exercise.Name.Contains("-16-", StringComparison.Ordinal) ? FastgenSingleCases.Few : FastgenSingleCases.Many;
            for (int step = 0; ; step++)
            {
                int first = Array.FindIndex(ops, op => op is IrAssign assign && assign.Destination == $"sample{step}x0");
                if (first < 0)
                {
                    Assert.True(step > 0);
                    break;
                }
                int total = Array.FindIndex(ops, op => op is IrAssign assign && assign.Destination == $"total{step}");
                var between = ops[first..total];
                Assert.DoesNotContain(between, op => op is IrLoad { Destination: "f1" } or IrBinary { Destination: "f1" } or IrCall);
                var saved = between.OfType<IrAssign>().Select(op => op.Destination).ToArray();
                Assert.Equal(samples, saved.Distinct().Count());
                Assert.All(saved, name => Assert.Equal(3, between.OfType<IrBinary>().Count(op => op.Right.RegisterName == name)));
            }
        }
    }

    [Fact]
    public void SharedProgramsRepeatTheWorkOfTheirTwin()
    {
        static IrInstruction[] Work(Plan plan) => plan.Exercise.Ops
            .Where(op => op is not IrStore { Address.Base: "r3", SizeBytes: 1 }).ToArray();
        static int Markers(Plan plan) => plan.Exercise.Ops.Length - Work(plan).Length;
        int pairs = 0;
        foreach (var body in new[] { "single", "fused", "rounded", "sign", "convert", "double", "pair", "pair-fixed", "pack", "words", "move" })
        foreach (var scheme in new[] { "plain", "held-1", "held-5" })
        {
            var (alone, shared) = (Find($"{body}-False-{scheme}"), Find($"{body}-True-{scheme}"));
            Assert.Equal(1, Markers(alone));
            Assert.True(Markers(shared) >= 2);
            Assert.Equal(Work(alone).Select(op => op.GetType()), Work(shared).Select(op => op.GetType()));
            pairs++;
        }
        Assert.Equal(33, pairs);
    }

    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public void PageProgramsHaveAKnownOutcome(bool crossing)
    {
        var ops = Find($"page-{crossing}").Exercise.Ops;
        long start = Assert.Single(ops.OfType<IrBinary>(), op => op.Op == "or").Right.Constant!.Value & 4095;
        var stores = ops.OfType<IrStore>().ToArray();
        Assert.Equal(Enumerable.Range(0, 12).Select(i => i * 4), stores.Select(s => s.Address.Offset));
        Assert.Equal(crossing, start + stores.Length * 4 > 4096);
    }

    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public void ProvenPagesReadEveryWordTheyStore(bool crossing)
    {
        foreach (var scheme in new[] { "early-35", "late-35" })
        {
            var plan = Find($"page-proven-{crossing}-{scheme}");
            var ops = plan.Exercise.Ops;
            long start = Assert.Single(ops.OfType<IrBinary>(), op => op.Op == "or").Right.Constant!.Value & 4095;
            var offsets = ops.OfType<IrStore>().Select(op => op.Address.Offset).ToArray();
            Assert.Equal(Enumerable.Range(0, 12).Select(i => i * 4), offsets);
            Assert.Equal(offsets, ops.OfType<IrLoad>().Where(op => op.Address.Base == "r3").Select(op => op.Address.Offset));
            Assert.Equal(crossing, start + offsets.Length * 4 > 4096);
            Assert.Equal(12, Lower(plan)[0].Split("FlatWriteAfterReadFloat32").Length - 1);
        }
    }

    // the shared program only runs its own checks with a pointer that is not valid.
    [Theory]
    [InlineData("wait-held-single-16")]
    [InlineData("wait-held-words-16")]
    [InlineData("words", "early-35")]
    [InlineData("word-pairs", "plain")]
    [InlineData("word-pairs", "early-35")]
    public void LaterSharedProgramsAlsoHaveATwin(string body, string scheme = "")
    {
        static IrInstruction[] Work(Plan plan) => plan.Exercise.Ops.Where(op => op is not IrStore { SizeBytes: 1 }).ToArray();
        var suffix = scheme.Length == 0 ? "" : "-" + scheme;
        var (alone, shared) = (Find($"{body}-False{suffix}"), Find($"{body}-True{suffix}"));
        Assert.Equal(alone.StateFree, shared.StateFree);
        // a shared program may only add guards and their pointer.
        var extra = Work(shared).Select(op => op.ToString()).Except(Work(alone).Select(op => op.ToString())).ToArray();
        Assert.All(extra, text => Assert.Contains("mark0", text, StringComparison.Ordinal));
        Assert.InRange(alone.Exercise.Ops.Length - Work(alone).Length, 0, 1);
        Assert.True(shared.Exercise.Ops.Length - Work(shared).Length >= 2);
    }

    [Fact]
    public void AReturnedDoubleWaitsForTheSamples()
    {
        var plan = Find("wait-returned-16-False");
        var leaf = Find("give-double");
        Assert.True(plan.StateFree && leaf.StateFree && leaf.Address < plan.Address);
        var code = Lower(plan)[0];
        // the entry and the clone both take the bits of the result.
        Assert.True(code.Split($" = func_{leaf.Address:X8}_statefree(").Length > 2);
        Assert.Contains("f1.raw = static_cast<uint64_t>(", code, StringComparison.Ordinal);
    }

    [Fact]
    public void LaterProgramsDoNotMoveTheEarlierOnes()
    {
        Assert.Equal(0x81029800u, Find("bare-words").Address);
        Assert.Equal(0x81029A00u, Find("alone-words-early-35").Address);
        Assert.Equal(0x81029C00u, Find("alone-words-late-35").Address);
        Assert.Equal(0x81029E00u, Find("wait-held-single-16-False").Address);
        var names = FastgenSingleCases.Plans().Select(plan => plan.Exercise.Name).ToArray();
        int last = Array.IndexOf(names, "wait-returned-16-False");
        Assert.Equal("zero-bare", names[last + 1]);
        Assert.All(names[(last + 1)..(last + 21)], name => Assert.Matches("^(zero|stack-range)-", name));
        Assert.Equal("fixed-pair-False-plain", names[last + 21]);
    }

    [Theory]
    [InlineData("zero-bare", 0)]
    [InlineData("zero-checked", 1)]
    public void ZerosAreWrittenByTheEntryAndTheClone(string name, int guards)
    {
        var plan = Find(name);
        Assert.True(plan.StateFree);
        Assert.Equal(guards, plan.Exercise.Ops.OfType<IrStore>().Count(op => op.Address.Base == "r3"));
        Assert.Equal(2, Lower(plan)[0].Split("f1.d = 0;").Length - 1);
    }

    [Theory]
    [InlineData("plain")]
    [InlineData("held-1")]
    [InlineData("held-5")]
    [InlineData("early-35")]
    [InlineData("late-16")]
    [InlineData("late-35")]
    public void WrappedStackRangesRepeatTheStoresOfTheirTwin(string scheme)
    {
        static IrResolvedStore[] Stores(Plan plan) => plan.Exercise.Ops.OfType<IrResolvedStore>().ToArray();
        var (inside, wrapped) = (Find($"stack-range-False-{scheme}"), Find($"stack-range-True-{scheme}"));
        Assert.Equal(Stores(inside), Stores(wrapped));
        Assert.Equal(new[] { 4, 8, 4, 8 }, Stores(wrapped).Select(op => op.SizeBytes));
        Assert.DoesNotContain(inside.Exercise.Ops, op => op is IrBinary { Destination: "r1" });

        // both values the mask leaves end behind the last address, and no store is split by it.
        foreach (uint start in new[] { 0xFFFFFFF8u, 0xFFFFFFFCu })
        {
            var range = Assert.Single(wrapped.Exercise.Ops.OfType<IrResolveGuestMemoryRange>());
            Assert.True(start + (ulong)range.Length > 1UL << 32);
            Assert.All(Stores(wrapped), op =>
            {
                uint at = unchecked(start + (uint)op.RangeOffset);
                Assert.True(at + (ulong)op.SizeBytes <= 1UL << 32);
            });
        }

        foreach (var plan in new[] { inside, wrapped })
        {
            var code = Lower(plan)[0];
            Assert.Contains("MemoryInline::ResolveStackRangeHost(", code, StringComparison.Ordinal);
            Assert.Equal(2, code.Split("WriteResolvedFloat32Native(").Length - 1);
            Assert.Equal(2, code.Split("WriteResolvedFloat64(").Length - 1);
        }
    }

    [Theory]
    [InlineData("fixed-pair", "plain", "PPC_PsqLKnownInline<", "PPC_PsqStKnownScalarInline<")]
    [InlineData("fixed-pair", "early-35", "PPC_PsqLKnownInline<", "PPC_PsqStKnownScalarInline<")]
    [InlineData("fixed-pair", "late-16", "PPC_PsqLKnownInline<", "PPC_PsqStKnownScalarInline<")]
    [InlineData("negate", "plain", "PpcNegPairInline(")]
    [InlineData("order", "plain", "SetCRFloat")]
    [InlineData("wait-held-narrow-16", "", "FlatWriteRamFloat32")]
    [InlineData("wait-held-order-16", "", "SetCRFloat")]
    public void GroupedWorkAlsoRunsAlone(string body, string scheme, params string[] expected)
    {
        var suffix = scheme.Length == 0 ? "" : "-" + scheme;
        var (alone, shared) = (Find($"{body}-False{suffix}"), Find($"{body}-True{suffix}"));
        static int Guards(Plan plan) => plan.Exercise.Ops.Count(op => op is IrStore { SizeBytes: 1 });
        // a late program has one guard on each side of its samples, too far apart to share a check.
        Assert.InRange(Guards(alone), 1, 2);
        Assert.True(Guards(shared) >= 2 * Guards(alone));
        foreach (var plan in new[] { alone, shared })
        {
            var code = Lower(plan)[0];
            foreach (var text in expected) Assert.Contains(text, code, StringComparison.Ordinal);
        }
    }

    [Theory]
    [InlineData(0)]
    [InlineData(35)]
    public void ABusyResultOutweighsEverySample(int samples)
    {
        var plan = Find($"busy-result-{samples}");
        var ops = plan.Exercise.Ops;
        Assert.Equal(40, ops.Count(op => op is IrBinary { Destination: "f1" }));
        Assert.Equal(samples, ops.OfType<IrAssign>().Count());
        Assert.Contains($" = func_{Find("give-double").Address:X8}_statefree(", Lower(plan)[0], StringComparison.Ordinal);
    }

    [Fact]
    public void ABareMergeReadsBothScalarInputsFromTheContext()
    {
        var code = Lower(Find("bare-merge"))[0];
        Assert.Contains("PPC_FPR f1 = ctx->fpr[1];", code, StringComparison.Ordinal);
        Assert.Contains("PPC_FPR f2 = ctx->fpr[2];", code, StringComparison.Ordinal);
        Assert.Contains("PPC_PsMerge10Inline(PPC_PsFromScalarInline(f1.d), PPC_PsFromScalarInline(f2.d))", code, StringComparison.Ordinal);
    }
}
