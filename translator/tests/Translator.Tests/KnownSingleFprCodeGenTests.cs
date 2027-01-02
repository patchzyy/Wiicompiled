using System;
using System.Collections.Generic;
using System.Linq;
using Translator.Core.Analysis.Representation;
using Translator.Core.Analysis.Ssa;
using Translator.Core.CodeGen;
using Translator.Core.Ir;
using Translator.Core.Representation;
using Xunit;

namespace Translator.Tests;

/// <summary>
/// Known-single FPR dataflow and the float32 arithmetic/store forms it selects.
/// </summary>
public sealed class KnownSingleFprCodeGenTests
{
    private static uint Bit(int fpr) => 1u << fpr;

    private static IrLoad Lfs(string destination, int offset = 0) =>
        new(destination, new IrAddress("r3", offset), 4);

    private static IrLoad Lfd(string destination, int offset = 0) =>
        new(destination, new IrAddress("r3", offset), 8);

    private static IrCall Single(string target, string destination, string left, string right) =>
        new(destination, target, new[] { IrValue.Register(left), IrValue.Register(right) });

    private static IrBinary Frsp(string destination, string source) =>
        new(destination, IrValue.Register(source), IrValue.Imm(0), "frsp");

    private static IrStore Stfs(string source, int offset = 0) =>
        new(new IrAddress("r4", offset), IrValue.Register(source), 4);

    private static IrFunction Function(params IrBasicBlock[] blocks) =>
        new("known_single_probe", blocks[0].Label, blocks);

    private static IrBasicBlock Block(string label, params IrInstruction[] instructions) =>
        new(label, instructions);

    private static CxxLinearCodeGenerator.KnownSingleFprs Facts(uint single, uint rounded, uint paired = 0) =>
        new(single, rounded, paired);

    private static readonly CxxLinearCodeGenerator.KnownSingleFprs NoFacts = CxxLinearCodeGenerator.KnownSingleFprs.None;

    /// <summary>Facts after the block's instructions, starting from its settled entry state.</summary>
    private static CxxLinearCodeGenerator.KnownSingleFprs OutOf(IrFunction function, string label)
    {
        var facts = CxxLinearCodeGenerator.ComputeKnownSingleFprFacts(function, IrCfg.Build(function));
        var block = function.Blocks.Single(b => b.Label == label);
        return block.Instructions.Aggregate(facts.In(label),
            (state, ins) => CxxLinearCodeGenerator.TransferKnownSingleFprs(ins, state));
    }

    private static CxxLinearCodeGenerator.KnownSingleFprs InOf(IrFunction function, string label) =>
        CxxLinearCodeGenerator.ComputeKnownSingleFprFacts(function, IrCfg.Build(function)).In(label);

    [Fact]
    public void LoadsAreSingleAndRoundingProducersAreAlsoRounded()
    {
        var function = Function(Block("entry",
            Lfs("f1"),
            Lfs("f2", 4),
            Single("PPC_Fadds", "f3", "f1", "f2"),
            Single("PPC_Fmuls", "f4", "f3", "f2"),
            new IrCall("f5", "PPC_Fmadds", new[] { IrValue.Register("f1"), IrValue.Register("f2"), IrValue.Register("f9") }),
            Frsp("f6", "f9"),
            Lfd("f7"),
            new IrBinary("f8", IrValue.Register("f1"), IrValue.Register("f2"), "add"),
            new IrReturn(null)));

        var rounded = Bit(3) | Bit(4) | Bit(5) | Bit(6);
        Assert.Equal(NoFacts, InOf(function, "entry"));
        Assert.Equal(Facts(Bit(1) | Bit(2) | rounded, rounded), OutOf(function, "entry"));
    }

    [Fact]
    public void MovesAndSignOpsCopyEveryFact()
    {
        var function = Function(Block("entry",
            Lfs("f1"),
            Frsp("f10", "f9"),
            new IrAssign("f2", IrValue.Register("f1")),
            new IrBinary("f3", IrValue.Register("f2"), IrValue.Imm(0), "fneg"),
            new IrBinary("f4", IrValue.Register("f10"), IrValue.Imm(0), "fabs"),
            new IrAssign("f11", IrValue.Register("f4")),
            new IrAssign("f5", IrValue.Register("f9")),
            new IrBinary("f6", IrValue.Register("f9"), IrValue.Imm(0), "fneg"),
            new IrAssign("f1", IrValue.Register("f9")),
            new IrReturn(null)));

        var rounded = Bit(4) | Bit(10) | Bit(11);
        Assert.Equal(Facts(Bit(2) | Bit(3) | rounded, rounded), OutOf(function, "entry"));
    }

    [Fact]
    public void JoinKeepsOnlyWhatEveryPredecessorAgreesOn()
    {
        var function = Function(
            Block("entry", Lfs("f1"), Frsp("f3", "f9"), new IrBranch("beq", "single", "double")),
            Block("single", Lfs("f2"), Frsp("f4", "f9"), new IrJump("merge")),
            Block("double", Lfd("f2"), Lfs("f4"), new IrJump("merge")),
            Block("merge", new IrReturn(null)));

        // f4 is a float on both paths but only rounded on one, so it may be a raw subnormal.
        Assert.Equal(Facts(Bit(1) | Bit(3) | Bit(4), Bit(3)), InOf(function, "merge"));
    }

