using static Translator.Tests.FastgenCaseCorpus;
using static Translator.Tests.FastgenPressureCorpus;

namespace Translator.Tests;

[Collection(nameof(GuestSaveRestoreThunkOverride))]
public sealed class FastgenDetailTests
{
    private const int RowBudget = 1250;

    private static Plan[] Cases() =>
    [
        .. Band(FastgenCopyCases.First, FastgenCopyCases.Plans(), FastgenCopyCases.RowBudget),
        .. Band(0x80F00000, FastgenSelectCases.Plans(), RowBudget),
        .. Band(FastgenSingleCases.Start, FastgenSingleCases.Plans(), RowBudget),
        .. Band(0x81100000, FastgenWindowCases.Plans(), RowBudget),
        .. Band(FastgenLeafCases.Start, FastgenLeafCases.Plans(), RowBudget)
    ];

    [Fact]
    public void DetailEntriesAndCallersHaveDistinctAddresses() =>
        AssertDistinct(Cases());

    [Fact]
    public void BandBudgetIncludesTheVariantAndItsCaller()
    {
        var leaf = FastgenLeafCases.Plans().First();
        Assert.True(leaf.StateFree);
        Assert.Single(Band(leaf.Address, [leaf], 3));
        Assert.Throws<Xunit.Sdk.InRangeException>(() => Band(leaf.Address, [leaf], 2).ToArray());
        Assert.Single(Band(leaf.Address, [leaf with { Jump = true }], 1));
    }

    [Fact]
    public void ExportDetailCorpus()
    {
        var root = Environment.GetEnvironmentVariable("WIICOMPILED_FASTGEN_DETAIL");
        if (string.IsNullOrWhiteSpace(root)) return;
        Export(root, Cases(), nestedCalls: true);
    }
}
