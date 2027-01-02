using Translator.Core.CodeGen;
using Translator.Core.Ir;
using Translator.Core.Translation;
using static Translator.Tests.FastgenPressureCorpus;

namespace Translator.Tests;

internal static class FastgenLeafCases
{
    internal const uint Start = 0x81200000;
    private static IrValue R(int i) => IrValue.Register($"r{i}");
    private static IrValue F(int i) => IrValue.Register($"f{i}");
    private static IrCall Call(uint target) => new("", $"func_{target:X8}", []);

    internal static IEnumerable<Plan> Plans()
    {
        uint pc = Start;
        Plan Next(Exercise exercise, int live = 0, bool jump = false)
        {
            var plan = new Plan(pc, exercise, live, jump);
            pc += 0x200;
            return plan;
        }

        // each inner leaf is emitted before any wrapper uses its native signature.
        var targets = new List<uint>();
        for (int results = 0; results <= 4; results++)
        {
            var ops = new List<IrInstruction> { new IrStore(new IrAddress("r3", 0), R(4), 4) };
            for (int i = 0; i < results; i++)
                ops.Add(new IrBinary($"r{i + 3}", R(i + 3), IrValue.Imm(i + 1), "add"));
            var inner = Next(new Exercise($"inner-{results}", [.. ops]));
            targets.Add(inner.Address);
            yield return inner;
            var call = Call(inner.Address);
            yield return Next(new Exercise($"forward-{results}", [call]));
            if (results == 1)
                yield return Next(new Exercise("discard-word", [call], CallerOverwritesR3: true));

            // the saved value has two uses after the call, so it can occupy a callee-saved
            // register even when the call needs no stack slots of its own.
            foreach (int live in new[] { 0, 3, 6, 10, 16, 24 })
            {
                var saved = IrValue.Register("saved");
                var wrapper = new Exercise($"combine-{results}", [
                    new IrBinary("saved", R(3), R(4), "xor"),
                    call,
                    new IrBinary("r3", results == 0 ? IrValue.Imm(1) : R(3), saved, "add"),
                    new IrBinary("r3", R(3), saved, "xor")
                ]);
                yield return Next(wrapper, live);
                if (live == 0) continue;
                yield return Next(new Exercise($"pressure-{results}", [call]), live);
            }
        }

        foreach (var (exercise, live) in Devices())
            yield return Next(exercise, live);
        foreach (var (exercise, live, jump) in Boundaries())
            yield return Next(exercise, live, jump);

        const uint continuation = 0x80080100;
        foreach (int live in new[] { 0, 24 })
        foreach (bool save in new[] { false, true })
        {
            var body = new List<IrInstruction>();
            if (save) body.Add(new IrBinary("saved", R(3), R(4), "xor"));
            body.Add(new IrAssign("lr", IrValue.Imm(pc + 4)));
            body.Add(Call(continuation));
            if (save)
            {
                body.Add(new IrBinary("r3", R(3), IrValue.Register("saved"), "add"));
                body.Add(new IrBinary("r3", R(3), IrValue.Register("saved"), "xor"));
            }
            yield return Next(new Exercise($"resume-{save}", [.. body], StateFree: false,
                LrContinuationTarget: continuation), live);
        }

        // keep the pointer live across division, then pass it to a store with
        // either no result, one word, or two packed results.
        for (int results = 0; results <= 2; results++)
            yield return Next(new Exercise($"quotient-store-{results}", [
                new IrBinary("r4", R(4), IrValue.Imm(13), "divu"),
                Call(targets[results])
            ]));

        var savedWord = IrValue.Register("saved");
        var saveWord = new IrBinary("saved", R(3), R(4), "xor");
        var mix = new IrBinary("r3", R(3), savedWord, "xor");
        yield return Next(new Exercise("quotient-mix", [
            saveWord, new IrBinary("r3", R(4), IrValue.Imm(13), "divu"),
            new IrBinary("r3", R(3), savedWord, "add"), mix
        ]));
        // the typed native consumes the old argument registers. only saved has
        // to survive, unlike calls that use both r3 and saved after returning.
        yield return Next(new Exercise("typed-replace", [
            saveWord, Call(0x8008E080), new IrBinary("r3", savedWord, IrValue.Imm(1), "add"), mix
        ], StateFree: false));
        yield return Next(new Exercise("native-under-pressure", [Call(0x8008E100)], StateFree: false), 24);

        foreach (var target in FastgenCallCorpus.Variants.Where(v => v.Symbol is "increment_twice" or "read_status"))
            yield return Next(new Exercise($"packed-{target.Symbol}", [
                saveWord, Call(target.Address), new IrBinary("r3", R(3), savedWord, "add"), mix
            ], StateFree: false));

        // the landing check precedes these reads. keep several incoming arguments
        // live through it, and publish their checksum before marking the frame.
        var checksum = IrValue.Register("checksum");
        var header = new List<IrInstruction> { new IrAssign("checksum", IrValue.Imm(0)) };
        foreach (string operation in new[] { "add", "xor", "add" })
        for (int i = 3; i <= 8; i++)
            header.Add(new IrBinary("checksum", checksum, R(i), operation));
        header.Add(new IrStore(new IrAddress("r1", -4), checksum, 4));
        foreach (int live in new[] { 0, 24 })
            yield return Next(new Exercise("jump-checksum", [
                new IrBinary("r3", R(3), R(4), "add")
            ], BeforeJump: [.. header]), live, true);

        // one word survives the FIFO call and is reused twice. on System V the
        // push for its saved register supplies the required stack alignment.
        yield return Next(new Exercise("fifo-mix", [
            saveWord,
            new IrAssign("r3", IrValue.Imm(0xCC008000)),
            new IrStore(new IrAddress("r3", 0), R(4), 4),
            new IrBinary("r3", savedWord, IrValue.Imm(1), "add"),
            mix
        ]));

        // the quotient goes to the stack. the original arguments still go to the void leaf.
        yield return Next(new Exercise("save-quotient-tail", [
            new IrBinary("quotient", R(3), R(4), "divu"),
            new IrStore(new IrAddress("r1", 16), IrValue.Register("quotient"), 4),
            Call(targets[0])
        ]));
        yield return Next(new Exercise("jump-stack-tag", [
            new IrStore(new IrAddress("r1", 12), IrValue.Imm(31), 4)
        ], BeforePressure: true), live: 10, jump: true);

        foreach (bool wrap in new[] { false, true })
        {
            const string range = "guest_range_0";
            // the range can wrap, but each scalar access stays on one side of the boundary.
            IrInstruction[] stack = [
                new IrAssign("saved_stack", R(1)),
                new IrBinary("r1", R(3), IrValue.Imm(4), "and"),
                new IrBinary("r1", R(1), IrValue.Imm(wrap ? -8L : 0x80502000L), "or"),
                new IrResolveGuestMemoryRange(range, R(1), 0, 16, false, true)
            ];
            var restore = new IrAssign("r1", IrValue.Register("saved_stack"));
            yield return Next(new Exercise($"stack-quotient-{wrap}", [
                new IrBinary("r4", R(4), IrValue.Imm(13), "divu"),
                .. stack,
                new IrResolvedStore(range, new IrAddress("r1", 0), 0, R(4), 4),
                new IrResolvedStore(range, new IrAddress("r1", 12), 12, R(4), 4),
                restore
            ]));

            // hold a single across division in one version of the same record.
            foreach (bool held in new[] { false, true })
            {
                IrInstruction[] work = held ? [new IrBinary("r4", R(4), IrValue.Imm(13), "divu")] : [];
                yield return Next(new Exercise($"stack-record-{wrap}-{held}", [
                    new IrLoad("f1", new IrAddress("r1", 16), 4),
                    .. work,
                    .. stack,
                    new IrResolvedStore(range, new IrAddress("r1", 0), 0, IrValue.Imm(3), 1),
                    new IrResolvedStore(range, new IrAddress("r1", 2), 2, IrValue.Imm(37), 2),
                    new IrResolvedStore(range, new IrAddress("r1", 4), 4, F(1), 4),
                    new IrResolvedStore(range, new IrAddress("r1", 12), 12, F(1), 4),
                    restore
                ]));
            }
        }
    }

