using Translator.Core.Analysis;
using Translator.Core.CodeGen;
using Translator.Core.Ir;
using Translator.Core.Translation;
using static Translator.Tests.FastgenPressureCorpus;

namespace Translator.Tests;

// single copies, runs, page fills and stack words in every kind of frame. a program with a shared check
// has a partner that checks each store on its own, because the copy behind a failed check never runs there.
internal static class FastgenCopyCases
{
    internal const uint First = 0x80E00000;
    internal const uint Step = 0x200;
    internal const int RowBudget = 1700;
    internal const int FillCount = 12;
    private const uint Fixed = 0x80502000;
    private const string Range = "guest_range_0";
    private const int Samples = 14;

    private enum Placement { Early, Middle, Late }
    private sealed record Scheme(string Name, Placement Placement, int Held, int Rounds = 1, bool Leaf = false,
        bool Full = false, bool Jump = false);
    private sealed record Form(string Name, int Width, bool Float = false, bool Constant = false);
    private sealed record Target(string Name, string Register, int Offset);

    // late pressure sits between load and rest. inputs get a second use where a saved register has to pay off.
    private sealed record Body(string Name, IrInstruction[] Setup, IrInstruction[] Load, IrInstruction[] Rest,
        string[] Inputs, bool Wide = false);

    private static readonly Form Word = new("i32", 4);
    private static readonly Form Single = new("f32", 4, Float: true);
    private static readonly Form[] Constants =
        [new("c8", 1, Constant: true), new("c16", 2, Constant: true), new("c32", 4, Constant: true)];
    private static readonly Form[] StackWrites =
        [.. Constants, new("i8", 1), new("i16", 2), Word, Single, new("f64", 8, Float: true)];

    private static readonly Target[] Guest = [new("guest-0", "r3", 0), new("guest-12", "r3", 12)];
    private static readonly Target[] Stack = [new("stack-0", "r1", 0), new("stack-16", "r1", 16)];
    private static readonly Target FixedWord = new("fixed", "r8", 16);
    private static readonly Target Host = new("host", Range, 0);

    private static readonly Scheme Plain = new("plain", Placement.Middle, 0, Leaf: true);
    private static readonly Scheme[] Frames =
    [
        new("early-14", Placement.Early, 14, Leaf: true), new("early-30", Placement.Early, 30),
        new("late-14", Placement.Late, 14, Leaf: true), new("late-30", Placement.Late, 30)
    ];
    // a pointer with many uses only loses its register when it is live for much longer.
    private static readonly Scheme[] LongFrames =
    [
        new("early-14", Placement.Early, 14), new("early-30", Placement.Early, 30),
        new("long-14", Placement.Late, 14, Rounds: 8), new("long-30", Placement.Late, 30, Rounds: 6)
    ];

    // the translator reads _n at the end of a name as a version, so the values of the schemes above share one variable.
    // these keep every value apart and really run out of registers.
    private static readonly Scheme FullEarly = new("full-early-14", Placement.Early, 14, Full: true);
    private static readonly Scheme FullEarlyLarge = new("full-early-30", Placement.Early, 30, Full: true);
    private static readonly Scheme FullLate = new("full-late-14", Placement.Late, 14, Full: true);
    private static readonly Scheme FullLateLarge = new("full-late-30", Placement.Late, 30, Full: true);
    private static readonly Scheme FullLong = new("full-long-14", Placement.Late, 14, Rounds: 8, Full: true);
    private static readonly Scheme FullLongLarge = new("full-long-30", Placement.Late, 30, Rounds: 6, Full: true);

    private static IrValue R(int index) => IrValue.Register($"r{index}");
    private static IrValue F(int index) => IrValue.Register($"f{index}");
    private static IrStore Store(string register, int offset, IrValue value, int width) => new(new(register, offset), value, width);
    private static IrStore Guard(string register, int offset) => Store(register, offset, IrValue.Imm(1), 1);
    private static IrBinary Mix(IrValue value) => new("r6", R(6), value, "xor");

    internal static IEnumerable<Plan> Plans()
    {
        uint pc = First;
        foreach (var exercise in Exercises())
        {
            yield return new Plan(pc, exercise, 0, false);
            pc += Step;
        }
        foreach (var (body, scheme) in Full())
        {
            yield return new Plan(pc, Build(body, scheme), 0, scheme.Jump);
            pc += Step;
        }
    }

