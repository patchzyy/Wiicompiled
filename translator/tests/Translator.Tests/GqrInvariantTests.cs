using System;
using System.Collections.Generic;
using System.Linq;
using Translator.Core.Analysis;
using Translator.Core.Analysis.Representation;
using Translator.Core.Analysis.Ssa;
using Translator.Core.CodeGen;
using Translator.Core.Ir;
using Translator.Core.Representation;
using Translator.Core.Translation;
using Xunit;

namespace Translator.Tests;

/// <summary>
/// The whole-program GQR0 == 0 invariant: PSQ sites on GQR0 specialize everywhere (across calls,
/// without entry guards, in resumable bodies), writes are classified under the invariant, and every
/// write it cannot prove stores 0 carries the runtime check that keeps it true.
/// </summary>
public sealed class GqrInvariantTests
{
    private static readonly IReadOnlyDictionary<string, uint> Gqr0Zero =
        new Dictionary<string, uint>(StringComparer.OrdinalIgnoreCase) { ["gqr0"] = 0u };

    [Fact]
    public void InvariantSpecializesGqr0AcrossGuestAndIndirectCalls()
    {
        var function = Function(
            PsqLoad(0),
            new IrCall(string.Empty, "func_80001000", Array.Empty<IrValue>()),
            PsqLoad(0),
            new IrIndirectCall(string.Empty, IrValue.Register("r5"), Array.Empty<IrValue>()),
            PsqStore(0),
            PsqLoad(2),
            new IrReturn(null));

        var instructions = GqrConstantPropagation.Specialize(function, invariants: Gqr0Zero).Blocks[0].Instructions;

        Assert.Equal(2, instructions.Count(i => i is IrCall { Target: "PPC_PsqLKnown_00000000" }));
        Assert.Single(instructions, i => i is IrCall { Target: "PPC_PsqStKnown_00000000" });
        // Only GQR0 is an invariant.
        Assert.Single(instructions, i => i is IrCall { Target: "PPC_PsqL" });
    }

    [Fact]
    public void WithoutTheInvariantGqr0StaysGeneric()
    {
        var instructions = GqrConstantPropagation.Specialize(Function(PsqLoad(0), new IrReturn(null)))
            .Blocks[0].Instructions;
        Assert.Single(instructions, i => i is IrCall { Target: "PPC_PsqL" });
    }

    [Fact]
    public void InvariantSitesNeverTakeAnEntryGuard()
    {
        var function = Function(PsqLoad(0), PsqLoad(5), new IrReturn(null));
        var instructions = GqrConstantPropagation.Specialize(
            function,
            new Dictionary<string, uint>(StringComparer.OrdinalIgnoreCase) { ["gqr5"] = 0x00070007u },
            requireRuntimeGuard: true,
            invariants: Gqr0Zero).Blocks[0].Instructions;

        Assert.Single(instructions, i => i is IrCall { Target: "PPC_PsqLKnown_00000000" });
        Assert.Single(instructions, i => i is IrCall { Target: "PPC_PsqLKnownGuarded_00070007" });
    }

    [Fact]
    public void InvariantsOnlyModeIgnoresFlowFacts()
    {
        var function = Function(
            new IrAssign("gqr2", IrValue.Imm(0x00040004)),
            PsqLoad(2),
            PsqLoad(0),
            new IrReturn(null));

        var instructions = GqrConstantPropagation.Specialize(
            function, invariants: Gqr0Zero, invariantsOnly: true).Blocks[0].Instructions;

        Assert.Single(instructions, i => i is IrCall { Target: "PPC_PsqLKnown_00000000" });
        Assert.Single(instructions, i => i is IrCall { Target: "PPC_PsqL" });
    }