    [Fact]
    public void GuestCallsFpscrWritesAndUnknownHelpersClearEveryFact()
    {
        var all = Facts(uint.MaxValue, uint.MaxValue);
        var cleared = new IrInstruction[]
        {
            new IrCall("lr", "0x80001000", Array.Empty<IrValue>()),
            new IrCall(string.Empty, "PPC_Mtfsb1", new[] { IrValue.Imm(29) }),
            new IrCall(string.Empty, "PPC_SomeFutureHelper", Array.Empty<IrValue>()),
            new IrIndirectCall("lr", IrValue.Register("ctr"), Array.Empty<IrValue>())
        };

        foreach (var instruction in cleared)
        {
            Assert.Equal(NoFacts, CxxLinearCodeGenerator.TransferKnownSingleFprs(instruction, all));
        }

        // A pure helper only redefines its destination.
        var pure = CxxLinearCodeGenerator.TransferKnownSingleFprs(
            new IrCall("f1", "PPC_Fsel", new[] { IrValue.Register("f2"), IrValue.Register("f3"), IrValue.Register("f4") }),
            Facts(Bit(1) | Bit(2), Bit(1) | Bit(2)));
        Assert.Equal(Facts(Bit(2), Bit(2)), pure);
    }

    [Fact]
    public void PairedProducersAreNotKnownSingle()
    {
        var facts = CxxLinearCodeGenerator.TransferKnownSingleFprs(
            new IrCall("f1", "PPC_PsAdd", new[] { IrValue.Register("f2"), IrValue.Register("f3") }),
            Facts(Bit(1) | Bit(2) | Bit(3), Bit(1) | Bit(2) | Bit(3)));
        facts = CxxLinearCodeGenerator.TransferKnownSingleFprs(
            new IrResolvedPsqLoad("f2", "guest_range_0", IrValue.Register("r3"), 0, 0, 0, null), facts);

        Assert.Equal(Facts(Bit(3), Bit(3), Bit(1) | Bit(2)), facts);
    }

    [Fact]
    public void LoopKeepsAFactTheBodyPreserves()
    {
        var function = Function(
            Block("entry", Lfs("f1"), Lfs("f2"), new IrJump("loop")),
            Block("loop",
                Single("PPC_Fmuls", "f1", "f1", "f1"),
                Lfd("f3"),
                new IrBranch("beq", "loop", "exit")),
            Block("exit", new IrReturn(null)));

        Assert.Equal(Facts(Bit(1) | Bit(2), 0u), InOf(function, "loop"));
        Assert.Equal(Facts(Bit(1) | Bit(2), Bit(1)), InOf(function, "exit"));
    }

    [Fact]
    public void LoopBackEdgeWithADoubleRedefinitionDropsTheFact()
    {
        var function = Function(
            Block("entry", Lfs("f1"), new IrJump("loop")),
            Block("loop",
                Single("PPC_Fadds", "f2", "f1", "f1"),
                new IrBinary("f1", IrValue.Register("f1"), IrValue.Register("f1"), "add"),
                new IrBranch("beq", "loop", "exit")),
            Block("exit", new IrReturn(null)));

        Assert.Equal(0u, InOf(function, "loop").Single);
    }

    [Fact]
    public void SelfLoopBlockMeetsItsOwnBackEdge()
    {
        var function = Function(
            Block("entry", Lfs("f1"), new IrJump("loop")),
            Block("loop",
                Single("PPC_Fadds", "f2", "f1", "f1"),
                Lfd("f1"),
                new IrBranch("beq", "loop", "exit")),
            Block("exit", new IrReturn(null)));

        Assert.Equal(0u, InOf(function, "loop").Single & Bit(1));
    }

    [Fact]
    public void EntryBlockWithABackEdgeStartsUnknown()
    {
        var function = Function(
            Block("entry", Single("PPC_Fadds", "f2", "f1", "f1"), Lfs("f1"), new IrBranch("beq", "entry", "exit")),
            Block("exit", new IrReturn(null)));

        Assert.Equal(NoFacts, InOf(function, "entry"));
        Assert.Equal(Facts(Bit(1) | Bit(2), Bit(2)), InOf(function, "exit"));
    }

    [Fact]
    public void UnreachableBlocksStartUnknown()
    {
        var function = Function(
            Block("entry", Lfs("f1"), new IrReturn(null)),
            Block("island_a", Lfs("f2"), new IrJump("island_b")),
            Block("island_b", new IrJump("island_a")));

        Assert.Equal(NoFacts, InOf(function, "island_a"));
        Assert.Equal(NoFacts, InOf(function, "island_b"));
    }

    [Fact]
    public void NativeSingleStoreRoundsOnlyAnUnknownMultiplier()
    {
        var code = Emit(Function(Block("entry",
            new IrBinary("f2", IrValue.Register("f6"), IrValue.Imm(0), "frsp_noni"),
            Stfs("f2"),
            Single("PPC_Fmuls", "f3", "f1", "f2"), Stfs("f3", 4),
            Single("PPC_Fmuls", "f4", "f1", "f5"), Stfs("f4", 8),
            new IrReturn(null))));
        Assert.Contains("fpr_single_2 = static_cast<float>(f6.d);", code);
        Assert.Contains("fpr_single_3 = PpcRoundedFmulInline(", code);
        Assert.Contains("fpr_single_4 = PpcRoundedFmulInline(f1.d, PpcForce25BitInline(f5.d));", code);
        Assert.Equal(1, code.Split("PpcForce25BitInline(").Length - 1);
    }

    [Fact]
    public void ResolvedStoresNarrowOnlySubwordIntegerValues()
    {
        var code = Emit(Function(Block("entry",
            new IrResolveGuestMemoryRange("guest_range_0", IrValue.Register("r4"), 0, 16, false, true),
            new IrResolvedStore("guest_range_0", new IrAddress("r4", 0), 0, IrValue.Register("r5"), 1),
            new IrResolvedStore("guest_range_0", new IrAddress("r4", 2), 2, IrValue.Register("r6"), 2),
            new IrResolvedStore("guest_range_0", new IrAddress("r4", 4), 4, IrValue.Register("r7"), 4),
            new IrResolvedStore("guest_range_0", new IrAddress("r4", 8), 8, IrValue.Register("f8"), 8),
            new IrReturn(null))));
        Assert.Contains("WriteResolved8(guest_range_0, 0u, r4, static_cast<uint8_t>(r5));", code);
        Assert.Contains("WriteResolved16(guest_range_0, 2u, (r4 + 2), static_cast<uint16_t>(r6));", code);
        Assert.Contains("WriteResolved32(guest_range_0, 4u, (r4 + 4), r7);", code);
        Assert.Contains("WriteResolvedFloat64(guest_range_0, 8u, (r4 + 8), f8.d);", code);
    }

