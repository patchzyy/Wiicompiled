using System.Collections.Generic;
using System.Linq;
using Translator.Core.Analysis.Representation;
using Translator.Core.Analysis.Ssa;
using Translator.Core.CodeGen;
using Translator.Core.Ir;
using Translator.Core.Representation;
using Xunit;

namespace Translator.Tests;

public sealed class StackFprCodeGenTests
{
    private static IrInstruction[] Save(int fpr, int offset, string frame = "r1", string target = "PPC_PsqSt",
        int w = 0, int gqr = 0, int gap = 8, string? pairSource = null, string temp = "slot") =>
    [
        new IrStore(new IrAddress(frame, offset), IrValue.Register($"f{fpr}"), 8),
        new IrTracePpc(0x80001000u + (uint)(31 - fpr) * 8u, "stfd", ""),
        new IrComment("psq_store"),
        new IrBinary(temp, IrValue.Register(frame), IrValue.Imm(offset + gap), "add"),
        new IrCall("", target, [IrValue.Register(temp), IrValue.Register(pairSource ?? $"f{fpr}"), IrValue.Imm(w), IrValue.Imm(gqr)]),
        new IrTracePpc(0x80001004u + (uint)(31 - fpr) * 8u, "psq_st", "")
    ];

    private static string Emit(IEnumerable<IrInstruction> instructions, bool resume = false, bool linked = false)
    {
        var function = new IrFunction("stack_fprs", "entry", [new IrBasicBlock("entry", [.. instructions, new IrReturn(null)])]);
        return new CxxLinearCodeGenerator().Emit(0x80001000, new SsaTransformer().Convert(function),
            new FunctionAbiClassification(function.Name, ValueRepresentation.Void), new RepresentationEnvironment(),
            lrContinuationCallTargets: resume ? new HashSet<uint> { 0x80002000u } : null,
            moduleLinkBase: linked ? 0x80000000u : null, moduleGuestBase: linked ? 0x81000000u : null,
            moduleLinkedCodeSize: 0x10000, gqrInvariants: new Dictionary<string, uint> { ["gqr0"] = 0 });
    }

    [Fact]
    public void ResolvedQuadsKeepEveryCheckedSaveAndTheOddTail()
    {
        var code = Emit(Enumerable.Range(0, 9).SelectMany(i => Save(31 - i, 304 - 16 * i)));
        Assert.Equal(2, code.Split("PpcSaveStackFprsInline(").Length - 1);
        Assert.Contains("MemoryInline::ResolvePsqPairHostD<264>(", code);
        Assert.Contains("stack_pairs && guest_range_0", code);
        Assert.Contains("PpcSaveStackFprsInline(guest_range_0 + 80u, stack_pairs, {f28.d, f29.d, f30.d, f31.d});", code);
        Assert.Contains("PpcSaveStackFprsInline(guest_range_0 + 16u, stack_pairs, {f24.d, f25.d, f26.d, f27.d});", code);
        Assert.Equal(9, code.Split("MemoryInline::WriteResolvedFloat64(").Length - 1);
        Assert.Equal(9, code.Split("PpcStorePairPsqFloatStackFromScalarDInline<").Length - 1);
        Assert.Contains("PpcStorePairPsqFloatStackFromScalarDInline<184>", code);
    }

    [Theory]
    [InlineData(-32768, true)]
    [InlineData(-32769, false)]
    [InlineData(32736, true)]
    [InlineData(32737, false)]
    public void DirectPairsNeedBothCompleteSlotsInTheDisplacementWindow(int low, bool eligible)
    {
        var code = Emit([.. Save(15, low + 16), .. Save(14, low), new IrAssign("r3", IrValue.Register("slot"))]);
        Assert.Equal(eligible, code.Contains("PpcSaveStackFprsInline(stack_pairs - 8, stack_pairs, {f14.d, f15.d});"));
        Assert.Contains("r3 = slot", code);
        if (eligible) Assert.Contains($"MemoryInline::ResolvePsqPairHostD<{low + 8}>(", code);
    }

    [Theory]
    [InlineData("PPC_PsqStKnownGuarded_00000000", 0, 0)]
    [InlineData("PPC_PsqStKnown_00000004", 0, 0)]
    [InlineData("PPC_PsqStKnown_00000000", 0, 1)]
    [InlineData("PPC_PsqStKnown_00000000", 1, 0)]
    public void OnlyAnUnconditionalGqrZeroPairIsEligible(string target, int w, int gqr)
    {
        var code = Emit([.. Save(31, 64), .. Save(30, 48, target: target, w: w, gqr: gqr)]);
        Assert.DoesNotContain("PpcSaveStackFprsInline(", code);
    }

