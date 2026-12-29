using System;
using System.Collections.Generic;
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
/// Compare+branch fusion, dead CR-field/XER.CA elimination, and LR store elision. Negative cases
/// outnumber positive ones because each would be a silent-corruption bug if it started firing.
/// </summary>
public class FlagElisionCodeGenTests
{
    private static string Emit(
        IrFunction function,
        IReadOnlyDictionary<uint, GuestAbiContract>? guestAbiContracts = null,
        IReadOnlySet<uint>? modOverridableCallTargets = null,
        IReadOnlySet<uint>? lrContinuationCallTargets = null) =>
        new CxxLinearCodeGenerator().Emit(
            0x80001000u,
            new SsaTransformer().Convert(function),
            new FunctionAbiClassification(function.Name, ValueRepresentation.Void),
            new RepresentationEnvironment(new Dictionary<string, ValueRepresentation>()),
            guestAbiContracts: guestAbiContracts,
            lrContinuationCallTargets: lrContinuationCallTargets,
            modOverridableCallTargets: modOverridableCallTargets);

    private static GuestAbiContract Contract(
        bool readsLr = false,
        bool readsXer = false,
        bool writesXer = false,
        byte crRead = 0,
        byte crWrite = 0,
        GuestCallBoundaryFlags flags = GuestCallBoundaryFlags.None) =>
        new(
            GprReadBeforeWriteMask: 0,
            GprPossibleWriteMask: 0,
            GprReturnMask: 0,
            FprReadBeforeWriteMask: 0,
            FprPossibleWriteMask: 0,
            FprReturnMask: 0,
            CrReadBeforeWriteMask: crRead,
            CrPossibleWriteMask: crWrite,
            ReadsXerBeforeWrite: readsXer,
            MayWriteXer: writesXer,
            ReadsCtrBeforeWrite: false,
            MayWriteCtr: false,
            ReadsLrBeforeWrite: readsLr,
            MayWriteLr: false,
            BoundaryFlags: flags,
            DirectCallTargets: Array.Empty<uint>());

    /// <summary>A block that overwrites CR0 and returns, so reaching it on every outgoing edge
    /// makes the CR0 producer dead (the function's return boundary always counts as a reader).</summary>
    private static IrBasicBlock Cr0KillingExit(string label, string register) =>
        new(label, new IrInstruction[]
        {
            new IrSetCrField(0, IrValue.Register(register), IrValue.Imm(0), false),
            new IrReturn(null)
        });

    private static IrFunction CompareThenBranch(
        string name,
        string condition,
        bool isUnsigned,
        IrValue right)
    {
        return new IrFunction(name, "entry", new[]
        {
            new IrBasicBlock("entry", new IrInstruction[]
            {
                new IrSetCrField(0, IrValue.Register("r3"), right, isUnsigned),
                new IrBranch(condition, "taken", "fallthrough", "cr0")
            }),
            Cr0KillingExit("taken", "r4"),
            Cr0KillingExit("fallthrough", "r5")
        });
    }

    [Theory]
    [InlineData("beq", false, "(static_cast<int32_t>(r3) == static_cast<int32_t>(0))")]
    [InlineData("bne", false, "(static_cast<int32_t>(r3) != static_cast<int32_t>(0))")]
    [InlineData("blt", false, "(static_cast<int32_t>(r3) < static_cast<int32_t>(0))")]
    [InlineData("bge", false, "(static_cast<int32_t>(r3) >= static_cast<int32_t>(0))")]
    [InlineData("bgt", false, "(static_cast<int32_t>(r3) > static_cast<int32_t>(0))")]
    [InlineData("ble", false, "(static_cast<int32_t>(r3) <= static_cast<int32_t>(0))")]
    [InlineData("blt", true, "(static_cast<uint32_t>(r3) < static_cast<uint32_t>(0))")]
    [InlineData("bge", true, "(static_cast<uint32_t>(r3) >= static_cast<uint32_t>(0))")]
    public void CompareFeedingItsOnlyBranchBecomesADirectComparison(
        string condition, bool isUnsigned, string expected)
    {
        var code = Emit(CompareThenBranch($"fuse_{condition}", condition, isUnsigned, IrValue.Imm(0)));

        Assert.Contains($"if ({expected})", code, StringComparison.Ordinal);
        // The two exit blocks still write CR0, so exactly two compares survive.
        Assert.Equal(2, CountOccurrences(code, "SetCRResident("));
    }

    [Fact]
    public void FusionUsesTheRegisterOperandOfARegisterToRegisterCompare()
    {
        var code = Emit(CompareThenBranch("fuse_reg", "bgt", isUnsigned: false, IrValue.Register("r6")));

        Assert.Contains(
            "if ((static_cast<int32_t>(r3) > static_cast<int32_t>(r6)))",
            code, StringComparison.Ordinal);
    }

    [Fact]
    public void FusionReachesTheCompareThroughASingleEntrySinglExitPredecessor()
    {
        // The basic-block builder frequently starts a new block at the branch,
        // which puts the compare in the sole predecessor.
        var function = new IrFunction("fuse_across_block", "entry", new[]
        {
            new IrBasicBlock("entry", new IrInstruction[]
            {
                new IrSetCrField(0, IrValue.Register("r3"), IrValue.Imm(7), false)
            }),
            new IrBasicBlock("branch", new IrInstruction[]
            {
                new IrBranch("beq", "taken", "fallthrough", "cr0")
            }),
            Cr0KillingExit("taken", "r4"),
            Cr0KillingExit("fallthrough", "r5")
        });

        var code = Emit(function);

        Assert.Contains(
            "if ((static_cast<int32_t>(r3) == static_cast<int32_t>(7)))",
            code, StringComparison.Ordinal);
        Assert.Equal(2, CountOccurrences(code, "SetCRResident("));
    }