    [Fact]
    public void ConstantZeroAndSaveRestoreWritesAreProven()
    {
        var zero = Function(
            new IrAssign("r3", IrValue.Imm(0)),
            new IrAssign("gqr0", IrValue.Register("r3")),
            new IrReturn(null));
        // mfspr r5, GQR0 ... mtspr GQR0, r5, in SSA form.
        var saveRestore = new SsaTransformer().Convert(Function(
            new IrAssign("r5", IrValue.Register("gqr0")),
            new IrAssign("r6", IrValue.Imm(0x00040004)),
            new IrAssign("gqr2", IrValue.Register("r6")),
            new IrAssign("gqr0", IrValue.Register("r5")),
            new IrReturn(null))).Function;

        Assert.Equal(GqrInvariantWriteKind.ProvenInvariant, GqrConstantPropagation.ClassifyInvariantWrites(zero, "gqr0", 0));
        Assert.Equal(GqrInvariantWriteKind.ProvenInvariant, GqrConstantPropagation.ClassifyInvariantWrites(saveRestore, "gqr0", 0));
        Assert.Same(zero, GqrConstantPropagation.EnforceInvariants(zero, Gqr0Zero));
        Assert.Same(saveRestore, GqrConstantPropagation.EnforceInvariants(saveRestore, Gqr0Zero));
    }

    [Fact]
    public void UnknownWriteIsUnprovenAndGetsTheRuntimeCheckFirst()
    {
        // Like TRKRestoreExtended1Block: GQR0 reloaded from memory.
        var function = Function(
            new IrLoad("r20", new IrAddress("r3", 0x1A4), 4),
            new IrAssign("gqr0", IrValue.Register("r20")),
            PsqLoad(0),
            new IrReturn(null));

        Assert.Equal(GqrInvariantWriteKind.Unproven, GqrConstantPropagation.ClassifyInvariantWrites(function, "gqr0", 0));
        var enforced = GqrConstantPropagation.EnforceInvariants(function, Gqr0Zero).Blocks[0].Instructions;
        var check = Assert.IsType<IrCall>(enforced[1]);
        Assert.Equal(GqrConstantPropagation.InvariantCheckTarget, check.Target);
        Assert.Equal(new long?[] { 0, 0 }, check.Arguments.Take(2).Select(argument => argument.Constant));
        Assert.Equal("r20", check.Arguments[2].RegisterName);
        Assert.IsType<IrAssign>(enforced[2]);
        // The site after the checked write still specializes.
        Assert.Contains(GqrConstantPropagation.Specialize(
                GqrConstantPropagation.EnforceInvariants(function, Gqr0Zero), invariants: Gqr0Zero).Blocks[0].Instructions,
            i => i is IrCall { Target: "PPC_PsqLKnown_00000000" });
    }

    [Fact]
    public void HelperWriteToTheSourceRegisterLeavesTheWriteUnproven()
    {
        // li r20,0; lswi r20,r4,4; mtspr GQR0,r20 in SSA form. PPC_Lswi writes r20 through
        // CpuContext and has no IR destination, so the GQR0 write reads the name that held 0.
        var function = new SsaTransformer().Convert(Function(
            new IrAssign("r20", IrValue.Imm(0)),
            new IrCall(string.Empty, "PPC_Lswi", new[] { IrValue.Imm(20), IrValue.Register("r4"), IrValue.Imm(4) }),
            new IrAssign("gqr0", IrValue.Register("r20")),
            new IrReturn(null))).Function;

        Assert.Equal(GqrInvariantWriteKind.Unproven, GqrConstantPropagation.ClassifyInvariantWrites(function, "gqr0", 0));
        Assert.Equal(GqrInvariantWriteKind.Unproven, GqrFunctionSummary.Create(function).Gqr0Writes);
        Assert.Contains(GqrConstantPropagation.EnforceInvariants(function, Gqr0Zero).Blocks[0].Instructions,
            i => i is IrCall { Target: GqrConstantPropagation.InvariantCheckTarget });
    }