    [Fact]
    public void GuardedResolvedStoreKeepsBothTheSpecializationAndTheGenericFallback()
    {
        var address = IrValue.Register("r3");
        var code = Emit(Function(Block("entry",
            new IrResolveGuestMemoryRange("range", address, 0, 8, false, true),
            new IrResolvedPsqStore("range", address, 0, IrValue.Register("f1"), 0, 2, 4, GuardKnownGqr: true),
            new IrReturn(null))));
        Assert.Contains("PPC_PsqStKnownResolvedInline<0u, 2u, 0x00000004u>", code);
        Assert.Contains("PPC_PsqStResolvedGqrInline<0u, 2u>", code);
    }

    [Fact]
    public void RoundedOperandsSelectTheSingleArithmeticAndStoreForms()
    {
        var code = Emit(Function(Block("entry",
            Lfs("f1"),
            Lfs("f2", 4),
            Frsp("f8", "f1"),
            Single("PPC_Fadds", "f3", "f1", "f2"),
            Single("PPC_Fsubs", "f4", "f3", "f8"),
            Single("PPC_Fmuls", "f5", "f4", "f3"),
            Single("PPC_Fdivs", "f6", "f5", "f4"),
            new IrBinary("f7", IrValue.Register("f6"), IrValue.Imm(0), "fneg"),
            Stfs("f7"),
            new IrReturn(null))));

        Assert.Contains("fpr_single_3 = PpcFaddsSingleInline(PpcLoadedSingle{fpr_single_1}, PpcLoadedSingle{fpr_single_2});", code, StringComparison.Ordinal);
        Assert.Contains("fpr_single_4 = PpcFsubsSingleInline(fpr_single_3, fpr_single_8);", code, StringComparison.Ordinal);
        Assert.Contains("fpr_single_5 = PpcFmulsSingleInline(fpr_single_4, fpr_single_3);", code, StringComparison.Ordinal);
        Assert.Contains("fpr_single_6 = PpcFdivsSingleInline(fpr_single_5, fpr_single_4);", code, StringComparison.Ordinal);
        Assert.Contains("MemoryInline::FlatWriteFloat32Native(r4, fpr_single_7);", code, StringComparison.Ordinal);
        var store = code.IndexOf("MemoryInline::FlatWriteFloat32Native", StringComparison.Ordinal);
        Assert.DoesNotContain("f3.d =", code[..store], StringComparison.Ordinal);
        Assert.Contains("f3.d = static_cast<double>(fpr_single_3);", code[store..], StringComparison.Ordinal);
    }

    [Fact]
    public void LoadedOperandsKeepTheirBitsForArithmeticAndStores()
    {
        var code = Emit(Function(Block("entry",
            Lfs("f1"),
            Lfs("f2", 4),
            Single("PPC_Fadds", "f3", "f1", "f2"),
            Single("PPC_Fmuls", "f4", "f1", "f2"),
            Single("PPC_Fmuls", "f5", "f3", "f2"),
            Stfs("f1"),
            Stfs("f2", 8),
            new IrReturn(null))));

        Assert.Contains("float fpr_single_1{};", code, StringComparison.Ordinal);
        Assert.Contains("float fpr_single_2{};", code, StringComparison.Ordinal);
        Assert.Contains("fpr_single_1 = PpcBitCastToFloatInline(MemoryInline::FlatRead32(r3));", code, StringComparison.Ordinal);
        Assert.Contains("fpr_single_2 = PpcBitCastToFloatInline(MemoryInline::FlatRead32D<4>(r3));", code, StringComparison.Ordinal);
        Assert.Contains("MemoryInline::FlatWriteFloat32NativeD<8>(r4, fpr_single_2);", code, StringComparison.Ordinal);
        Assert.Contains("PpcFaddsSingleInline(PpcLoadedSingle{fpr_single_1}, PpcLoadedSingle{fpr_single_2})", code, StringComparison.Ordinal);
        Assert.Contains("PpcFmulsSingleInline(PpcLoadedSingle{fpr_single_1}, PpcLoadedSingle{fpr_single_2})", code, StringComparison.Ordinal);
        Assert.Contains("PpcFmulsSingleInline(fpr_single_3, PpcLoadedSingle{fpr_single_2})", code, StringComparison.Ordinal);
        Assert.Contains("MemoryInline::FlatWriteFloat32Native(r4, fpr_single_1);", code, StringComparison.Ordinal);
        Assert.DoesNotContain("static_cast<float>(", code, StringComparison.Ordinal);
    }

    [Fact]
    public void MovesAndSignOpsCopyNativeBits()
    {
        var code = Emit(Function(Block("entry",
            Lfs("f1"),
            new IrAssign("f2", IrValue.Register("f1")),
            new IrBinary("f3", IrValue.Register("f2"), IrValue.Imm(0), "fneg"),
            new IrBinary("f4", IrValue.Register("f3"), IrValue.Imm(0), "fabs"),
            new IrBinary("f5", IrValue.Register("f9"), IrValue.Imm(0), "fneg"),
            Single("PPC_Fadds", "f6", "f4", "f2"),
            Stfs("f3"),
            Stfs("f5"),
            new IrReturn(null))));

        Assert.Contains("fpr_single_2 = fpr_single_1;", code, StringComparison.Ordinal);
        Assert.Contains("fpr_single_3 = (-(fpr_single_2));", code, StringComparison.Ordinal);
        Assert.Contains("fpr_single_4 = std::fabs(fpr_single_3);", code, StringComparison.Ordinal);
        Assert.DoesNotContain("fpr_single_5", code, StringComparison.Ordinal);
        Assert.Contains("PpcFaddsSingleInline(PpcLoadedSingle{fpr_single_4}, PpcLoadedSingle{fpr_single_2})", code, StringComparison.Ordinal);
        Assert.Contains("MemoryInline::FlatWriteFloat32Native(r4, fpr_single_3);", code, StringComparison.Ordinal);
        Assert.Contains("MemoryInline::FlatWriteFloat32(r4, f5.d);", code, StringComparison.Ordinal);
    }