    [Theory]
    [InlineData("blt", "if ((f1.d < f2.d))")]
    [InlineData("bge", "if ((!(f1.d < f2.d)))")]
    [InlineData("beq", "if ((f1.d == f2.d))")]
    [InlineData("ble", "if ((!(f1.d > f2.d)))")]
    public void FloatCompareFusionKeepsThePowerPcBitSemantics(string condition, string expected)
    {
        // A cleared LT bit means "not less than", which is true for an unordered
        // compare; spelling it as >= would be wrong for NaN.
        var function = new IrFunction($"fuse_float_{condition}", "entry", new[]
        {
            new IrBasicBlock("entry", new IrInstruction[]
            {
                new IrSetCrField(0, IrValue.Register("f1"), IrValue.Register("f2"), false),
                new IrBranch(condition, "taken", "fallthrough", "cr0")
            }),
            Cr0KillingExit("taken", "r4"),
            Cr0KillingExit("fallthrough", "r5")
        });

        var code = Emit(function);

        Assert.Contains(expected, code, StringComparison.Ordinal);
        Assert.DoesNotContain("SetCRFloatResident(", code, StringComparison.Ordinal);
    }

    [Fact]
    public void SplitFloatBranchKeepsPairedPs0AndUnorderedSemantics()
    {
        var function = new IrFunction("split_fcmp", "entry", new[]
        {
            new IrBasicBlock("entry", new IrInstruction[]
            {
                new IrCall("f2", "PPC_PsMul", new[] { IrValue.Register("f3"), IrValue.Register("f4") }),
                new IrSetCrField(0, IrValue.Register("f1"), IrValue.Register("f2"), false),
                new IrTracePpc(0x80001004, "fcmpu cr0,f1,f2", "")
            }),
            new IrBasicBlock("branch", new IrInstruction[]
            {
                new IrTracePpc(0x80001008, "bge taken", ""),
                new IrBranch("bge", "taken", "other", "cr0")
            }),
            Cr0KillingExit("taken", "r4"),
            Cr0KillingExit("other", "r5")
        });

        var code = Emit(function);
        Assert.Contains("if ((!(f1.d < PPC_PsToScalarInline(f2.d))))", code, StringComparison.Ordinal);
        Assert.DoesNotContain("SetCRFloatResident(", code, StringComparison.Ordinal);
    }

    [Theory]
    [InlineData(true, false)]
    [InlineData(false, true)]
    public void SplitFloatBranchRetainsVisibleOrResumableCompare(bool visible, bool resumable)
    {
        var function = new IrFunction("keep_split_fcmp", "entry", new[]
        {
            new IrBasicBlock("entry", new IrInstruction[]
            {
                new IrCall("r3", "0x80002000", Array.Empty<IrValue>()),
                new IrSetCrField(0, IrValue.Register("f1"), IrValue.Register("f2"), false)
            }),
            new IrBasicBlock("branch", new IrInstruction[] { new IrBranch("beq", "taken", "other") }),
            visible ? new IrBasicBlock("taken", new IrInstruction[] { new IrReturn(null) })
                    : Cr0KillingExit("taken", "r4"),
            Cr0KillingExit("other", "r5")
        });

        var code = Emit(function, lrContinuationCallTargets: resumable ? new HashSet<uint> { 0x80002000u } : null);
        Assert.Contains("SetCRFloatResident(", code, StringComparison.Ordinal);
    }

    [Fact]
    public void SplitFloatBranchKeepsCompareBeforeMixedPairedAndScalarJoin()
    {
        var function = new IrFunction("join_fcmp", "entry", new[]
        {
            new IrBasicBlock("entry", new IrInstruction[] { new IrBranch("beq", "packed", "scalar", "cr1") }),
            new IrBasicBlock("packed", new IrInstruction[]
            {
                new IrCall("f2", "PPC_PsMul", new[] { IrValue.Register("f3"), IrValue.Register("f4") }),
                new IrSetCrField(0, IrValue.Register("f1"), IrValue.Register("f2"), false),
                new IrJump("branch")
            }),
            new IrBasicBlock("scalar", new IrInstruction[]
            {
                new IrSetCrField(0, IrValue.Register("f1"), IrValue.Register("f5"), false)
            }),
            new IrBasicBlock("branch", new IrInstruction[] { new IrBranch("bge", "taken", "other") }),
            Cr0KillingExit("taken", "r4"),
            Cr0KillingExit("other", "r5")
        });

        var code = Emit(function);
        Assert.Contains("SetCRFloatResident(cr, 0, f1.d, PPC_PsToScalarInline(f2.d))", code);
        Assert.Contains("SetCRFloatResident(cr, 0, f1.d, f5.d)", code);
    }

    [Fact]
    public void CompareSinksToTheOnlyEdgeWithALaterReader()
    {
        var function = new IrFunction("live_across_branch", "entry", new[]
        {
            new IrBasicBlock("entry", new IrInstruction[]
            {
                new IrSetCrField(0, IrValue.Register("r3"), IrValue.Imm(0), false),
                new IrBranch("beq", "taken", "fallthrough", "cr0")
            }),
            // Reads CR0 again before writing it: the packed field is live.
            new IrBasicBlock("taken", new IrInstruction[]
            {
                new IrBranch("bgt", "fallthrough", "second", "cr0")
            }),
            Cr0KillingExit("second", "r4"),
            Cr0KillingExit("fallthrough", "r5")
        });

        var code = Emit(function);

        Assert.Contains("if ((static_cast<int32_t>(r3) == static_cast<int32_t>(0))) {\n        SetCRResident(cr, xer, 0, static_cast<int32_t>(r3)",
            code.Replace("\r\n", "\n"), StringComparison.Ordinal);
        Assert.Equal(1, CountOccurrences(code, "SetCRResident(cr, xer, 0, static_cast<int32_t>(r3)"));
    }

