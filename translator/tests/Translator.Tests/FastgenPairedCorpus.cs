using Translator.Core.Analysis;
using Translator.Core.CodeGen;
using Translator.Core.Translation;

namespace Translator.Tests;

/// <summary>
/// Programs for paired lanes that cross calls and joins, and for quantization registers that change
/// while a function holds them in a local.
/// </summary>
internal static class FastgenPairedCorpus
{
    private const uint First = 0x80300000;
    private const uint Stride = 0x100;
    private const uint Return = 0x4E800020;
    private const uint Increment = 0x38C60001;
    private const uint Compare = 0x2C050000;
    private const uint Skip1 = 0x41820008;
    private const uint Skip2 = 0x4182000C;
    private const uint SetGqr2 = 0x7CB2E3A6;

    private const uint Neutral = First;
    private const uint ReadsPair = First + Stride;
    private const uint ReadsScalar = First + 2 * Stride;
    private const uint WritesGqr = First + 3 * Stride;
    private const uint FirstCaller = First + 4 * Stride;

    private static readonly TranslationOptions Standard = new(EnableLeafInlining: false);
    private static readonly TranslationOptions FloatPairs = Standard with
    {
        GqrInvariants = new Dictionary<string, uint> { ["gqr0"] = 0 }
    };

    // an integer format in both halves, unknown to the translator but always a valid one.
    private static readonly uint[] AnyFormat = [0x70A50003, 0x60A50004, 0x50A5801E];

    // no caller comes before a callee, so a call is never taken for a branch over data.
    private static readonly (uint Address, uint[] Words, TranslationOptions Options)[] Callees =
    [
        (Neutral, [Increment, Return], Standard),
        (ReadsPair, [Psq(60, 7, 4, 0, 0), Return], FloatPairs),
        (ReadsScalar, [D(54, 7, 4, 0), Return], Standard),
        (WritesGqr, [.. AnyFormat, SetGqr2, Return], Standard)
    ];

    /// <summary>One program with the text its C++ must have, and the text it must not have.</summary>
    private sealed record Body(TranslationOptions Options, uint[] Words, string[] Expected, params string[] Absent);

    public static IEnumerable<(uint Address, uint[] Words, TranslationOptions Options)> Programs() =>
        Callees.Concat(Callers().Select(caller => (caller.Address, caller.Body.Words, caller.Body.Options)));

    /// <summary>Checks the emitted shards, so a program cannot quietly stop reaching its form.</summary>
    public static void Verify(string generated)
    {
        var shards = Path.Combine(generated, "build_shards");
        var rows = File.ReadAllLines(Path.Combine(shards, "fastgen.tsv")).Skip(1).Select(row => row.Split('\t'))
            .Where(row => row[1] == "function" && row[0] is "base" or "shared").ToLookup(row => row[3], row => row[2]);
        foreach (var (address, body) in Callers())
        {
            var symbol = $"func_{address:X8}";
            var source = File.ReadAllText(Path.Combine(shards, Assert.Single(rows[symbol]))).ReplaceLineEndings("\n");
            var start = source.IndexOf($"#line 1 \"{symbol}.cpp\"\n", StringComparison.Ordinal);
            Assert.True(start >= 0, $"{symbol} has no source");
            var end = source.IndexOf("#line 1 \"", start + 1, StringComparison.Ordinal);
            var code = end < 0 ? source[start..] : source[start..end];
            var wrong = body.Expected.Where(text => !code.Contains(text, StringComparison.Ordinal))
                .Select(text => $"missing '{text.Trim()}'")
                .Concat(body.Absent.Where(text => code.Contains(text, StringComparison.Ordinal))
                    .Select(text => $"unexpected '{text.Trim()}'")).ToArray();
            Assert.True(wrong.Length == 0, $"{symbol}: {string.Join(", ", wrong)}");
        }
    }

