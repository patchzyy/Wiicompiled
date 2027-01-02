using Translator.Core.Analysis.Ssa;
using Translator.Core.Analysis.Representation;
using Translator.Core.CodeGen;
using Translator.Core.Ir;
using Translator.Core.Representation;

namespace Translator.Tests;

public sealed class PairedFlowCodeGenTests
{
    [Fact]
    public void LiveVoidTemporaryCannotBecomeACxxLocal()
    {
        var function = new IrFunction("void_local", "entry", [Block("entry",
            new IrAssign("temporary", IrValue.Register("r3")),
            new IrAssign("r4", IrValue.Register("temporary")),
            new IrReturn(null))]);
        var types = new RepresentationEnvironment(new Dictionary<string, ValueRepresentation>
        {
            ["temporary"] = ValueRepresentation.Void
        });
        var error = Assert.Throws<InvalidOperationException>(() => new CxxLinearCodeGenerator().Emit(
            0x80006000, new SsaTransformer().Convert(function),
            new FunctionAbiClassification(function.Name, ValueRepresentation.Void), types));
        Assert.Contains("void local temporary", error.Message);
    }

    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public void PairedJoinOnlyUnpacksThePredecessorThatNeedsIt(bool bothPaired)
    {
        IrInstruction pair = new IrCall("f5", "PPC_PsMul", [IrValue.Register("f1"), IrValue.Register("f2")]);
        var code = Emit(
            Block("entry", new IrBranch("beq", "left", "right")),
            Block("left", pair, new IrJump("join")),
            Block("right", bothPaired
                ? new IrCall("f5", "PPC_PsAdd", [IrValue.Register("f1"), IrValue.Register("f2")])
                : new IrAssign("f5", IrValue.Register("f3")), new IrJump("join")),
            Block("join", new IrCall("f6", "PPC_PsNeg", [IrValue.Register("f5")]), new IrReturn(null)));

        Assert.DoesNotContain("f5.d = PPC_PsFromScalarInline(f5.d);", code);
        const string unpack = "f5.d = PPC_PsToScalarInline(f5.d);";
        Assert.Equal(bothPaired ? 0 : 1, code.Split(unpack).Length - 1);
    }

    [Fact]
    public void MixedScalarAndPairedPredecessorsNormalizeLiveFprOnTheEdge()
    {
        var function = new IrFunction(
            "mixed_ps_merge",
            "entry",
            new[]
            {
                new IrBasicBlock("entry", new IrInstruction[]
                {
                    new IrBranch("beq", "paired", "scalar")
                }),
                new IrBasicBlock("paired", new IrInstruction[]
                {
                    new IrCall("f5", "PPC_PsMul", new[]
                    {
                        IrValue.Register("f1"), IrValue.Register("f2")
                    }),
                    new IrJump("merge")
                }),
                new IrBasicBlock("scalar", new IrInstruction[]
                {
                    new IrAssign("f5", IrValue.Register("f3")),
                    new IrJump("merge")
                }),
                new IrBasicBlock("merge", new IrInstruction[]
                {
                    new IrCall("f6", "PPC_PsNeg", new[] { IrValue.Register("f5") }),
                    new IrReturn(null)
                })
            });
        var types = new RepresentationEnvironment(new Dictionary<string, ValueRepresentation>
        {
            ["f1"] = ValueRepresentation.Float64,
            ["f2"] = ValueRepresentation.Float64,
            ["f3"] = ValueRepresentation.Float64,
            ["f5"] = ValueRepresentation.Float64,
            ["f6"] = ValueRepresentation.Float64,
            ["cr0"] = ValueRepresentation.UInt32
        });
        var signature = new FunctionAbiClassification("mixed_ps_merge", ValueRepresentation.Void);

        var code = new CxxLinearCodeGenerator().Emit(
            0x80006000, new SsaTransformer().Convert(function), signature, types);

        Assert.Contains(
            "f5.d = PPC_PsToScalarInline(f5.d);",
            code,
            StringComparison.Ordinal);
        Assert.Contains(
            "PPC_PsNegInline(PpcPackPairedInline(PpcNarrowPairedOperandInline(f5.d), fpr_ps1_5))",
            code,
            StringComparison.Ordinal);
    }

