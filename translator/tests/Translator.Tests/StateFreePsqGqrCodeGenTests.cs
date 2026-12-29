using Translator.Core.Analysis.Representation;
using Translator.Core.Analysis.Ssa;
using Translator.Core.CodeGen;
using Translator.Core.Ir;
using Translator.Core.Representation;

namespace Translator.Tests;

public sealed class StateFreePsqGqrCodeGenTests
{
    public static IEnumerable<object[]> AccessCases()
    {
        for (uint w = 0; w < 2; ++w)
        for (uint i = 0; i < 8; ++i)
        foreach (var route in new[] { "generic", "stack", "resolved" })
        foreach (var update in new[] { false, true })
            yield return [w, i, route, update];
    }

    [Theory]
    [MemberData(nameof(AccessCases))]
    public void StateFreePsqLoadsAndStoresKeepTheirGqrAndTemplateArguments(
        uint w, uint i, string route, bool update)
    {
        var instructions = new List<IrInstruction>();
        if (route == "stack")
            instructions.Add(new IrBinary("r4", IrValue.Register("r1"), IrValue.Imm(32), "add"));
        if (route == "resolved")
        {
            instructions.Add(new IrResolveGuestMemoryRange("range", IrValue.Register("r4"), 0, 16, true, true));
            instructions.Add(new IrResolvedPsqLoad("f1", "range", IrValue.Register("r4"), 0, w, i, null));
        }
        else
            instructions.Add(new IrCall("f1", "PPC_PsqL", [IrValue.Register("r4"), IrValue.Imm(w), IrValue.Imm(i)]));
        if (update)
            instructions.Add(new IrBinary("r4", IrValue.Register("r4"), IrValue.Imm(8), "add"));
        if (route == "resolved")
            instructions.Add(new IrResolvedPsqStore("range", IrValue.Register("r4"), update ? 8 : 0,
                IrValue.Register("f1"), w, i, null));
        else
            instructions.Add(new IrCall(string.Empty, "PPC_PsqSt",
                [IrValue.Register("r4"), IrValue.Register("f1"), IrValue.Imm(w), IrValue.Imm(i)]));
        instructions.Add(new IrReturn(null));
        var function = new IrFunction("psq_gqr", "entry", [new IrBasicBlock("entry", instructions)]);

        var code = new CxxLinearCodeGenerator().Emit(0x80001000,
            new SsaTransformer().Convert(function),
            new FunctionAbiClassification(function.Name, ValueRepresentation.Void),
            new RepresentationEnvironment(),
            emitStateFreeLeafVariant: true,
            stateFreeCallSymbols: new Dictionary<uint, string> { [0x80001000] = "psq_gqr_native" });

        var start = code.IndexOf("psq_gqr_native(", StringComparison.Ordinal);
        Assert.True(start >= 0, code);
        var end = code.IndexOf("RECOMP_STATE_FREE_ABI", start, StringComparison.Ordinal);
        Assert.True(end > start, code);
        var variant = code[start..end];
        Assert.DoesNotContain("ctx", variant, StringComparison.Ordinal);
        Assert.Contains($"native_gqr{i}", variant, StringComparison.Ordinal);
        Assert.DoesNotContain("PpcPsqStoreSource", variant, StringComparison.Ordinal);
        if (route == "generic")
        {
            Assert.Contains($"PPC_PsqLStateInline<{w}u, {i}u, false>(native_gqr{i},", variant, StringComparison.Ordinal);
            Assert.Contains($"PPC_PsqStStateInline<{w}u, {i}u, false>(native_gqr{i},", variant, StringComparison.Ordinal);
            Assert.DoesNotContain("GqrInline<", variant, StringComparison.Ordinal);
            Assert.DoesNotContain("mkw_gqr", code, StringComparison.Ordinal);
            Assert.Contains($"PPC_PsqLInline<{w}u, {i}u>(ctx,", code, StringComparison.Ordinal);
        }
        else if (route == "stack")
        {
            Assert.Contains($"PPC_PsqLStateInline<{w}u, {i}u, true>(native_gqr{i},", variant, StringComparison.Ordinal);
            Assert.Contains($"PPC_PsqStStateInline<{w}u, {i}u, true>(native_gqr{i},", variant, StringComparison.Ordinal);
        }
        else
        {
            Assert.Contains($"PPC_PsqLResolvedStateInline<{w}u, {i}u>(native_gqr{i},", variant, StringComparison.Ordinal);
            Assert.Contains($"PPC_PsqStResolvedStateInline<{w}u, {i}u>(native_gqr{i},", variant, StringComparison.Ordinal);
        }
        if (update) Assert.Contains("+ 8", variant, StringComparison.Ordinal);
    }