    [Fact]
    public void JoinOfALoadAndARoundedValueRetainsRawBits()
    {
        var code = Emit(Function(
            Block("entry", Lfs("f1"), new IrBranch("beq", "load", "round")),
            Block("load", Lfs("f2", 4), new IrJump("merge")),
            Block("round", Frsp("f2", "f9"), new IrJump("merge")),
            Block("merge",
                Single("PPC_Fadds", "f3", "f1", "f2"),
                Single("PPC_Fadds", "f4", "f1", "f1"),
                Stfs("f2"),
                new IrReturn(null))));

        Assert.Contains("PpcFaddsSingleInline(PpcLoadedSingle{fpr_single_1}, PpcLoadedSingle{fpr_single_2})", code, StringComparison.Ordinal);
        Assert.Contains("PpcFaddsSingleInline(PpcLoadedSingle{fpr_single_1}, PpcLoadedSingle{fpr_single_1})", code, StringComparison.Ordinal);
        Assert.Contains("MemoryInline::FlatWriteFloat32Native(r4, fpr_single_2);", code, StringComparison.Ordinal);
    }

    [Fact]
    public void UnknownOperandsKeepTheGenericForms()
    {
        // f1/f2 arrive from the caller, so nothing is known about them.
        var code = Emit(Function(Block("entry",
            Single("PPC_Fadds", "f3", "f1", "f2"),
            Single("PPC_Fmuls", "f4", "f1", "f2"),
            Stfs("f2"),
            new IrReturn(null))));

        Assert.Contains("f3.d = static_cast<double>(PpcRoundedFaddInline(f1.d, f2.d));", code, StringComparison.Ordinal);
        Assert.Contains("f4.d = PpcFmulsInline(f1.d, f2.d);", code, StringComparison.Ordinal);
        Assert.Contains("MemoryInline::FlatWriteFloat32(r4, f2.d);", code, StringComparison.Ordinal);
        Assert.DoesNotContain("KnownSingle", code, StringComparison.Ordinal);
    }

    [Fact]
    public void FmulsWithOnlyAKnownMultiplierSkipsJustTheMultiplierRounding()
    {
        var code = Emit(Function(Block("entry",
            Lfs("f2"),
            Single("PPC_Fmuls", "f3", "f1", "f2"),
            Single("PPC_Fmuls", "f4", "f2", "f1"),
            Single("PPC_Fadds", "f5", "f1", "f2"),
            new IrReturn(null))));

        Assert.Contains("f3.d = PpcFmulsSingleMultiplierInline(f1.d, f2.d);", code, StringComparison.Ordinal);
        Assert.Contains("f4.d = PpcFmulsInline(f2.d, f1.d);", code, StringComparison.Ordinal);
        Assert.Contains("f5.d = static_cast<double>(PpcRoundedFaddInline(f1.d, f2.d));", code, StringComparison.Ordinal);
    }

    [Fact]
    public void NoNiTargetsKeepTheirGenericForms()
    {
        var code = Emit(Function(Block("entry",
            Frsp("f1", "f9"),
            Frsp("f2", "f9"),
            Single("PPC_FaddsNoNi", "f3", "f1", "f2"),
            Single("PPC_FmulsNoNi", "f4", "f1", "f2"),
            new IrReturn(null))));

        Assert.Contains("f3.d = static_cast<double>(static_cast<float>(PpcFaddInline(f1.d, f2.d)));", code, StringComparison.Ordinal);
        Assert.Contains("f4.d = PpcFmulsNoNiInline(f1.d, f2.d);", code, StringComparison.Ordinal);
    }

    [Fact]
    public void ACallBetweenProducerAndUseKeepsTheGenericForms()
    {
        var code = Emit(Function(Block("entry",
            Frsp("f1", "f9"),
            Lfs("f2", 4),
            new IrCall("lr", "0x80001000", Array.Empty<IrValue>()),
            Single("PPC_Fmuls", "f3", "f1", "f2"),
            Single("PPC_Fadds", "f3", "f1", "f1"),
            Stfs("f1"),
            new IrReturn(null))));

        Assert.Contains("f3.d = PpcFmulsInline(f1.d, f2.d);", code, StringComparison.Ordinal);
        Assert.Contains("f3.d = static_cast<double>(PpcRoundedFaddInline(f1.d, f1.d));", code, StringComparison.Ordinal);
        Assert.DoesNotContain("KnownSingle", code, StringComparison.Ordinal);
        Assert.DoesNotContain("SingleMultiplier", code, StringComparison.Ordinal);
    }

    [Fact]
    public void JoinWithOneUnknownInputKeepsTheGenericFormInTheMergeBlock()
    {
        var code = Emit(Function(
            Block("entry", Frsp("f1", "f9"), new IrBranch("beq", "single", "double")),
            Block("single", Frsp("f2", "f9"), new IrJump("merge")),
            Block("double", Lfd("f2"), new IrJump("merge")),
            Block("merge",
                Single("PPC_Fadds", "f3", "f1", "f2"),
                Single("PPC_Fadds", "f4", "f1", "f1"),
                new IrReturn(null))));

        Assert.Contains("f3.d = static_cast<double>(PpcRoundedFaddInline(static_cast<double>(fpr_single_1), f2.d));", code, StringComparison.Ordinal);
        Assert.Contains("f4.d = static_cast<double>(PpcFaddsSingleInline(fpr_single_1, fpr_single_1));", code, StringComparison.Ordinal);
    }

