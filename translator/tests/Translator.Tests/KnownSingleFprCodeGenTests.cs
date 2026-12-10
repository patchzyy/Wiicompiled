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

    private static CxxLinearCodeGenerator.KnownSingleFprs Facts(uint single, uint rounded, uint shadowed = 0) =>
        new(single, rounded, shadowed);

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
        Assert.Equal(Facts(Bit(1) | Bit(2) | rounded, rounded, Bit(1) | Bit(2)), OutOf(function, "entry"));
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
        Assert.Equal(Facts(Bit(2) | Bit(3) | rounded, rounded, Bit(2) | Bit(3)), OutOf(function, "entry"));
    }

    [Fact]
    public void JoinKeepsOnlyWhatEveryPredecessorAgreesOn()
    {
        var function = Function(
            Block("entry", Lfs("f1"), Frsp("f3", "f9"), new IrBranch("beq", "single", "double")),
            Block("single", Lfs("f2"), Frsp("f4", "f9"), new IrJump("merge")),
            Block("double", Lfd("f2"), Lfs("f4"), new IrJump("merge")),
            Block("merge", new IrReturn(null)));

        // f4 is a float on both paths but rounded on one and shadowed on the other: neither holds.
        Assert.Equal(Facts(Bit(1) | Bit(3) | Bit(4), Bit(3), Bit(1)), InOf(function, "merge"));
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

        Assert.Equal(Facts(Bit(3), Bit(3)), facts);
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

        Assert.Equal(Facts(Bit(1) | Bit(2), 0u, Bit(2)), InOf(function, "loop"));
        Assert.Equal(Facts(Bit(1) | Bit(2), Bit(1), Bit(2)), InOf(function, "exit"));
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
        Assert.Equal(Facts(Bit(1) | Bit(2), Bit(2), Bit(1)), InOf(function, "exit"));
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

        // f1/f2 are lfs results and pass their shadows; rounded values pass their own float.
        Assert.Contains("f3.d = PpcFaddsSingleInline(f1.d, f2.d, fpr_shadow_1, fpr_shadow_2);", code, StringComparison.Ordinal);
        Assert.Contains("f4.d = PpcFsubsSingleInline(f3.d, f8.d, static_cast<float>(f3.d), static_cast<float>(f8.d));", code, StringComparison.Ordinal);
        Assert.Contains("f5.d = PpcFmulsSingleInline(f4.d, f3.d, static_cast<float>(f4.d), static_cast<float>(f3.d));", code, StringComparison.Ordinal);
        Assert.Contains("f6.d = PpcFdivsSingleInline(f5.d, f4.d, static_cast<float>(f5.d), static_cast<float>(f4.d));", code, StringComparison.Ordinal);
        Assert.Contains("MemoryInline::FlatWriteFloat32KnownSingle(r4, f7.d);", code, StringComparison.Ordinal);
    }

    [Fact]
    public void LoadedOperandsUseTheirShadowsForArithmeticAndStores()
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

        Assert.Contains("float fpr_shadow_1 = kPpcUnknownSingleShadow;", code, StringComparison.Ordinal);
        Assert.Contains("float fpr_shadow_2 = kPpcUnknownSingleShadow;", code, StringComparison.Ordinal);
        Assert.Contains("f1.d = MemoryInline::FlatReadFloat32(r3, fpr_shadow_1);", code, StringComparison.Ordinal);
        // A displaced lfs/stfs takes the flat displacement form and still threads the shadow.
        Assert.Contains("f2.d = MemoryInline::FlatReadFloat32D<4>(r3, fpr_shadow_2);", code, StringComparison.Ordinal);
        Assert.Contains("MemoryInline::FlatWriteFloat32ShadowD<8>(r4, f2.d, fpr_shadow_2);", code, StringComparison.Ordinal);
        Assert.Contains("f3.d = PpcFaddsSingleInline(f1.d, f2.d, fpr_shadow_1, fpr_shadow_2);", code, StringComparison.Ordinal);
        Assert.Contains("f4.d = PpcFmulsSingleInline(f1.d, f2.d, fpr_shadow_1, fpr_shadow_2);", code, StringComparison.Ordinal);
        Assert.Contains("f5.d = PpcFmulsSingleInline(f3.d, f2.d, static_cast<float>(f3.d), fpr_shadow_2);", code, StringComparison.Ordinal);
        Assert.Contains("MemoryInline::FlatWriteFloat32Shadow(r4, f1.d, fpr_shadow_1);", code, StringComparison.Ordinal);
        Assert.DoesNotContain("KnownSingle", code, StringComparison.Ordinal);
    }

    [Fact]
    public void MovesAndSignOpsCopyTheShadow()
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

        Assert.Contains("fpr_shadow_2 = fpr_shadow_1;", code, StringComparison.Ordinal);
        Assert.Contains("fpr_shadow_3 = -fpr_shadow_2;", code, StringComparison.Ordinal);
        Assert.Contains("fpr_shadow_4 = std::fabs(fpr_shadow_3);", code, StringComparison.Ordinal);
        // f5 negates an unknown value: no shadow is written or read for it.
        Assert.DoesNotContain("fpr_shadow_5 = -", code, StringComparison.Ordinal);
        Assert.Contains("f6.d = PpcFaddsSingleInline(f4.d, f2.d, fpr_shadow_4, fpr_shadow_2);", code, StringComparison.Ordinal);
        Assert.Contains("MemoryInline::FlatWriteFloat32Shadow(r4, f3.d, fpr_shadow_3);", code, StringComparison.Ordinal);
        Assert.Contains("MemoryInline::FlatWriteFloat32(r4, f5.d);", code, StringComparison.Ordinal);
    }

    [Fact]
    public void JoinOfALoadAndARoundedValueKeepsTheGenericForms()
    {
        // f2 is a float in the merge block, but the shadow was only written on one path and the
        // value only rounded on the other, so neither float operand form is available.
        var code = Emit(Function(
            Block("entry", Lfs("f1"), new IrBranch("beq", "load", "round")),
            Block("load", Lfs("f2", 4), new IrJump("merge")),
            Block("round", Frsp("f2", "f9"), new IrJump("merge")),
            Block("merge",
                Single("PPC_Fadds", "f3", "f1", "f2"),
                Single("PPC_Fadds", "f4", "f1", "f1"),
                Stfs("f2"),
                new IrReturn(null))));

        Assert.Contains("f3.d = static_cast<double>(PpcForceSingleValueInline(f1.d + f2.d));", code, StringComparison.Ordinal);
        Assert.Contains("f4.d = PpcFaddsSingleInline(f1.d, f1.d, fpr_shadow_1, fpr_shadow_1);", code, StringComparison.Ordinal);
        Assert.Contains("MemoryInline::FlatWriteFloat32(r4, f2.d);", code, StringComparison.Ordinal);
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

        Assert.Contains("f3.d = static_cast<double>(PpcForceSingleValueInline(f1.d + f2.d));", code, StringComparison.Ordinal);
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
        Assert.Contains("f5.d = static_cast<double>(PpcForceSingleValueInline(f1.d + f2.d));", code, StringComparison.Ordinal);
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

        Assert.Contains("f3.d = static_cast<double>(static_cast<float>(f1.d + f2.d));", code, StringComparison.Ordinal);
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
        Assert.Contains("f3.d = static_cast<double>(PpcForceSingleValueInline(f1.d + f1.d));", code, StringComparison.Ordinal);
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

        Assert.Contains("f3.d = static_cast<double>(PpcForceSingleValueInline(f1.d + f2.d));", code, StringComparison.Ordinal);
        Assert.Contains("f4.d = PpcFaddsSingleInline(f1.d, f1.d, static_cast<float>(f1.d), static_cast<float>(f1.d));", code, StringComparison.Ordinal);
    }

    [Fact]
    public void ResolvedFloatStoresUseTheKnownSingleAndShadowForms()
    {
        var code = Emit(Function(Block("entry",
            new IrResolveGuestMemoryRange("guest_range_0", IrValue.Register("r4"), 0, 32, true, true),
            new IrResolvedLoad("f1", "guest_range_0", new IrAddress("r4", 0), 0, 4),
            Frsp("f2", "f9"),
            new IrResolvedStore("guest_range_0", new IrAddress("r4", 16), 16, IrValue.Register("f2"), 4),
            new IrResolvedStore("guest_range_0", new IrAddress("r4", 8), 8, IrValue.Register("f1"), 4),
            new IrResolvedStore("guest_range_0", new IrAddress("r4", 0), 0, IrValue.Register("f9"), 4),
            new IrReturn(null))));

        Assert.Contains("MemoryInline::WriteResolvedFloat32KnownSingle(guest_range_0, 16u, (r4 + 16), f2.d);", code, StringComparison.Ordinal);
        Assert.Contains("f1.d = MemoryInline::ReadResolvedFloat32(guest_range_0, 0u, r4, fpr_shadow_1);", code, StringComparison.Ordinal);
        Assert.Contains("MemoryInline::WriteResolvedFloat32Shadow(guest_range_0, 8u, (r4 + 8), f1.d, fpr_shadow_1);", code, StringComparison.Ordinal);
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
        Assert.Equal(!resumable, code.Contains("fpr_shadow_", StringComparison.Ordinal));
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