    [Theory]
    [InlineData("beq", false, "==", true, "2u", "<", "8u : 4u")]
    [InlineData("bne", true, "!=", false, "2u", "<", "8u : 4u")]
    [InlineData("blt", false, "<", true, "8u", ">", "4u : 2u")]
    [InlineData("bge", true, ">=", false, "8u", ">", "4u : 2u")]
    [InlineData("bgt", true, ">", true, "4u", "<", "8u : 2u")]
    [InlineData("ble", false, "<=", false, "4u", "<", "8u : 2u")]
    public void BothLiveEdgesUseTheKnownIntegerResult(
        string condition, bool unsigned, string op, bool setOnTrue, string known, string remainingOp, string outcomes)
    {
        var function = new IrFunction("both_live", "entry", new[]
        {
            new IrBasicBlock("entry", new IrInstruction[]
            {
                new IrSetCrField(2, IrValue.Register("r3"), IrValue.Register("r4"), unsigned),
                new IrBranch(condition, "taken", "fallthrough", "cr2")
            }),
            new IrBasicBlock("taken", new IrInstruction[] { new IrReturn(null) }),
            new IrBasicBlock("fallthrough", new IrInstruction[] { new IrReturn(null) })
        });

        var code = Emit(function).Replace("\r\n", "\n");
        var cast = unsigned ? "uint32_t" : "int32_t";
        var left = $"static_cast<{cast}>(r3)";
        var right = $"static_cast<{cast}>(r4)";
        var remaining = $"{left} {remainingOp} {right} ? {outcomes}";
        Assert.Equal(2, CountOccurrences(code, "SetCRResident("));
        Assert.Contains($"if (({left} {op} {right})) {{\n        SetCRResident(cr, xer, 2, {(setOnTrue ? known : remaining)});", code);
        Assert.Contains($"}} else {{\n        SetCRResident(cr, xer, 2, {(setOnTrue ? remaining : known)});", code);
    }

    [Fact]
    public void SplitCompareAfterCallKillsOnlyTheOverwrittenField()
    {
        var function = new IrFunction("split_after_call", "entry",
        [
            new IrBasicBlock("entry",
            [
                new IrCall("lr", "0x80002000", []),
                new IrSetCrField(0, IrValue.Register("r3"), IrValue.Imm(0), false)
            ]),
            new IrBasicBlock("branch", [new IrBranch("beq", "yes", "no", "cr0")]),
            new IrBasicBlock("yes", [new IrReturn(null)]),
            new IrBasicBlock("no", [new IrReturn(null)])
        ]);
        string AfterCall(byte written)
        {
            var contract = Contract(crWrite: written, writesXer: true) with { GprPossibleWriteMask = 1u << 3 };
            var code = Emit(function, new Dictionary<uint, GuestAbiContract> { [0x80002000u] = contract });
            return code[code.IndexOf("InvokeDirectCpu<0x80002000u>(ctx);", StringComparison.Ordinal)..];
        }

        var cr0 = AfterCall(1);
        Assert.DoesNotContain("cr = ctx->cr;", cr0);
        Assert.Contains("r3 = ctx->gpr[3];", cr0);
        Assert.Contains("xer = ctx->xer;", cr0);
        Assert.Contains("SetCRResident(cr, xer, 0, 2u);", cr0);
        Assert.Contains("cr = ctx->cr;", AfterCall(3));
    }

    [Fact]
    public void BothLiveEdgesPreserveRawInvertedCr0BeforeAnIndirectCall()
    {
        var code = Emit(new IrFunction("raw_inverted", "entry",
        [
            new IrBasicBlock("entry", [new IrSetCrField(0, IrValue.Register("r3"), IrValue.Imm(0), false)]),
            new IrBasicBlock("branch", [new IrBranch("bc", "callback", "done", "((true) && ((GetCRBit(ctx, 0, 0) == false)))")]),
            new IrBasicBlock("callback", [new IrIndirectCall(string.Empty, IrValue.Register("ctr"), []), new IrReturn(null)]),
            new IrBasicBlock("done", [new IrReturn(null)])
        ]));
        var branch = code.IndexOf("if ((static_cast<int32_t>(r3) >= static_cast<int32_t>(0)))", StringComparison.Ordinal);
        var pack = code.IndexOf("SetCRResident(cr, xer, 0, static_cast<int32_t>(r3) > static_cast<int32_t>(0) ? 4u : 2u);", StringComparison.Ordinal);
        var flush = code.IndexOf("ctx->cr = cr;", StringComparison.Ordinal);
        var callback = code.IndexOf("InvokeIndirectCpu(", StringComparison.Ordinal);
        Assert.True(branch >= 0 && branch < pack && pack < flush && flush < callback, code);
        Assert.Contains("SetCRResident(cr, xer, 0, 8u);", code);
    }

    [Fact]
    public void BothLiveFloatEdgesRetainTheUnorderedResult()
    {
        var code = Emit(new IrFunction("both_float", "entry",
        [
            new IrBasicBlock("entry",
            [
                new IrSetCrField(0, IrValue.Register("f1"), IrValue.Register("f2"), false),
                new IrBranch("bge", "taken", "other", "cr0")
            ]),
            new IrBasicBlock("taken", [new IrReturn(null)]),
            new IrBasicBlock("other", [new IrReturn(null)])
        ]));
        Assert.Equal(1, CountOccurrences(code, "SetCRFloatResident("));
        Assert.DoesNotContain("SetCRResident(", code);
    }

    [Fact]
    public void BothLiveEdgesKeepANonAdjacentCompareAtItsOriginalPosition()
    {
        var code = Emit(new IrFunction("both_separated", "entry",
        [
            new IrBasicBlock("entry",
            [
                new IrSetCrField(0, IrValue.Register("r3"), IrValue.Imm(0), false),
                new IrAssign("r5", IrValue.Register("r6")),
                new IrBranch("beq", "taken", "other", "cr0")
            ]),
            new IrBasicBlock("taken", [new IrReturn(null)]),
            new IrBasicBlock("other", [new IrReturn(null)])
        ]));
        var pack = code.IndexOf("SetCRResident(cr, xer, 0, static_cast<int32_t>(r3), static_cast<int32_t>(0));", StringComparison.Ordinal);
        var copy = code.IndexOf("r5 = r6;", StringComparison.Ordinal);
        var branch = code.IndexOf("if ((static_cast<int32_t>(r3) == static_cast<int32_t>(0)))", StringComparison.Ordinal);
        Assert.True(pack >= 0 && pack < copy && copy < branch, code);
    }

