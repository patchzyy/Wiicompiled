using Translator.Core.Ir;
using Translator.Core.Translation;
using static Translator.Tests.FastgenPressureCorpus;

namespace Translator.Tests;

internal static class FastgenWindowCases
{
    private const string Range = "guest_range_0";
    private const long Origin = 0x80502000;
    private static IrValue R(int index) => IrValue.Register($"r{index}");
    private static IrValue F(int index) => IrValue.Register($"f{index}");
    private static IrValue Zero => IrValue.Imm(0);

    internal static IEnumerable<Plan> Plans()
    {
        uint address = 0x81100000;
        var cases = Windows().Concat(Singles()).Concat(Pairs()).Concat(DoubleReads()).Concat(HeldWindows())
            .Concat(Transfers()).Concat(WordWindows()).Concat(SampleWindows());
        foreach (var (exercise, live) in cases)
        {
            yield return new Plan(address, exercise, live, false);
            address += 0x200;
        }
    }

    private static IEnumerable<(Exercise, int)> SampleWindows()
    {
        // keep the double across the entire reduction.
        yield return (new("delayed-zero", [
            new IrAssign("f1", Zero), new IrStore(new("r1", 16), F(1), 8),
            .. Samples(), new IrStore(new("r1", 32), F(1), 8)
        ]), 0);

        // keep several terms across a load between two writes with the same base.
        foreach (int count in new[] { 2, 3, 4, 5 })
        {
            var terms = Reduce(count).ToArray();
            yield return (new($"sample-between-writes-{count}", [
                new IrAssign("r4", IrValue.Imm(Origin)),
                new IrResolveGuestMemoryRange(Range, R(4), 0, 16, true, false),
                .. terms[..count],
                new IrStore(new("r3", 8), R(6), 4),
                new IrResolvedLoadPair("f1", "f2", Range, new("r4", 0), new("r4", 4), 0, 4),
                new IrStore(new("r3", 16), R(6), 4),
                new IrCall("f1", "PPC_Fadds", [F(1), F(2)]),
                new IrStore(new("r1", 16), F(1), 4),
                .. terms[count..]
            ], StateFree: false), 0);
        }
    }

    private static IEnumerable<(Exercise, int)> WordWindows()
    {
        // a fixed, contiguous stack lets both hosts use the pair without any fallback reads.
        var stack = new IrAssign("r1", IrValue.Imm(Origin));
        var first = new IrStore(new("r13", 96), IrValue.Imm(1), 1);
        var last = new IrStore(new("r13", 104), IrValue.Imm(2), 1);
        var divide = new IrBinary("r31", R(31), IrValue.Imm(13), "divu");
        var add = new IrBinary("r31", R(31), R(30), "add");
        foreach (int offset in new[] { 0, 16 })
        {
            var span = new IrResolveGuestMemoryRange(Range, R(1), 0, offset + 8, true, false);
            var pair = StackWords(2, offset, true).Single();
            yield return (new($"word-restore-{offset}", [stack, span, pair], StateFree: false), 0);
            yield return (new($"word-restore-{offset}-total", [
                stack, span, pair, divide, add
            ], StateFree: false), 0);
            yield return (new($"word-restore-{offset}-shared", [
                stack, span, first, pair, last, divide, add
            ], StateFree: false), 0);
        }

        // the first stored word is the only input needed after the call.
        yield return (new("word-save-leaf", [
            stack, new IrResolveGuestMemoryRange(Range, R(1), 0, 24, false, true),
            .. StackWords(2, 16, false), divide, add
        ]), 0);
        yield return (new("word-host-leaf", [
            new IrAssign("r4", IrValue.Imm(Origin)),
            new IrResolveGuestMemoryRange(Range, R(4), 0, 4, false, true),
            new IrResolvedStore(Range, new("r4", 0), 0, R(30), 4), divide, add
        ]), 0);

        foreach (bool wrap in new[] { false, true })
            yield return (new($"word-read-leaf-{wrap}", [
                .. Address("base", wrap, 0),
                new IrResolveGuestMemoryRange(Range, R(4), 0, 16, true, false),
                new IrResolvedLoad("r31", Range, new("r4", 12), 12, 4),
                divide, new IrBinary("r31", R(31), R(4), "add")
            ]), 0);

        // a delayed address can spill even when the words move directly to or from the context.
        yield return (new("quad-base-held", [
            stack, new IrResolveGuestMemoryRange(Range, R(1), 0, 16, true, false),
            .. Reduce(11), .. StackWords(4, 0, true), new IrBinary("r6", R(6), R(31), "xor")
        ], StateFree: false), 0);
        yield return (new("restore-context-held", [
            stack, new IrResolveGuestMemoryRange(Range, R(1), 0, 32, true, false),
            .. Reduce(11), .. StackWords(8, 0, true)
        ], StateFree: false), 0);
        yield return (new("save-context-held", [
            stack, new IrResolveGuestMemoryRange(Range, R(1), 0, 48, false, true),
            .. Reduce(30), .. StackWords(8, 16, false)
        ], StateFree: false), 0);

        foreach (bool shared in new[] { false, true })
            yield return (new($"save-two-blocks-{shared}", [
                stack, new IrResolveGuestMemoryRange(Range, R(1), 0, 64, false, true),
                new IrBinary("r31", R(31), R(6), "xor"), .. Reduce(30),
                first, .. StackWords(8, 0, false), .. StackWords(8, 32, false),
                shared ? last : new IrStore(new("r2", 104), IrValue.Imm(2), 1)
            ], StateFree: false), 0);

        // use both ends of the restored block, then keep two derived values across division.
        var low = IrValue.Register("low_word");
        var high = IrValue.Register("high_word");
        yield return (new("restore-split-sum", [
            stack, new IrResolveGuestMemoryRange(Range, R(1), 0, 48, true, false),
            .. StackWords(8, 16, true),
            new IrBinary("r6", R(24), R(31), "xor"),
            new IrBinary("low_word", R(6), IrValue.Imm(65535), "and"),
            new IrBinary("high_word", R(6), IrValue.Imm(16), "shr"),
            new IrBinary("r6", R(6), IrValue.Imm(13), "divu"),
            new IrBinary("r6", R(6), low, "add"), new IrBinary("r6", R(6), high, "xor"),
            new IrBinary("r6", R(6), low, "xor"), new IrBinary("r6", R(6), high, "add")
        ], StateFree: false), 0);
    }