    [Fact]
    public void FloatingCrCompareExtractsPs0FromPairedOperands()
    {
        var function = new IrFunction("paired_fcmp", "entry", new[]
        {
            new IrBasicBlock("entry", new IrInstruction[]
            {
                new IrCall("f2", "PPC_PsMul", new[] { IrValue.Register("f3"), IrValue.Register("f4") }),
                new IrCall("f5", "PPC_PsAdd", new[] { IrValue.Register("f6"), IrValue.Register("f7") }),
                new IrSetCrField(0, IrValue.Register("f2"), IrValue.Register("f5"), false),
                new IrReturn(null)
            })
        });
        var types = new RepresentationEnvironment(Enumerable.Range(0, 8)
            .ToDictionary(index => $"f{index}", _ => (ValueRepresentation)ValueRepresentation.Float64));
        var signature = new FunctionAbiClassification("paired_fcmp", ValueRepresentation.Void);

        var code = new CxxLinearCodeGenerator().Emit(
            0x80006004, new SsaTransformer().Convert(function), signature, types);

        Assert.Contains(
            "SetCRFloatResident(cr, 0, PPC_PsToScalarInline(f2.d), PPC_PsToScalarInline(f5.d));",
            code, StringComparison.Ordinal);
    }

    [Fact]
    public void FloatingCrCompareLeavesScalarOperandsUnchanged()
    {
        var function = new IrFunction("scalar_fcmp", "entry", new[]
        {
            new IrBasicBlock("entry", new IrInstruction[]
            {
                new IrSetCrField(3, IrValue.Register("f1"), IrValue.Register("f2"), false),
                new IrReturn(null)
            })
        });
        var types = new RepresentationEnvironment(new Dictionary<string, ValueRepresentation>
        {
            ["f1"] = ValueRepresentation.Float64,
            ["f2"] = ValueRepresentation.Float64
        });
        var signature = new FunctionAbiClassification("scalar_fcmp", ValueRepresentation.Void);

        var code = new CxxLinearCodeGenerator().Emit(
            0x80006004, new SsaTransformer().Convert(function), signature, types);

        Assert.Contains("SetCRFloatResident(cr, 3, f1.d, f2.d);", code, StringComparison.Ordinal);
    }

    private const string UnpackF1 = "f1.d = PPC_PsToScalarInline(f1.d);";

    [Fact]
    public void PairedReturnIsUnpackedAfterLaterStores()
    {
        var code = Emit(Block("entry",
            new IrCall("f1", "PPC_PsMul", [IrValue.Register("f2"), IrValue.Register("f3")]),
            new IrStore(new IrAddress("r3", 0), IrValue.Register("r4"), 4),
            new IrReturn(null)));

        var unpack = code.IndexOf(UnpackF1, StringComparison.Ordinal);
        Assert.True(unpack > code.IndexOf("PPC_PsMul", StringComparison.Ordinal), code);
        Assert.True(unpack < code.IndexOf("ctx->fpr[1] = f1", unpack, StringComparison.Ordinal), code);
        Assert.Equal(unpack, code.LastIndexOf(UnpackF1, StringComparison.Ordinal));
    }

    [Fact]
    public void EveryReturnPathHandsBackAScalar()
    {
        var code = Emit(
            Block("entry", new IrBranch("beq", "paired", "scalar")),
            Block("paired",
                new IrCall("f1", "PPC_PsMul", [IrValue.Register("f2"), IrValue.Register("f3")]),
                new IrJump("exit")),
            Block("scalar", new IrAssign("f1", IrValue.Register("f4")), new IrJump("exit")),
            Block("exit", new IrReturn(null)));

        // only the paired path converts, on its way to the shared return
        var unpack = code.IndexOf(UnpackF1, StringComparison.Ordinal);
        Assert.True(unpack > code.IndexOf("PPC_PsMul", StringComparison.Ordinal), code);
        Assert.Equal(unpack, code.LastIndexOf(UnpackF1, StringComparison.Ordinal));
    }