    [Fact]
    public void BothLiveEdgesKeepTheOriginalSummaryOverflowAcrossAnXerWrite()
    {
        var code = Emit(new IrFunction("both_xer", "entry",
        [
            new IrBasicBlock("entry",
            [
                new IrSetCrField(0, IrValue.Register("r3"), IrValue.Imm(0), false),
                new IrAssign("xer", IrValue.Register("r6")),
                new IrBranch("beq", "taken", "other", "cr0")
            ]),
            new IrBasicBlock("taken", [new IrReturn(null)]),
            new IrBasicBlock("other", [new IrReturn(null)])
        ]));
        var pack = code.IndexOf("SetCRResident(cr, xer, 0, static_cast<int32_t>(r3), static_cast<int32_t>(0));", StringComparison.Ordinal);
        Assert.True(pack >= 0 && code.IndexOf("xer = r6;", StringComparison.Ordinal) > pack, code);
    }

    [Fact]
    public void CompareIsNotFusedWhenTheBranchTestsTheSummaryOverflowBit()
    {
        // bso reads the XER.SO copy, which a direct comparison cannot rebuild.
        var code = Emit(CompareThenBranch("so_consumer", "bso", isUnsigned: false, IrValue.Imm(0)));

        Assert.Contains("SetCRResident(cr, xer, 0, static_cast<int32_t>(r3)", code, StringComparison.Ordinal);
        Assert.Equal(3, CountOccurrences(code, "SetCRResident("));
    }

    [Fact]
    public void MfcrStillObservesThePackedRegister()
    {
        var function = new IrFunction("mfcr_reader", "entry", new[]
        {
            new IrBasicBlock("entry", new IrInstruction[]
            {
                new IrSetCrField(0, IrValue.Register("r3"), IrValue.Imm(0), false),
                new IrBranch("beq", "taken", "fallthrough", "cr0")
            }),
            new IrBasicBlock("taken", new IrInstruction[]
            {
                new IrAssign("r7", IrValue.Register("cr")),
                new IrReturn(null)
            }),
            Cr0KillingExit("fallthrough", "r5")
        });

        var code = Emit(function);

        Assert.Contains("SetCRResident(cr, xer, 0, static_cast<int32_t>(r3)", code, StringComparison.Ordinal);
    }

    [Fact]
    public void CompareIsNotFusedWhenAnOperandIsRedefinedBeforeTheBranch()
    {
        // The fused comparison is evaluated at the branch, where r3 no longer
        // holds the compared value.
        var function = new IrFunction("clobbered_operand", "entry", new[]
        {
            new IrBasicBlock("entry", new IrInstruction[]
            {
                new IrSetCrField(0, IrValue.Register("r3"), IrValue.Imm(0), false),
                new IrBinary("r3", IrValue.Register("r3"), IrValue.Imm(1), "add"),
                new IrBranch("beq", "taken", "fallthrough", "cr0")
            }),
            Cr0KillingExit("taken", "r4"),
            Cr0KillingExit("fallthrough", "r5")
        });

        var code = Emit(function);

        Assert.Contains("SetCRResident(cr, xer, 0, static_cast<int32_t>(r3)", code, StringComparison.Ordinal);
        Assert.DoesNotContain("if ((static_cast<int32_t>(r3) == static_cast<int32_t>(0)))", code, StringComparison.Ordinal);
    }

    [Fact]
    public void CompareIsNotFusedAcrossACall()
    {
        var function = new IrFunction("call_between", "entry", new[]
        {
            new IrBasicBlock("entry", new IrInstruction[]
            {
                new IrSetCrField(0, IrValue.Register("r3"), IrValue.Imm(0), false),
                new IrCall(string.Empty, "0x80002000", Array.Empty<IrValue>()),
                new IrBranch("beq", "taken", "fallthrough", "cr0")
            }),
            Cr0KillingExit("taken", "r4"),
            Cr0KillingExit("fallthrough", "r5")
        });

        var code = Emit(
            function,
            guestAbiContracts: new Dictionary<uint, GuestAbiContract> { [0x80002000u] = Contract() });

        Assert.Contains("SetCRResident(cr, xer, 0, static_cast<int32_t>(r3)", code, StringComparison.Ordinal);
    }

    [Fact]
    public void CompareIsNotFusedIntoTheFunctionEntryBlock()
    {
        // "branch" is the entry label, so control reaches it without ever
        // executing the block that happens to be its only recorded predecessor.
        var function = new IrFunction("entry_is_branch", "branch", new[]
        {
            new IrBasicBlock("branch", new IrInstruction[]
            {
                new IrBranch("beq", "taken", "fallthrough", "cr0")
            }),
            new IrBasicBlock("producer", new IrInstruction[]
            {
                new IrSetCrField(0, IrValue.Register("r3"), IrValue.Imm(0), false),
                new IrJump("branch")
            }),
            Cr0KillingExit("taken", "r4"),
            Cr0KillingExit("fallthrough", "r5")
        });

        var code = Emit(function);

        Assert.DoesNotContain("static_cast<int32_t>(r3) == static_cast<int32_t>(0)", code, StringComparison.Ordinal);
        Assert.Contains("SetCRResident(cr, xer, 0, static_cast<int32_t>(r3)", code, StringComparison.Ordinal);
    }

    [Fact]
    public void NoFlagIsElidedInABodyThatCanResumeThroughALinkRegisterDispatch()
    {
        // A callee that returns into one of this function's own labels makes the
        // static CFG incomplete, so every flag statement derived from it is void.
        var function = new IrFunction("lr_continuation", "entry", new[]
        {
            new IrBasicBlock("entry", new IrInstruction[]
            {
                new IrAssign("lr", IrValue.Imm(0x80001010)),
                new IrCall(string.Empty, "0x80002000", Array.Empty<IrValue>()),
                new IrSetCrField(0, IrValue.Register("r3"), IrValue.Imm(0), false),
                new IrBranch("beq", "taken", "fallthrough", "cr0")
            }),
            Cr0KillingExit("taken", "r4"),
            Cr0KillingExit("fallthrough", "r5")
        });

        var code = Emit(
            function,
            guestAbiContracts: new Dictionary<uint, GuestAbiContract> { [0x80002000u] = Contract() },
            lrContinuationCallTargets: new HashSet<uint> { 0x80002000u });

        Assert.Equal(3, CountOccurrences(code, "SetCRResident("));
        Assert.Contains("ctx->lr = 2147487760;", code, StringComparison.Ordinal);
    }