    private static IEnumerable<(uint Address, Body Body)> Callers()
    {
        var address = FirstCaller;
        foreach (var at in PackedArguments().Concat(ScalarArguments()).Concat(QuantizationWrites())
                     .Concat(ExtendedLanes()).Concat(Joins()).Concat(SavedLanes()).Concat(NativeSingles()))
        {
            yield return (address, at(address));
            address += Stride;
        }
    }

    private static Func<uint, Body> Check(TranslationOptions options, uint[] words, string[] expected, params string[] absent) =>
        _ => new(options, words, expected, absent);

    private static IEnumerable<Func<uint, Body>> PackedArguments()
    {
        // both lanes come from doubles. a callee that reads the pair needs them packed, others do not.
        const string packed = "PPC_PsMerge00Inline(";
        const string separate = "PpcRoundPs0Inline(";
        Func<uint, Body> Merge(uint callee, TranslationOptions options, string expected, string absent) => address =>
        {
            uint[] before = [D(50, 3, 3, 0), D(50, 4, 3, 8), Ps(528, 7, 3, 4), Compare, Skip1, Increment];
            return new(options, [.. before, CallAfter(address, before, callee), Return], [expected], absent);
        };
        var pair = FloatPairs with { GuestAbiContracts = Contract(ReadsPair) };
        yield return Merge(ReadsPair, FloatPairs, packed, separate);
        yield return Merge(ReadsPair, pair, packed, separate);
        yield return Merge(ReadsPair, pair with { ModOverridableCallTargets = new HashSet<uint> { ReadsPair } }, packed, separate);
        yield return Merge(ReadsScalar, FloatPairs, separate, packed);
        yield return Merge(Neutral, FloatPairs with { GuestAbiContracts = Contract(Neutral) }, separate, packed);

        yield return address =>
        {
            // a save thunk takes no arguments, and r11 is where it writes.
            var thunk = Assert.IsType<GuestSaveRestoreThunkRange>(GuestSaveRestoreThunks.Current.SaveFpr).BaseAddress;
            uint[] before = [D(50, 3, 3, 0), D(50, 4, 3, 8), Ps(528, 7, 3, 4), 0x39610060];
            return new(FloatPairs, [.. before, CallAfter(address, before, thunk), Psq(60, 7, 4, 0, 0), Return], [separate], packed);
        };
        yield return address =>
        {
            // the second lane stays in its local across a call that writes no floats.
            uint[] before = [Psq(56, 5, 3, 0, 0), D(50, 5, 3, 8)];
            return new(FloatPairs with { GuestAbiContracts = Contract(Neutral) },
                [.. before, CallAfter(address, before, Neutral), Ps(72, 7, 0, 5), Psq(60, 7, 4, 0, 0), Return],
                ["fpr_ps1_5 = PpcGetPs1Inline(", "PpcExtendedPs1{fpr_ps1_5}"]);
        };
    }

    private static IEnumerable<Func<uint, Body>> ScalarArguments()
    {
        // a loaded pair is unpacked for a callee that reads a scalar, known or not.
        yield return address => new(FloatPairs, [Psq(56, 7, 3, 0, 0), Call(address + 4, ReadsScalar), Return],
            ["PPC_PsToScalarInline(ctx->fpr[7].d)"]);
        foreach (var jump in new uint[] { 0x4E800421, 0x4E800420 })
            yield return _ => new(FloatPairs, [Psq(56, 2, 3, 0, 0), .. SetCounter(Neutral), jump, Return],
                ["PPC_PsToScalarInline(ctx->fpr[2].d)"]);
    }

