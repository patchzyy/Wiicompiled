using Translator.Core.Analysis;
using Translator.Core.Analysis.Representation;
using Translator.Core.Analysis.Ssa;
using Translator.Core.CodeGen;
using Translator.Core.Ir;
using Translator.Core.Representation;

namespace Translator.Tests;

public sealed class LocalCodeGenOptimizationTests
{
    [Fact]
    public void DeadPureLocalAssignmentsAreRemovedButMemoryReadsRemainObservable()
    {
        var code = Emit(
            new IrAssign("dead0", IrValue.Imm(7)),
            new IrBinary("dead1", IrValue.Register("dead0"), IrValue.Imm(5), "add"),
            new IrLoad("dead_load", new IrAddress("r3", 0), 4));

        Assert.DoesNotContain("dead0", code, StringComparison.Ordinal);
        Assert.DoesNotContain("dead1", code, StringComparison.Ordinal);
        Assert.Contains("MemoryInline::FlatRead32(r3)", code, StringComparison.Ordinal);
    }

    [Fact]
    public void PairedStackRestoreIsKeptWhenConsumedBeforeScalarRestore()
    {
        var code = Emit(
            new IrBinary("tmp_psq_load", IrValue.Register("r1"), IrValue.Imm(120), "add"),
            new IrCall("f31", "PPC_PsqL", [IrValue.Register("tmp_psq_load"), IrValue.Imm(0), IrValue.Imm(0)]),
            new IrStore(new IrAddress("r1", 40), IrValue.Register("f31"), 8),
            new IrLoad("f31", new IrAddress("r1", 112), 8));

        Assert.Contains("PPC_PsqLStackInline<0u, 0u>", code, StringComparison.Ordinal);
        Assert.Contains("MemoryInline::FlatWriteRamFloat64D<40>(r1, PPC_PsToScalarInline(f31.d))", code, StringComparison.Ordinal);
    }

    private static string Emit(params IrInstruction[] instructions)
    {
        var function = new IrFunction("local_probe", "entry",
            [new IrBasicBlock("entry", [.. instructions, new IrReturn(null)])]);
        return new CxxLinearCodeGenerator().Emit(
            0x80008010, new SsaTransformer().Convert(function),
            new FunctionAbiClassification(function.Name, ValueRepresentation.Void), new RepresentationEnvironment());
    }
}