    [Fact]
    public void ResolvedFloatStoresRetainNativeWords()
    {
        var code = Emit(Function(Block("entry",
            new IrResolveGuestMemoryRange("guest_range_0", IrValue.Register("r4"), 0, 32, true, true),
            new IrResolvedLoad("f1", "guest_range_0", new IrAddress("r4", 0), 0, 4),
            Frsp("f2", "f9"),
            new IrResolvedStore("guest_range_0", new IrAddress("r4", 16), 16, IrValue.Register("f2"), 4),
            new IrResolvedStore("guest_range_0", new IrAddress("r4", 8), 8, IrValue.Register("f1"), 4),
            new IrResolvedStore("guest_range_0", new IrAddress("r4", 0), 0, IrValue.Register("f9"), 4),
            new IrReturn(null))));

        Assert.Contains("MemoryInline::WriteResolvedFloat32Native(guest_range_0, 16u, (r4 + 16), fpr_single_2);", code, StringComparison.Ordinal);
        Assert.Contains("fpr_single_1 = PpcBitCastToFloatInline(MemoryInline::ReadResolved32(guest_range_0, 0u, r4));", code, StringComparison.Ordinal);
        Assert.Contains("MemoryInline::WriteResolvedFloat32Native(guest_range_0, 8u, (r4 + 8), fpr_single_1);", code, StringComparison.Ordinal);
        Assert.Contains("MemoryInline::WriteResolvedFloat32(guest_range_0, 0u, r4, f9.d);", code, StringComparison.Ordinal);
    }

    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public void ResumableBodiesGetNoKnownSingleForms(bool resumable)
    {
        // The hook call comes first, so with an LR continuation every later guest
        // instruction is a resume target and no fact may cross one.
        const uint entry = 0x80040000;
        const uint hook = 0x8179AC3C;
        var function = new IrFunction("known_single_resume", $"0x{entry:X8}", new[]
        {
            new IrBasicBlock($"0x{entry:X8}", new IrInstruction[]
            {
                new IrAssign("lr", IrValue.Imm(unchecked((int)(entry + 4)))),
                new IrCall(string.Empty, $"0x{hook:X8}", Array.Empty<IrValue>()),
                new IrTracePpc(entry, "bl", "0x48000001"),
                Lfs("f1"),
                new IrTracePpc(entry + 4, "lfs", "0xC0230000"),
                Lfs("f2", 4),
                new IrTracePpc(entry + 8, "lfs", "0xC0430004"),
                Single("PPC_Fmuls", "f3", "f1", "f2"),
                new IrTracePpc(entry + 12, "fmuls", "0xEC6100B2"),
                new IrReturn(null)
            })
        });

        var code = Emit(function, lrContinuationCallTargets: resumable ? new HashSet<uint> { hook } : null);

        Assert.Equal(!resumable, code.Contains("PpcFmulsSingleInline(", StringComparison.Ordinal));
        Assert.Equal(!resumable, code.Contains("fpr_single_", StringComparison.Ordinal));
    }

    [Theory]
    [InlineData("PPC_Fmadds", "false, false")]
    [InlineData("PPC_Fmsubs", "true, false")]
    [InlineData("PPC_Fnmadds", "false, true")]
    [InlineData("PPC_Fnmsubs", "true, true")]
    public void FusedSingleOverwritesAnOperandWithoutPublishingIntermediateDoubles(string target, string flags)
    {
        var code = Emit(Function(Block("entry",
            Lfs("f1"), Lfs("f2", 4),
            Single("PPC_Fmuls", "f3", "f1", "f2"),
            new IrCall("f3", target, new[] { IrValue.Register("f1"), IrValue.Register("f2"), IrValue.Register("f3") }),
            Stfs("f3"),
            new IrReturn(null))));

        Assert.Contains($"fpr_single_3 = PpcMaddSingleInline<{flags}>(PpcLoadedSingle{{fpr_single_1}}, PpcLoadedSingle{{fpr_single_2}}, fpr_single_3);", code, StringComparison.Ordinal);
        Assert.Equal(1, code.Split("f3.d =", StringSplitOptions.None).Length - 1);
        Assert.Contains("MemoryInline::FlatWriteFloat32Native(r4, fpr_single_3);", code, StringComparison.Ordinal);
    }

    [Fact]
    public void FusedSingleKeepsUnprovenInputsWide()
    {
        var args = new[] { IrValue.Register("f1"), IrValue.Register("f2"), IrValue.Register("f3") };
        var code = Emit(Function(Block("entry",
            new IrCall("f4", "PPC_Fmadds", args),
            Lfs("f2"),
            new IrCall("f5", "PPC_Fnmsubs", args),
            new IrReturn(null))));

        Assert.Contains("PpcRoundedMaddInline<false, false, false>(f1.d, f2.d, f3.d)", code, StringComparison.Ordinal);
        Assert.Contains("PpcRoundedMaddInline<true, true, true>(f1.d, f2.d, f3.d)", code, StringComparison.Ordinal);
        Assert.DoesNotContain("PpcMaddSingleInline", code, StringComparison.Ordinal);
    }

    [Theory]
    [InlineData("PPC_PsMerge01", "f0", "f1")]
    [InlineData("PPC_PsSum0", "f0", "f0", "f1")]
    [InlineData("PPC_PsMadd", "f1", "f1", "f0")]
    public void PairedResultReadsOverlappingScalarBeforeWriting(string target, params string[] operands)
    {
        var code = Emit(Function(Block("entry",
            Lfd("f1"),
            new IrCall("f1", target, operands.Select(name => IrValue.Register(name)).ToArray()),
            Single("PPC_PsMul", "f2", "f1", "f3"),
            new IrReturn(null))));

        if (target == "PPC_PsMadd")
        {
            var assignment = code.Split('\n').Single(line => line.Contains("fpr_pair_1 = ", StringComparison.Ordinal));
            Assert.Contains("PPC_PsFromScalarInline(f1.d)", assignment, StringComparison.Ordinal);
        }
        else
        {
            var read = code.IndexOf("PpcExtendedPs1{f1.d}.Value()", StringComparison.Ordinal);
            Assert.True(read >= 0 && read < code.IndexOf("f1.d = movedPs0;", StringComparison.Ordinal), code);
        }
        Assert.DoesNotContain("fpr_single_1", code, StringComparison.Ordinal);
    }

