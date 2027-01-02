using System;
using System.Reflection;
using System.Collections.Generic;
using System.Text;
using Translator.Core.Analysis;
using Translator.Core.Analysis.Representation;
using Translator.Core.CodeGen;
using Translator.Core.Ir;
using Translator.Core.Representation;
using Xunit;

namespace Translator.Tests;

public class CodeGenExpressionCoverageTests
{
    private static readonly Type GeneratorType = typeof(CxxLinearCodeGenerator);

    internal static T InvokePrivate<T>(string name, params object?[] args)
    {
        var method = GeneratorType.GetMethod(name, BindingFlags.NonPublic | BindingFlags.Static);
        Assert.NotNull(method);
        return (T)method!.Invoke(null, args)!;
    }

    private static string FormatBinary(IrBinary binary, RepresentationEnvironment types)
    {
        var left = InvokePrivate<string>("ToExpression", binary.Left, types);
        var right = InvokePrivate<string>("ToExpression", binary.Right, types);
        return InvokePrivate<string>("BinaryExpressionWithOperands", binary, left, right);
    }

    [Fact]
    public void BinaryExpression_FormatsRareOperations()
    {
        var types = new RepresentationEnvironment();
        Assert.Equal("(ctx->gpr[3] >> ctx->gpr[4])",
            FormatBinary(new IrBinary("r5", IrValue.Register("r3"), IrValue.Register("r4"), "shr"), types));
        Assert.Equal("static_cast<double>(static_cast<float>(ctx->fpr[4].d))",
            FormatBinary(new IrBinary("f5", IrValue.Register("f4"), IrValue.Imm(0), "frsp_noni"), types));

        Assert.Equal(
            "(static_cast<int32_t>(ctx->gpr[3]))",
            FormatBinary(new IrBinary("r4", IrValue.Register("r3"), IrValue.Imm(12), "sext"), types));
        Assert.Equal(
            "~(ctx->gpr[3] & ctx->gpr[4])",
            FormatBinary(new IrBinary("r5", IrValue.Register("r3"), IrValue.Register("r4"), "nand"), types));
        Assert.Equal(
            "~(ctx->gpr[3] ^ ctx->gpr[4])",
            FormatBinary(new IrBinary("r5", IrValue.Register("r3"), IrValue.Register("r4"), "eqv"), types));
        Assert.Equal(
            "std::sqrt(ctx->fpr[1].d)",
            FormatBinary(new IrBinary("f2", IrValue.Register("f1"), IrValue.Register("f3"), "fsqrt"), types));
        Assert.Equal(
            "(ctx->fpr[1].d - ctx->fpr[2].d)",
            FormatBinary(new IrBinary("f3", IrValue.Register("f1"), IrValue.Register("f2"), "fcmp"), types));
        Assert.Equal(
            "PPC_Divw(static_cast<int32_t>(ctx->gpr[7]), static_cast<int32_t>(ctx->gpr[8]))",
            FormatBinary(new IrBinary("r9", IrValue.Register("r7"), IrValue.Register("r8"), "div"), types));
        Assert.Equal(
            "(static_cast<int32_t>(static_cast<int16_t>(ctx->gpr[9])))",
            FormatBinary(new IrBinary("r10", IrValue.Register("r9"), IrValue.Imm(0), "sext16"), types));
        Assert.Equal(
            "(CompareUnsigned(static_cast<uint32_t>(ctx->gpr[11]), static_cast<uint32_t>(ctx->gpr[12])))",
            FormatBinary(new IrBinary("r13", IrValue.Register("r11"), IrValue.Register("r12"), "sub_u"), types));
        Assert.Equal(
            "PPC_Fctiwz(ctx->fpr[4].d)",
            FormatBinary(new IrBinary("f5", IrValue.Register("f4"), IrValue.Imm(0), "fctiwz"), types));
        Assert.Equal(
            "PPC_Fctiw(ctx->fpr[4].d)",
            FormatBinary(new IrBinary("f5", IrValue.Register("f4"), IrValue.Imm(0), "fctiw"), types));
        Assert.Equal(
            "PPC_Slw(static_cast<uint32_t>(ctx->gpr[3]), static_cast<uint32_t>(ctx->gpr[4]))",
            FormatBinary(new IrBinary("r5", IrValue.Register("r3"), IrValue.Register("r4"), "ppc_slw"), types));
        Assert.Equal(
            "PPC_Srw(static_cast<uint32_t>(ctx->gpr[3]), static_cast<uint32_t>(ctx->gpr[4]))",
            FormatBinary(new IrBinary("r5", IrValue.Register("r3"), IrValue.Register("r4"), "ppc_srw"), types));
        Assert.Equal(
            "PPC_Sraw(static_cast<uint32_t>(ctx->gpr[3]), static_cast<uint32_t>(ctx->gpr[4]))",
            FormatBinary(new IrBinary("r5", IrValue.Register("r3"), IrValue.Register("r4"), "ppc_sraw"), types));
    }