    private static IEnumerable<(Body Body, Scheme Scheme)> Full()
    {
        Scheme[] late = [FullLate, FullLateLarge], early = [FullEarly, FullEarlyLarge];
        var guestForms = Constants.Append(Word).Append(Single).ToArray();

        // a store with its own check for every one that only runs behind a shared check below.
        foreach (var form in guestForms)
        foreach (var target in Guest)
        foreach (var scheme in early.Concat(late))
            yield return (Transfer(form, target, shared: false, copy: false), scheme);

        foreach (bool proven in new[] { false, true })
        foreach (var form in guestForms)
        foreach (bool crossing in new[] { false, true })
        foreach (var scheme in early.Append(FullLong).Append(FullLongLarge))
            yield return (Fill(form, proven, crossing), scheme);

        yield return (ProvenWords(), FullEarly);
        foreach (bool crossing in new[] { false, true })
            yield return (GuardedFill(crossing), FullEarly);

        foreach (bool shared in new[] { false, true })
        foreach (var scheme in late)
        {
            yield return (Transfer(Word, Guest[0], shared, copy: true), scheme);
            yield return (Transfer(Word, FixedWord, shared, copy: false), scheme);
        }
        foreach (bool shared in new[] { false, true })
        foreach (var target in new[] { Stack[0], Guest[1] })
            yield return (Transfer(Single, target, shared, copy: false), FullLate with { Name = "full-late-14-leaf", Leaf = true });

        foreach (var target in new[] { Guest[0], Stack[1] })
        foreach (var scheme in new[] { FullEarly, FullLate, FullLong })
            yield return (Run(Word, target), scheme);
        var jump = FullEarly with { Name = "full-early-14-jump", Jump = true };
        yield return (Run(Word, Guest[0]), jump);
        foreach (var target in Guest)
            yield return (Transfer(Word, target, shared: false, copy: false), jump);

        foreach (var scheme in late)
            yield return (Burst(), scheme with { Leaf = true });

        foreach (bool wrap in new[] { false, true })
        {
            foreach (bool shared in new[] { false, true })
            foreach (var scheme in late)
                yield return (FixedSpan(wrap, shared), scheme);
            foreach (int offset in new[] { 0, 16 })
            {
                foreach (var scheme in late)
                {
                    yield return (LoadWords(2, offset, wrap), scheme);
                    yield return (LoadWords(4, offset, wrap), scheme);
                    yield return (SaveUntouched(offset, wrap), scheme);
                }
                foreach (var scheme in early)
                {
                    yield return (SaveUsed(offset, wrap), scheme);
                    yield return (LoadUsed(offset, wrap), scheme);
                }
            }
        }

        foreach (bool shared in new[] { false, true })
        foreach (var scheme in Counts(2, 7))
            yield return (GuardedPair(shared), scheme with { Name = "full-" + scheme.Name, Leaf = false, Full = true });

        // linux refuses a stack span around zero and then leaves each write to the runtime.
        // the accepted twin runs the other side of the same code.
        foreach (bool wrap in new[] { false, true })
        {
            foreach (var form in StackWrites)
            foreach (var scheme in Counts(2, 6))
                yield return (StackWrite(form, wrap), scheme with { Name = "full-" + scheme.Name, Leaf = false, Full = true });
            foreach (var form in StackWrites.Where(f => f.Constant || f.Float))
            foreach (var scheme in early.Concat(late))
                yield return (StackWrite(form, wrap), scheme);
            yield return (StackWrite(Constants[2], wrap), FullLate with { Name = "full-late-14-leaf", Leaf = true });
        }

        // two words at -8 end right at the top and are still accepted. these repeat them in the same frames, one word higher.
        foreach (var scheme in Frames.Concat(late))
            yield return (Crossing(LoadWords(2, 0, wrap: true)), scheme with { Leaf = false });

        // the same stack writes in a clone. both sides of each range again.
        static Scheme Clone(Scheme scheme) => scheme with { Name = scheme.Name + "-leaf", Leaf = true };
        static IEnumerable<Scheme> Sweep(int from, int to, bool leaf = false) =>
            Counts(from, to).Select(s => s with { Name = "full-" + s.Name, Leaf = leaf, Full = true });
        var small = Clone(FullEarly);
        foreach (bool wrap in new[] { false, true })
        {
            foreach (var form in new[] { Constants[0], Constants[1], Single })
                yield return (StackLeaf(form, wrap), small);
            yield return (StackLeaf(Single, wrap), Clone(FullLate));
            foreach (var scheme in Sweep(1, 4, leaf: true))
                yield return (StackPair(wrap), scheme);
            foreach (int offset in new[] { 0, 16 })
            foreach (bool fresh in new[] { true, false })
                yield return (StackPairLoad(offset, wrap, fresh), FullEarly with { Name = "full-early-1", Held = 1 });
        }

        foreach (bool shared in new[] { false, true })
        foreach (var scheme in Sweep(4, 7))
            yield return (Transfer(Constants[2], FixedWord, shared, copy: false), scheme);

        foreach (var form in new[] { Constants[1], Constants[2] })
        {
            foreach (var target in Guest)
                yield return (Transfer(form, target, shared: false, copy: false), small);
            foreach (bool crossing in new[] { false, true })
                yield return (Fill(form, proven: false, crossing), small);
        }
        foreach (bool crossing in new[] { false, true })
        foreach (var scheme in Sweep(4, 7))
            yield return (Fill(Single, proven: false, crossing), scheme);

        foreach (var (name, start) in HostStarts)
        {
            foreach (var scheme in Sweep(3, 6, leaf: true).Append(FullEarlyLarge))
                yield return (HostFill(Constants[2], name, start), scheme);
            yield return (HostFill(Constants[0], name, start), FullLongLarge);
        }

        // a single byte takes the direct path even when the range permits a full fill.
        foreach (var (name, start) in HostStarts)
        {
            var fill = HostFill(Constants[0], name, start);
            yield return (fill with { Name = $"host-byte-{name}", Rest = [fill.Rest[0]] }, FullLongLarge);
        }
    }

    private static IEnumerable<Exercise> Exercises()
    {
        foreach (bool shared in new[] { false, true })
        {
            foreach (var target in new[] { Guest[0], Guest[1], Stack[0], Stack[1], FixedWord, Host })
            {
                foreach (var scheme in Frames.Append(Plain).Concat(Counts(2, 6)))
                    yield return Build(Transfer(Single, target, shared, copy: true), scheme);
                // the separate stores also stand in for the ones of a run.
                var value = Transfer(Single, target, shared, copy: false);
                foreach (var scheme in !shared && (target == Host || Guest.Contains(target)) ? Frames.Concat(Counts(2, 6)) : Frames)
                    yield return Build(value, scheme);
            }
            foreach (var scheme in Frames)
                yield return Build(Transfer(Word, Guest[0], shared, copy: true), scheme);
            foreach (bool copy in new[] { false, true })
            foreach (var scheme in Frames.Where(s => s.Placement == Placement.Late))
                yield return Build(Transfer(Single, FixedWord, shared, copy, wide: true), scheme);
            foreach (var scheme in Frames)
                yield return Build(Product(shared), scheme);
        }

        foreach (var target in Guest.Append(Host))
        {
            foreach (var scheme in Frames)
                yield return Build(Transfer(Word, target, shared: false, copy: false), scheme);
            if (target == Host) continue;
            foreach (var form in Constants)
            foreach (var scheme in Frames)
                yield return Build(Transfer(form, target, shared: false, copy: false), scheme with { Leaf = false });
        }

        foreach (var body in new[] { Run(Single, Guest[0]), Run(Single, Stack[0]), Run(Single, Stack[1]), Run(Single, Host),
                     Run(Word, Guest[0]), Run(Word, Stack[1]), Run(Word, Host) })
        foreach (var scheme in Frames.Append(Plain).Concat(Counts(2, 6)))
            yield return Build(body, scheme);

        foreach (bool proven in new[] { false, true })
        foreach (var form in Constants.Append(Word).Append(Single))
        foreach (bool crossing in new[] { false, true })
        foreach (var scheme in proven ? LongFrames.Concat(Counts(3, 6)) : LongFrames)
            yield return Build(Fill(form, proven, crossing), scheme with { Leaf = false });

        foreach (bool wrap in new[] { false, true })
        {
            foreach (int offset in new[] { 0, 16 })
            {
                foreach (int count in new[] { 4, 8 })
                foreach (var scheme in LongFrames.Where(s => s.Placement == Placement.Early))
                    yield return Build(SaveWords(count, offset, wrap), scheme);
                foreach (int count in new[] { 2, 4, 8 })
                foreach (var scheme in Frames)
                    yield return Build(LoadWords(count, offset, wrap), scheme with { Leaf = false });
                foreach (bool shared in new[] { false, true })
                foreach (var scheme in LongFrames)
                    yield return Build(Span(offset, wrap, shared), scheme);
            }
            foreach (var (width, constant) in new[] { (4, false), (2, false), (2, true) })
            foreach (var scheme in Counts(2, 9))
                yield return Build(Pair(width, constant, wrap), scheme);
        }

        foreach (var scheme in Frames.Append(Plain))
            yield return Build(Burst(), scheme with { Leaf = true });
    }

    // without a frame the number of saved registers has to be odd, so neighbouring counts are tried.
    private static IEnumerable<Scheme> Counts(int from, int to) =>
        Enumerable.Range(from, to - from + 1).Select(n => new Scheme($"middle-{n}", Placement.Middle, n, Leaf: true));

    private static Exercise Build(Body body, Scheme scheme)
    {
        var define = Define(scheme, 0);
        var reduce = Reduce(scheme, 0);
        var pressure = Enumerable.Range(0, scheme.Rounds)
            .SelectMany(round => Define(scheme, round).Concat(Reduce(scheme, round))).ToArray();
        if (body.Wide)
        {
            var (load, sum) = FloatPressure();
            pressure = [.. load, .. pressure, .. sum];
        }
        IrInstruction[] ops = scheme.Placement switch
        {
            Placement.Early => [.. body.Setup, .. body.Load, .. body.Rest, .. pressure],
            Placement.Middle => [.. body.Setup, .. define, .. body.Load,
                .. scheme.Held == 0 ? [] : body.Inputs.Select(name => Mix(IrValue.Register(name))), .. body.Rest, .. reduce],
            _ => [.. body.Setup, .. body.Load, .. pressure, .. body.Rest]
        };
        // the float samples write a second fpr, which a leaf cannot return next to the others.
        return new($"{body.Name}-{scheme.Name}", ops, StateFree: scheme.Leaf && !body.Wide);
    }