    private static IEnumerable<(Exercise, int)> Devices()
    {
        var fifo = new IrAssign("r3", IrValue.Imm(0xCC008000));
        static IrStore Write(IrValue value, int width) => new(new IrAddress("r3", 0), value, width);
        foreach (int live in new[] { 0, 8, 16, 24 })
        {
            // the second argument is live across a helper call. four stores or more
            // instead exercise the local byte buffer and its address argument.
            foreach (int width in new[] { 1, 2, 4 })
                yield return (new Exercise($"writes-{width}", [fifo, Write(R(4), width), Write(R(5), width)]), live);
            yield return (new Exercise("command", [fifo, Write(R(4), 1), Write(R(5), 4), Write(R(7), 4)]), live);
            yield return (new Exercise("burst", [fifo, Write(R(4), 1), Write(R(5), 2),
                Write(R(4), 4), Write(R(5), 1)]), live);
            yield return (new Exercise("float-burst", [fifo, Write(F(1), 4), Write(F(2), 4),
                Write(F(1), 4), Write(F(2), 4)]), live);
            yield return (new Exercise("paired-words", [new IrBinary("f1", R(4), R(5), "fpr_words")]), live);
            yield return (new Exercise("low-word", [
                new IrBinary("r3", F(1), IrValue.Imm(0), "fpr_low_word")
            ]), live);
            yield return (new Exercise("convert-and-mix", [
                new IrBinary("saved", R(3), R(4), "xor"),
                new IrBinary("f1", F(2), IrValue.Imm(0), "fctiwz"),
                // let stack elision introduce the integer low word after type classification.
                new IrStore(new IrAddress("r1", -16), F(1), 8),
                new IrLoad("r3", new IrAddress("r1", -12), 4),
                new IrBinary("r3", R(3), IrValue.Register("saved"), "add"),
                new IrBinary("r3", R(3), IrValue.Register("saved"), "xor")
            ]), live);
        }
    }