    private static IEnumerable<(Exercise, int)> Transfers()
    {
        // the address dies at the load. the eight results can reuse the registers of the saved words.
        var snapshot = new List<IrInstruction>(StackSpan(160, true, true));
        for (int i = 0; i < 8; i++)
            snapshot.Add(new IrBinary($"r{24 + i}", R(6), IrValue.Imm(3 + 2 * i), "mul"));
        for (int offset = 32; offset < 160; offset += 32)
            snapshot.AddRange(StackWords(8, offset, false));
        snapshot.AddRange(StackWords(8, 0, true));
        snapshot.Add(new IrAssign("r1", IrValue.Register("original_stack")));
        snapshot.Add(new IrBinary("r6", R(24), R(31), "xor"));
        var restore = new Exercise("stack-restore-last", snapshot.ToArray(), StateFree: false, BeforePressure: true);
        yield return (restore, 11);
        yield return (restore, 32);

        var load = new IrCall("f1", "PPC_PsqLKnown_00000000", [R(2), Zero, Zero]);
        var store = StorePair(IrValue.Imm(Origin), F(1));
        yield return (new("absolute-pair-delayed", [load, .. Samples(), store], StateFree: false), 0);
        yield return (new("absolute-pair-leaf", [load, store, .. Reduce(6)]), 0);

        // the outer byte stores share a check even when the intervening pair checks itself.
        foreach (bool shared in new[] { false, true })
        {
            var first = new IrStore(new("r13", 96), IrValue.Imm(1), 1);
            var last = new IrStore(new(shared ? "r13" : "r2", 104), IrValue.Imm(2), 1);
            var scalar = StorePair(R(2), F(5));
            yield return (new($"guard-scalar-{shared}", shared ? [first, scalar, last] : [first, scalar]), 0);
            yield return (new($"guard-link-{shared}", [
                first, new IrAssign("lr", IrValue.Imm(Origin)), last
            ], StateFree: false), 0);

            // setting a fixed stack top leaves only the saved words and the two bases live.
            yield return (new($"guard-words-{shared}", [
                new IrAssign("r1", IrValue.Imm(Origin)),
                new IrResolveGuestMemoryRange(Range, R(1), 0, 24, false, true),
                first, .. StackWords(2, 16, false), last, .. Reduce(6)
            ], StateFree: false), 0);
        }

        // only the first saved word survives the divide. one register push aligns the helper call.
        foreach (bool shared in new[] { false, true })
            yield return (new($"stack-pair-total-{shared}", [
                new IrAssign("r1", IrValue.Imm(Origin)),
                new IrResolveGuestMemoryRange(Range, R(1), 0, 24, false, true),
                new IrStore(new("r13", 96), IrValue.Imm(1), 1),
                .. StackWords(2, 16, false),
                new IrStore(new(shared ? "r13" : "r2", 104), IrValue.Imm(2), 1),
                new IrBinary("r6", R(31), IrValue.Imm(13), "divu"),
                new IrBinary("r6", R(6), R(30), "add")
            ], StateFree: false), 0);
    }