    [Fact]
    public void ACalleeThatDoesNotReadTheFieldDoesNotKeepItAlive()
    {
        // This is what makes the transform pay off in a real build: without an
        // ABI contract every call after the branch is a potential CR reader.
        var function = new IrFunction("call_after_branch", "entry", new[]
        {
            new IrBasicBlock("entry", new IrInstruction[]
            {
                new IrSetCrField(0, IrValue.Register("r3"), IrValue.Imm(0), false),
                new IrBranch("beq", "taken", "fallthrough", "cr0")
            }),
            new IrBasicBlock("taken", new IrInstruction[]
            {
                new IrCall(string.Empty, "0x80002000", Array.Empty<IrValue>()),
                new IrSetCrField(0, IrValue.Register("r4"), IrValue.Imm(0), false),
                new IrReturn(null)
            }),
            Cr0KillingExit("fallthrough", "r5")
        });

        var contracts = new Dictionary<uint, GuestAbiContract> { [0x80002000u] = Contract() };
        Assert.Contains(
            "if ((static_cast<int32_t>(r3) == static_cast<int32_t>(0)))",
            Emit(function, guestAbiContracts: contracts), StringComparison.Ordinal);

        // The same callee declared as a CR0 reader keeps the compare.
        var readerContracts = new Dictionary<uint, GuestAbiContract>
        {
            [0x80002000u] = Contract(crRead: 0x01)
        };
        Assert.Contains(
            "SetCRResident(cr, xer, 0, static_cast<int32_t>(r3)",
            Emit(function, guestAbiContracts: readerContracts), StringComparison.Ordinal);

        // ...and so does an unknown callee.
        Assert.Contains(
            "SetCRResident(cr, xer, 0, static_cast<int32_t>(r3)",
            Emit(function), StringComparison.Ordinal);
    }

    [Fact]
    public void RecordFormWriteOverwrittenBeforeAnyReadIsRemoved()
    {
        // add. followed by cmpwi into the same field with no reader in between:
        // only the compare can be observed.
        var function = new IrFunction("dead_record_form", "entry", new[]
        {
            new IrBasicBlock("entry", new IrInstruction[]
            {
                new IrBinary("r3", IrValue.Register("r3"), IrValue.Register("r4"), "add"),
                new IrSetCrField(0, IrValue.Register("r3"), IrValue.Imm(0), false),
                new IrBinary("r5", IrValue.Register("r5"), IrValue.Register("r6"), "add"),
                new IrSetCrField(0, IrValue.Register("r5"), IrValue.Imm(0), false),
                new IrReturn(null)
            })
        });

        var code = Emit(function);

        Assert.DoesNotContain("SetCRResident(cr, xer, 0, static_cast<int32_t>(r3)", code, StringComparison.Ordinal);
        Assert.Contains("SetCRResident(cr, xer, 0, static_cast<int32_t>(r5)", code, StringComparison.Ordinal);
        Assert.Equal(1, CountOccurrences(code, "SetCRResident("));
    }

    [Fact]
    public void LastCrWriteBeforeReturnIsAlwaysKept()
    {
        // The return boundary publishes ctx->cr and the emitter has no caller
        // information there.
        var function = new IrFunction("cr_live_out", "entry", new[]
        {
            new IrBasicBlock("entry", new IrInstruction[]
            {
                new IrSetCrField(3, IrValue.Register("r3"), IrValue.Imm(0), false),
                new IrReturn(null)
            })
        });

        var code = Emit(function);

        Assert.Contains("SetCRResident(cr, xer, 3,", code, StringComparison.Ordinal);
    }

    [Fact]
    public void RedundantCrWriteIsEliminated()
    {
        var function = new IrFunction("dead_cr_off", "entry", new[]
        {
            new IrBasicBlock("entry", new IrInstruction[]
            {
                new IrSetCrField(0, IrValue.Register("r3"), IrValue.Imm(0), false),
                new IrSetCrField(0, IrValue.Register("r5"), IrValue.Imm(0), false),
                new IrReturn(null)
            })
        });

        Assert.Equal(1, CountOccurrences(Emit(function), "SetCRResident("));
    }

    [Fact]
    public void XerBecomesAResidentLocal()
    {
        var function = new IrFunction("resident_xer", "entry", new[]
        {
            new IrBasicBlock("entry", new IrInstruction[]
            {
                new IrSetCrField(0, IrValue.Register("r3"), IrValue.Imm(0), false),
                new IrReturn(null)
            })
        });

        var code = Emit(function);

        Assert.Contains("uint32_t xer = ctx->xer;", code, StringComparison.Ordinal);
        Assert.Contains("SetCRResident(cr, xer, 0,", code, StringComparison.Ordinal);
        Assert.DoesNotContain("SetCRResident(cr, ctx->xer", code, StringComparison.Ordinal);
    }

    [Fact]
    public void CarryUpdatesAndReadsUseTheResidentXerLocal()
    {
        var function = new IrFunction("resident_carry", "entry", new[]
        {
            new IrBasicBlock("entry", new IrInstruction[]
            {
                new IrCall("xer", "PPC_UpdateCarryAdd", new[]
                {
                    IrValue.Register("r3"), IrValue.Register("r4"), IrValue.Imm(0)
                }),
                new IrCall("r7", "PPC_GetCarry", Array.Empty<IrValue>()),
                new IrReturn(null)
            })
        });

        var code = Emit(function);

        Assert.Contains("xer = (xer & 0xDFFFFFFFu)", code, StringComparison.Ordinal);
        Assert.Contains("r7 = (xer >> 29) & 1u;", code, StringComparison.Ordinal);
        Assert.Contains("ctx->xer = xer;", code, StringComparison.Ordinal);
        Assert.DoesNotContain("ctx->xer >> 29", code, StringComparison.Ordinal);
    }