    [Fact]
    public void ThreeSavesKeepExactlyThreeSlots()
    {
        var code = Emit([.. Save(31, 64), .. Save(30, 48), .. Save(29, 32)]);
        Assert.Contains("MemoryInline::ResolvePsqPairHostD<40>(", code);
        Assert.Contains("stack_pairs, {f29.d, f30.d, f31.d});", code);
        Assert.Equal(3, code.Split("PpcStorePairPsqFloatStackFromScalarDInline<").Length - 1);
    }

    [Fact]
    public void SavesCannotCrossOtherOperationsOrUseMismatchedSlots()
    {
        foreach (var second in new[]
                 {
                     Save(30, 48, frame: "r4"), Save(30, 48, gap: 4), Save(30, 48, pairSource: "f31"),
                     Save(30, 48, temp: "r11"), Save(30, 56), Save(29, 48)
                 })
            Assert.DoesNotContain("PpcSaveStackFprsInline(", Emit([.. Save(31, 64), .. second]));

        var saves = Save(31, 64).Concat(Save(30, 48)).ToArray();
        Assert.DoesNotContain("PpcSaveStackFprsInline(", Emit(saves, linked: true));
        Assert.DoesNotContain("PpcSaveStackFprsInline(", Emit([.. saves, new IrCall("", "func_80002000", [])], resume: true));
        Assert.DoesNotContain("PpcSaveStackFprsInline(", Emit([.. Save(31, 64),
            new IrLoad("r3", new IrAddress("r1", 64), 4), .. Save(30, 48)]));
        Assert.DoesNotContain("PpcSaveStackFprsInline(", Emit([.. Save(14, 64), .. Save(13, 48)]));
    }

    [Fact]
    public void SavesLeavePendingNativeAndPairedValuesAlone()
    {
        var paired = Emit([new IrCall("f30", "PPC_PsMul", [IrValue.Register("f3"), IrValue.Register("f4")]),
            .. Save(31, 64), .. Save(30, 48)]);
        Assert.DoesNotContain("PpcSaveStackFprsInline(", paired);

        var single = Emit([new IrLoad("f30", new IrAddress("r3", 0), 4),
            new IrStore(new IrAddress("r4", 0), IrValue.Register("f30"), 4), .. Save(31, 64), .. Save(30, 48)]);
        Assert.Contains("fpr_single_30", single);
        Assert.DoesNotContain("PpcSaveStackFprsInline(", single);
    }

    [Fact]
    public void AFloatTemporaryCannotProveAdjacentPairAddresses()
    {
        var function = new IrFunction("rounded_address", "entry", [new IrBasicBlock("entry", [
            .. Save(31, 64), .. Save(30, 48, temp: "rounded"), new IrReturn(null)
        ])]);
        var types = new RepresentationEnvironment(new Dictionary<string, ValueRepresentation>
        {
            ["rounded"] = ValueRepresentation.Float32
        });
        var code = new CxxLinearCodeGenerator().Emit(0x80001000, new SsaTransformer().Convert(function),
            new FunctionAbiClassification(function.Name, ValueRepresentation.Void), types,
            gqrInvariants: new Dictionary<string, uint> { ["gqr0"] = 0 });
        Assert.DoesNotContain("PpcSaveStackFprsInline(", code);
    }

    [Fact]
    public void RestorePairsRequireConsecutiveDoubleLoadsInTheSameStackRange()
    {
        var instructions = new List<IrInstruction>();
        for (var i = 0; i < 8; ++i)
        {
            instructions.Add(new IrComment("psq_load"));
            instructions.Add(new IrBinary("slot", IrValue.Register("r1"), IrValue.Imm(312 - 16 * i), "add"));
            instructions.Add(new IrCall($"f{31 - i}", "PPC_PsqL", [IrValue.Register("slot"), IrValue.Imm(0), IrValue.Imm(0)]));
            instructions.Add(new IrLoad($"f{31 - i}", new IrAddress("r1", 304 - 16 * i), 8));
        }
        var code = Emit(instructions);
        Assert.Equal(4, code.Split("PpcRestoreStackFprsInline(").Length - 1);
        Assert.Contains("PpcRestoreStackFprsInline(guest_range_0 + 96u, f30.d, f31.d);", code);
        Assert.Equal(8, code.Split("MemoryInline::ReadResolvedFloat64(").Length - 1);

        instructions.Insert(7, new IrStore(new IrAddress("r4", 0), IrValue.Register("f30"), 8));
        var observed = Emit(instructions);
        Assert.DoesNotContain("PpcRestoreStackFprsInline(guest_range_0 + 96u, f30.d, f31.d);", observed);
        Assert.Contains("PpcLoadPairPsqFloatDInline<296>(", observed);
    }