    [Fact]
    public void ScalarReturnIsLeftAlone()
    {
        var code = Emit(Block("entry", new IrAssign("f1", IrValue.Register("f4")), new IrReturn(null)));

        Assert.DoesNotContain("PPC_PsToScalarInline", code, StringComparison.Ordinal);
    }

    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public void UnknownCalleesGetScalarArguments(bool jump)
    {
        IrInstruction pair = new IrCall("f2", "PPC_PsMul", [IrValue.Register("f3"), IrValue.Register("f4")]);
        var code = jump
            ? Emit(Block("entry", pair, new IrIndirectJump(IrValue.Register("ctr"))))
            : Emit(Block("entry", pair,
                new IrIndirectCall(string.Empty, IrValue.Register("ctr"), [IrValue.Register("f2")]),
                new IrReturn(null)));

        var unpack = code.IndexOf("ctx->fpr[2].d = PPC_PsToScalarInline(ctx->fpr[2].d);", StringComparison.Ordinal);
        Assert.True(unpack > code.IndexOf("PPC_PsMul", StringComparison.Ordinal), code);
        Assert.True(unpack < code.IndexOf(jump ? "InvokeIndirectJump(" : "InvokeIndirectCpu(", StringComparison.Ordinal), code);
    }

    [Fact]
    public void GuessedJumpTableUnpacksRegistersOnEveryWayIn()
    {
        var code = Emit(
            Block("entry", new IrBranch("beq", "paired", "scalar")),
            Block("paired",
                new IrCall("f31", "PPC_PsMul", [IrValue.Register("f2"), IrValue.Register("f3")]),
                new IrJump("table")),
            Block("scalar", new IrAssign("f31", IrValue.Register("f4")), new IrJump("table")),
            Block("table", new IrJumpTable("ctr", [new IrJumpTableCase(0x80006020, "exit")], BoundIsGuessed: true)),
            Block("exit", new IrReturn(null)));

        Assert.Contains("f31.d = PPC_PsToScalarInline(f31.d);", code, StringComparison.Ordinal);
    }

    private static IrBasicBlock Block(string label, params IrInstruction[] instructions) => new(label, instructions);

    private static string Emit(params IrBasicBlock[] blocks)
    {
        var types = Enumerable.Range(0, 32)
            .SelectMany(static i => new[] { ($"f{i}", (ValueRepresentation)ValueRepresentation.Float64), ($"r{i}", ValueRepresentation.UInt32) })
            .Append(("ctr", ValueRepresentation.UInt32))
            .Append(("cr0", ValueRepresentation.UInt32))
            .ToDictionary(static pair => pair.Item1, static pair => pair.Item2);
        return new CxxLinearCodeGenerator().Emit(
            0x80006010, new SsaTransformer().Convert(new IrFunction("paired_exit", "entry", blocks)),
            new FunctionAbiClassification("paired_exit", ValueRepresentation.Void), new RepresentationEnvironment(types));
    }

    [Fact]
    public void ExternalEntryFprsStayScalarAcrossBackedge()
    {
        var function = new IrFunction(
            "entry_backedge_ps_state",
            "entry",
            new[]
            {
                new IrBasicBlock("entry", new IrInstruction[]
                {
                    new IrCall(string.Empty, "PPC_Fcmp", new[] { IrValue.Imm(0), IrValue.Register("f31"), IrValue.Register("f1") }),
                    new IrBranch("beq", "loop", "exit")
                }),
                new IrBasicBlock("loop", new IrInstruction[]
                {
                    new IrCall("f31", "PPC_PsMul", new[] { IrValue.Register("f2"), IrValue.Register("f3") }),
                    new IrJump("entry")
                }),
                new IrBasicBlock("exit", new IrInstruction[] { new IrReturn(null) })
            });

        var types = new RepresentationEnvironment(new Dictionary<string, ValueRepresentation>
        {
            ["f1"] = ValueRepresentation.Float64,
            ["f2"] = ValueRepresentation.Float64,
            ["f3"] = ValueRepresentation.Float64,
            ["f31"] = ValueRepresentation.Float64,
            ["cr0"] = ValueRepresentation.UInt32
        });
        var signature = new FunctionAbiClassification("entry_backedge_ps_state", ValueRepresentation.Void);

        var ssa = new SsaTransformer().Convert(function);
        var code = new CxxLinearCodeGenerator().Emit(0x80006008, ssa, signature, types);

        // A raw "PPC_Fcmp" IrCall isn't normal decoder output, but residency treats it as a
        // safety-net form of fcmpo/fcmpu and fuses it into the resident CR write like IrSetCrField,
        // using the operands directly instead of PPC_PsToScalarInline (CxxLinearCodeGenerator.Inlines.cs "PPC_FCMP").
        Assert.Contains("SetCRFloatResident(cr, 0, f31.d, f1.d);", code, StringComparison.Ordinal);
        Assert.DoesNotContain("SetCRFloatResident(cr, 0, PPC_PsToScalarInline(f31.d)", code, StringComparison.Ordinal);
    }

