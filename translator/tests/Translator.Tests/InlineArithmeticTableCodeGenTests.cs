using System;
using System.Collections.Generic;
using Translator.Core.Analysis.Representation;
using Translator.Core.Analysis.Ssa;
using Translator.Core.CodeGen;
using Translator.Core.Ir;
using Translator.Core.Representation;
using Xunit;

namespace Translator.Tests;

/// <summary>
/// Coverage for the descriptor-driven arithmetic inline emitters, going through the public
/// C++ generator (not the private emitter directly) so lookup and output are tested together.
/// </summary>
public sealed class InlineArithmeticTableCodeGenTests
{
    [Fact]
    public void PairedArithmeticTargetsUseTheirInlineHelper()
    {
        string[] operations =
        [
            "Merge00", "Merge01", "Merge10", "Merge11", "Add", "AddNoNi", "Sub", "SubNoNi", "Div",
            "Mul", "MulNoNi", "Muls0", "Muls1", "Neg", "Abs", "Sum0", "Sum1", "Madd", "MaddNoNi", "Madds0", "Madds1",
            "Msub", "MsubNoNi", "Nmadd", "Nmsub", "NmsubNoNi"
        ];
        foreach (var operation in operations)
        {
            var code = EmitCall($"PPC_Ps{operation}", IrValue.Register("f1"), IrValue.Register("f2"), IrValue.Register("f3"));
            Assert.Contains($"PPC_Ps{operation}Inline(", code, StringComparison.Ordinal);
        }
    }

    [Theory]
    [InlineData("PPC_Fadds", "PpcRoundedFaddInline")]
    [InlineData("PPC_FaddsNoNi", "static_cast<float>")]
    [InlineData("PPC_Fsubs", "PpcRoundedFsubInline")]
    [InlineData("PPC_FsubsNoNi", "static_cast<float>")]
    [InlineData("PPC_Fmuls", "PpcFmulsInline")]
    [InlineData("PPC_FmulsNoNi", "PpcFmulsNoNiInline")]
    [InlineData("PPC_Fdivs", "PpcRoundedFdivInline")]
    [InlineData("PPC_FdivsNoNi", "static_cast<float>")]
    [InlineData("PPC_Fsqrt", "std::sqrt")]
    [InlineData("PPC_Fmadd", "PpcFmaddInline")]
    [InlineData("PPC_Fmsub", "PpcFmsubInline")]
    [InlineData("PPC_Fnmadd", "PpcFnmaddInline")]
    [InlineData("PPC_Fnmsub", "PpcFnmsubInline")]
    public void ScalarArithmeticTargetsUseExpectedInlineHelper(string target, string expected)
    {
        var code = EmitCall(target, IrValue.Register("f1"), IrValue.Register("f2"), IrValue.Register("f3"));

        Assert.Contains(expected, code, StringComparison.Ordinal);
    }

    [Theory]
    [InlineData("nand", "~(r3 & r4)")]
    [InlineData("eqv", "~(r3 ^ r4)")]
    [InlineData("sext16", "static_cast<int32_t>(static_cast<int16_t>(r3))")]
    [InlineData("div", "PPC_Divw(static_cast<int32_t>(r3), static_cast<int32_t>(r4))")]
    [InlineData("ppc_slw", "PPC_Slw(static_cast<uint32_t>(r3), static_cast<uint32_t>(r4))")]
    [InlineData("ppc_srw", "PPC_Srw(static_cast<uint32_t>(r3), static_cast<uint32_t>(r4))")]
    [InlineData("ppc_sraw", "PPC_Sraw(static_cast<uint32_t>(r3), static_cast<uint32_t>(r4))")]
    public void IntegerOperatorsKeepOperandOrderAndWidth(string op, string expected)
    {
        var code = Emit(new IrBinary("r5", IrValue.Register("r3"), IrValue.Register("r4"), op));

        Assert.Contains(expected, code, StringComparison.Ordinal);
    }

    [Fact]
    public void CountLeadingZerosUsesTheInlineHelper()
    {
        var code = Emit(new IrCall("r5", "PPC_Cntlzw", [IrValue.Register("r3")]));

        Assert.Contains("r5 = PPC_CntlzwInline(static_cast<uint32_t>(r3));", code, StringComparison.Ordinal);
    }

    [Fact]
    public void PairedTablePreservesOperandOrderAndNoNiPacking()
    {
        var code = EmitCall("PPC_PsMaddNoNi", IrValue.Imm(1), IrValue.Imm(2), IrValue.Imm(3));

        Assert.Contains(
            "PPC_PsMaddNoNiInline(PPC_PsFromScalarNoNiInline(1), PPC_PsFromScalarNoNiInline(2), PPC_PsFromScalarNoNiInline(3))",
            code,
            StringComparison.Ordinal);
    }

    [Fact]
    public void ScalarTablePreservesFmaOperandOrder()
    {
        var code = EmitCall("PPC_Fmsub", IrValue.Imm(1), IrValue.Imm(2), IrValue.Imm(3));

        Assert.Contains("PpcFmsubInline(1, 2, 3)", code, StringComparison.Ordinal);
    }

    private static string EmitCall(string target, params IrValue[] arguments) => Emit(new IrCall("f0", target, arguments));

    private static string Emit(IrInstruction instruction)
    {
        var function = new IrFunction("inline_table_probe", "entry",
            [new IrBasicBlock("entry", [instruction, new IrReturn(null)])]);

        return new CxxLinearCodeGenerator().Emit(
            0x80040000,
            new SsaTransformer().Convert(function),
            new FunctionAbiClassification(function.Name, ValueRepresentation.Void),
            new RepresentationEnvironment());
    }
}