    [Fact]
    public void CarryUpdateOverwrittenBeforeAnyReadIsRemoved()
    {
        var function = new IrFunction("dead_carry", "entry", new[]
        {
            new IrBasicBlock("entry", new IrInstruction[]
            {
                new IrCall("xer", "PPC_UpdateCarryAdd", new[]
                {
                    IrValue.Register("r3"), IrValue.Register("r4"), IrValue.Imm(0)
                }),
                new IrCall("xer", "PPC_UpdateCarrySub", new[]
                {
                    IrValue.Register("r5"), IrValue.Register("r6")
                }),
                new IrReturn(null)
            })
        });

        var code = Emit(function);

        Assert.Equal(0, CountOccurrences(code, "const uint64_t ppcCarryWide"));
        Assert.Contains(
            "xer = (xer & 0xDFFFFFFFu) | ((static_cast<uint32_t>(r5) >= static_cast<uint32_t>(r6) ? 1u : 0u) << 29);",
            code, StringComparison.Ordinal);
    }

    [Fact]
    public void CarryUpdateIsKeptWhenAnAddeChainReadsIt()
    {
        var function = new IrFunction("live_carry", "entry", new[]
        {
            new IrBasicBlock("entry", new IrInstruction[]
            {
                new IrCall("xer", "PPC_UpdateCarryAdd", new[]
                {
                    IrValue.Register("r3"), IrValue.Register("r4"), IrValue.Imm(0)
                }),
                new IrCall("r8", "PPC_GetCarry", Array.Empty<IrValue>()),
                new IrCall("xer", "PPC_UpdateCarrySub", new[]
                {
                    IrValue.Register("r5"), IrValue.Register("r6")
                }),
                new IrReturn(null)
            })
        });

        var code = Emit(function);

        Assert.Equal(1, CountOccurrences(code, "const uint64_t ppcCarryWide"));
    }

    [Fact]
    public void CarryUpdateIsKeptWhenTheOnlyReaderIsTheReturnBoundary()
    {
        var function = new IrFunction("carry_live_out", "entry", new[]
        {
            new IrBasicBlock("entry", new IrInstruction[]
            {
                new IrCall("xer", "PPC_UpdateCarryAdd", new[]
                {
                    IrValue.Register("r3"), IrValue.Register("r4"), IrValue.Imm(0)
                }),
                new IrReturn(null)
            })
        });

        Assert.Equal(1, CountOccurrences(Emit(function), "const uint64_t ppcCarryWide"));
    }

    [Fact]
    public void CarryUpdateIsKeptAcrossACalleeThatReadsXer()
    {
        var function = new IrFunction("carry_across_call", "entry", new[]
        {
            new IrBasicBlock("entry", new IrInstruction[]
            {
                new IrCall("xer", "PPC_UpdateCarryAdd", new[]
                {
                    IrValue.Register("r3"), IrValue.Register("r4"), IrValue.Imm(0)
                }),
                new IrCall(string.Empty, "0x80002000", Array.Empty<IrValue>()),
                new IrCall("xer", "PPC_UpdateCarrySub", new[]
                {
                    IrValue.Register("r5"), IrValue.Register("r6")
                }),
                new IrReturn(null)
            })
        });

        var code = Emit(
            function,
            guestAbiContracts: new Dictionary<uint, GuestAbiContract>
            {
                [0x80002000u] = Contract(readsXer: true)
            });

        Assert.Equal(1, CountOccurrences(code, "const uint64_t ppcCarryWide"));
    }

    private static IrFunction CallWithLinkRegister(string name, uint target) =>
        new(name, "entry", new[]
        {
            new IrBasicBlock("entry", new IrInstruction[]
            {
                new IrAssign("lr", IrValue.Imm(0x80001010)),
                new IrCall(string.Empty, $"0x{target:X8}", Array.Empty<IrValue>()),
                new IrReturn(null)
            })
        });

    [Fact]
    public void LinkRegisterStoreIsElidedForACalleeThatNeverReadsLr()
    {
        var code = Emit(
            CallWithLinkRegister("leaf_caller", 0x80002000u),
            guestAbiContracts: new Dictionary<uint, GuestAbiContract> { [0x80002000u] = Contract() });

        Assert.Contains("InvokeDirectCpu<0x80002000u>(ctx);", code, StringComparison.Ordinal);
        Assert.DoesNotContain("ctx->lr = ", code, StringComparison.Ordinal);
    }

    [Fact]
    public void MflrAfterTwoLeafCallsReadsOnlyTheSecondLink()
    {
        var function = new IrFunction("read_link", "entry",
        [
            new IrBasicBlock("entry",
            [
                new IrAssign("lr", IrValue.Imm(unchecked((int)0x80001004u))),
                new IrCall(string.Empty, "0x80002000", []),
                new IrTracePpc(0x80001000, "bl 0x80002000", ""),
                new IrAssign("lr", IrValue.Imm(unchecked((int)0x80001008u))),
                new IrCall(string.Empty, "0x80002000", []),
                new IrTracePpc(0x80001004, "bl 0x80002000", ""),
                new IrAssign("r3", IrValue.Register("lr")),
                new IrReturn(null)
            ])
        ]);

        var code = Emit(function, new Dictionary<uint, GuestAbiContract> { [0x80002000u] = Contract() });

        Assert.DoesNotContain("ctx->lr = 0x80001004u;", code, StringComparison.Ordinal);
        var link = code.IndexOf("ctx->lr = 0x80001008u;", StringComparison.Ordinal);
        var call = code.LastIndexOf("InvokeDirectCpu<0x80002000u>(ctx);", StringComparison.Ordinal);
        var read = code.IndexOf("r3 = ctx->lr;", StringComparison.Ordinal);
        Assert.True(link >= 0 && link < call && call < read, code);
    }

    [Fact]
    public void LinkRegisterStoreIsKeptWhenOnlyOneSuccessorReadsIt()
    {
        var function = new IrFunction("branch_after_leaf", "entry",
        [
            new IrBasicBlock("entry",
            [
                new IrAssign("lr", IrValue.Imm(0x80001010)),
                new IrCall(string.Empty, "0x80002000", []),
                new IrBranch("beq", "read", "restore", "cr0")
            ]),
            new IrBasicBlock("restore", [new IrAssign("lr", IrValue.Register("r0")), new IrReturn(null)]),
            new IrBasicBlock("read", [new IrAssign("r3", IrValue.Register("lr")), new IrReturn(null)])
        ]);

        var code = Emit(function, new Dictionary<uint, GuestAbiContract> { [0x80002000u] = Contract() });

        Assert.Contains("ctx->lr = 2147487760;", code, StringComparison.Ordinal);
    }

