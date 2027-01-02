using Translator.Core.Ir;
using Translator.Core.Translation;
using static Translator.Tests.FastgenCaseCorpus;
using static Translator.Tests.FastgenPressureCorpus;

namespace Translator.Tests;

[Collection(nameof(GuestSaveRestoreThunkOverride))]
public sealed class FastgenExtraTests
{
    private static Plan[] Cases() =>
    [
        .. Band(FastgenTransferCases.First, FastgenTransferCases.Plans(), FastgenTransferCases.RowBudget),
        .. Band(0x80A00000, FastgenIntegerCases.Plans()),
        .. Band(0x80B00000, FastgenFloatCases.Plans()),
        .. Band(0x80C00000, FastgenRangeCases.Plans()),
        .. Band(FastgenExtraCallCases.Start, FastgenExtraCallCases.Plans())
    ];

    [Fact]
    public void ExtraEntriesAndCallersHaveDistinctAddresses()
        => AssertDistinct(Cases());

    [Fact]
    public void BranchCasesCanKeepTheirComparedFieldLive()
    {
        var exercise = new Exercise("branch", [
            new IrSetCrField(0, IrValue.Register("r4"), IrValue.Imm(7), false)
        ], Condition: "blt");
        var plan = new Plan(FastgenExtraCallCases.Start, exercise, 0, false);
        var existing = Function(plan);
        var preserved = Function(plan with { Exercise = exercise with { PreserveCr = true } });
        Assert.Single(existing.Blocks.Single(b => b.Label == "finish").Instructions.OfType<IrSetCrField>());
        Assert.Empty(preserved.Blocks.Single(b => b.Label == "finish").Instructions.OfType<IrSetCrField>());
        Assert.Single(preserved.Blocks.Single(b => b.Label == "entry").Instructions.OfType<IrSetCrField>());
    }

    [Theory]
    [InlineData(1)]
    [InlineData(2)]
    [InlineData(4)]
    public void FifoCallsUseTheDeviceHelper(int width)
    {
        var plan = FastgenExtraCallCases.Plans().Single(p => p.Exercise.Name == $"fifo-{width}" && p.Live == 24);
        var translator = new FunctionTranslator(TranslatorCppTestHarness.CreateImage((plan.Address, 0x4E800020u)));
        var bodies = Translate(translator, new TranslationOptions(EnableLeafInlining: false), plan).ToArray();
        Assert.Contains($"GX_HLE_FIFO_Write{width * 8}(", bodies[0].Code, StringComparison.Ordinal);
        Assert.Contains($"func_{plan.Address:X8}_statefree(", bodies[1].Code, StringComparison.Ordinal);
    }

    [Fact]
    public void IndependentConstantStoresReachTheLeafAndItsCaller()
    {
        var cases = FastgenExtraCallCases.Plans().ToArray();
        foreach (int width in new[] { 1, 2, 4 })
        foreach (int offset in new[] { 0, 12 })
        {
            var plan = Assert.Single(cases, p => p.Exercise.Name == $"store-copy-read-{width}-{offset}");
            var translator = new FunctionTranslator(TranslatorCppTestHarness.CreateImage((plan.Address, 0x4E800020u)));
            var bodies = Translate(translator, new TranslationOptions(EnableLeafInlining: false), plan).ToArray();
            var suffix = offset == 0 ? "" : $"D<{offset}>";
            var write = $"MemoryInline::FlatWrite{width * 8}{suffix}(cached_r3, ";
            Assert.Contains(write, bodies[0].Code, StringComparison.Ordinal);
            Assert.Contains($"func_{plan.Address:X8}_statefree(", bodies[1].Code, StringComparison.Ordinal);
        }
    }

    [Fact]
    public void ABaseBodyCannotSubstituteForItsMissingModBody()
    {
        string[] rows =
        [
            "base\tfunction\tbase.cpp\tfunc_80D00000",
            "shared\tvariant\tleaf.cpp\tfunc_80D00000_statefree",
            "shared\tfunction\tcaller.cpp\tfunc_80D00100"
        ];
        var entry = ("function", "func_80D00000");
        Assert.Contains(entry, Entries(rows, "base"));
        var mod = Entries(rows, "mod");
        Assert.DoesNotContain(entry, mod);
        Assert.Contains(("variant", "func_80D00000_statefree"), mod);
        Assert.Contains(("function", "func_80D00100"), mod);
        Assert.Contains(entry, Entries(rows.Append("mod\tfunction\tmod.cpp\tfunc_80D00000"), "mod"));
    }

    [Fact]
    public void ExportExtraCorpus()
    {
        var root = Environment.GetEnvironmentVariable("WIICOMPILED_FASTGEN_EXTRA");
        if (string.IsNullOrWhiteSpace(root)) return;
        Export(root, Cases());
    }
}