    [Theory]
    [InlineData("r1", 64, "f23", 8, "r11", false, true)]
    [InlineData("r1", 64, "f13", 8, "r11", false, false)]
    [InlineData("r1", 64, "r11", 4, "r11", false, false)]
    [InlineData("r1", 64, "r1", 4, "r11", false, false)]
    [InlineData("r1", 64, "f23", 4, "r11", false, false)]
    [InlineData("r3", 64, "f23", 8, "r11", false, false)]
    [InlineData("r1", 32761, "f23", 8, "r11", false, false)]
    [InlineData("r1", 64, "f23", 8, "r10", false, false)]
    [InlineData("r1", 64, "f23", 8, "r11", true, false)]
    public void OnlyProvenStackDoublesAreTransparentToTheRestoreBase(
        string frame, int offset, string target, int size, string restoreBase, bool writes, bool eligible)
    {
        var function = new IrFunction("scheduled_lfd", "entry", [new IrBasicBlock("entry", [
            new IrResolveGuestMemoryRange("scalar", IrValue.Register(frame), offset, 24, true, false),
            new IrResolvedLoad("f24", "scalar", new IrAddress(frame, offset + 16), 16, 8),
            new IrBinary(restoreBase, IrValue.Register("r1"), IrValue.Imm(64), "add"),
            new IrResolvedLoad(target, "scalar", new IrAddress(frame, offset), 0, size),
            new IrComment("restore"),
            new IrResolveGuestMemoryRange("saved_gprs", IrValue.Register(restoreBase), -16, 16, true, writes),
            new IrResolvedLoadPair("r28", "r29", "saved_gprs", new IrAddress(restoreBase, -16), new IrAddress(restoreBase, -12), 0, 4),
            new IrResolvedLoadPair("r30", "r31", "saved_gprs", new IrAddress(restoreBase, -8), new IrAddress(restoreBase, -4), 8, 4),
            new IrReturn(null)
        ])]);
        var code = new CxxLinearCodeGenerator().Emit(0x80001000, new SsaResult(function, IrCfg.Build(function)),
            new FunctionAbiClassification(function.Name, ValueRepresentation.Void), new RepresentationEnvironment());
        Assert.Equal(eligible, code.Contains("saved_gprs = MemoryInline::ResolveStackRangeHost("));
        var bounded = frame == "r1" && offset <= short.MaxValue - 23;
        Assert.Equal(bounded, code.Contains("PpcRestoreStackFprInline(scalar + 16u)"));
        Assert.Equal(bounded && target == "f23" && size == 8, code.Contains("PpcRestoreStackFprInline(scalar + 0u)"));
        Assert.DoesNotContain("PpcRestoreStackFprsInline(", code);
        if (eligible) Assert.Contains(", 16u);", code);
        Assert.Equal(eligible, code.Contains("MemoryInline::ReadStackGprs(saved_gprs"));
        Assert.Contains("MemoryInline::ReadResolvedPair32(saved_gprs", code);
    }

    [Fact]
    public void OddRestorePrecedingSameRangeGprsKeepsItsCheckedLoad()
    {
        var function = new IrFunction("odd_restore", "entry", [new IrBasicBlock("entry", [
            new IrResolveGuestMemoryRange("saved", IrValue.Register("r1"), 16, 56, true, false),
            new IrResolvedLoad("f31", "saved", new IrAddress("r1", 64), 48, 8),
            new IrResolvedLoad("f30", "saved", new IrAddress("r1", 48), 32, 8),
            new IrResolvedLoad("f29", "saved", new IrAddress("r1", 32), 16, 8),
            new IrResolvedLoadPair("r30", "r31", "saved", new IrAddress("r1", 24), new IrAddress("r1", 28), 8, 4),
            new IrReturn(null)
        ])]);
        var code = new CxxLinearCodeGenerator().Emit(0x80001000, new SsaResult(function, IrCfg.Build(function)),
            new FunctionAbiClassification(function.Name, ValueRepresentation.Void), new RepresentationEnvironment());
        Assert.Contains("PpcRestoreStackFprsInline(saved + 32u, f30.d, f31.d)", code);
        Assert.Contains("PpcRestoreStackFprInline(saved + 16u)", code);
        Assert.Equal(3, code.Split("MemoryInline::ReadResolvedFloat64(saved,").Length - 1);
        Assert.Contains("MemoryInline::ReadResolvedPair32(saved, 8u)", code);
    }
}