    [Fact]
    public void LinkRegisterStoreIsKeptForAnMflrCallee()
    {
        var code = Emit(
            CallWithLinkRegister("nonleaf_caller", 0x80002000u),
            guestAbiContracts: new Dictionary<uint, GuestAbiContract>
            {
                [0x80002000u] = Contract(readsLr: true)
            });

        Assert.Contains("ctx->lr = 2147487760;", code, StringComparison.Ordinal);
    }

    [Fact]
    public void LinkRegisterStoreIsKeptWithoutACalleeContract()
    {
        var code = Emit(CallWithLinkRegister("unknown_callee", 0x80002000u));

        Assert.Contains("ctx->lr = 2147487760;", code, StringComparison.Ordinal);
    }

    [Theory]
    [InlineData(GuestCallBoundaryFlags.RequiresCompleteContext)]
    [InlineData(GuestCallBoundaryFlags.CanSuspend)]
    [InlineData(GuestCallBoundaryFlags.CanSwitchThreads)]
    [InlineData(GuestCallBoundaryFlags.InvokesGuestCode)]
    public void LinkRegisterStoreIsKeptForACalleeThatEscapesAnalysis(GuestCallBoundaryFlags flags)
    {
        // setjmp-style natives (OSSaveContext) and anything that re-enters guest
        // code can observe the architectural return address.
        var code = Emit(
            CallWithLinkRegister("escaping_callee", 0x80002000u),
            guestAbiContracts: new Dictionary<uint, GuestAbiContract>
            {
                [0x80002000u] = Contract(flags: flags)
            });

        Assert.Contains("ctx->lr = 2147487760;", code, StringComparison.Ordinal);
    }

    [Fact]
    public void LinkRegisterStoreIsKeptForAModOverridableCallee()
    {
        var code = Emit(
            CallWithLinkRegister("mod_callee", 0x80002000u),
            guestAbiContracts: new Dictionary<uint, GuestAbiContract> { [0x80002000u] = Contract() },
            modOverridableCallTargets: new HashSet<uint> { 0x80002000u });

        Assert.Contains("ctx->lr = 2147487760;", code, StringComparison.Ordinal);
    }

    [Fact]
    public void DefinitionsCarryRestrictWhileDeclarationsDoNot()
    {
        var function = new IrFunction("restrict_probe", "entry", new[]
        {
            new IrBasicBlock("entry", new IrInstruction[]
            {
                new IrCall(string.Empty, "func_helper_target", Array.Empty<IrValue>()),
                new IrReturn(null)
            })
        });

        var code = Emit(function);

        Assert.Contains("extern \"C\" void MKW_TRANSLATED_BODY_CALL MKW_TRANSLATED_BODY(restrict_probe)(CpuContext* MKW_RESTRICT ctx)", code, StringComparison.Ordinal);
        Assert.Contains("extern \"C\" void func_80001000(CpuContext* MKW_RESTRICT ctx)", code, StringComparison.Ordinal);
        // Top-level restrict is not part of the function type, so forward
        // declarations stay plain and still match.
        Assert.Contains("extern \"C\" void func_helper_target(CpuContext* ctx);", code, StringComparison.Ordinal);
    }

    [Fact]
    public void DeadCarryUpdateBeforeAMergePhiAndOverwriteIsRemoved()
    {
        // Both branches write XER.CA and merge into a block that immediately overwrites
        // XER.CA before returning. The SSA phi at the merge must not resurrect XER.CA.
        var function = new IrFunction("dead_carry_across_phi", "entry", new[]
        {
            new IrBasicBlock("entry", new IrInstruction[]
            {
                new IrSetCrField(0, IrValue.Register("r3"), IrValue.Imm(0), false),
                new IrBranch("beq", "left", "right", "cr0")
            }),
            new IrBasicBlock("left", new IrInstruction[]
            {
                new IrCall("xer", "PPC_UpdateCarryAdd", new[]
                {
                    IrValue.Register("r4"), IrValue.Register("r5"), IrValue.Imm(0)
                }),
                new IrJump("merge")
            }),
            new IrBasicBlock("right", new IrInstruction[]
            {
                new IrCall("xer", "PPC_UpdateCarryAdd", new[]
                {
                    IrValue.Register("r6"), IrValue.Register("r7"), IrValue.Imm(0)
                }),
                new IrJump("merge")
            }),
            new IrBasicBlock("merge", new IrInstruction[]
            {
                new IrCall("xer", "PPC_UpdateCarrySub", new[]
                {
                    IrValue.Register("r8"), IrValue.Register("r9")
                }),
                new IrSetCrField(0, IrValue.Register("r8"), IrValue.Imm(0), false),
                new IrReturn(null)
            })
        });

        var code = Emit(function);

        Assert.Equal(0, CountOccurrences(code, "const uint64_t ppcCarryWide"));
        Assert.Contains(
            "xer = (xer & 0xDFFFFFFFu) | ((static_cast<uint32_t>(r8) >= static_cast<uint32_t>(r9) ? 1u : 0u) << 29);",
            code, StringComparison.Ordinal);
    }

    [Fact]
    public void LoopBackEdgeCompareFusesAndSinksCrMaterializationToExitEdge()
    {
        // Loop back-edge overwrites CR1 on the next iteration, while the fallthrough
        // returns without overwriting CR1. The branch should fuse directly and sink
        // SetCRResident onto the exit edge only.
        var function = new IrFunction("loop_exit_sink", "entry", new[]
        {
            new IrBasicBlock("entry", new IrInstruction[]
            {
                new IrAssign("r5", IrValue.Imm(1)),
                new IrJump("loop")
            }),
            new IrBasicBlock("loop", new IrInstruction[]
            {
                new IrBinary("r5", IrValue.Register("r5"), IrValue.Imm(1), "add"),
                new IrSetCrField(1, IrValue.Register("r5"), IrValue.Imm(64), false),
                new IrBranch("blt", "loop", "done", "cr1")
            }),
            new IrBasicBlock("done", new IrInstruction[]
            {
                new IrReturn(null)
            })
        });

        var code = Emit(function);

        Assert.Contains("if ((static_cast<int32_t>(r5) < static_cast<int32_t>(64))) {", code, StringComparison.Ordinal);
        Assert.Contains("} else {\r\n        SetCRResident(cr, xer, 1, static_cast<int32_t>(r5), static_cast<int32_t>(64));", code.Replace("\r\n", "\n").Replace("\n", "\r\n"), StringComparison.Ordinal);
        Assert.Equal(1, CountOccurrences(code, "SetCRResident("));
    }