    private static string Held(Scheme scheme, int round, int i) =>
        scheme.Full ? $"live{round * scheme.Held + i}" : $"held{round}_{i}";

    private static IEnumerable<IrInstruction> Define(Scheme scheme, int round) => Enumerable.Range(0, scheme.Held).Select(i =>
        new IrBinary(Held(scheme, round, i), R(6), IrValue.Imm(3 + 2 * (round * scheme.Held + i)), "mul"));

    private static IEnumerable<IrInstruction> Reduce(Scheme scheme, int round) => Enumerable.Range(0, scheme.Held).SelectMany(i =>
    {
        var held = IrValue.Register(Held(scheme, round, i));
        return new IrInstruction[] { Mix(held), new IrBinary("r6", R(6), held, "add") };
    });

    // two pointers with seven loads each stay below the count where loads become a range.
    private static (IrInstruction[] Load, IrInstruction[] Sum) FloatPressure() => (
        Enumerable.Range(0, Samples).SelectMany(i => new IrInstruction[]
        {
            new IrLoad("f1", new(i < Samples / 2 ? "r10" : "r11", i % (Samples / 2) * 8), 8),
            new IrAssign($"wide{i}", F(1))
        }).ToArray(),
        Enumerable.Range(0, Samples * 2).Select(i =>
            (IrInstruction)new IrBinary("f1", F(1), IrValue.Register($"wide{i % Samples}"), "add")).ToArray());

    // a copy is loaded once and stored once, and nothing sees the value afterwards. a value stays live.
    private static Body Transfer(Form form, Target target, bool shared, bool copy, bool wide = false)
    {
        string register = form.Float ? wide ? "f3" : "f1" : "r5";
        var value = form.Constant ? IrValue.Imm(form.Width == 1 ? 0x5A : 0x1234) : IrValue.Register(register);
        bool host = target == Host, fixedWord = target == FixedWord;
        bool loaded = copy || form.Float;
        bool stack = Stack.Contains(target);
        // r1 takes an input of its own, and a clone has six. there the source also carries the second guard.
        string other = shared ? "r3" : stack ? "r4" : "r7";

        var setup = new List<IrInstruction>();
        if (fixedWord) setup.Add(new IrAssign("r8", IrValue.Imm(Fixed)));
        // using the incoming value first separates it from the loaded one.
        if (copy && !form.Float) setup.Add(Mix(value));
        IrInstruction[] read = loaded ? [new IrLoad(register, new(fixedWord ? "r8" : "r4", fixedWord ? 0 : target.Offset), form.Width)] : [];

        IrInstruction[] resolve = !host ? [] : shared
            ? [new IrResolveGuestMemoryRange(Range, R(3), 0, 32, false, true)]
            : [new IrResolveGuestMemoryRange(Range, R(3), 0, form.Width, false, true),
               new IrResolveGuestMemoryRange("guest_range_1", R(7), 24, 1, false, true)];
        IrInstruction write = host
            ? new IrResolvedStore(Range, new("r3", 0), 0, value, form.Width)
            : Store(target.Register, target.Offset, value, form.Width);
        // stack and fixed stores have no check of their own, they only run inside one.
        bool inside = fixedWord || stack;
        IrInstruction before = host
            ? shared
                ? new IrResolvedStore(Range, new("r3", 24), 24, IrValue.Imm(1), 1)
                : new IrResolvedStore("guest_range_1", new("r7", 24), 0, IrValue.Imm(1), 1)
            : Guard(inside ? "r3" : other, 96);
        IrInstruction[] after = inside ? [Guard(other, 104)] : [];
        IrInstruction[] end = !copy ? [] : [new IrAssign(register, form.Float ? F(2) : IrValue.Imm(0))];

        string[] inputs = [.. loaded && !fixedWord ? new[] { "r4" } : [], "r3", .. shared || stack ? Array.Empty<string>() : ["r7"]];
        return new($"{(copy ? "copy" : "value")}-{form.Name}-{target.Name}-{(shared ? "shared" : "own")}{(wide ? "-wide" : "")}",
            setup.ToArray(),
            wide ? [before, .. read, .. after] : resolve,
            wide ? [before, write, .. after, .. end] : [before, .. read, write, .. after, .. end],
            inputs, wide);
    }

    // the upper half of a product is narrowed between the guards and stays live through the pressure.
    private static Body Product(bool shared) => new($"product-{(shared ? "shared" : "own")}", [],
        [Guard("r3", 96), new IrBinary("r5", R(4), R(6), "mulhwu"), Guard(shared ? "r3" : "r7", 104)], [Mix(R(5))], []);

    // four rising stores of one value are a run, below the count that checks for a page.
    private static Body Run(Form form, Target target)
    {
        var value = form.Float ? F(1) : R(5);
        bool host = target == Host;
        var rest = new List<IrInstruction>();
        if (form.Float) rest.Add(new IrLoad("f1", new("r4", 0), 4));
        if (host) rest.Add(new IrResolveGuestMemoryRange(Range, R(3), 0, 16, false, true));
        for (int i = 0; i < 4; i++)
        {
            // the live product keeps neighbours from becoming one pair write.
            if (host && i != 0) rest.Add(new IrBinary("r6", R(6), IrValue.Imm(i + 2), "mul"));
            rest.Add(host
                ? new IrResolvedStore(Range, new("r3", i * 4), i * 4, value, 4)
                : Store(target.Register, target.Offset + i * 4, value, 4));
        }
        string[] inputs = [target.Register == "r1" ? "r1" : "r3", form.Float ? "r4" : "r5"];
        return new($"run-{form.Name}-{target.Name}", [], [], rest.ToArray(), inputs);
    }

    // the pointer is masked, so a program always stays in its page or always leaves it.
    // reading every element first proves the stores, reading one back only keeps them out of a resolved range.
    private static Body Fill(Form form, bool proven, bool crossing)
    {
        var value = form.Constant ? IrValue.Imm(0x01234567) : form.Float ? F(1) : R(4);
        var load = new List<IrInstruction>();
        if (form.Float) load.Add(new IrLoad("f1", new("r4", 0), 4));
        if (proven)
            for (int i = 0; i < FillCount; i++)
            {
                load.Add(new IrLoad("r5", new("r3", i * form.Width), form.Width));
                load.Add(Mix(R(5)));
            }
        var rest = Enumerable.Range(0, FillCount)
            .Select(i => (IrInstruction)Store("r3", i * form.Width, value, form.Width)).ToList();
        if (!proven) rest.Add(new IrLoad("r5", new("r3", 0), form.Width));
        return new($"fill-{form.Name}-{(proven ? "proven" : "checked")}-{(crossing ? "crossing" : "inside")}",
        [
            new IrBinary("r3", R(3), IrValue.Imm(0x000FF000), "and"),
            new IrBinary("r3", R(3), IrValue.Imm(crossing ? 0x80600FF8 : 0x80600000), "or")
        ], load.ToArray(), rest.ToArray(), []);
    }