    private static IEnumerable<Func<uint, Body>> QuantizationWrites()
    {
        // gqr2 is read once at the entry, and again behind everything that can change it.
        const string reload = "\n    mkw_gqr2 = ctx->gqr[2];";
        Func<uint, Body> Between(bool reloads, TranslationOptions options, Func<uint, uint[]> middle) => address =>
        {
            uint[] words = [Psq(56, 2, 3, 0, 2), .. middle(address + 4), Psq(60, 2, 4, 0, 2), Return];
            const string entry = "uint32_t mkw_gqr2 = ctx->gqr[2];";
            return reloads ? new(options, words, [entry, reload]) : new(options, words, [entry], reload);
        };
        TranslationOptions Writes(uint callee, byte mask) =>
            Standard with { GqrCalleeWriteMasks = new Dictionary<uint, byte> { [callee] = mask } };

        yield return Between(true, Standard, _ => [.. AnyFormat, SetGqr2]);
        // only one way into the store changes it.
        yield return Between(true, Standard, _ => [.. AnyFormat, 0x2C070000, Skip1, SetGqr2]);
        yield return Between(true, Standard, address => [Call(address, WritesGqr)]);
        yield return Between(true, Writes(WritesGqr, 1 << 2), address => [Call(address, WritesGqr)]);
        yield return Between(false, Writes(Neutral, 0), address => [Call(address, Neutral)]);
        yield return Between(true, Standard, _ => [.. SetCounter(WritesGqr), 0x4E800421]);
        yield return Between(true, Standard, _ => [0x44000002]);
        // mtspr 272 is an ordinary register.
        yield return Between(false, Standard, _ => [0x7CB043A6]);
    }

    private static IEnumerable<Func<uint, Body>> ExtendedLanes()
    {
        // a scalar move replaces the first lane and keeps the extended second one.
        uint[] merge = [D(50, 2, 3, 0), Ps(528, 5, 2, 2)];
        yield return Check(FloatPairs, [.. merge, X(63, 72, 5, 0, 3), Psq(60, 5, 4, 0, 0), Return],
            ["PpcExtendedPs1 fpr_ps1_5{};"]);
        yield return Check(FloatPairs, [Psq(56, 6, 3, 8, 0), .. merge, X(63, 72, 5, 0, 6), Psq(60, 5, 4, 0, 0), Return],
            ["PpcExtendedPs1 fpr_ps1_5{};"]);
        // nothing reads the second lane, so only the first one is written.
        foreach (uint xo in new uint[] { 40, 72, 136, 264 })
            yield return Check(FloatPairs, [D(50, 2, 3, 0), Ps(xo, 1, 0, 2), D(54, 1, 4, 0), Return],
                ["PpcRoundPs0Inline("], "fpr_ps1_");
        yield return Check(FloatPairs, [D(50, 2, 3, 0), D(50, 3, 3, 8), Ps(528, 1, 2, 3), D(54, 1, 4, 0), Return],
            ["PpcRoundPs0Inline("], "fpr_ps1_");
    }

    private static IEnumerable<Func<uint, Body>> Joins()
    {
        // the way around the arm brings in whatever the register held before.
        const string pair = "\n        fpr_ps1_5 = PpcGetPs1Inline(";
        const string scalar = "\n        fpr_ps1_5 = PpcNarrowPairedOperandInline(";
        const string split = " = PPC_PsToScalarInline(";
        uint[] use = [Ps(72, 7, 0, 5), Psq(60, 7, 4, 0, 0), Return];
        uint[] merge = [Compare, Skip2, D(50, 3, 3, 0), Ps(528, 5, 3, 3)];
        yield return Check(FloatPairs, [.. merge, Ps(72, 7, 0, 5), Ps(624, 10, 7, 7), Psq(60, 10, 4, 0, 0), Return], [pair, split]);
        // here the caller passed a scalar, because the function stores it as a double.
        yield return Check(FloatPairs, [.. merge, D(54, 5, 4, 8), .. use], [scalar], split);
        yield return Check(FloatPairs, [D(50, 5, 3, 0), Compare, Skip1, Psq(56, 5, 3, 8, 0), .. use], [scalar]);
        // two turns of a loop. f31 belongs to the caller until the first pair is loaded.
        yield return Check(FloatPairs,
        [
            0x38C00002, Compare, Skip1, Psq(56, 31, 3, 0, 0), Psq(60, 31, 4, 0, 0), D(50, 31, 3, 8),
            0x38A00000, 0x34C6FFFF, 0x4082FFE4, Return
        ], ["fpr_ps1_31 = PpcNarrowPairedOperandInline("]);
        // an unknown callee can write the register, but the pair from before the call is still packed.
        yield return address => new(FloatPairs,
            [Psq(56, 5, 3, 0, 0), Call(address + 4, Neutral), Compare, Skip2, Psq(56, 5, 3, 8, 0), D(50, 5, 3, 16), .. use], [pair]);
    }