    [Fact]
    public void NonZeroConstantWriteViolatesTheInvariant()
    {
        var function = Function(
            new IrAssign("r3", IrValue.Imm(0x00040004)),
            new IrAssign("gqr0", IrValue.Register("r3")),
            new IrReturn(null));

        Assert.Equal(GqrInvariantWriteKind.Violated, GqrConstantPropagation.ClassifyInvariantWrites(function, "gqr0", 0));
        Assert.Equal(GqrInvariantWriteKind.Violated, GqrFunctionSummary.Create(function).Gqr0Writes);
        // Mod code keeps running under a base that assumed the invariant only through the check.
        Assert.Contains(GqrConstantPropagation.EnforceInvariants(function, Gqr0Zero).Blocks[0].Instructions,
            i => i is IrCall { Target: GqrConstantPropagation.InvariantCheckTarget });
    }

    [Fact]
    public void SummaryClassifiesGqr0Writes()
    {
        Assert.Equal(GqrInvariantWriteKind.None,
            GqrFunctionSummary.Create(Function(new IrAssign("gqr2", IrValue.Imm(4)), new IrReturn(null))).Gqr0Writes);
        Assert.Equal(GqrInvariantWriteKind.ProvenInvariant,
            GqrFunctionSummary.Create(Function(new IrAssign("gqr0", IrValue.Imm(0)), new IrReturn(null))).Gqr0Writes);
        Assert.Equal(GqrInvariantWriteKind.Unproven,
            GqrFunctionSummary.Create(Function(new IrAssign("gqr0", IrValue.Register("r3")), new IrReturn(null))).Gqr0Writes);
    }

    [Fact]
    public void CheckHelperHasNoArchitecturalEffect()
    {
        var check = new IrCall(string.Empty, GqrConstantPropagation.InvariantCheckTarget,
            new[] { IrValue.Imm(0), IrValue.Imm(0), IrValue.Register("r3") });
        Assert.Equal(GuestCallBoundaryFlags.None, GuestHelperEffectCatalog.Analyze(check).BoundaryFlags);
    }

    [Fact]
    public void CodegenEmitsKnownGqr0FormsAndTheWriteCheck()
    {
        var code = Emit(Function(
            PsqLoad(0),
            new IrLoad("r20", new IrAddress("r3", 0x1A4), 4),
            new IrAssign("gqr0", IrValue.Register("r20")),
            PsqStore(0),
            new IrReturn(null)));

        Assert.Contains("PPC_PsqLKnownInline<0u, 0u, 0x00000000u>(ctx,", code, StringComparison.Ordinal);
        Assert.Contains("PPC_PsqStKnownInline<0u, 0u, 0x00000000u>(ctx,", code, StringComparison.Ordinal);
        Assert.Contains("PPC_CheckGqrInvariant(", code, StringComparison.Ordinal);
        Assert.DoesNotContain("PPC_PsqLInline<", code, StringComparison.Ordinal);
        Assert.DoesNotContain("mkw_gqr0", code, StringComparison.Ordinal);
        Assert.True(code.IndexOf("PPC_CheckGqrInvariant(", StringComparison.Ordinal) <
                    code.IndexOf("ctx->gqr[0] =", StringComparison.Ordinal));
    }

    [Fact]
    public void KnownStoreOfAScalarFprPassesTheScalarToTheScalarHelper()
    {
        // lfd f2 then psq_st f2 (a prologue-style save): the scalar never becomes a pair at the site.
        var code = Emit(Function(
            new IrLoad("f2", new IrAddress("r3", 8), 8),
            new IrCall(string.Empty, "PPC_PsqSt",
                new[] { IrValue.Register("r4"), IrValue.Register("f2"), IrValue.Imm(0), IrValue.Imm(0) }),
            PsqLoad(0),
            PsqStore(0),
            new IrReturn(null)));

        Assert.Contains("PPC_PsqStKnownScalarInline<0u, 0u, 0x00000000u>(ctx,", code, StringComparison.Ordinal);
        Assert.DoesNotContain("PPC_PsFromScalarInline(f2", code, StringComparison.Ordinal);
        // A paired source keeps the ordinary known helper.
        Assert.Contains("PPC_PsqStKnownInline<0u, 0u, 0x00000000u>(ctx,", code, StringComparison.Ordinal);
    }