    [Fact]
    public void PairedChainFeedsScalarMathThroughPs0()
    {
        var code = Emit(Function(Block("entry",
            Single("PPC_PsMul", "f2", "f5", "f6"),
            Single("PPC_PsMul", "f3", "f7", "f8"),
            new IrCall("f2", "PPC_PsMadds1", new[] { IrValue.Register("f2"), IrValue.Register("f3"), IrValue.Register("f3") }),
            Single("PPC_Fmuls", "f2", "f2", "f3"),
            Stfs("f2"),
            new IrReturn(null))));

        Assert.Contains("PpcPairVec fpr_pair_2{};", code, StringComparison.Ordinal);
        Assert.Contains("fpr_pair_2 = PpcFmaddBroadcastInline<1>(fpr_pair_2, fpr_pair_3, fpr_pair_3);", code, StringComparison.Ordinal);
        Assert.Contains("fpr_single_2 = PpcFmulsSingleInline(PpcGetPs0Inline(fpr_pair_2), PpcGetPs0Inline(fpr_pair_3));", code, StringComparison.Ordinal);
        Assert.DoesNotContain("PpcM128ToPsInline(fpr_pair_2)", code, StringComparison.Ordinal);
        Assert.Contains("f3.d = PpcM128ToPsInline(fpr_pair_3);", code, StringComparison.Ordinal);
    }

    [Fact]
    public void ScalarArithmeticAcceptsRawPs0FromMoves()
    {
        var code = Emit(Function(Block("entry",
            Single("PPC_PsMerge00", "f2", "f5", "f6"),
            Lfs("f3"),
            Single("PPC_Fmuls", "f2", "f2", "f3"),
            Stfs("f2"),
            new IrReturn(null))));

        Assert.Contains("PpcFmulsSingleInline(PpcLoadedSingle{PpcGetPs0Inline(fpr_pair_2)}, PpcLoadedSingle{fpr_single_3})",
            code, StringComparison.Ordinal);
    }

    [Fact]
    public void FusedLoadsAndMixedStoresKeepWordsAndFallbacksInGuestOrder()
    {
        var first = new IrAddress("r4", 4);
        var second = new IrAddress("r4", 0);
        var code = Emit(Function(Block("entry",
            new IrResolveGuestMemoryRange("guest_range_0", IrValue.Register("r4"), 0, 32, true, true),
            new IrResolvedLoadPair("f1", "f2", "guest_range_0", first, second, 0, 4, Descending: true),
            new IrResolvedStorePair("guest_range_0", first, second, 0,
                IrValue.Register("f1"), IrValue.Register("f8"), 4, Descending: true),
            new IrReturn(null))));

        Assert.Contains("fpr_single_1 = PpcBitCastToFloatInline(resolved_pair.second);", code, StringComparison.Ordinal);
        Assert.Contains("fpr_single_1 = PpcBitCastToFloatInline(MemoryInline::ReadResolved32(guest_range_0, 4u, (r4 + 4)));", code, StringComparison.Ordinal);
        Assert.Contains("static_cast<uint64_t>(MemoryInline::ConvertPpcDoubleToSingleBits(f8.d)) << 32", code, StringComparison.Ordinal);
        Assert.Contains("| PpcBitCastToU32Inline(fpr_single_1)", code, StringComparison.Ordinal);
        Assert.Contains("MemoryInline::WriteResolvedFloat32Native(guest_range_0, 4u, (r4 + 4), fpr_single_1);", code, StringComparison.Ordinal);
        Assert.Contains("MemoryInline::WriteResolvedFloat32(guest_range_0, 0u, r4, f8.d);", code, StringComparison.Ordinal);
    }

    [Fact]
    public void DirectAndBurstFifoStoresKeepTheLoadedFloatBits()
    {
        var code = Emit(Function(Block("entry",
            new IrAssign("r4", IrValue.Imm(unchecked((int)0xCC008000u))),
            Lfs("f1"), Stfs("f1"), Lfs("f1", 4),
            Stfs("f1"), Stfs("f1"), Stfs("f1"), Stfs("f1"), new IrReturn(null))));

        Assert.Contains("GX_HLE_FIFO_WriteFloat(fpr_single_1);", code, StringComparison.Ordinal);
        Assert.Contains("PpcBitCastToU32Inline(fpr_single_1)", code, StringComparison.Ordinal);
        Assert.Contains("GX_HLE_FIFO_WriteBurst(", code, StringComparison.Ordinal);
    }

    [Fact]
    public void MixedConsumersWidenRawSingleOnceAndRetainItsNativeValue()
    {
        var code = Emit(Function(Block("entry",
            Lfs("f1"),
            Single("PPC_Fmuls", "f3", "f9", "f1"),
            new IrSetCrField(0, IrValue.Register("f1"), IrValue.Register("f3"), false),
            Single("PPC_Fadds", "f4", "f1", "f1"), Stfs("f4"), new IrReturn(null))));

        Assert.Equal(2, code.Split("PpcWidenSingleInline(PpcLoadedSingle{fpr_single_1})").Length);
        Assert.Contains("PpcFmulsSingleMultiplierInline(f9.d, f1.d)", code, StringComparison.Ordinal);
        Assert.Contains("PpcFaddsSingleInline(PpcLoadedSingle{fpr_single_1}, PpcLoadedSingle{fpr_single_1})", code, StringComparison.Ordinal);
    }