    // a proven fill between two guards runs in the copy behind a shared check.
    private static Body GuardedFill(bool crossing)
    {
        var fill = Fill(Word, proven: true, crossing);
        return fill with { Name = "guarded-" + fill.Name, Rest = [Guard("r7", 96), .. fill.Rest, Guard("r7", 104)] };
    }

    // the same stores without a neighbour, as they run when that check fails.
    private static Body ProvenWords() => new("proven-words", [],
        [new IrLoad("r5", new("r3", 0), 4), Mix(R(5)), new IrLoad("r5", new("r3", 12), 4), Mix(R(5))],
        [Store("r3", 0, R(4), 4), Store("r3", 12, R(4), 4)], []);

    // a span around zero is refused, but its words are still aligned. the caller gets its stack back.
    private static (IrInstruction[] Before, IrInstruction[] After) StackBase(bool wrap) => !wrap ? ([], []) : (
    [
        new IrAssign("saved_stack", R(1)),
        new IrBinary("r1", R(1), IrValue.Imm(4), "and"),
        new IrBinary("r1", R(1), IrValue.Imm(-8), "or")
    ], [new IrAssign("r1", IrValue.Register("saved_stack"))]);

    private static IEnumerable<int> Saved(int count) => Enumerable.Range(32 - count, count);

    // computed values cannot move straight out of the context. they end here, so eight of them fit in registers.
    private static Body SaveWords(int count, int offset, bool wrap)
    {
        var (before, after) = StackBase(wrap);
        var ops = new List<IrInstruction>
            { new IrAssign("r8", IrValue.Imm(Fixed)), new IrAssign("r9", IrValue.Imm(Fixed + 0x100)) };
        foreach (int i in Enumerable.Range(0, count))
            ops.Add(new IrLoad($"r{32 - count + i}", new(i % 2 == 0 ? "r8" : "r9", i * 12), 4));
        ops.AddRange(before);
        ops.Add(new IrResolveGuestMemoryRange(Range, R(1), 0, offset + count * 4, false, true));
        for (int i = 0; i < count; i += 2)
        {
            int at = offset + i * 4;
            ops.Add(new IrResolvedStorePair(Range, new("r1", at), new("r1", at + 4), at,
                R(32 - count + i), R(33 - count + i), 4));
        }
        ops.AddRange(after);
        ops.AddRange(Saved(count).Select(r => new IrAssign($"r{r}", IrValue.Imm(0))));
        ops.Add(new IrLoad("r6", new("r8", 200), 4));
        return new($"save-words-{count}-{offset}-{wrap}", [], [], ops.ToArray(), []);
    }

    private static Body LoadWords(int count, int offset, bool wrap)
    {
        var (before, after) = StackBase(wrap);
        var load = new List<IrInstruction>(before)
            { new IrResolveGuestMemoryRange(Range, R(1), 0, offset + count * 4, true, false) };
        for (int i = 0; i < count; i += 2)
        {
            int at = offset + i * 4;
            load.Add(new IrResolvedLoadPair($"r{32 - count + i}", $"r{33 - count + i}", Range,
                new("r1", at), new("r1", at + 4), at, 4));
        }
        load.AddRange(after);
        IrInstruction[] rest = [.. Saved(count).Select(r => Mix(R(r))),
            .. Saved(count).Select(r => new IrAssign($"r{r}", IrValue.Imm(0)))];
        return new($"load-words-{count}-{offset}-{wrap}", [], load.ToArray(), rest, []);
    }

    private static Body Crossing(Body words) => words with
    {
        Name = words.Name.Replace("-True", "-crossing", StringComparison.Ordinal),
        Load = words.Load.Select(op => op is IrBinary { Destination: "r1", Op: "or" } start
            ? start with { Right = IrValue.Imm(-4) } : op).ToArray()
    };

    private static IrInstruction[] FixedBases() =>
        [new IrAssign("r8", IrValue.Imm(Fixed)), new IrAssign("r9", IrValue.Imm(Fixed + 0x100))];
    private static IrAddress FixedAt(int i, int start) => new(i % 2 == 0 ? "r8" : "r9", start + i * 12);

    // a saved register needs three uses, so every word is also stored at a fixed address.
    private static Body SaveUsed(int offset, bool wrap)
    {
        var words = SaveWords(8, offset, wrap);
        int first = Array.FindLastIndex(words.Rest, op => op is IrLoad { Destination: not "r6" }) + 1;
        return words with
        {
            Name = $"save-used-8-{offset}-{wrap}",
            Rest = [.. words.Rest[..first], .. Enumerable.Range(0, 8).Select(i => new IrStore(FixedAt(i, 0x400), R(24 + i), 4)), .. words.Rest[first..]]
        };
    }

    // the accumulator starts after the load, which leaves registers for all eight words.
    private static Body LoadUsed(int offset, bool wrap) => LoadWords(8, offset, wrap) with
    {
        Name = $"load-used-8-{offset}-{wrap}",
        Setup = FixedBases(),
        Rest =
        [
            new IrAssign("r6", R(24)), .. Saved(8).Skip(1).Select(r => Mix(R(r))),
            .. Enumerable.Range(0, 8).Select(i => new IrStore(FixedAt(i, 0x400), R(24 + i), 4)),
            .. Saved(8).Select(r => new IrAssign($"r{r}", IrValue.Imm(0)))
        ]
    };

    // untouched registers move straight out of the context. only the resolved pointer waits through the pressure.
    private static Body SaveUntouched(int offset, bool wrap)
    {
        var (before, after) = StackBase(wrap);
        return new($"save-untouched-4-{offset}-{wrap}", before,
            [new IrResolveGuestMemoryRange(Range, R(1), 0, offset + 16, false, true)],
            [
                new IrResolvedStorePair(Range, new("r1", offset), new("r1", offset + 4), offset, R(28), R(29), 4),
                new IrResolvedStorePair(Range, new("r1", offset + 8), new("r1", offset + 12), offset + 8, R(30), R(31), 4),
                .. after
            ], []);
    }

    private static Body GuardedPair(bool shared) => new($"guarded-pair-{(shared ? "shared" : "own")}", [], [],
    [
        Guard("r3", 96),
        new IrResolveGuestMemoryRange(Range, R(1), 0, 24, false, true),
        new IrResolvedStorePair(Range, new("r1", 16), new("r1", 20), 16, R(4), R(5), 4),
        Guard(shared ? "r3" : "r7", 104)
    ], ["r3", "r4", "r5", .. shared ? Array.Empty<string>() : ["r7"]]);

    // the pointer is used again after the pressure, so it is spilled right where it is resolved.
    private static Body FixedSpan(bool wrap, bool shared)
    {
        IrInstruction Write(int at, IrValue value) => new IrResolvedStore(Range, new("r4", at), at, value, 4);
        return new($"fixed-span-{wrap}-{(shared ? "shared" : "own")}", [new IrAssign("r4", IrValue.Imm(wrap ? -8L : Fixed))],
            [new IrResolveGuestMemoryRange(Range, R(4), 0, 16, false, true), Write(0, R(3)),
                .. shared ? new[] { Write(12, R(3)) } : []],
            [Write(4, R(5))], []);
    }