    private static IEnumerable<(Exercise, int, bool)> Boundaries()
    {
        // the first two targets swap which body writes f31. the callback and raw override
        // keep the dynamic lookup, with and without an all-register guard.
        foreach (uint target in new uint[] { 0x80200040, 0x802000C0, 0x80200240, 0x802002E0, 0x80080100, 0x8008E000,
                     0x8008E040, 0x8008E080, 0x8008E140, 0x8008E180 })
        foreach (int live in new[] { 0, 6, 24 })
        {
            var call = new Exercise($"boundary-{target:X8}", [Call(target)], StateFree: false);
            yield return (call, live, true);
            yield return (call, live, false);
            var saved = IrValue.Register("saved");
            yield return (new Exercise($"saved-{target:X8}", [
                new IrBinary("saved", R(3), R(4), "xor"), Call(target),
                new IrBinary("r3", R(3), saved, "add"), new IrBinary("r3", R(3), saved, "xor")
            ], StateFree: false), live, false);
        }
        foreach (int live in new[] { 0, 24 })
            yield return (new Exercise("indirect", [
                new IrAssign("ctr", IrValue.Imm(0x80080100)),
                new IrIndirectCall("", IrValue.Register("ctr"), [])
            ], StateFree: false), live, true);
    }
}

[Collection(nameof(GuestSaveRestoreThunkOverride))]
public sealed class FastgenLeafCasesTests
{
    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public void BothStackRecordsKeepTheirScalarStoresWhenTheRangeWraps(bool held)
    {
        var plans = FastgenLeafCases.Plans().ToArray();
        Plan Record(bool wrap) => plans.Single(p => p.Exercise.Name == $"stack-record-{wrap}-{held}");
        var inside = Record(false);
        var wrapped = Record(true);
        var stores = wrapped.Exercise.Ops.OfType<IrResolvedStore>().ToArray();
        Assert.Equal(inside.Exercise.Ops.OfType<IrResolvedStore>().ToArray(), stores);
        Assert.Equal(new[] { 1, 2, 4, 4 }, stores.Select(s => s.SizeBytes));
        var range = Assert.Single(wrapped.Exercise.Ops.OfType<IrResolveGuestMemoryRange>());
        foreach (uint start in new[] { 0xFFFFFFF8u, 0xFFFFFFFCu })
        {
            Assert.True(start + (ulong)range.Length > 1UL << 32);
            foreach (var store in stores)
            {
                uint at = unchecked(start + (uint)store.RangeOffset);
                Assert.True(at + (ulong)store.SizeBytes <= 1UL << 32);
            }
        }
    }