    [Fact]
    public void ResolvedScalarLoadEndsPairedStateAcrossEdge()
    {
        var function = new IrFunction("resolved_load_clears_paired", "entry", new[]
        {
            new IrBasicBlock("entry", new IrInstruction[]
            {
                new IrCall("f5", "PPC_PsMul", new[] { IrValue.Register("f1"), IrValue.Register("f2") }),
                new IrResolveGuestMemoryRange("range", IrValue.Register("r3"), 0, 8, true, false),
                new IrResolvedLoad("f5", "range", new IrAddress("r3", 0), 0, 8),
                new IrJump("next")
            }),
            new IrBasicBlock("next", new IrInstruction[]
            {
                new IrSetCrField(0, IrValue.Register("f5"), IrValue.Register("f1"), false),
                new IrReturn(null)
            })
        });
        var types = new RepresentationEnvironment(new Dictionary<string, ValueRepresentation>
        {
            ["f1"] = ValueRepresentation.Float64,
            ["f2"] = ValueRepresentation.Float64,
            ["f5"] = ValueRepresentation.Float64,
            ["r3"] = ValueRepresentation.UInt32
        });
        var signature = new FunctionAbiClassification("resolved_load_clears_paired", ValueRepresentation.Void);

        var code = new CxxLinearCodeGenerator().Emit(
            0x80006008, new SsaTransformer().Convert(function), signature, types);

        Assert.Contains("SetCRFloatResident(cr, 0, f5.d, f1.d);", code, StringComparison.Ordinal);
        Assert.DoesNotContain("PPC_PsToScalarInline(f5.d)", code, StringComparison.Ordinal);
    }

    [Fact]
    public void ResolvedPsqLoadStaysPairedAcrossEdge()
    {
        var function = new IrFunction("resolved_psq_load_paired", "entry", new[]
        {
            new IrBasicBlock("entry", new IrInstruction[]
            {
                new IrResolveGuestMemoryRange("range", IrValue.Register("r3"), 0, 8, true, false),
                new IrResolvedPsqLoad("f5", "range", IrValue.Register("r3"), 0, 0, 0, 0u),
                new IrJump("next")
            }),
            new IrBasicBlock("next", new IrInstruction[]
            {
                new IrSetCrField(0, IrValue.Register("f5"), IrValue.Register("f1"), false),
                new IrReturn(null)
            })
        });
        var types = new RepresentationEnvironment(new Dictionary<string, ValueRepresentation>
        {
            ["f1"] = ValueRepresentation.Float64,
            ["f5"] = ValueRepresentation.Float64,
            ["r3"] = ValueRepresentation.UInt32
        });
        var signature = new FunctionAbiClassification("resolved_psq_load_paired", ValueRepresentation.Void);

        var code = new CxxLinearCodeGenerator().Emit(
            0x8000600C, new SsaTransformer().Convert(function), signature, types);

        Assert.Contains("SetCRFloatResident(cr, 0, PPC_PsToScalarInline(f5.d), f1.d);", code, StringComparison.Ordinal);
    }
}