    [Fact]
    public void ExpressionFallback_PreservesNamedTemporariesAndDefaultsMissingValuesToZero()
    {
        var types = new RepresentationEnvironment();
        Assert.Equal("temporary_2", InvokePrivate<string>("ToExpression", IrValue.Register("temporary_2"), types));
        Assert.Equal("0", InvokePrivate<string>("ToExpression", new IrValue("register"), types));
        Assert.Equal("0", InvokePrivate<string>("ToExpression", new IrValue("undefined", "r3"), types));
        Assert.Equal("0", InvokePrivate<string>("ToExpression", new IrValue("const"), types));
    }

    [Fact]
    public void RegisterNames_PreserveCachedAndFallbackSpellings()
    {
        foreach (var index in new[] { -1, 0, 9, 10, 31, 32, 99 })
        {
            var number = index.ToString(System.Globalization.CultureInfo.InvariantCulture);
            Assert.Equal("r" + number, InvokePrivate<string>("GprRegisterName", index));
            Assert.Equal("f" + number, InvokePrivate<string>("FprRegisterName", index));
            Assert.Equal($"f{number}.d", InvokePrivate<string>("FprScalarLocalName", index));
            Assert.Equal($"ctx->gpr[{number}]", InvokePrivate<string>("CtxGprName", index));
            Assert.Equal($"ctx->fpr[{number}].d", InvokePrivate<string>("CtxFprScalarName", index));
        }
    }

    [Theory]
    [InlineData("gqr0", "ctx->gqr[0]", "ctx->gqr[0]")]
    [InlineData("GQR7_3", "ctx->gqr[7]", "ctx->gqr[7]")]
    [InlineData("gqr8_2", "0", "gqr8_2")]
    [InlineData("gqr-1", "0", "gqr-1")]
    [InlineData("gqrBad", "0", "gqrBad")]
    public void GqrExpressions_KeepOriginalNameOnlyOnInvalidWrites(string name, string read, string write)
    {
        var types = new RepresentationEnvironment();
        Assert.Equal(read, InvokePrivate<string>("RegisterToCtxRead", name, types));
        Assert.Equal(write, InvokePrivate<string>("RegisterToCtxWrite", name, types));
    }