    [Fact]
    public void SavingTheQuotientLeavesBothTailArgumentsIntact()
    {
        var region = new Dictionary<uint, GuestStateFreeEmissionFacts>();
        var options = new TranslationOptions(EnableLeafInlining: false);
        var plans = FastgenLeafCases.Plans().ToArray();
        var inner = plans.Single(p => p.Exercise.Name == "inner-0");
        var wrapper = plans.Single(p => p.Exercise.Name == "save-quotient-tail");
        var translator = new FunctionTranslator(TranslatorCppTestHarness.CreateImage(
            (inner.Address, 0x4E800020u), (wrapper.Address, 0x4E800020u)));
        _ = Translate(translator, options, inner, region).ToArray();
        var bodies = Translate(translator, options, wrapper, region).ToArray();
        var leaf = region[wrapper.Address];
        Assert.Equal(0u, leaf.Contract.GprPossibleWriteMask);
        var code = bodies[0].Code;
        int start = code.IndexOf("MKW_STATE_FREE_CALL " + leaf.Symbol + "(", StringComparison.Ordinal);
        Assert.True(start >= 0);
        var clone = code[start..];
        int division = clone.IndexOf("PPC_Divwu(", StringComparison.Ordinal);
        int save = clone.IndexOf("FlatWriteRam32D<16>(cached_r1,", StringComparison.Ordinal);
        int call = clone.IndexOf($"{region[inner.Address].Symbol}(cached_r3, cached_r4);", StringComparison.Ordinal);
        Assert.True(division >= 0 && save > division && call > save);
        Assert.Contains(leaf.Symbol + "(", bodies[1].Code);
    }

    [Fact]
    public void FifoWriteKeepsOneResultLiveThroughTheDeviceCall()
    {
        var plan = FastgenLeafCases.Plans().Single(p => p.Exercise.Name == "fifo-mix");
        var translator = new FunctionTranslator(TranslatorCppTestHarness.CreateImage((plan.Address, 0x4E800020u)));
        var bodies = Translate(translator, new TranslationOptions(EnableLeafInlining: false), plan).ToArray();
        var symbol = $"func_{plan.Address:X8}_statefree(";
        var source = bodies[0].Code;
        int split = source.IndexOf("MKW_STATE_FREE_CALL " + symbol, StringComparison.Ordinal);
        Assert.True(split > 0);
        Check(source[..split], "");
        Check(source[split..], "cached_");
        Assert.Contains(" = " + symbol, bodies[1].Code);

        static void Check(string body, string prefix)
        {
            int save = body.IndexOf($"saved_0 = ({prefix}r3 ^ {prefix}r4);", StringComparison.Ordinal);
            int write = body.IndexOf($"GX_HLE_FIFO_Write32(static_cast<uint32_t>({prefix}r4));", StringComparison.Ordinal);
            int add = body.IndexOf($"{prefix}r3 = (saved_0 + 1);", StringComparison.Ordinal);
            int mix = body.IndexOf($"{prefix}r3 = ({prefix}r3 ^ saved_0);", StringComparison.Ordinal);
            Assert.True(save >= 0 && write > save && add > write && mix > add);
        }
    }
}