    [Fact]
    public void CompareFusesAcrossCarryOnlyShiftRightHelper()
    {
        var function = new IrFunction("fuse_across_srawi", "entry", new[]
        {
            new IrBasicBlock("entry", new IrInstruction[]
            {
                new IrSetCrField(0, IrValue.Register("r28"), IrValue.Imm(0), false),
                new IrCall("xer", "PPC_UpdateCarryShiftRight", new[]
                {
                    IrValue.Register("r31"), IrValue.Imm(4)
                }),
                new IrBinary("r31", IrValue.Register("r31"), IrValue.Imm(4), "sar"),
                new IrBranch("beq", "taken", "fallthrough", "cr0")
            }),
            Cr0KillingExit("taken", "r4"),
            Cr0KillingExit("fallthrough", "r5")
        });

        var code = Emit(function);

        Assert.Contains("if ((static_cast<int32_t>(r28) == static_cast<int32_t>(0)))", code, StringComparison.Ordinal);
        Assert.Equal(2, CountOccurrences(code, "SetCRResident("));
    }

    [Fact]
    public void CompareDoesNotSinkAwayFromJumpTableDefaultDispatch()
    {
        // Every listed jump-table case overwrites cr0, but the emitted default:
        // arm leaves via InvokeIndirectJump, which observes all live guest flags.
        var function = new IrFunction("jump_table_default_preserves_cr", "entry", new[]
        {
            new IrBasicBlock("entry", new IrInstruction[]
            {
                new IrSetCrField(0, IrValue.Register("r3"), IrValue.Imm(0), false),
                new IrBranch("beq", "table", "exit", "cr0")
            }),
            new IrBasicBlock("table", new IrInstruction[]
            {
                new IrJumpTable("r4", new[]
                {
                    new IrJumpTableCase(0x80001000u, "case0"),
                    new IrJumpTableCase(0x80001010u, "case1")
                })
            }),
            Cr0KillingExit("case0", "r5"),
            Cr0KillingExit("case1", "r6"),
            new IrBasicBlock("exit", new IrInstruction[]
            {
                new IrReturn(null)
            })
        });

        var code = Emit(function);

        var taken = code.IndexOf("SetCRResident(cr, xer, 0, 2u);", StringComparison.Ordinal);
        var dispatch = code.IndexOf("InvokeIndirectJump(", StringComparison.Ordinal);
        Assert.True(taken >= 0 && dispatch > taken, code);
        Assert.Contains("SetCRResident(cr, xer, 0, static_cast<int32_t>(r3) < static_cast<int32_t>(0) ? 8u : 4u);", code);
    }

    [Fact]
    public void ComparesWithoutSummaryOverflowNeedNoXer()
    {
        // cr0 is live on both edges of the first compare, so its fused branch packs the field
        var function = new IrFunction("compare_without_so", "entry", new[]
        {
            new IrBasicBlock("entry", new IrInstruction[]
            {
                new IrSetCrField(0, IrValue.Register("r3"), IrValue.Imm(0), false),
                new IrBranch("beq", "taken", "fallthrough", "cr0")
            }),
            new IrBasicBlock("taken", new IrInstruction[] { new IrReturn(null) }),
            new IrBasicBlock("fallthrough", new IrInstruction[]
            {
                new IrSetCrField(1, IrValue.Register("r4"), IrValue.Register("r5"), true),
                new IrReturn(null)
            })
        });
        Assert.Contains("ctx->xer", Emit(function), StringComparison.Ordinal);

        var code = Emit(SummaryOverflowInvariant.Apply(function));

        Assert.DoesNotContain("ctx->xer", code, StringComparison.Ordinal);
        Assert.Contains("SetCRResident(cr, 0u, 0, 2u);", code, StringComparison.Ordinal);
        Assert.Contains("SetCRResident(cr, 0u, 1, static_cast<uint32_t>(r4), static_cast<uint32_t>(r5));", code, StringComparison.Ordinal);
    }

    [Fact]
    public void CarryStillUsesXerWithoutSummaryOverflow()
    {
        var function = new IrFunction("carry_without_so", "entry", new[]
        {
            new IrBasicBlock("entry", new IrInstruction[]
            {
                new IrCall("xer", "PPC_UpdateCarryAdd", new[] { IrValue.Register("r3"), IrValue.Imm(1), IrValue.Imm(0) }),
                new IrSetCrField(0, IrValue.Register("r3"), IrValue.Imm(0), false),
                new IrReturn(null)
            })
        });

        var code = Emit(SummaryOverflowInvariant.Apply(function));

        Assert.Contains("xer = ctx->xer;", code, StringComparison.Ordinal);
        Assert.Contains("ctx->xer = xer;", code, StringComparison.Ordinal);
        Assert.Contains("SetCRResident(cr, 0u, 0,", code, StringComparison.Ordinal);
    }

    [Fact]
    public void DcbzLowersInlineToFlatZero32()
    {
        var function = new IrFunction("dcbz_inline", "entry", new[]
        {
            new IrBasicBlock("entry", new IrInstruction[]
            {
                new IrCall(string.Empty, "memset_zero_32", new[] { IrValue.Register("r4") }),
                new IrReturn(null)
            })
        });

        var code = Emit(function);

        Assert.Contains("MemoryInline::FlatZero32(static_cast<uint32_t>(r4));", code, StringComparison.Ordinal);
        Assert.DoesNotContain("memset_zero_32(", code, StringComparison.Ordinal);
    }

    private static int CountOccurrences(string text, string value)
    {
        var count = 0;
        var index = text.IndexOf(value, StringComparison.Ordinal);
        while (index >= 0)
        {
            ++count;
            index = text.IndexOf(value, index + value.Length, StringComparison.Ordinal);
        }

        return count;
    }
}