    private static IEnumerable<(Exercise, int)> HeldWindows()
    {
        // a separate, larger reduction lets the existing window keep its own spill pattern.
        foreach (var (exercise, live) in Windows())
            if (live == 24 && exercise.Name.StartsWith("window-absolute-", StringComparison.Ordinal))
                yield return (exercise, 32);

        yield return (new("held-word", [
            new IrLoad("r3", new("r2", 16), 4),
            .. Reduce(30),
            new IrBinary("r6", R(6), R(3), "xor")
        ]), 0);
        yield return (new("held-base", [
            .. Reduce(30),
            new IrLoad("r3", new("r2", 16), 4)
        ]), 0);
        yield return (new("held-double", [
            new IrAssign("r4", IrValue.Imm(Origin)),
            new IrLoad("f2", new("r4", 0), 8),
            new IrAssign("first_sample", F(2)),
            .. Samples(),
            new IrBinary("f2", F(2), IrValue.Register("first_sample"), "add")
        ]), 0);

        foreach (int offset in new[] { 0, 32 })
        {
            // each word feeds both copies before the reduction needs the registers.
            var copy = new Exercise($"stack-copies-{offset}", [
                .. StackSpan(160, true, true),
                .. StackWords(8, offset, true),
                .. StackWords(8, 32 - offset, false),
                .. StackWords(8, 64, false),
                new IrBinary("r6", R(24), R(31), "xor"),
                .. Enumerable.Range(24, 8).Select(i => new IrBinary($"r{i}", R(6), IrValue.Imm(2 * i + 1), "mul")),
                .. StackWords(8, 96, false),
                .. StackWords(8, 128, false),
                new IrAssign("r1", IrValue.Register("original_stack")),
                .. Enumerable.Range(24, 8).Select(i => new IrAssign($"r{i}", Zero))
            ], StateFree: false, BeforePressure: true);
            yield return (copy, 11);
            yield return (copy, 32);
        }

        foreach (var (count, offset, terms) in new[] { (2, 0, 30), (2, 16, 11), (2, 16, 30), (4, 16, 30) })
        foreach (bool holdAddress in new[] { false, true })
        {
            var ops = new List<IrInstruction>(StackSpan(offset + count * 4, true, false));
            if (holdAddress) ops.AddRange(Reduce(terms));
            ops.AddRange(StackWords(count, offset, true));
            ops.Add(new IrAssign("r1", IrValue.Register("original_stack")));
            if (!holdAddress) ops.AddRange(Reduce(terms));
            ops.Add(new IrBinary("r6", R(6), R(31), "xor"));
            yield return (new($"stack-held-{count}-{offset}-{terms}-{holdAddress}", ops.ToArray(), StateFree: false), 0);
        }

        yield return (new("stack-held-address", [
            .. StackSpan(32, false, true), .. Reduce(11),
            .. StackWords(4, 16, false),
            new IrAssign("r1", IrValue.Register("original_stack"))
        ], StateFree: false), 0);

        foreach (bool shared in new[] { false, true })
        foreach (int count in new[] { 4, 5, 6 })
        {
            var ops = new List<IrInstruction>(StackSpan(24, false, true));
            if (shared) ops.Add(new IrStore(new("r13", 96), IrValue.Imm(1), 1));
            ops.AddRange(StackWords(2, 16, false));
            if (shared) ops.Add(new IrStore(new("r13", 104), IrValue.Imm(2), 1));
            ops.Add(new IrAssign("r1", IrValue.Register("original_stack")));
            ops.AddRange(Reduce(count));
            yield return (new($"stack-guard-{shared}-{count}", ops.ToArray(), StateFree: false), 0);
        }
    }

    // a fixed stack keeps the whole transfer contiguous on hosts without a wrap alias.
    private static IrInstruction[] StackSpan(int length, bool read, bool write) =>
    [
        new IrAssign("original_stack", R(1)),
        new IrAssign("r1", IrValue.Imm(Origin)),
        new IrResolveGuestMemoryRange(Range, R(1), 0, length, read, write)
    ];

    private static IEnumerable<IrInstruction> StackWords(int count, int offset, bool load)
    {
        for (int i = 0; i < count; i += 2)
        {
            int register = 32 - count + i;
            int at = offset + 4 * i;
            var first = new IrAddress("r1", at);
            var second = new IrAddress("r1", at + 4);
            yield return load
                ? new IrResolvedLoadPair($"r{register}", $"r{register + 1}", Range, first, second, at, 4)
                : new IrResolvedStorePair(Range, first, second, at, R(register), R(register + 1), 4);
        }
    }

    private static IEnumerable<(Exercise, int)> DoubleReads()
    {
        // keep the original address live through the reduction. the fallback reads it directly at offset zero.
        foreach (bool wrap in new[] { false, true })
            yield return (new($"double-window-{wrap}", [
                new IrBinary("r4", R(4), IrValue.Imm(8), "and"),
                new IrBinary("r4", R(4), IrValue.Imm(wrap ? -16L : Origin), "or"),
                .. Reduce(30),
                new IrResolveGuestMemoryRange(Range, R(4), 0, 24, true, false),
                new IrResolvedLoad("f5", Range, new("r4", 0), 0, 8),
                new IrResolvedLoad("f2", Range, new("r4", 16), 16, 8)
            ], StateFree: false), 0);
    }

    // each product has two uses. a pointer held across the whole reduction outlives them all.
    private static IEnumerable<IrInstruction> Reduce(int count)
    {
        for (int i = 0; i < count; i++)
            yield return new IrBinary($"term{i}", R(6), IrValue.Imm(5 + 2 * i), "mul");
        for (int i = 0; i < count; i++)
        {
            var term = IrValue.Register($"term{i}");
            yield return new IrBinary("r6", R(6), term, "xor");
            yield return new IrBinary("r6", R(6), term, "add");
        }
    }

    // the offset changes the base register, never the address of the first byte.
    private static IrInstruction[] Address(string form, bool wrap, int offset)
    {
        long start = (wrap ? -8L : Origin) - offset;
        return form == "absolute"
            ? [new IrAssign("r4", IrValue.Imm(start))]
            : [new IrBinary("r4", R(4), IrValue.Imm(4), "and"),
               new IrBinary("r4", R(4), IrValue.Imm(start), "or")];
    }