    // the extra uses of both stack pointers make them worth a saved register, so small counts need no frame.
    private static Body StackWrite(Form form, bool wrap)
    {
        var value = form.Constant ? IrValue.Imm(form.Width == 1 ? 0x5A : 0x1234) : form.Float ? F(1) : R(5);
        return new($"stack-write-{form.Name}-{wrap}",
        [
            new IrAssign("saved_stack", R(1)),
            new IrBinary("r1", R(1), IrValue.Imm(8), "and"),
            new IrBinary("r1", R(1), IrValue.Imm(wrap ? -16L : Fixed), "or")
        ],
        [
            .. form.Float ? new IrInstruction[] { new IrLoad("f1", new("r4", 0), form.Width) } : [],
            new IrResolveGuestMemoryRange(Range, R(1), 0, 32, false, true)
        ],
        [
            new IrResolvedStore(Range, new("r1", 0), 0, value, form.Width), Mix(R(1)),
            new IrAssign("r1", IrValue.Register("saved_stack")), Mix(IrValue.Register("saved_stack"))
        ], form.Constant ? [] : [form.Float ? "r4" : "r5"]);
    }

    private static Body StackLeaf(Form form, bool wrap) =>
        StackWrite(form, wrap) with { Name = $"stack-leaf-{form.Name}-{wrap}" };

    private static Body StackPair(bool wrap)
    {
        var body = StackWrite(Word, wrap);
        return body with
        {
            Name = $"stack-pair-{wrap}",
            Load = [new IrResolveGuestMemoryRange(Range, R(1), 0, 24, false, true)],
            Rest = [new IrResolvedStorePair(Range, new("r1", 16), new("r1", 20), 16, R(4), R(5), 4), .. body.Rest[1..]],
            Inputs = ["r4", "r5"]
        };
    }

    // without a pointer both words come from calls, and whatever is live there needs a saved register.
    // a fresh sum is one less of them, so one of the two has an odd number.
    private static Body StackPairLoad(int offset, bool wrap, bool fresh) => new($"stack-pair-load-{offset}-{fresh}-{wrap}",
    [
        new IrAssign("saved_stack", R(1)),
        new IrBinary("r1", R(3), IrValue.Imm(4), "and"),
        new IrBinary("r1", R(1), IrValue.Imm(wrap ? -4L : Fixed), "or")
    ],
    [
        new IrResolveGuestMemoryRange(Range, R(1), 0, offset + 8, true, false),
        new IrResolvedLoadPair("r30", "r31", Range, new("r1", offset), new("r1", offset + 4), offset, 4)
    ],
    [
        new IrBinary("r6", fresh ? R(31) : R(6), R(30), "add"), .. fresh ? [] : new IrInstruction[] { Mix(R(31)) },
        Mix(R(30)), Mix(R(1)), new IrAssign("r1", IrValue.Register("saved_stack")), Mix(IrValue.Register("saved_stack")),
        new IrAssign("r30", IrValue.Imm(0)), new IrAssign("r31", IrValue.Imm(0))
    ], []);

    private static readonly (string Name, long Start)[] HostStarts =
        [("inside", 0x80600000), ("crossing", 0x80600FF8), ("refused", -8)];

    // the products between the words keep them from becoming pairs.
    private static Body HostFill(Form form, string name, long start) => new($"host-fill-{form.Name}-{name}",
    [
        new IrBinary("r3", R(3), IrValue.Imm(0x000FF000), "and"),
        new IrBinary("r3", R(3), IrValue.Imm(start), "or")
    ],
    [new IrResolveGuestMemoryRange(Range, R(3), 0, FillCount * form.Width, false, true)],
    Enumerable.Range(0, FillCount).SelectMany(i => new IrInstruction[]
    {
        new IrResolvedStore(Range, new("r3", i * form.Width), i * form.Width, IrValue.Imm(0x5A), form.Width),
        new IrBinary("r6", R(6), IrValue.Imm(i + 2), "mul")
    }).ToArray(), []);

    private static IrInstruction[] HostBase(int start, bool wrap) =>
    [
        new IrBinary("r4", R(4), IrValue.Imm(4), "and"),
        new IrBinary("r4", R(4), IrValue.Imm((wrap ? -8L : Fixed) - start), "or")
    ];

    // resolved after the pressure, so the guest pointer is the one that can spill.
    private static Body Span(int start, bool wrap, bool shared)
    {
        IrInstruction Write(int at, IrValue value) => new IrResolvedStore(Range, new("r4", start + at), at, value, 4);
        return new($"span-{start}-{wrap}-{(shared ? "shared" : "own")}", HostBase(start, wrap), [],
            [new IrResolveGuestMemoryRange(Range, R(4), start, 16, false, true), Write(0, R(3)),
                .. shared ? new[] { Write(12, R(5)) } : []], []);
    }

    private static Body Pair(int width, bool constant, bool wrap)
    {
        var (first, second) = constant ? (IrValue.Imm(0), IrValue.Imm(0)) : (R(3), R(5));
        return new($"pair-{width}-{constant}-{wrap}", HostBase(0, wrap), [],
        [
            new IrResolveGuestMemoryRange(Range, R(4), 0, 16, false, true),
            new IrResolvedStorePair(Range, new("r4", 0), new("r4", width), 0, first, second, width)
        ], constant ? [] : ["r3", "r5"]);
    }

    // neighbouring writes to the graphics fifo are collected in a local array.
    private static Body Burst() => new("burst", [], [new IrLoad("r5", new("r4", 12), 4)],
    [
        new IrAssign("r8", IrValue.Imm(0xCC008000)),
        Store("r8", 0, R(5), 4), Store("r8", 0, R(3), 1), Store("r8", 0, R(4), 4), Store("r8", 0, R(3), 4), Store("r8", 0, R(5), 2)
    ], []);
}

[Collection(nameof(GuestSaveRestoreThunkOverride))]
public sealed class FastgenCopyCasesTests
{
    private const int EarlierPlans = 582;

    private static Exercise Find(string name) =>
        FastgenCopyCases.Plans().Single(p => p.Exercise.Name == name).Exercise;

    private static (uint Address, string Code)[] Bodies(FunctionTranslator translator, Plan plan) =>
        Translate(translator, new TranslationOptions(EnableLeafInlining: false), plan).ToArray();

    private static FunctionTranslator Translator() =>
        new(TranslatorCppTestHarness.CreateImage((FastgenCopyCases.First, 0x4E800020u)));

    private static string Code(FunctionTranslator translator, string name) =>
        Bodies(translator, FastgenCopyCases.Plans().Single(p => p.Exercise.Name == name))[0].Code;

    [Fact]
    public void PlansStayInsideTheirAddressesAndBudget()
    {
        var plans = FastgenCopyCases.Plans().ToArray();
        Assert.Equal(plans.Length, plans.Select(p => p.Exercise.Name).Distinct().Count());
        Assert.Equal(Enumerable.Range(0, plans.Length).Select(i => FastgenCopyCases.First + (uint)i * FastgenCopyCases.Step),
            plans.Select(p => p.Address));
        Assert.All(plans, p => Assert.InRange(p.Caller, FastgenCopyCases.First, 0x80EFFFFFu));
        Assert.InRange(plans.Sum(p => p.StateFree ? 3 : 1), 1, FastgenCopyCases.RowBudget);
    }