    private static IEnumerable<Func<uint, Body>> SavedLanes()
    {
        // the second lane is saved where the whole register was written, whichever form that had.
        uint[] use = [D(50, 5, 3, 8), Ps(72, 7, 0, 5), Psq(60, 7, 4, 0, 0), Return];
        yield return Check(FloatPairs, [D(48, 5, 3, 0), .. use], ["fpr_ps1_5 = PpcNarrowPairedOperandInline("]);
        yield return Check(FloatPairs, [D(48, 5, 3, 0), D(52, 5, 4, 16), .. use], ["fpr_ps1_5 = fpr_single_5;"]);
        yield return Check(FloatPairs,
            [Psq(56, 5, 3, 0, 0), Ps(21, 6, 5, 5), D(50, 5, 3, 8), Ps(21, 7, 5, 6), Psq(60, 7, 4, 0, 0), Return],
            ["fpr_ps1_5 = PpcGetPs1Inline(fpr_pair_5);"]);
    }

    private static IEnumerable<Func<uint, Body>> NativeSingles()
    {
        // every other word, so that no two neighbours combine.
        var slots = Enumerable.Range(0, 8).Select(i => (Register: 1 + (uint)i, Offset: i * 8)).ToArray();
        yield return Check(Standard,
        [
            .. slots.Select(slot => D(48, slot.Register, 3, slot.Offset)),
            .. slots.Select(slot => D(52, slot.Register, 4, slot.Offset)), Return
        ], ["PpcBitCastToFloatInline(MemoryInline::ReadResolved32("]);
        // the compare already widened f1, so the copy takes both forms.
        yield return Check(Standard,
            [D(48, 1, 3, 0), X(63, 0, 0, 1, 3), X(63, 72, 2, 0, 1), D(52, 2, 4, 0), D(54, 2, 4, 8), 0x7C600026, Return],
            ["f2.d = f1.d;", "fpr_single_2 = fpr_single_1;"]);
    }

    private static Dictionary<uint, GuestAbiContract> Contract(uint address)
    {
        var (_, words, options) = Assert.Single(Callees, callee => callee.Address == address);
        var translator = new FunctionTranslator(TranslatorCppTestHarness.CreateImage(
            words.Select((word, index) => (address + (uint)index * 4, word)).ToArray()), guardCode: true);
        var function = translator.Discover(address, options).Ssa.Function;
        return new() { [address] = CxxLinearCodeGenerator.WithLeafCallFacts(function, GuestAbiContractAnalyzer.Analyze(function)) };
    }

    private static uint[] SetCounter(uint target) =>
        [0x3D800000 | (target >> 16), 0x618C0000 | (target & 0xFFFF), 0x7D8903A6];

    private static uint D(uint opcode, uint register, uint address, int offset) =>
        (opcode << 26) | (register << 21) | (address << 16) | unchecked((ushort)offset);

    private static uint X(uint opcode, uint extended, uint d, uint a, uint b) =>
        (opcode << 26) | (d << 21) | (a << 16) | (b << 11) | (extended << 1);

    private static uint Ps(uint extended, uint d, uint a, uint b) => X(4, extended, d, a, b);

    private static uint Psq(uint opcode, uint register, uint address, int offset, uint gqr) =>
        D(opcode, register, address, 0) | (gqr << 12) | (unchecked((uint)offset) & 0xFFF);

    private static uint Call(uint from, uint to) => 0x48000001 | (unchecked(to - from) & 0x03FFFFFC);

    private static uint CallAfter(uint address, uint[] before, uint to) => Call(address + (uint)before.Length * 4, to);
}