    [Fact]
    public void CopyAfterCompareReusesTheWidenedLoadUntilItIsOverwritten()
    {
        var code = Emit(Function(Block("entry",
            Lfs("f1"),
            new IrSetCrField(0, IrValue.Register("f1"), IrValue.Register("f9"), false),
            new IrAssign("f2", IrValue.Register("f1")),
            Lfs("f1", 4),
            new IrAssign("f3", IrValue.Register("f1")),
            Stfs("f2"), Stfs("f3", 4), new IrReturn(null))));

        Assert.Contains("fpr_single_2 = fpr_single_1;", code);
        Assert.Contains("f2.d = f1.d;", code);
        Assert.DoesNotContain("PpcWidenSingleInline(PpcLoadedSingle{fpr_single_2})", code);
        Assert.DoesNotContain("f3.d = f1.d;", code);
        Assert.Contains("f3.d = PpcWidenSingleInline(PpcLoadedSingle{fpr_single_3});", code);
    }

    [Theory]
    [InlineData(-2048, true)]
    [InlineData(2047, true)]
    [InlineData(0, false)]
    [InlineData(-2049, false)]
    [InlineData(2048, false)]
    public void PairedFloatDisplacementPreservesTheEffectiveAddress(int offset, bool eligible)
    {
        var code = Emit(Function(Block("entry",
            new IrBinary("load_ea", IrValue.Register("r3"), IrValue.Imm(offset), "add"),
            new IrCall("f1", "PPC_PsqLKnown_00000000",
                new[] { IrValue.Register("load_ea"), IrValue.Imm(0), IrValue.Imm(0) }),
            Single("PPC_PsMul", "f1", "f1", "f3"),
            new IrBinary("store_ea", IrValue.Register("r4"), IrValue.Imm(offset), "add"),
            new IrCall(string.Empty, "PPC_PsqStKnown_00000000",
                new[] { IrValue.Register("store_ea"), IrValue.Register("f1"), IrValue.Imm(0), IrValue.Imm(0) }),
            new IrReturn(null))));
        Assert.Contains(eligible ? $"PpcLoadPairPsqFloatDInline<{offset}>(load_ea_0)" :
                                   "PPC_PsqLKnownInline<0u, 0u, 0x00000000u>(ctx, load_ea_0)", code);
        var suffix = eligible ? $"<{offset}>" : string.Empty;
        Assert.Contains($"PpcStoreQuietPairPsqFloatInline{suffix}(store_ea_0, fpr_pair_1);", code);
    }

    [Theory]
    [InlineData(-32768, true, true)]
    [InlineData(8, true, true)]
    [InlineData(32760, true, true)]
    [InlineData(0, true, false)]
    [InlineData(32761, false, false)]
    [InlineData(-32769, false, false)]
    public void StackPairsUseTheFlatHelpersForEverySignedDisplacement(int offset, bool stack, bool displaced)
    {
        var code = Emit(Function(Block("entry",
            new IrBinary("load_ea", IrValue.Register("r1"), IrValue.Imm(offset), "add"),
            new IrCall("f1", "PPC_PsqLKnown_00000000",
                new[] { IrValue.Register("load_ea"), IrValue.Imm(0), IrValue.Imm(0) }),
            Single("PPC_PsMul", "f1", "f1", "f3"),
            new IrBinary("store_ea", IrValue.Register("r1"), IrValue.Imm(offset), "add"),
            new IrCall(string.Empty, "PPC_PsqStKnown_00000000",
                new[] { IrValue.Register("store_ea"), IrValue.Register("f1"), IrValue.Imm(0), IrValue.Imm(0) }),
            new IrReturn(null))));
        var helper = stack ? "PPC_PsqLKnownStackInline" : "PPC_PsqLKnownInline";
        Assert.Contains(displaced ? $"PpcLoadPairPsqFloatDInline<{offset}>(load_ea_0)" :
                                    $"{helper}<0u, 0u, 0x00000000u>(ctx, load_ea_0)", code);
        var suffix = displaced ? $"<{offset}>" : string.Empty;
        Assert.Contains($"PpcStoreQuietPairPsqFloatInline{suffix}(store_ea_0, fpr_pair_1);", code);
    }

    [Fact]
    public void PairedStoreOnlySkipsQuietingAfterBothLanesAreRounded()
    {
        static IrCall Store(string target = "PPC_PsqStKnown_00000000") =>
            new(string.Empty, target, new[] { IrValue.Register("r3"), IrValue.Register("f1"), IrValue.Imm(0), IrValue.Imm(0) });
        var code = Emit(Function(Block("entry",
            Single("PPC_PsMul", "f1", "f2", "f3"), Store(),
            Store("PPC_PsqStKnown_00000004"),
            Single("PPC_PsMerge00", "f1", "f2", "f1"), Store(),
            new IrReturn(null))));

        Assert.Contains("PpcStoreQuietPairPsqFloatInline(r3, fpr_pair_1);", code, StringComparison.Ordinal);
        Assert.Contains("PPC_PsqStKnownInline<0u, 0u, 0x00000004u>(ctx, r3, PpcM128ToPsInline(fpr_pair_1));", code, StringComparison.Ordinal);
        Assert.Contains("PPC_PsqStKnownInline<0u, 0u, 0x00000000u>(ctx, r3, PpcM128ToPsInline(fpr_pair_1));", code, StringComparison.Ordinal);
    }

    [Fact]
    public void FallthroughChainDefersMaterializationAcrossTheBlockSplit()
    {
        var code = Emit(Function(
            Block("entry", Lfs("f1"), Lfs("f2", 4), new IrJump("next")),
            Block("next",
                Single("PPC_Fmuls", "f1", "f1", "f2"),
                Stfs("f1"), new IrReturn(null))));

        Assert.Contains("fpr_single_1 = PpcFmulsSingleInline(PpcLoadedSingle{fpr_single_1}, PpcLoadedSingle{fpr_single_2});", code, StringComparison.Ordinal);
        Assert.DoesNotContain("f1.d = PpcWidenSingleInline", code, StringComparison.Ordinal);
        Assert.Contains("f1.d = static_cast<double>(fpr_single_1);", code, StringComparison.Ordinal);
    }