    [Fact]
    public void RegisterHelpers_MapSpecialRegistersAndConditions()
    {
        var types = new RepresentationEnvironment();

        Assert.Equal("ctx->cr", InvokePrivate<string>("RegisterToCtxRead", "cr", types));
        Assert.Equal("ctx->xer", InvokePrivate<string>("RegisterToCtxRead", "xer", types));
        Assert.Equal("0", InvokePrivate<string>("RegisterToCtxRead", "unknown", types));
        Assert.Equal("((ctx->cr >> 0) & 0xF)", InvokePrivate<string>("RegisterToCtxRead", "cr7", types));
        Assert.Equal("ctx->srr0", InvokePrivate<string>("RegisterToCtxRead", "srr0", types));
        Assert.Equal("ctx->srr1", InvokePrivate<string>("RegisterToCtxRead", "srr1", types));
        Assert.Equal("ctx->hid0", InvokePrivate<string>("RegisterToCtxRead", "hid0", types));
        Assert.Equal("ctx->hid1", InvokePrivate<string>("RegisterToCtxRead", "hid1", types));
        Assert.Equal("ctx->hid2", InvokePrivate<string>("RegisterToCtxRead", "hid2", types));
        Assert.Equal("ctx->gqr[3]", InvokePrivate<string>("RegisterToCtxRead", "gqr3", types));
        Assert.Equal("0", InvokePrivate<string>("RegisterToCtxRead", "gqr9", types));

        Assert.Equal("ctx->cr", InvokePrivate<string>("RegisterToCtxWrite", "cr", types));
        Assert.Equal("ctx->ctr", InvokePrivate<string>("RegisterToCtxWrite", "ctr", types));
        Assert.Equal("ctx->srr0", InvokePrivate<string>("RegisterToCtxWrite", "srr0", types));
        Assert.Equal("ctx->srr1", InvokePrivate<string>("RegisterToCtxWrite", "srr1", types));
        Assert.Equal("cr6", InvokePrivate<string>("RegisterToCtxWrite", "cr6", types));
        Assert.Equal("ctx->hid2", InvokePrivate<string>("RegisterToCtxWrite", "hid2", types));
        Assert.Equal("ctx->gqr[5]", InvokePrivate<string>("RegisterToCtxWrite", "gqr5", types));
        Assert.Equal("gqr8", InvokePrivate<string>("RegisterToCtxWrite", "gqr8", types));

        Assert.Equal("0", InvokePrivate<string>("ToExpression", new IrValue("temporary"), types));
        Assert.Equal("tmp_local", InvokePrivate<string>("ToExpression", IrValue.Register("tmp_local"), types));

        Assert.Equal("(ctx->ctr != 0)", InvokePrivate<string>("ToCondition", "bdnz", "ctr", types));
        Assert.Equal("(ctx->ctr == 0)", InvokePrivate<string>("ToCondition", "bdz", "ctr", types));
        Assert.Equal("((ctx->cr & 0x00000001u) != 0)", InvokePrivate<string>("ToCondition", "bso", "cr7", types));
        Assert.Equal("((ctx->cr & 0x00000001u) == 0)", InvokePrivate<string>("ToCondition", "bns", "cr7", types));
        Assert.Equal("flag_local", InvokePrivate<string>("ToCondition", "custom", "flag_local", types));

        Assert.Equal("ctx->gpr[4]", InvokePrivate<string>("Address", new IrAddress("r4", 0), types));
        Assert.Equal("(ctx->gpr[4] + 16)", InvokePrivate<string>("Address", new IrAddress("r4", 16), types));
        Assert.Equal("r3", InvokePrivate<string>("BaseRegister", "r3_17"));
        Assert.Equal("tmp", InvokePrivate<string>("BaseRegister", "tmp_local"));

        Assert.Equal(8, InvokePrivate<int>("Bits", 1));
        Assert.Equal(16, InvokePrivate<int>("Bits", 2));
        Assert.Equal(64, InvokePrivate<int>("Bits", 8));
        Assert.Equal(32, InvokePrivate<int>("Bits", 4));
        Assert.Equal("Memory::Read64", InvokePrivate<string>("CheckedMmioLoadHelper", 8));
        Assert.Equal("_", InvokePrivate<string>("SanitizeIdentifier", " "));
        Assert.Equal("tmp = pair;", InvokePrivate<string>("PairedAssignment", "tmp", "pair", types));
    }

    [Theory]
    [InlineData("bne", "0x2", "==")]
    [InlineData("beq", "0x2", "!=")]
    [InlineData("bgt", "0x4", "!=")]
    [InlineData("blt", "0x8", "!=")]
    [InlineData("bge", "0x8", "==")]
    [InlineData("ble", "0x4", "==")]
    [InlineData("bso", "0x1", "!=")]
    [InlineData("bns", "0x1", "==")]
    public void BranchOnUnpackedFieldTestsTheCorrectBit(string branch, string mask, string comparison)
    {
        Assert.Equal($"((flag_local & {mask}) {comparison} 0)",
            InvokePrivate<string>("ToCondition", branch, "flag_local", new RepresentationEnvironment()));
    }