    [Fact]
    public void EveryCloneFitsInRegisters()
    {
        // lists all of them, translating stops at the first one.
        var refused = FastgenCopyCases.Plans().Where(p => p.StateFree).Where(plan =>
        {
            var function = Function(plan);
            var contract = CxxLinearCodeGenerator.WithLeafCallFacts(function, GuestAbiContractAnalyzer.Analyze(function));
            return contract.HasFullSynchronizationFence || !CxxLinearCodeGenerator.StateFreeFitsRegisterBudget(contract);
        }).Select(p => p.Exercise.Name);
        Assert.Empty(refused);
    }

    [Theory]
    [InlineData("stack-0", 0)]
    [InlineData("stack-16", 16)]
    public void StackCopiesKeepTheirCloneAndSeparateChecks(string target, int offset)
    {
        var plans = FastgenCopyCases.Plans().Where(p => p.Exercise.Name.StartsWith($"copy-f32-{target}-own-", StringComparison.Ordinal)).ToArray();
        // only the large frames go without a clone.
        Assert.Equal(new[] { "early-30", "late-30" }, plans.Where(p => !p.StateFree).Select(p => p.Exercise.Name[^8..].TrimStart('-')));
        Assert.Equal(8, plans.Count(p => p.StateFree));
        foreach (var plan in plans)
        {
            var load = Assert.Single(plan.Exercise.Ops.OfType<IrLoad>());
            var stores = plan.Exercise.Ops.OfType<IrStore>().ToArray();
            Assert.Equal(new[] { ("r3", 96), ("r1", offset), ("r4", 104) }, stores.Select(s => (s.Address.Base, s.Address.Offset)));
            Assert.Equal(("r4", offset), (load.Address.Base, load.Address.Offset));
            Assert.Equal(load.Destination, stores[1].Source.RegisterName);
        }
    }

    [Fact]
    public void EveryPlanTranslates()
    {
        // the corpus export names the guest's setjmp before it translates. without a name it is an ordinary call.
        var previous = GuestJumps.Current;
        try
        {
            GuestJumps.Current = new GuestJumps([0x80004040], [], []);
            var translator = Translator();
            foreach (var plan in FastgenCopyCases.Plans())
                Assert.Equal(plan.StateFree ? new[] { plan.Address, plan.Caller } : [plan.Address],
                    Bodies(translator, plan).Select(b => b.Address));
        }
        finally
        {
            GuestJumps.Current = previous;
        }
    }

    [Fact]
    public void LaterProgramsAreOnlyAppended()
    {
        var plans = FastgenCopyCases.Plans().ToArray();
        Assert.Equal(EarlierPlans, Array.FindIndex(plans, p => p.Exercise.Name.Contains("-full-", StringComparison.Ordinal)));
        // the only others repeat earlier programs in their own frames.
        Assert.Equal(new[] { "early-14", "early-30", "late-14", "late-30" }.Select(s => $"load-words-2-0-crossing-{s}"),
            plans[EarlierPlans..].Select(p => p.Exercise.Name).Where(n => !n.Contains("-full-", StringComparison.Ordinal)));
        Assert.Equal(("copy-f32-guest-0-own-early-14", "burst-plain"), (plans[0].Exercise.Name, plans[EarlierPlans - 1].Exercise.Name));
    }

    [Fact]
    public void FullPressureKeepsEveryValueInItsOwnVariable()
    {
        var translator = Translator();
        foreach (var plan in FastgenCopyCases.Plans().Skip(EarlierPlans)
                     .Where(p => !p.Jump && p.Exercise.Name.Contains("-full-", StringComparison.Ordinal)))
        {
            var ops = plan.Exercise.Ops;
            int count = ops.OfType<IrBinary>().Count(op => op.Destination.StartsWith("live", StringComparison.Ordinal));
            var names = System.Text.RegularExpressions.Regex.Matches(Bodies(translator, plan)[0].Code, @"\blive(\d+)(?:_\d+)?\b")
                .Select(match => match.Groups[1].Value).Distinct();
            Assert.True(count != 0 && count == names.Count(), plan.Exercise.Name);
        }
    }

    [Fact]
    public void EverySharedFillHasSeparateStoresInTheSameFrame()
    {
        var names = FastgenCopyCases.Plans().Skip(EarlierPlans).Select(p => p.Exercise.Name).ToHashSet();
        foreach (var form in new[] { "c8", "c16", "c32", "i32", "f32" })
        foreach (var (fill, store) in new[] { ("early-14", "early-14"), ("early-30", "early-30"), ("long-14", "late-14"), ("long-30", "late-30") })
        {
            Assert.Contains($"fill-{form}-checked-inside-full-{fill}", names);
            Assert.Contains($"fill-{form}-checked-crossing-full-{fill}", names);
            Assert.Contains($"value-{form}-guest-0-own-full-{store}", names);
            Assert.Contains($"value-{form}-guest-12-own-full-{store}", names);
        }
    }

    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public void GuardedFillsStayProven(bool crossing)
    {
        var name = $"guarded-fill-i32-proven-{(crossing ? "crossing" : "inside")}-full-early-14";
        var stores = Find(name).Ops.OfType<IrStore>().ToArray();
        Assert.Equal(new[] { "r7", "r7" }, new[] { stores[0].Address.Base, stores[^1].Address.Base });
        Assert.Equal(FastgenCopyCases.FillCount, stores.Count(s => s.Address.Base == "r3"));
        // only the two guards are checked.
        var translator = Translator();
        Assert.Equal(FastgenCopyCases.FillCount, Code(translator, name).Split("FlatWriteAfterRead").Length - 1);
        Assert.Equal(2, Code(translator, "proven-words-full-early-14").Split("FlatWriteAfterRead").Length - 1);
    }

    [Fact]
    public void FixedSpansAreAcceptedAndRefused()
    {
        foreach (var shared in new[] { "own", "shared" })
        foreach (bool wrap in new[] { false, true })
        {
            var ops = Find($"fixed-span-{wrap}-{shared}-full-late-30").Ops;
            long start = Assert.Single(ops.OfType<IrAssign>(), a => a.Destination == "r4").Value.Constant!.Value;
            var range = Assert.Single(ops.OfType<IrResolveGuestMemoryRange>());
            Assert.Equal(wrap, start < 0 && start + range.Length > 0);
            var stores = ops.OfType<IrResolvedStore>().ToArray();
            Assert.Equal(shared == "shared" ? 3 : 2, stores.Length);
            Assert.All(stores, s => Assert.Equal(0L, (start + s.RangeOffset) % 4));
            // the last one comes after the pressure.
            Assert.Same(ops[^1], stores[^1]);
        }
    }

    [Fact]
    public void SinglesAreCopiedWithoutADouble()
    {
        var translator = Translator();
        var copies = FastgenCopyCases.Plans().Where(p => p.Exercise.Name.StartsWith("copy-f32-", StringComparison.Ordinal)).ToArray();
        Assert.NotEmpty(copies);
        foreach (var plan in copies)
        {
            var code = Bodies(translator, plan)[0].Code;
            Assert.Contains("Float32Native", code, StringComparison.Ordinal);
            // a widened copy has a second use, which would need the value in host order.
            Assert.DoesNotContain("PpcWidenSingleInline", code, StringComparison.Ordinal);
        }
        Assert.Contains("PpcWidenSingleInline", Code(translator, "value-f32-guest-0-own-early-14"), StringComparison.Ordinal);
    }