    private static IEnumerable<(Exercise, int)> Windows()
    {
        foreach (string form in new[] { "absolute", "base", "offset" })
        foreach (bool wrap in new[] { false, true })
        foreach (bool shared in new[] { false, true })
        {
            int offset = form == "offset" ? 16 : 0;
            var setup = Address(form, wrap, offset);
            var span = new IrResolveGuestMemoryRange(Range, R(4), offset, 16, false, true);
            var first = new IrResolvedStore(Range, new("r4", offset), 0, R(3), 4);
            var last = new IrResolvedStore(Range, new("r4", offset + 12), 12, R(5), 4);
            IrInstruction[] head = shared ? [.. setup, span, first] : [.. setup, span];
            string name = $"window-{form}-{wrap}-{shared}";
            // keep the first store next to the resolve so both belong to the shared check.
            var held = new Exercise(name, [.. head, .. Reduce(11), last], StateFree: false, BeforePressure: true);
            yield return (held, 0);
            yield return (held, 24);
            if (form == "base")
                yield return (held with { Name = name + "-leaf", StateFree = true }, 0);

            if (form == "absolute") continue;
            var direct = new Exercise(name + "-direct", [.. head, last], BeforePressure: true);
            yield return (direct, 0);
            yield return (direct with { StateFree = false }, 24);
            foreach (int count in new[] { 4, 5, 6, 7 })
                yield return (new($"{name}-early-{count}", [.. head, last, .. Reduce(count)]), 0);
        }

        foreach (bool wrap in new[] { false, true })
        {
            var setup = Address("base", wrap, 0);
            var span = new IrResolveGuestMemoryRange(Range, R(4), 0, 16, false, true);
            foreach (int size in new[] { 2, 4 })
            foreach (bool constant in new[] { false, true })
            {
                var pair = new IrResolvedStorePair(Range, new("r4", 0), new("r4", size), 0,
                    constant ? IrValue.Imm(19) : R(3), constant ? IrValue.Imm(43) : R(5), size);
                string name = $"packed-{size}-{constant}-{wrap}";
                // a refused pair can only reach the slow write. exercise each width with a valid pointer too.
                var word = new IrResolvedStore(Range, new("r4", 0), 0, pair.FirstSource, size);
                var other = new IrResolvedStore(Range, new("r4", 12), 12, pair.SecondSource, size);
                (string Name, IrInstruction[] Ops)[] writes =
                    [(name, [pair]), (name + "-single", [word]), (name + "-shared", [word, other])];
                foreach (var (kind, stores) in writes)
                {
                    foreach (int count in new[] { 4, 5, 6, 7 })
                        yield return (new($"{kind}-early-{count}", [.. setup, span, .. stores, .. Reduce(count)]), 0);
                    var held = new Exercise(kind, [.. setup, span, .. Reduce(11), .. stores], BeforePressure: true);
                    yield return (held, 0);
                    yield return (held with { StateFree = false }, 24);
                }
            }

            foreach (int count in new[] { 4, 5, 6, 7 })
                yield return (new($"read-window-{wrap}-{count}", [
                    .. setup, new IrResolveGuestMemoryRange(Range, R(4), 0, 16, true, false),
                    new IrResolvedLoad("r3", Range, new("r4", 12), 12, 4), .. Reduce(count)
                ], StateFree: false), 0);
        }
    }

    private static IEnumerable<(Exercise, int)> Singles()
    {
        foreach (bool shared in new[] { false, true })
        foreach (bool copy in new[] { false, true })
        {
            string name = $"single-window-{shared}-{copy}";
            var span = new IrResolveGuestMemoryRange(Range, R(13), 0, 16, false, true);
            var first = new IrResolvedStore(Range, new("r13", 0), 0, R(6), 4);
            IrInstruction[] head = shared ? [span, first] : [span];
            // overwrite the fpr after the store to give the loaded word exactly one consumer.
            IrInstruction[] tail = copy ? [new IrLoad("f1", new("r2", 32), 8)] : [];
            IrInstruction[] access = [
                new IrLoad("f1", new("r2", 16), 4),
                new IrResolvedStore(Range, new("r13", 12), 12, F(1), 4),
                .. tail
            ];
            var early = new Exercise(name, [.. head, .. access], BeforePressure: true);
            yield return (early, 0);
            yield return (early with { StateFree = false }, 24);
            foreach (int count in new[] { 5, 6, 7 })
                yield return (new($"{name}-early-{count}", [.. head, .. access, .. Reduce(count)], StateFree: false), 0);
            var held = new Exercise(name + "-held", [.. head, .. Reduce(11), .. access], BeforePressure: true);
            yield return (held, 0);
            yield return (held with { StateFree = false }, 24);
        }

        var stores = Enumerable.Range(0, 4).Select(i =>
            new IrResolvedStore(Range, new("r13", 4 * i), 4 * i, F(1), 4));
        yield return (new("single-window-run", [
            new IrLoad("f1", new("r2", 16), 4),
            new IrResolveGuestMemoryRange(Range, R(13), 0, 16, false, true),
            .. stores
        ], StateFree: false), 0);
    }

    private static IrCall StorePair(IrValue address, IrValue source) =>
        new("", "PPC_PsqStKnown_00000000", [address, source, Zero, Zero]);