    [Fact]
    public void ExtendedMovesSplitTheLanesOfAPackedSource()
    {
        var types = new RepresentationEnvironment();
        var paired = new Dictionary<string, bool> { ["f1"] = true };
        var body = new StringBuilder();
        var source = IrValue.Register("f1");
        InvokePrivate<object?>("EmitExtendedMove", new IrAssign("f2", source), body, "", types, paired, 4u);
        Assert.Contains("ctx->fpr[2].d = PPC_PsToScalarInline(ctx->fpr[1].d);", body.ToString());
        Assert.False(paired["f2"]);
        InvokePrivate<object?>("EmitExtendedMove", new IrCall("f2", "PPC_PsMr", [source]), body, "", types, paired, 4u);
        Assert.Contains("PpcWidenLaneInline(PpcGetPs1Inline(ctx->fpr[1].d))", body.ToString());
    }

    [Theory]
    [InlineData("r1", "Stack")]
    [InlineData("r3", "")]
    public void GuardedPsqFallbackWithoutHoistingSelectsTheRightAddressSpace(string register, string suffix)
    {
        var address = IrValue.Register(register);
        var load = Inline(new IrCall("f2", "PPC_PsqLKnownGuarded_00050004", [address, IrValue.Imm(0), IrValue.Imm(2)]));
        var store = Inline(new IrCall("", "PPC_PsqStKnownGuarded_00050004",
            [address, IrValue.Register("f2"), IrValue.Imm(0), IrValue.Imm(2)]));
        Assert.Contains($"PPC_PsqLKnown{suffix}Inline<0u, 2u, 0x00050004u>", load);
        Assert.Contains($"PPC_PsqL{suffix}Inline<0u, 2u>", load);
        Assert.Contains($"PPC_PsqStKnown{suffix}ScalarInline<0u, 2u, 0x00050004u>", store);
        Assert.Contains($"PPC_PsqSt{suffix}Inline<0u, 2u>", store);
    }

    private static string Inline(IrCall call)
    {
        var body = new StringBuilder();
        Assert.True(InvokePrivate<bool>("TryEmitInlinePpc", call, body, "", new RepresentationEnvironment(),
            new Dictionary<string, bool>(), StackAddressFacts.Empty, null));
        return body.ToString();
    }

    [Fact]
    public void MissingInlineArgumentsDefaultToZero()
    {
        Assert.Contains("PpcCrSetBitResident(ctx->cr, static_cast<uint32_t>(3), static_cast<uint32_t>(0));",
            Inline(new IrCall("cr", "PPC_CrSetBit", [IrValue.Imm(3)])));
        Assert.Contains("ctx->fpr[2].d = 0;", Inline(new IrCall("f2", "PPC_PsToScalar", [])));
    }

    [Theory]
    [InlineData("Sub", "PpcSubPairInline(a, b)")]
    [InlineData("Div", "PpcDivPairInline(a, b)")]
    [InlineData("Neg", "PpcNegPairInline(a)")]
    [InlineData("Abs", "PpcAbsPairInline(a)")]
    [InlineData("Msub", "PpcFmsubPairInline(a, b, c)")]
    [InlineData("Nmadd", "PpcNegateNonNanLanesInline(PpcFmaddPairInline(a, b, c))")]
    [InlineData("Nmsub", "PpcNegateNonNanLanesInline(PpcFmsubPairInline(a, b, c))")]
    [InlineData("Muls0", "PpcMulPairInline(a, PpcBroadcastPs0Inline(b))")]
    [InlineData("Muls1", "PpcMulPairInline(a, PpcBroadcastPs1Inline(b))")]
    [InlineData("Madds0", "PpcFmaddBroadcastInline<0>(a, b, c)")]
    [InlineData("Merge01", "PpcMergePairInline<0, 1>(a, b)")]
    [InlineData("Merge10", "PpcMergePairInline<1, 0>(a, b)")]
    [InlineData("Sum0", "PpcSumPairInline<0>(a, b, c)")]
    [InlineData("Sum1", "PpcSumPairInline<1>(a, b, c)")]
    public void NativePairHelpersKeepOperandOrder(string op, string expected)
    {
        Assert.Equal(expected, InvokePrivate<string>("NativePairExpression", $"PPC_Ps{op}Inline", new[] { "a", "b", "c" }));
    }
}