    [Fact]
    public void CheckedStoresShareTheirPointerOnlyWhenTheyShould()
    {
        foreach (var plan in FastgenCopyCases.Plans())
        {
            var name = plan.Exercise.Name;
            if (!name.StartsWith("copy-", StringComparison.Ordinal) && !name.StartsWith("value-", StringComparison.Ordinal)) continue;
            // the guards of a wide program stand on both sides of the pressure.
            int groups = name.Contains("-wide-", StringComparison.Ordinal) ? 2 : 1;
            var keys = plan.Exercise.Ops.Select(op => op switch
            {
                IrStore { Address.Base: not ("r1" or "r8") } store => store.Address.Base,
                IrResolvedStore store => store.Range,
                _ => null
            }).OfType<string>().GroupBy(key => key).ToArray();
            Assert.Equal(name.Contains("-shared", StringComparison.Ordinal) ? [2 * groups] : new[] { groups, groups }, keys.Select(k => k.Count()));
        }
    }

    [Theory]
    [InlineData(1, "c8")]
    [InlineData(2, "c16")]
    [InlineData(4, "c32")]
    [InlineData(4, "i32")]
    [InlineData(4, "f32")]
    public void FillsReachBothSidesOfAPageCheck(int width, string form)
    {
        var translator = Translator();
        foreach (bool proven in new[] { false, true })
        foreach (bool crossing in new[] { false, true })
        {
            var name = $"fill-{form}-{(proven ? "proven" : "checked")}-{(crossing ? "crossing" : "inside")}-early-14";
            var ops = Find(name).Ops;
            long start = Assert.Single(ops.OfType<IrBinary>(), op => op.Destination == "r3" && op.Op == "or").Right.Constant!.Value & 4095;
            var stores = ops.OfType<IrStore>().ToArray();
            Assert.Equal(Enumerable.Range(0, FastgenCopyCases.FillCount).Select(i => i * width), stores.Select(s => s.Address.Offset));
            Assert.Equal(crossing, start + stores.Length * width > 4096);
            // no element crosses by itself.
            Assert.All(stores, s => Assert.True((start + s.Address.Offset) % 4096 + width <= 4096));
            var code = Code(translator, name);
            Assert.DoesNotContain("ResolveRangeHost", code, StringComparison.Ordinal);
            Assert.Equal(proven, code.Contains("AfterRead", StringComparison.Ordinal));
        }
    }

    [Fact]
    public void RefusedSpansWrapAroundZero()
    {
        foreach (int start in new[] { 0, 16 })
        {
            var ops = Find($"span-{start}-True-shared-early-14").Ops;
            var range = Assert.Single(ops.OfType<IrResolveGuestMemoryRange>());
            long origin = Assert.Single(ops.OfType<IrBinary>(), op => op.Destination == "r4" && op.Op == "or").Right.Constant!.Value;
            foreach (long at in new[] { origin + range.MinOffset, (origin | 4) + range.MinOffset })
            {
                Assert.True(at < 0 && at + range.Length > 0);
                Assert.Equal(0L, at % 4);
            }
        }
    }

    [Fact]
    public void EveryRefusedRangeReallyCrossesZero()
    {
        var accepted = new List<string>();
        int refused = 0;
        foreach (var plan in FastgenCopyCases.Plans())
        {
            var ops = plan.Exercise.Ops;
            foreach (var range in ops.OfType<IrResolveGuestMemoryRange>())
            {
                string name = range.Base.RegisterName!;
                long mask = ops.OfType<IrBinary>().SingleOrDefault(op => op.Destination == name && op.Op == "and")?.Right.Constant ?? 0;
                long? start = ops.OfType<IrBinary>().SingleOrDefault(op => op.Destination == name && op.Op == "or")?.Right.Constant
                    ?? ops.OfType<IrAssign>().FirstOrDefault(op => op.Destination == name)?.Value.Constant;
                if (start is not < 0) continue;
                // the exam starts r1 at a multiple of eight, any other register can hold every value.
                var origins = Enumerable.Range(0, 32).Select(v => (long)v).Where(v => name != "r1" || v % 8 == 0)
                    .Select(v => ((v & mask) | start.Value) + range.MinOffset).Distinct().ToArray();
                Assert.All(origins, at => Assert.True(at < 0, plan.Exercise.Name));
                if (origins.All(at => at + range.Length > 0)) refused++;
                else accepted.Add(plan.Exercise.Name);
            }
        }
        Assert.NotEqual(0, refused);
        // these six end at the last byte. each has a twin that only starts somewhere else.
        Assert.Equal(new[] { "early-14", "early-30", "late-14", "late-30", "full-late-14", "full-late-30" }
            .Select(s => $"load-words-2-0-True-{s}"), accepted);
        var translator = Translator();
        foreach (var name in accepted)
        {
            var first = Find(name).Ops;
            var twin = Find(name.Replace("-True-", "-crossing-", StringComparison.Ordinal)).Ops;
            Assert.Equal(first.Length, twin.Length);
            int changed = Assert.Single(Enumerable.Range(0, first.Length), i => !first[i].Equals(twin[i]));
            var start = Assert.IsType<IrBinary>(twin[changed]);
            Assert.Equal(("r1", "or", -4L), (start.Destination, start.Op, start.Right.Constant!.Value));
            // the span crosses zero between its two words.
            var pair = Assert.Single(twin.OfType<IrResolvedLoadPair>());
            Assert.Equal((-4L, 0L), (-4L + pair.FirstOriginalAddress.Offset, -4L + pair.SecondOriginalAddress.Offset));
            Assert.Contains("guest_range_0 = MemoryInline::ResolveStackRangeHost(r1, 8u)",
                Code(translator, name.Replace("-True-", "-crossing-", StringComparison.Ordinal)), StringComparison.Ordinal);
        }
    }

    [Fact]
    public void LaterStackProgramsRunBothSidesInTheSameFrames()
    {
        var plans = FastgenCopyCases.Plans().ToArray();
        string[] Names(string prefix) => plans.Select(p => p.Exercise.Name).Where(n => n.StartsWith(prefix, StringComparison.Ordinal))
            .Select(n => n[prefix.Length..]).ToArray();
        string[] sweep = Enumerable.Range(1, 4).Select(n => $"full-middle-{n}").ToArray();
        foreach (bool wrap in new[] { false, true })
        {
            Assert.Equal(sweep, Names($"stack-pair-{wrap}-"));
            Assert.Equal(new[] { "full-early-14-leaf" }, Names($"stack-leaf-c8-{wrap}-"));
            Assert.Equal(new[] { "full-early-14-leaf" }, Names($"stack-leaf-c16-{wrap}-"));
            Assert.Equal(new[] { "full-early-14-leaf", "full-late-14-leaf" }, Names($"stack-leaf-f32-{wrap}-"));
            foreach (int offset in new[] { 0, 16 })
            foreach (bool fresh in new[] { false, true })
                Assert.Equal(new[] { "full-early-1" }, Names($"stack-pair-load-{offset}-{fresh}-{wrap}-"));
        }
        var translator = Translator();
        foreach (var plan in plans.Where(p => p.Exercise.Name.StartsWith("stack-leaf-", StringComparison.Ordinal) ||
                     p.Exercise.Name.StartsWith("stack-pair-", StringComparison.Ordinal)))
        {
            var bodies = Bodies(translator, plan);
            Assert.Contains("MemoryInline::ResolveStackRangeHost(", bodies[0].Code, StringComparison.Ordinal);
            Assert.Equal(!plan.Exercise.Name.Contains("-load-", StringComparison.Ordinal), plan.StateFree);
            if (plan.Exercise.Name.Contains("-f32-", StringComparison.Ordinal))
                Assert.Contains("WriteResolvedFloat32Native(", bodies[0].Code, StringComparison.Ordinal);
        }
    }