    private static IEnumerable<(Exercise, int)> Pairs()
    {
        var load = new IrCall("f1", "PPC_PsqLKnown_00000000", [R(2), Zero, Zero]);
        var copy = StorePair(R(13), F(1));
        var scalar = StorePair(R(13), F(5));
        yield return (new("absolute-pair-window", [
            load, StorePair(IrValue.Imm(Origin), F(1)), .. Reduce(6)
        ], StateFree: false), 0);

        foreach (string form in new[] { "base", "offset", "both" })
        {
            // a constant read window retains its displacement even on a host without a wrap alias.
            var reads = new List<IrInstruction>
            {
                new IrAssign("r4", IrValue.Imm(Origin)),
                new IrResolveGuestMemoryRange(Range, R(4), 0, 24, true, false)
            };
            reads.AddRange(Reduce(11));
            if (form != "offset")
                reads.Add(new IrResolvedPsqLoad("f3", Range, R(4), 0, 0, 0, 0));
            if (form != "base")
            {
                reads.Add(new IrBinary("next_pair", R(4), IrValue.Imm(16), "add"));
                reads.Add(new IrResolvedPsqLoad("f1", Range, IrValue.Register("next_pair"), 16, 0, 0, 0));
            }
            yield return (new($"read-pair-window-{form}", reads.ToArray(), StateFree: false, BeforePressure: true), 24);

            // also hold the loaded lanes themselves across a full set of scalar samples.
            reads.AddRange(Samples());
            if (form != "offset") reads.Add(StorePair(R(13), F(3)));
            if (form != "base") reads.Add(StorePair(R(1), F(1)));
            yield return (new($"read-pair-window-{form}-held", reads.ToArray(), StateFree: false), 24);
        }

        foreach (string form in new[] { "copy", "scalar", "both" })
        {
            var ops = new List<IrInstruction>();
            if (form != "scalar") ops.Add(load);
            if (form != "copy") ops.Add(new IrLoad("f5", new("r2", 48), 8));
            ops.AddRange(Samples());
            if (form != "scalar") ops.Add(copy);
            if (form != "copy") ops.Add(scalar);
            var exercise = new Exercise($"write-pair-window-{form}", ops.ToArray(), StateFree: false);
            yield return (exercise, 0);
            yield return (exercise, 24);
        }

        foreach (bool grouped in new[] { false, true })
        {
            List<IrInstruction> ops =
            [
                new IrLoad("f30", new("r1", 64), 8),
                new IrLoad("f31", new("r1", 72), 8),
                .. Samples()
            ];
            for (int i = 1; i >= 0; i--)
            {
                int offset = 16 + 16 * i;
                ops.Add(new IrStore(new("r1", offset), F(30 + i), 8));
                ops.Add(new IrBinary($"save{i}", R(1), IrValue.Imm(offset + 8), "add"));
                ops.Add(StorePair(IrValue.Register($"save{i}"), F(30 + i)));
                if (!grouped) ops.Add(new IrBinary("r6", R(6), IrValue.Imm(3), "mul"));
            }
            yield return (new($"save-window-{grouped}", ops.ToArray(), StateFree: false), 0);
        }
    }

    private static IEnumerable<IrInstruction> Samples()
    {
        // seven per base leaves the explicit window as the only resolved range.
        for (int i = 0; i < 14; i++)
        {
            yield return new IrLoad("f2", new(i < 7 ? "r2" : "r13", (i % 7) * 8), 8);
            yield return new IrAssign($"sample{i}", F(2));
        }
        for (int i = 0; i < 14; i++)
            yield return new IrBinary("f2", F(2), IrValue.Register($"sample{i}"), "add");
    }
}

[Collection(nameof(GuestSaveRestoreThunkOverride))]
public sealed class FastgenWindowCasesTests
{
    [Theory]
    [InlineData(0)]
    [InlineData(16)]
    public void FixedStackLoadsEndAtTheWindowBoundary(int offset)
    {
        foreach (string suffix in new[] { "", "-total", "-shared" })
        {
            var plan = FastgenWindowCases.Plans().Single(p => p.Exercise.Name == $"word-restore-{offset}{suffix}");
            var ops = plan.Exercise.Ops;
            var span = Assert.Single(ops.OfType<IrResolveGuestMemoryRange>());
            var pair = Assert.Single(ops.OfType<IrResolvedLoadPair>());
            Assert.Equal(offset, pair.RangeOffset);
            Assert.Equal(span.Length, pair.RangeOffset + 8);
            Assert.Equal(suffix == "-shared" ? 2 : 0, ops.OfType<IrStore>().Count(s => s.Address.Base == "r13"));
            var translator = new FunctionTranslator(TranslatorCppTestHarness.CreateImage((plan.Address, 0x4E800020u)));
            var code = Assert.Single(Translate(translator, new TranslationOptions(EnableLeafInlining: false), plan)).Code;
            Assert.Contains($"ReadResolvedPair32(guest_range_0, {offset}u)", code);
        }
    }

    [Theory]
    [InlineData("word-save-leaf", "WriteResolvedPair32(guest_range_0, 16u,")]
    [InlineData("word-host-leaf", "WriteResolved32(guest_range_0, 0u,")]
    [InlineData("word-read-leaf-False", "ReadResolved32(guest_range_0, 12u,")]
    [InlineData("word-read-leaf-True", "ReadResolved32(guest_range_0, 12u,")]
    public void WordLeavesHaveExplicitCallers(string name, string helper)
    {
        var plan = FastgenWindowCases.Plans().Single(p => p.Exercise.Name == name);
        var translator = new FunctionTranslator(TranslatorCppTestHarness.CreateImage((plan.Address, 0x4E800020u)));
        var bodies = Translate(translator, new TranslationOptions(EnableLeafInlining: false), plan).ToArray();
        Assert.Contains(helper, bodies[0].Code);
        Assert.Equal(plan.Caller, bodies[1].Address);
        Assert.Contains($"func_{plan.Address:X8}_statefree(", bodies[1].Code);
    }