    [Fact]
    public void FallthroughArmCanReplaceRawSingleBeforeTheJoin()
    {
        var code = Emit(Function(
            Block("entry", Lfs("f1"), new IrBranch("beq", "join", "replace")),
            Block("replace", Lfs("f1", 4)),
            Block("join", Single("PPC_Fmuls", "f1", "f1", "f1"), Stfs("f1"), new IrReturn(null))));

        Assert.Contains("PpcFmulsSingleInline(PpcLoadedSingle{fpr_single_1}, PpcLoadedSingle{fpr_single_1})", code, StringComparison.Ordinal);
        Assert.DoesNotContain("f1.d = PpcWidenSingleInline", code, StringComparison.Ordinal);
        Assert.Contains("f1.d = static_cast<double>(fpr_single_1);", code, StringComparison.Ordinal);
    }

    [Fact]
    public void DiamondKeepsBothArmsNativeAndPublishesTheFloatCompareOperand()
    {
        var code = Emit(Function(
            Block("entry", Lfs("f1"), Lfs("f2", 4),
                new IrSetCrField(0, IrValue.Register("f1"), IrValue.Register("f9"), false),
                new IrBranch("blt", "left", "right")),
            Block("left", Lfs("f2", 8), new IrJump("join")),
            Block("right", Frsp("f2", "f10")),
            Block("join", new IrSetCrField(0, IrValue.Register("r3"), IrValue.Imm(0), false),
                Single("PPC_Fadds", "f2", "f2", "f1"), Stfs("f2"), new IrReturn(null))));

        Assert.Contains("f1.d = PpcWidenSingleInline(PpcLoadedSingle{fpr_single_1});", code, StringComparison.Ordinal);
        Assert.DoesNotContain("f2.d = PpcWidenSingleInline", code, StringComparison.Ordinal);
        Assert.Contains("PpcFaddsSingleInline(PpcLoadedSingle{fpr_single_2}, PpcLoadedSingle{fpr_single_1})", code, StringComparison.Ordinal);
    }

    [Fact]
    public void DiamondWithGuestCallPublishesBeforeTheCall()
    {
        var code = Emit(Function(
            Block("entry", Lfs("f1"), new IrBranch("beq", "join", "replace")),
            Block("replace", new IrCall(string.Empty, "0x80002000", Array.Empty<IrValue>()), Lfs("f1", 4)),
            Block("join", Stfs("f1"), new IrReturn(null))));

        var call = code.IndexOf("InvokeDirectCpu<0x80002000u>", StringComparison.Ordinal);
        Assert.True(call > 0);
        Assert.Contains("f1.d = PpcWidenSingleInline(PpcLoadedSingle{fpr_single_1});", code[..call], StringComparison.Ordinal);
    }

    [Fact]
    public void PendingValuesAreVisibleBeforeFpscrChanges()
    {
        var code = Emit(Function(Block("entry",
            Lfs("f1"), Single("PPC_Fadds", "f2", "f1", "f1"),
            Stfs("f2"),
            new IrCall(string.Empty, "PPC_Mtfsb1", new[] { IrValue.Imm(29) }),
            Single("PPC_Fmuls", "f3", "f2", "f1"),
            new IrReturn(null))));

        var barrier = code.IndexOf("PPC_Mtfsb1(", StringComparison.Ordinal);
        Assert.True(barrier > 0);
        Assert.Contains("f1.d = PpcWidenSingleInline(PpcLoadedSingle{fpr_single_1});", code[..barrier], StringComparison.Ordinal);
        Assert.Contains("f2.d = static_cast<double>(fpr_single_2);", code[..barrier], StringComparison.Ordinal);
        Assert.Contains("f3.d = PpcFmulsInline(f2.d, f1.d);", code[barrier..], StringComparison.Ordinal);
        Assert.DoesNotContain("fpr_single_", code[barrier..], StringComparison.Ordinal);
    }

    [Fact]
    public void IndirectCallPublishesBothRepresentationsAndInvalidatesThem()
    {
        var code = Emit(Function(Block("entry",
            Single("PPC_PsMul", "f3", "f5", "f6"),
            Lfs("f1"), Single("PPC_Fadds", "f2", "f1", "f3"),
            Stfs("f2"),
            new IrIndirectCall(string.Empty, IrValue.Register("ctr"), Array.Empty<IrValue>()),
            Single("PPC_Fadds", "f4", "f1", "f3"),
            new IrReturn(null))));

        var barrier = code.IndexOf("InvokeIndirectCpu(", StringComparison.Ordinal);
        Assert.True(barrier > 0);
        Assert.Contains("f2.d = static_cast<double>(fpr_single_2);", code[..barrier], StringComparison.Ordinal);
        Assert.Contains("f3.d = PpcM128ToPsInline(fpr_pair_3);", code[..barrier], StringComparison.Ordinal);
        Assert.DoesNotContain("fpr_single_", code[barrier..], StringComparison.Ordinal);
        Assert.DoesNotContain("fpr_pair_", code[barrier..], StringComparison.Ordinal);
    }

    private static string Emit(IrFunction function, IReadOnlySet<uint>? lrContinuationCallTargets = null)
    {
        var representations = new Dictionary<string, ValueRepresentation>();
        for (var i = 0; i < 32; i++)
        {
            representations[$"f{i}"] = ValueRepresentation.Float64;
            representations[$"r{i}"] = ValueRepresentation.UInt32;
        }
        representations["cr0"] = ValueRepresentation.UInt32;

        return new CxxLinearCodeGenerator().Emit(
            0x80040000,
            new SsaTransformer().Convert(function),
            new FunctionAbiClassification(function.Name, ValueRepresentation.Void),
            new RepresentationEnvironment(representations),
            lrContinuationCallTargets: lrContinuationCallTargets);
    }
}
