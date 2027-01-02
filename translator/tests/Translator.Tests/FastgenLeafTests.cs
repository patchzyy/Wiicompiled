using Translator.Core.Analysis;
using Translator.Core.CodeGen;
using Translator.Core.Translation;
using static Translator.Tests.FastgenPressureCorpus;

namespace Translator.Tests;

[Collection(nameof(GuestSaveRestoreThunkOverride))]
public sealed class FastgenLeafTests
{
    private static Plan Case(string name, int live = 0) =>
        FastgenLeafCases.Plans().Single(p => p.Exercise.Name == name && p.Live == live);

    private static (uint Address, string Code)[] Lower(Plan plan, Dictionary<uint, GuestStateFreeEmissionFacts> region)
    {
        var translator = new FunctionTranslator(TranslatorCppTestHarness.CreateImage((plan.Address, 0x4E800020u)));
        return Translate(translator, new TranslationOptions(EnableLeafInlining: false), plan, region).ToArray();
    }

    private static string CloneBody(Plan plan, string source)
    {
        var marker = $"MKW_STATE_FREE_CALL func_{plan.Address:X8}_statefree(";
        int start = source.IndexOf(marker, StringComparison.Ordinal);
        Assert.True(start >= 0, plan.Exercise.Name);
        return source[start..];
    }

    [Theory]
    [InlineData(0)]
    [InlineData(1)]
    [InlineData(2)]
    [InlineData(3)]
    [InlineData(4)]
    public void WrappersForwardTheEmittedRegisters(int results)
    {
        var inner = Case($"inner-{results}");
        var wrapper = Case($"forward-{results}");
        var region = new Dictionary<uint, GuestStateFreeEmissionFacts>();
        Lower(inner, region);
        var bodies = Lower(wrapper, region);
        var target = region[inner.Address];
        Assert.Equal(((1u << results) - 1) << 3, target.Contract.GprPossibleWriteMask);
        Assert.Equal(target.Contract.GprPossibleWriteMask, region[wrapper.Address].Contract.GprPossibleWriteMask);
        var clone = CloneBody(wrapper, bodies[0].Code);
        Assert.Contains(target.Symbol + "(", clone);
        Assert.DoesNotContain("MkwStateFreeAbiEnabled(", clone);
        Assert.DoesNotContain("ctx->", clone);
        Assert.Contains(region[wrapper.Address].Symbol + "(", bodies[1].Code);
    }

    [Fact]
    public void QuotientStoresPassTheOriginalPointerAcrossDivision()
    {
        for (int results = 0; results <= 2; results++)
        {
            var region = new Dictionary<uint, GuestStateFreeEmissionFacts>();
            var inner = Case($"inner-{results}");
            var wrapper = Case($"quotient-store-{results}");
            Lower(inner, region);
            var bodies = Lower(wrapper, region);
            var clone = CloneBody(wrapper, bodies[0].Code);
            int division = clone.IndexOf("cached_r4 = PPC_Divwu(", StringComparison.Ordinal);
            int store = clone.IndexOf($"{region[inner.Address].Symbol}(cached_r3, cached_r4)", StringComparison.Ordinal);
            Assert.True(division >= 0 && store > division);
            Assert.Contains(region[wrapper.Address].Symbol + "(", bodies[1].Code);
        }
    }

    [Fact]
    public void OneWordFeedsBothOperationsAfterTheHelper()
    {
        var plan = Case("quotient-mix");
        var clone = CloneBody(plan, Lower(plan, new())[0].Code);
        int save = clone.IndexOf("saved_0 = (cached_r3 ^ cached_r4);", StringComparison.Ordinal);
        int division = clone.IndexOf("cached_r3 = PPC_Divwu(", StringComparison.Ordinal);
        int add = clone.IndexOf("cached_r3 = (cached_r3 + saved_0);", StringComparison.Ordinal);
        int xor = clone.IndexOf("cached_r3 = (cached_r3 ^ saved_0);", StringComparison.Ordinal);
        Assert.True(save >= 0 && division > save && add > division && xor > add);
    }

    [Theory]
    [InlineData("typed-replace", 0, "8008E080")]
    [InlineData("native-under-pressure", 24, "8008E100")]
    [InlineData("packed-increment_twice", 0, "800831C0")]
    [InlineData("packed-read_status", 0, "80083240")]
    public void SavedWordOrProductsSpanTheGuestBoundary(string name, int live, string target)
    {
        var code = Assert.Single(Lower(Case(name, live), new())).Code;
        int before = code.IndexOf(live == 0 ? "saved_0 = (" : "product23_0 = (", StringComparison.Ordinal);
        int call = code.IndexOf($"InvokeDirectCpu<0x{target}u>(ctx);", StringComparison.Ordinal);
        int after = code.IndexOf(live == 0 ? "^ saved_0)" : "^ product23_0)", StringComparison.Ordinal);
        Assert.True(before >= 0 && call > before && after > call);
    }