    [Fact]
    public void PlansReserveEachCallerAndFitTheDetailBand()
    {
        uint address = 0x81100000;
        int rows = 0;
        var names = new HashSet<(string, int, bool)>();
        foreach (var plan in FastgenWindowCases.Plans())
        {
            Assert.Equal(address, plan.Address);
            Assert.Equal(address + 0x100, plan.Caller);
            Assert.True(names.Add((plan.Exercise.Name, plan.Live, plan.Jump)));
            rows += plan.StateFree ? 3 : 1;
            address += 0x200;
        }
        Assert.InRange(rows, 1, 1250);
    }

    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public void DoubleReadWindowCanWrapWithoutSplittingEitherLoad(bool wrap)
    {
        var plan = FastgenWindowCases.Plans().Single(p => p.Exercise.Name == $"double-window-{wrap}");
        var ops = plan.Exercise.Ops;
        var mask = Assert.IsType<IrBinary>(ops[0]);
        var origin = Assert.IsType<IrBinary>(ops[1]);
        Assert.Equal("and", mask.Op);
        Assert.Equal(8L, mask.Right.Constant!.Value);
        Assert.Equal("or", origin.Op);
        var span = Assert.Single(ops.OfType<IrResolveGuestMemoryRange>());
        Assert.True(span.NeedsReadAccess && !span.NeedsWriteAccess);
        Assert.Equal(30, ops[2..Array.IndexOf(ops, span)].OfType<IrBinary>().Count(op => op.Op == "mul"));
        var reads = ops.OfType<IrResolvedLoad>().ToArray();
        Assert.Equal(new[] { 0, 16 }, reads.Select(read => read.RangeOffset));
        foreach (uint bit in new uint[] { 0, 8 })
        {
            uint start = unchecked((uint)origin.Right.Constant!.Value) | bit;
            Assert.Equal(wrap, (long)start + span.Length - 1 > uint.MaxValue);
            foreach (var read in reads)
            {
                Assert.Equal(8, read.SizeBytes);
                Assert.Equal(new IrAddress("r4", read.RangeOffset), read.OriginalAddress);
                uint at = unchecked(start + (uint)read.RangeOffset);
                Assert.Equal(0u, at % 8);
                Assert.True((long)at + read.SizeBytes - 1 <= uint.MaxValue);
            }
        }
        var translator = new FunctionTranslator(TranslatorCppTestHarness.CreateImage((plan.Address, 0x4E800020u)));
        var code = Assert.Single(Translate(translator, new TranslationOptions(EnableLeafInlining: false), plan)).Code;
        Assert.Contains("ResolveRangeHost(r4, 0, 24u, true, false)", code);
        Assert.Contains("ReadResolvedFloat64(guest_range_0, 0u, r4)", code);
        Assert.Contains("ReadResolvedFloat64(guest_range_0, 16u, (r4 + 16))", code);
    }

    [Theory]
    [InlineData("absolute")]
    [InlineData("base")]
    [InlineData("offset")]
    public void RefusedWindowKeepsTheSameAlignedStoresAsItsValidControl(string form)
    {
        var cases = FastgenWindowCases.Plans().Where(p => p.Live == 0).ToDictionary(p => p.Exercise.Name);
        var valid = cases[$"window-{form}-False-True"].Exercise.Ops;
        var refused = cases[$"window-{form}-True-True"].Exercise.Ops;
        var span = Assert.Single(refused.OfType<IrResolveGuestMemoryRange>());
        var stores = refused.OfType<IrResolvedStore>().ToArray();
        Assert.Equal(valid.OfType<IrResolvedStore>(), stores);
        Assert.Equal(new[] { 0, 12 }, stores.Select(s => s.RangeOffset));
        Assert.Equal(stores[1], Assert.Single(cases[$"window-{form}-False-False"].Exercise.Ops.OfType<IrResolvedStore>()));
        int start = Array.IndexOf(refused, stores[0]);
        int end = Array.IndexOf(refused, stores[1]);
        Assert.Equal(span, refused[start - 1]);
        Assert.Equal(11, refused[start..end].OfType<IrBinary>().Count(op => op.Op == "mul"));

        foreach (var ops in new[] { valid, refused })
        {
            long origin = ops[0] is IrAssign absolute
                ? absolute.Value.Constant!.Value
                : Assert.IsType<IrBinary>(ops[1]).Right.Constant!.Value;
            foreach (uint bit in new uint[] { 0, 4 })
            {
                uint basis = unchecked((uint)origin) | (form == "absolute" ? 0u : bit);
                long first = (long)basis + span.MinOffset;
                Assert.Equal(ops == refused, first + span.Length - 1 > uint.MaxValue);
                foreach (var store in stores)
                {
                    Assert.Equal(span.MinOffset + store.RangeOffset, store.OriginalAddress.Offset);
                    Assert.InRange(store.RangeOffset, 0, span.Length - store.SizeBytes);
                    Assert.Equal(0L, (first + store.RangeOffset) % store.SizeBytes);
                }
            }
        }
    }