    [Fact]
    public void ResumableBodyChecksAWriteThatOnlyFlowProvesZero()
    {
        // li r3, 0 then mtspr GQR0, r3. A resume can enter at the mtspr with any r3.
        var function = Function(
            new IrAssign("r3", IrValue.Imm(0)),
            new IrAssign("gqr0", IrValue.Register("r3")),
            new IrReturn(null));

        Assert.Same(function, GqrConstantPropagation.EnforceInvariants(function, Gqr0Zero));
        var enforced = GqrConstantPropagation.EnforceInvariants(function, Gqr0Zero, invariantsOnly: true)
            .Blocks[0].Instructions;
        var check = Assert.IsType<IrCall>(enforced[1]);
        Assert.Equal(GqrConstantPropagation.InvariantCheckTarget, check.Target);
        Assert.Equal("r3", check.Arguments[2].RegisterName);
        // An immediate operand proves itself on any entry.
        var immediate = Function(new IrAssign("gqr0", IrValue.Imm(0)), new IrReturn(null));
        Assert.Same(immediate, GqrConstantPropagation.EnforceInvariants(immediate, Gqr0Zero, invariantsOnly: true));
    }

    [Fact]
    public void CodegenChecksGqr0WritesInABodyThatCanResumeThroughALinkRegisterDispatch()
    {
        var function = Function(
            new IrAssign("lr", IrValue.Imm(0x80001010)),
            new IrCall(string.Empty, "0x80002000", Array.Empty<IrValue>()),
            new IrAssign("r3", IrValue.Imm(0)),
            new IrAssign("gqr0", IrValue.Register("r3")),
            PsqLoad(0),
            new IrReturn(null));

        var resumable = Emit(function, lrContinuationCallTargets: new HashSet<uint> { 0x80002000u });

        Assert.Contains("PPC_CheckGqrInvariant(", resumable, StringComparison.Ordinal);
        Assert.Contains("PPC_PsqLKnownInline<0u, 0u, 0x00000000u>(ctx,", resumable, StringComparison.Ordinal);
    }

    [Fact]
    public void CodegenWithoutTheInvariantKeepsTheRuntimeGqrRead()
    {
        var code = Emit(Function(PsqLoad(0), new IrReturn(null)), withInvariant: false);

        Assert.Contains("ctx->gqr[0]", code, StringComparison.Ordinal);
        Assert.DoesNotContain("0x00000000u>", code, StringComparison.Ordinal);
        Assert.DoesNotContain("PPC_CheckGqrInvariant", code, StringComparison.Ordinal);
    }

    // mtxer
    private static IrBinary MoveToXer(string source) =>
        new("xer", IrValue.Register(source), IrValue.Imm(0xE000FF7Fu), "and");

    [Fact]
    public void SummaryFindsEveryWriterThatCanSetSummaryOverflow()
    {
        static bool Sets(params IrInstruction[] body) =>
            GqrFunctionSummary.Create(new SsaTransformer().Convert(Function([.. body, new IrReturn(null)])).Function)
                .SetsSummaryOverflow;
        var compare = new IrSetCrField(0, IrValue.Register("r3"), IrValue.Imm(0), false);
        var carry = new IrCall("xer", "PPC_UpdateCarryAdd", [IrValue.Register("r3"), IrValue.Imm(1), IrValue.Imm(0)]);
        var reload = new IrLoad("r4", new IrAddress("r3", 0x8C), 4);

        Assert.False(Sets(compare, carry, new IrCall("cr", "PPC_Mcrxr", [IrValue.Imm(0)])));
        // a saved xer comes back, from memory or from another register
        Assert.False(Sets(reload, MoveToXer("r4")));
        Assert.False(Sets(new IrBinary("r5", IrValue.Register("xer"), IrValue.Imm(0xE000FF7Fu), "and"), carry, MoveToXer("r5")));
        Assert.False(Sets(new IrCall(string.Empty, "PPC_WriteSpr", [IrValue.Imm(912), IrValue.Register("r3")])));

        Assert.True(Sets(new IrCall("r3", "PPC_Addo", [IrValue.Register("r3"), IrValue.Register("r4")])));
        Assert.True(Sets(new IrCall(string.Empty, "PPC_WriteSpr", [IrValue.Imm(1), IrValue.Register("r3")])));
        Assert.True(Sets(MoveToXer("r3")));
        Assert.True(Sets(reload, new IrBinary("r4", IrValue.Register("r4"), IrValue.Imm(0x80000000u), "or"), MoveToXer("r4")));
    }