    [Fact]
    public void BothJumpFramesPublishTheChecksumBeforeMarking()
    {
        var previous = GuestJumps.Current;
        try
        {
            GuestJumps.Current = new GuestJumps([0x80004040], [], []);
            foreach (int live in new[] { 0, 24 })
            {
                var source = Assert.Single(Lower(Case("jump-checksum", live), new())).Code;
                int landing = source.IndexOf("jump_frame.TakeLanding(", StringComparison.Ordinal);
                int store = source.IndexOf("checksum_18);", StringComparison.Ordinal);
                int mark = source.IndexOf("jump_frame.Mark(ctx)", StringComparison.Ordinal);
                Assert.True(landing >= 0 && store > landing && mark > store);
            }
        }
        finally
        {
            GuestJumps.Current = previous;
        }
    }

    [Fact]
    public void MissingDescendantCannotBecomeAnEmptySignature()
    {
        var error = Assert.Throws<InvalidOperationException>(() => Lower(Case("forward-2"), new()));
        Assert.Contains($"missing callee {Case("inner-2").Address:X8}", error.Message);
    }

    [Fact]
    public void OnlyTheWrapperWithAnOverwritingCallerDropsTheWord()
    {
        var inner = Case("inner-1");
        var wrapper = Case("discard-word");
        var region = new Dictionary<uint, GuestStateFreeEmissionFacts>();
        Lower(inner, region);
        var bodies = Lower(wrapper, region);
        Assert.Equal(1u << 3, region[inner.Address].Contract.GprPossibleWriteMask);
        Assert.Equal(0u, region[wrapper.Address].Contract.GprPossibleWriteMask);
        Assert.Contains("void MKW_STATE_FREE_CALL " + region[wrapper.Address].Symbol, bodies[0].Code);
        Assert.Contains(" = " + region[inner.Address].Symbol + "(", CloneBody(wrapper, bodies[0].Code));
        Assert.Matches(@"(?:r3|gpr\[3\]) = 7u?;", bodies[1].Code);
    }

    [Theory]
    [InlineData("burst", "GX_HLE_FIFO_WriteBurst(mkw_fifo_burst_0, 8u);")]
    [InlineData("float-burst", "GX_HLE_FIFO_WriteBurst(mkw_fifo_burst_0, 16u);")]
    [InlineData("command", "GX_HLE_FIFO_WriteCommand(")]
    [InlineData("paired-words", "PpcPackPairedBitsInline(")]
    [InlineData("low-word", "PPC_FprLowWordInline(")]
    [InlineData("convert-and-mix", "PPC_Fctiwz(")]
    public void DeviceAndRegisterOperationsSurviveCloning(string name, string fragment)
    {
        foreach (int live in new[] { 0, 24 })
        {
            var plan = Case(name, live);
            var bodies = Lower(plan, new());
            Assert.Contains(fragment, CloneBody(plan, bodies[0].Code));
            Assert.Contains($"func_{plan.Address:X8}_statefree(", bodies[1].Code);
        }
    }

    [Fact]
    public void ConvertedLowWordAndSavedXorRemainIntegersInBothBodies()
    {
        foreach (int live in new[] { 0, 8, 16, 24 })
        {
            var plan = Case("convert-and-mix", live);
            var source = Lower(plan, new())[0].Code;
            var clone = CloneBody(plan, source);
            Check(source[..^clone.Length], "");
            Check(clone, "cached_");
        }

        static void Check(string body, string prefix)
        {
            Assert.Contains("uint32_t saved_0 = 0;", body);
            Assert.Contains("uint32_t fctiwzword0 = 0;", body);
            Assert.Contains($"saved_0 = ({prefix}r3 ^ {prefix}r4);", body);
            Assert.Contains($"{prefix}f1.d = PPC_Fctiwz({prefix}f2.d);", body);
            Assert.Contains($"fctiwzword0 = PPC_FprLowWordInline({prefix}f1.d);", body);
            Assert.Contains($"{prefix}r3 = fctiwzword0;", body);
            Assert.Contains($"{prefix}r3 = ({prefix}r3 + saved_0);", body);
            Assert.Contains($"{prefix}r3 = ({prefix}r3 ^ saved_0);", body);
        }
    }

    [Fact]
    public void ContinuationChecksBothTheSavedLinkAndTheRegistry()
    {
        var plan = Case("resume-True", 24);
        var source = Assert.Single(Lower(plan, new())).Code;
        Assert.Contains($"!= 0x{plan.Address + 4:X8}u", source);
        Assert.Contains("TranslatedFunctionRegistry::FindByAddressPtr(", source);
        Assert.Contains("InvokeIndirectCpu(", source);
    }
}