    [Fact]
    public void HostFillsAreAcceptedSplitAndRefused()
    {
        var translator = Translator();
        foreach (var (name, scheme, width) in new[] { ("c32", "full-middle-4", 4), ("c32", "full-early-30", 4), ("c8", "full-long-30", 1) })
        foreach (var kind in new[] { "inside", "crossing", "refused" })
        {
            var plan = FastgenCopyCases.Plans().Single(p => p.Exercise.Name == $"host-fill-{name}-{kind}-{scheme}");
            var ops = plan.Exercise.Ops;
            long start = Assert.Single(ops.OfType<IrBinary>(), op => op.Destination == "r3" && op.Op == "or").Right.Constant!.Value;
            var range = Assert.Single(ops.OfType<IrResolveGuestMemoryRange>());
            Assert.Equal(FastgenCopyCases.FillCount * width, range.Length);
            Assert.Equal(kind == "refused", start < 0 && start + range.Length > 0);
            Assert.Equal(kind != "inside", (start & 4095) + range.Length > 4096);
            var stores = ops.OfType<IrResolvedStore>().ToArray();
            Assert.Equal(Enumerable.Range(0, FastgenCopyCases.FillCount).Select(i => i * width), stores.Select(s => s.RangeOffset));
            Assert.All(stores, s => Assert.Equal(0L, (start + s.RangeOffset) % width));
            var code = Bodies(translator, plan)[0].Code;
            // the clone and the ordinary entry each write every element.
            Assert.Equal(stores.Length * (plan.StateFree ? 2 : 1), code.Split($"MemoryInline::WriteResolved{width * 8}(").Length - 1);
            Assert.DoesNotContain("WriteResolvedPair", code, StringComparison.Ordinal);
        }
    }

    [Theory]
    [InlineData("c8", "8", 1)]
    [InlineData("c16", "16", 2)]
    [InlineData("c32", "32", 4)]
    [InlineData("i8", "8", 1)]
    [InlineData("i16", "16", 2)]
    [InlineData("i32", "32", 4)]
    [InlineData("f32", "Float32Native", 4)]
    [InlineData("f64", "Float64", 8)]
    public void StackWritesAreAcceptedAndRefused(string form, string helper, int width)
    {
        var translator = Translator();
        var schemes = new List<string[]>();
        foreach (bool wrap in new[] { false, true })
        {
            var prefix = $"stack-write-{form}-{wrap}-";
            var plans = FastgenCopyCases.Plans().Where(p => p.Exercise.Name.StartsWith(prefix, StringComparison.Ordinal)).ToArray();
            schemes.Add(plans.Select(p => p.Exercise.Name[prefix.Length..]).ToArray());
            foreach (var plan in plans)
            {
                var ops = plan.Exercise.Ops;
                var range = Assert.Single(ops.OfType<IrResolveGuestMemoryRange>());
                var store = Assert.Single(ops.OfType<IrResolvedStore>());
                long origin = Assert.Single(ops.OfType<IrBinary>(), op => op.Destination == "r1" && op.Op == "or").Right.Constant!.Value;
                foreach (long at in new[] { origin, origin | 8 })
                {
                    Assert.Equal(wrap, at < 0 && at + range.Length > 0);
                    // only the span wraps, never the write.
                    Assert.Equal(0L, (at + store.RangeOffset) % width);
                    Assert.Equal(wrap, at + store.RangeOffset + width <= 0);
                }
                Assert.Equal(width, store.SizeBytes);
                Assert.Equal(form[0] == 'c', store.Source.RegisterName is null);
                var code = Bodies(translator, plan)[0].Code;
                Assert.Contains("MemoryInline::ResolveStackRangeHost(", code, StringComparison.Ordinal);
                Assert.Contains($"MemoryInline::WriteResolved{helper}(guest_range_0, 0u, ", code, StringComparison.Ordinal);
            }
        }
        // both sides need the same frames.
        Assert.Equal(schemes[0], schemes[1]);
        string[] sweep = Enumerable.Range(2, 5).Select(n => $"full-middle-{n}").ToArray();
        string[] frames = form[0] == 'i' ? [] : ["full-early-14", "full-early-30", "full-late-14", "full-late-30"];
        string[] leaf = form == "c32" ? ["full-late-14-leaf"] : [];
        Assert.Equal(sweep.Concat(frames).Concat(leaf), schemes[0]);
    }

    [Fact]
    public void TheStackPointerIsGivenBack()
    {
        foreach (var plan in FastgenCopyCases.Plans())
        {
            var writes = plan.Exercise.Ops.Where(op => op is IrBinary { Destination: "r1" } or IrAssign { Destination: "r1" }).ToArray();
            if (writes.Length == 0) continue;
            Assert.Equal("saved_stack", Assert.IsType<IrAssign>(writes[^1]).Value.RegisterName);
            Assert.Equal("r1", Assert.Single(plan.Exercise.Ops.OfType<IrAssign>(), a => a.Destination == "saved_stack").Value.RegisterName);
        }
    }

    [Fact]
    public void StackWordsMoveTogether()
    {
        var translator = Translator();
        foreach (int offset in new[] { 0, 16 })
        {
            Assert.Contains("WriteStackGprs<8>(", Code(translator, $"save-words-8-{offset}-False-early-30"), StringComparison.Ordinal);
            Assert.Contains("ReadStackGprs<8>(", Code(translator, $"load-words-8-{offset}-False-early-30"), StringComparison.Ordinal);
        }
    }

    [Fact]
    public void FifoWritesAreCollectedInTheLeaf()
    {
        var translator = Translator();
        foreach (var plan in FastgenCopyCases.Plans().Where(p => p.Exercise.Name.StartsWith("burst-", StringComparison.Ordinal)))
        {
            Assert.True(plan.StateFree);
            Assert.Contains("GX_HLE_FIFO_WriteBurst(mkw_fifo_burst_0", Bodies(translator, plan)[0].Code, StringComparison.Ordinal);
        }
    }

    [Fact]
    public void HeldValuesAreAllConsumedTwice()
    {
        foreach (var plan in FastgenCopyCases.Plans())
        {
            var uses = plan.Exercise.Ops.OfType<IrBinary>().GroupBy(op => op.Right.RegisterName ?? "").ToDictionary(g => g.Key, g => g.Count());
            foreach (var held in plan.Exercise.Ops.OfType<IrBinary>().Where(op => op.Destination.StartsWith("held", StringComparison.Ordinal) ||
                         op.Destination.StartsWith("live", StringComparison.Ordinal)))
                Assert.Equal(2, uses[held.Destination]);
        }
    }
}