    [Fact]
    public void ClearSummaryOverflowDropsTheXerReadAndChecksReloads()
    {
        var function = Function(
            new IrLoad("r4", new IrAddress("r3", 0x8C), 4),
            MoveToXer("r4"),
            new IrSetCrField(0, IrValue.Register("r3"), IrValue.Imm(0), false),
            new IrReturn(null));
        var applied = SummaryOverflowInvariant.Apply(function);

        var check = Assert.IsType<IrCall>(applied.Blocks[0].Instructions[1]);
        Assert.Equal(SummaryOverflowInvariant.CheckTarget, check.Target);
        Assert.Equal("r4", Assert.Single(check.Arguments).RegisterName);
        Assert.Equal(GuestCallBoundaryFlags.None, GuestHelperEffectCatalog.Analyze(check).BoundaryFlags);
        Assert.IsType<IrBinary>(applied.Blocks[0].Instructions[2]);
        var code = Emit(applied);
        Assert.True(code.IndexOf("PPC_CheckSummaryOverflow(r4);", StringComparison.Ordinal) is var at and >= 0 &&
                    at < code.IndexOf("xer = (r4 &", StringComparison.Ordinal), code);

        // the fact survives the canonical store and reaches the contracts callers see
        var store = new CanonicalIrStore();
        store.Put(1, SummaryOverflowInvariant.Apply(Function(
            new IrSetCrField(3, IrValue.Register("r3"), IrValue.Imm(0), true), new IrReturn(null))));
        Assert.True(store.TryGet(1, out var stored));
        Assert.Equal(new IrSetCrField(3, IrValue.Register("r3"), IrValue.Imm(0), true, SummaryOverflowClear: true),
            stored.Blocks[0].Instructions[0]);
        Assert.False(GuestAbiContractAnalyzer.Analyze(stored).ReadsXerBeforeWrite);

        var untouched = Function(new IrAssign("r3", IrValue.Imm(0)), new IrReturn(null));
        Assert.Same(untouched, SummaryOverflowInvariant.Apply(untouched));
    }

    private static string Emit(
        IrFunction function,
        bool withInvariant = true,
        IReadOnlySet<uint>? lrContinuationCallTargets = null) =>
        new CxxLinearCodeGenerator().Emit(
            0x80001000u,
            new SsaTransformer().Convert(function),
            new FunctionAbiClassification(function.Name, ValueRepresentation.Void),
            new RepresentationEnvironment(new Dictionary<string, ValueRepresentation>()),
            lrContinuationCallTargets: lrContinuationCallTargets,
            gqrInvariants: withInvariant ? Gqr0Zero : null);

    private static IrCall PsqLoad(int index) =>
        new("f1", "PPC_PsqL", new[] { IrValue.Register("r4"), IrValue.Imm(0), IrValue.Imm(index) });

    private static IrCall PsqStore(int index) =>
        new(string.Empty, "PPC_PsqSt",
            new[] { IrValue.Register("r4"), IrValue.Register("f1"), IrValue.Imm(0), IrValue.Imm(index) });

    private static IrFunction Function(params IrInstruction[] instructions) =>
        new("gqr_invariant", "entry", new[] { new IrBasicBlock("entry", instructions) });
}