    [Theory]
    [InlineData("packed-2-False-False", 0, "WriteResolvedPair16(guest_range_0, 0u,")]
    [InlineData("packed-4-True-True", 0, "WriteResolvedPair32(guest_range_0, 0u,")]
    [InlineData("single-window-True-True-held", 0, "WriteResolvedFloat32Native(guest_range_0, 12u,")]
    [InlineData("single-window-run", 0, "WriteResolvedFloat32Native(guest_range_0, 12u,")]
    [InlineData("read-pair-window-both", 24, "PPC_PsqLKnownResolvedInline<0u, 0u, 0x00000000u>(ctx, guest_range_0, 16u,")]
    [InlineData("save-window-True", 0, "PpcSaveStackFprsInline(")]
    [InlineData("sample-between-writes-3", 0, "PpcBitCastToFloatInline(resolved_pair.first)")]
    public void LoweringRetainsTheWindowAccess(string name, int live, string helper)
    {
        var plan = FastgenWindowCases.Plans().Single(p => p.Exercise.Name == name && p.Live == live);
        var translator = new FunctionTranslator(TranslatorCppTestHarness.CreateImage((plan.Address, 0x4E800020u)));
        var bodies = Translate(translator, new TranslationOptions(EnableLeafInlining: false), plan).ToArray();
        Assert.Contains(helper, bodies[0].Code);
        if (plan.StateFree) Assert.Equal(plan.Caller, bodies[1].Address);
    }

    [Theory]
    [InlineData(0, 11)]
    [InlineData(32, 32)]
    public void StackCopiesReadOneBlockAndWriteFourDisjointBlocks(int offset, int live)
    {
        var plan = FastgenWindowCases.Plans().Single(p => p.Exercise.Name == $"stack-copies-{offset}" && p.Live == live);
        var ops = plan.Exercise.Ops;
        var span = Assert.Single(ops.OfType<IrResolveGuestMemoryRange>());
        Assert.True(span.NeedsReadAccess && span.NeedsWriteAccess);
        var reads = ops.OfType<IrResolvedLoadPair>().Select(p => p.RangeOffset).ToArray();
        var writes = ops.OfType<IrResolvedStorePair>().Select(p => p.RangeOffset);
        Assert.Equal(Enumerable.Range(0, 4).Select(i => offset + i * 8), reads);
        Assert.Equal(Enumerable.Range(0, span.Length / 8).Select(i => 8 * i), reads.Concat(writes).OrderBy(i => i));
        var saved = Assert.IsType<IrAssign>(ops[0]);
        Assert.Contains(new IrAssign("r1", IrValue.Register(saved.Destination)), ops);
        var translator = new FunctionTranslator(TranslatorCppTestHarness.CreateImage((plan.Address, 0x4E800020u)));
        var code = Assert.Single(Translate(translator, new TranslationOptions(EnableLeafInlining: false), plan)).Code;
        Assert.Contains($"ReadStackGprs<8>(guest_range_0 + {offset}u)", code);
        Assert.Contains($"WriteStackGprs<8>(guest_range_0 + {32 - offset}u,", code);
        Assert.Contains("WriteStackGprs<8>(guest_range_0 + 128u,", code);
    }

    [Theory]
    [InlineData("quad-base-held", "ReadStackGprs(")]
    [InlineData("restore-context-held", "ReadStackGprs<8>(")]
    [InlineData("save-context-held", "WriteStackGprs<8>(")]
    [InlineData("save-two-blocks-True", "WriteStackGprs<8>(")]
    [InlineData("save-two-blocks-False", "WriteStackGprs<8>(")]
    [InlineData("restore-split-sum", "ReadStackGprs<8>(")]
    public void DelayedStackTransfersKeepTheBlockOperation(string name, string helper)
    {
        var plan = FastgenWindowCases.Plans().Single(p => p.Exercise.Name == name);
        var translator = new FunctionTranslator(TranslatorCppTestHarness.CreateImage((plan.Address, 0x4E800020u)));
        var body = Translate(translator, new TranslationOptions(EnableLeafInlining: false), plan).First();
        Assert.Contains(helper, body.Code);
    }

    [Theory]
    [InlineData("held-word", "FlatRead32D<16>(")]
    [InlineData("held-base", "FlatRead32D<16>(")]
    [InlineData("held-double", "FlatReadFloat64(")]
    public void HeldLoadsRetainTheExplicitLeafAndCaller(string name, string helper)
    {
        var plan = FastgenWindowCases.Plans().Single(p => p.Exercise.Name == name);
        var translator = new FunctionTranslator(TranslatorCppTestHarness.CreateImage((plan.Address, 0x4E800020u)));
        var bodies = Translate(translator, new TranslationOptions(EnableLeafInlining: false), plan).ToArray();
        Assert.Contains(helper, bodies[0].Code);
        Assert.Equal(plan.Caller, bodies[1].Address);
        Assert.Contains($"func_{plan.Address:X8}_statefree(", bodies[1].Code);
    }

    [Theory]
    [InlineData(11)]
    [InlineData(32)]
    public void RestoringEightWordsIsTheLastUseOfTheStackWindow(int live)
    {
        var plan = FastgenWindowCases.Plans().Single(p => p.Exercise.Name == "stack-restore-last" && p.Live == live);
        var ops = plan.Exercise.Ops;
        Assert.True(plan.Exercise.BeforePressure);
        var span = Assert.Single(ops.OfType<IrResolveGuestMemoryRange>());
        var loads = ops.OfType<IrResolvedLoadPair>().ToArray();
        Assert.Equal(new[] { 0, 8, 16, 24 }, loads.Select(load => load.RangeOffset));
        var stores = ops.OfType<IrResolvedStorePair>().ToArray();
        Assert.Equal(Enumerable.Range(4, 16).Select(i => 8 * i), stores.Select(store => store.RangeOffset));
        Assert.Equal(span.Length, stores[^1].RangeOffset + 8);
        Assert.True(Array.IndexOf(ops, stores[^1]) < Array.IndexOf(ops, loads[0]));
        var translator = new FunctionTranslator(TranslatorCppTestHarness.CreateImage((plan.Address, 0x4E800020u)));
        var code = Assert.Single(Translate(translator, new TranslationOptions(EnableLeafInlining: false), plan)).Code;
        Assert.Contains("ReadStackGprs<8>(guest_range_0 + 0u)", code);
        Assert.Contains("WriteStackGprs<8>(guest_range_0 + 128u,", code);
    }