    [Theory]
    [InlineData("r1", 296, "PPC_PsqStKnown_00000000", 0, 0, true)]
    [InlineData("r1", -32768, "PPC_PsqStKnown_00000000", 0, 0, true)]
    [InlineData("r1", 32760, "PPC_PsqStKnown_00000000", 0, 0, true)]
    [InlineData("r1", 32761, "PPC_PsqStKnown_00000000", 0, 0, false)]
    [InlineData("r1", -32769, "PPC_PsqStKnown_00000000", 0, 0, false)]
    [InlineData("r4", 296, "PPC_PsqStKnown_00000000", 0, 0, false)]
    [InlineData("r1", 296, "PPC_PsqStKnown_00000000", 1, 0, false)]
    [InlineData("r1", 296, "PPC_PsqStKnown_00000004", 0, 0, false)]
    [InlineData("r1", 296, "PPC_PsqStKnownGuarded_00000000", 0, 0, false)]
    [InlineData("r1", 296, "PPC_PsqStKnown_00000000", 0, 1, false)]
    public void OnlyProvenFloatPairStackSavesUseTheDisplacementHelper(
        string source, int displacement, string target, int w, int i, bool expected)
    {
        var function = new IrFunction("psq_save", "entry", [new IrBasicBlock("entry", [
            new IrBinary("slot", IrValue.Register(source), IrValue.Imm(displacement), "add"),
            new IrCall(string.Empty, target,
                [IrValue.Register("slot"), IrValue.Register("f31"), IrValue.Imm(w), IrValue.Imm(i)]),
            new IrReturn(null)
        ])]);
        var code = new CxxLinearCodeGenerator().Emit(0x80001000,
            new SsaTransformer().Convert(function),
            new FunctionAbiClassification(function.Name, ValueRepresentation.Void),
            new RepresentationEnvironment());

        if (expected)
            Assert.Contains($"PpcStorePairPsqFloatStackFromScalarDInline<{displacement}>(slot", code, StringComparison.Ordinal);
        else
            Assert.DoesNotContain("PpcStorePairPsqFloatStackFromScalarDInline", code, StringComparison.Ordinal);
    }

    [Theory]
    [InlineData(true, true)]
    [InlineData(false, true)]
    [InlineData(true, false)]
    [InlineData(false, false)]
    public void StateFreeStoreOfAScalarFprDropsTheContextAndKeepsTheDouble(bool stack, bool known)
    {
        var instructions = new List<IrInstruction>();
        if (stack)
            instructions.Add(new IrBinary("r4", IrValue.Register("r1"), IrValue.Imm(32), "add"));
        instructions.Add(new IrCall(string.Empty, known ? "PPC_PsqStKnown_00000000" : "PPC_PsqSt",
            [IrValue.Register("r4"), IrValue.Register("f31"), IrValue.Imm(0), IrValue.Imm(0)]));
        instructions.Add(new IrReturn(null));
        var function = new IrFunction("psq_scalar", "entry", [new IrBasicBlock("entry", instructions)]);

        var code = new CxxLinearCodeGenerator().Emit(0x80001000,
            new SsaTransformer().Convert(function),
            new FunctionAbiClassification(function.Name, ValueRepresentation.Void),
            new RepresentationEnvironment(),
            emitStateFreeLeafVariant: true,
            stateFreeCallSymbols: new Dictionary<uint, string> { [0x80001000] = "psq_scalar_native" });

        var start = code.IndexOf("psq_scalar_native(", StringComparison.Ordinal);
        Assert.True(start >= 0, code);
        var end = code.IndexOf("RECOMP_STATE_FREE_ABI", start, StringComparison.Ordinal);
        Assert.True(end > start, code);
        var variant = code[start..end];
        Assert.DoesNotContain("ctx", variant, StringComparison.Ordinal);
        if (!known)
        {
            Assert.Contains($"PPC_PsqStStateInline<0u, 0u, {(stack ? "true" : "false")}>(native_gqr0,", variant);
            Assert.Contains("PpcPsqStoreSource{", variant);
            Assert.DoesNotContain("PPC_PsFromScalarInline", variant);
            return;
        }
        var helper = stack ? "PPC_PsqStKnownStackScalarInline" : "PPC_PsqStKnownScalarInline";
        Assert.Contains($"{helper}<0u, 0u, 0x00000000u>(ctx,", code, StringComparison.Ordinal);
        Assert.Contains($"{helper}<0u, 0u, 0x00000000u>(nullptr,", variant, StringComparison.Ordinal);
    }
}
