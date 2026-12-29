using Translator.Core;
using Translator.Core.Ir;
using Translator.Core.Loading;
using Translator.Core.Translation;
using Xunit;

namespace Translator.Tests;

public class LeafInlinerAccuracyTests
{
    private const uint Caller = MemoryLayout.RamBase;
    private const uint Leaf = Caller + 0x100;
    private const uint Reader = Caller + 0x180;
    private const uint Blr = 0x4E800020;
    private const uint MflrR3 = 0x7C6802A6;
    private const uint MtlrR0 = 0x7C0803A6;

    [Fact]
    public void MflrAfterInlinedLeafReadsTheBranchFallthrough()
    {
        var result = Translate(
            (Caller, 0x7C0802A6),     // mflr r0
            (Caller + 4, 0x480000FD), // bl leaf
            (Caller + 8, MflrR3),
            (Caller + 12, MtlrR0),
            (Caller + 16, Blr),
            (Leaf, 0x38840001),       // addi r4,r4,1
            (Leaf + 4, Blr));

        Assert.Equal(1, result.Metrics.InlinedCallSites);
        AssertLinkAtRead(result, Caller + 8);
    }

    [Fact]
    public void ReadOnOneSuccessorKeepsOnlyTheLastOfTwoLinksToABranchingLeaf()
    {
        var result = Translate(
            (Caller, 0x7C0802A6),      // mflr r0
            (Caller + 4, 0x480000FD),  // bl leaf
            (Caller + 8, 0x480000F9),  // bl leaf
            (Caller + 12, 0x40820008), // bne +8
            (Caller + 16, MflrR3),
            (Caller + 20, MtlrR0),
            (Caller + 24, Blr),
            (Leaf, 0x2C040000),        // cmpwi r4,0
            (Leaf + 4, 0x40820008),    // bne +8
            (Leaf + 8, 0x38840001),    // addi r4,r4,1
            (Leaf + 12, Blr));

        Assert.Equal(2, result.Metrics.InlinedCallSites);
        AssertLinkAtRead(result, Caller + 12);
    }

    [Fact]
    public void TailBranchForwardsTheInlinedLinkToAnExternalReader()
    {
        var result = Translate(
            (Caller, 0x7C0802A6),     // mflr r0
            (Caller + 4, 0x480000FD), // bl leaf
            (Caller + 8, 0x48000178), // b reader
            (Leaf, Blr),
            (Reader, MflrR3),
            (Reader + 4, MtlrR0),
            (Reader + 8, Blr));

        Assert.Equal(1, result.Metrics.InlinedCallSites);
        var link = Assert.Single(Assignments(result), IsLinkWrite);
        Assert.Equal(IrValue.Imm(unchecked((int)(Caller + 8))), link.Value);
        Assert.Contains(result.LinearIr.Blocks.SelectMany(block => block.Instructions),
            instruction => instruction is IrCall { Target: "0x80000180" });
    }

    [Fact]
    public void RestoringLrBeforeMflrMakesTheInlinedLinkDead()
    {
        var result = Translate(
            (Caller, 0x7C0802A6),     // mflr r0
            (Caller + 4, 0x480000FD), // bl leaf
            (Caller + 8, MtlrR0),
            (Caller + 12, MflrR3),
            (Caller + 16, Blr),
            (Leaf, Blr));

        Assert.Equal(1, result.Metrics.InlinedCallSites);
        Assert.DoesNotContain(Assignments(result), IsLinkWrite);
    }

    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public void SaveThunkKeepsItsLinkOnlyWhenTheCallerReadsIt(bool readsLink)
    {
        const uint saveR30 = 0x800215ACu; // _savegpr_30
        const uint caller = saveR30 - 0x100;
        var image = TranslatorCppTestHarness.CreateImage(
            (caller, 0x7C0802A6),               // mflr r0
            (caller + 4, 0x39610020),           // addi r11,r1,0x20
            (caller + 8, 0x480000F9),           // bl _savegpr_30
            (caller + 12, readsLink ? MflrR3 : 0x38600000), // li r3,0
            (caller + 16, MtlrR0),
            (caller + 20, Blr),
            (saveR30, 0x93CBFFF8),              // stw r30,-8(r11)
            (saveR30 + 4, 0x93EBFFFC),          // stw r31,-4(r11)
            (saveR30 + 8, Blr));
        var result = new FunctionTranslator(image).Translate(caller,
            TranslationOptions.Default with { KnownFunctionEntryPoints = new HashSet<uint> { caller, saveR30 } });

        Assert.Equal(1, result.Metrics.InlinedCallSites);
        Assert.Equal(readsLink, Assignments(result).Any(IsLinkWrite));
    }

    private static FunctionTranslationResult Translate(params (uint Address, uint Value)[] words) =>
        new FunctionTranslator(TranslatorCppTestHarness.CreateImage(words)).Translate(
            Caller, TranslationOptions.Default with { KnownFunctionEntryPoints = new HashSet<uint> { Caller, Leaf, Reader } });

    private static IrAssign[] Assignments(FunctionTranslationResult result) =>
        result.Ssa.Function.Blocks.SelectMany(block => block.Instructions).OfType<IrAssign>().ToArray();

    private static bool IsLinkWrite(IrAssign assign) =>
        RegisterNameUtils.StripNumericSuffix(assign.Destination) == "lr" && assign.Value.Kind == "const";

    private static void AssertLinkAtRead(FunctionTranslationResult result, uint address)
    {
        var assignments = Assignments(result);
        var link = Assert.Single(assignments, IsLinkWrite);
        Assert.Equal(IrValue.Imm(unchecked((int)address)), link.Value);
        var read = Assert.Single(assignments, a => RegisterNameUtils.StripNumericSuffix(a.Destination) == "r3");
        Assert.Equal(IrValue.Register(link.Destination), read.Value);
    }
}