    [Theory]
    [InlineData("scalar", "PPC_PsqStKnownScalarInline<")]
    [InlineData("link", "ctx->lr =")]
    [InlineData("words", "WriteResolvedPair32(guest_range_0, 16u,")]
    public void EachGuardedTransferAlsoLowersIndependently(string transfer, string helper)
    {
        foreach (bool shared in new[] { false, true })
        {
            var plan = FastgenWindowCases.Plans().Single(p => p.Exercise.Name == $"guard-{transfer}-{shared}");
            var guards = plan.Exercise.Ops.OfType<IrStore>().Count(store => store.Address.Base == "r13");
            Assert.Equal(shared ? 2 : 1, guards);
            var translator = new FunctionTranslator(TranslatorCppTestHarness.CreateImage((plan.Address, 0x4E800020u)));
            var bodies = Translate(translator, new TranslationOptions(EnableLeafInlining: false), plan).ToArray();
            Assert.Contains(helper, bodies[0].Code);
            if (plan.StateFree) Assert.Equal(plan.Caller, bodies[1].Address);
        }
    }

    [Fact]
    public void DelayedAndLeafStoresUseTheSameAbsolutePairAddress()
    {
        var plans = FastgenWindowCases.Plans().ToDictionary(p => (p.Exercise.Name, p.Live));
        var delayed = plans[("absolute-pair-delayed", 0)];
        var leaf = plans[("absolute-pair-leaf", 0)];
        Assert.False(delayed.StateFree);
        Assert.True(leaf.StateFree);
        Assert.Equal(14, delayed.Exercise.Ops.OfType<IrLoad>().Count());
        var store = Assert.IsType<IrCall>(delayed.Exercise.Ops[^1]);
        Assert.Equal(0x80502000L, store.Arguments[0].Constant!.Value);
        var early = Assert.IsType<IrCall>(leaf.Exercise.Ops[1]);
        Assert.Equal(store.Target, early.Target);
        Assert.Equal(store.Arguments, early.Arguments);
        Assert.Equal(6, leaf.Exercise.Ops.OfType<IrBinary>().Count(op => op.Op == "mul"));
    }

    [Fact]
    public void EachPairedReadHasAnIndependentWindowWithTheSameDisplacement()
    {
        var plans = FastgenWindowCases.Plans().Where(p => p.Live == 24).ToDictionary(p => p.Exercise.Name);
        var combined = plans["read-pair-window-both"].Exercise.Ops;
        var span = Assert.Single(combined.OfType<IrResolveGuestMemoryRange>());
        Assert.True(span.NeedsReadAccess && !span.NeedsWriteAccess);
        var loads = combined.OfType<IrResolvedPsqLoad>().ToArray();
        Assert.Equal(new[] { 0, 16 }, loads.Select(l => l.RangeOffset));
        foreach (var load in loads)
        {
            string form = load.RangeOffset == 0 ? "base" : "offset";
            var single = plans[$"read-pair-window-{form}"].Exercise.Ops;
            Assert.Equal(span, Assert.Single(single.OfType<IrResolveGuestMemoryRange>()));
            Assert.Equal(load, Assert.Single(single.OfType<IrResolvedPsqLoad>()));
            Assert.InRange(load.RangeOffset, 0, span.Length - 8);
        }
    }

    [Theory]
    [InlineData(false, "r2")]
    [InlineData(true, "r13")]
    public void StackPairKeepsItsFirstWordAcrossDivision(bool shared, string lastBase)
    {
        var plan = FastgenWindowCases.Plans().Single(p => p.Exercise.Name == $"stack-pair-total-{shared}");
        var ops = plan.Exercise.Ops;
        var pair = Assert.Single(ops.OfType<IrResolvedStorePair>());
        var index = Array.IndexOf(ops, pair);
        Assert.Equal("r13", Assert.IsType<IrStore>(ops[index - 1]).Address.Base);
        Assert.Equal(lastBase, Assert.IsType<IrStore>(ops[index + 1]).Address.Base);
        Assert.Equal(new IrBinary("r6", pair.SecondSource, IrValue.Imm(13), "divu"), ops[^2]);
        Assert.Equal(new IrBinary("r6", IrValue.Register("r6"), pair.FirstSource, "add"), ops[^1]);

        var translator = new FunctionTranslator(TranslatorCppTestHarness.CreateImage((plan.Address, 0x4E800020u)));
        var code = Assert.Single(Translate(translator, new TranslationOptions(EnableLeafInlining: false), plan)).Code;
        int first = code.IndexOf("FlatWrite8D<96>(r13,", StringComparison.Ordinal);
        int write = code.IndexOf("WriteResolvedPair32(guest_range_0, 16u,", StringComparison.Ordinal);
        int last = code.IndexOf($"FlatWrite8D<104>({lastBase},", StringComparison.Ordinal);
        int divide = code.IndexOf("PPC_Divwu(", StringComparison.Ordinal);
        Assert.True(first >= 0 && first < write && write < last && last < divide, code);
    }
}
