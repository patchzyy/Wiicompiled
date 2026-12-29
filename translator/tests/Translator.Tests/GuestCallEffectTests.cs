using Translator.Core.Analysis;
using Translator.Core.Analysis.Representation;
using Translator.Core.Analysis.Ssa;
using Translator.Core.CodeGen;
using Translator.Core.Disassembly;
using Translator.Core.Ir;
using Translator.Core.Lifting;
using Translator.Core.Representation;
using Xunit;

namespace Translator.Tests;

public sealed class GuestCallEffectTests
{
    [Fact]
    public void RuntimeDispatchInsideWrapperKeepsOuterRegistersAndFlagsLive()
    {
        var caller = Function("caller",
            new IrAssign("r11", IrValue.Imm(42)),
            new IrSetCrField(2, IrValue.Register("r3"), IrValue.Imm(0), false),
            new IrCall("xer", "PPC_UpdateCarryAdd", [IrValue.Register("r3"), IrValue.Imm(1), IrValue.Imm(0)]),
            new IrAssign("lr", IrValue.Imm(0x80001010)),
            new IrCall("", "0x80002000", []),
            new IrAssign("r3", IrValue.Register("r11")),
            new IrSetCrField(2, IrValue.Register("r4"), IrValue.Imm(0), false),
            new IrCall("xer", "PPC_UpdateCarrySub", [IrValue.Register("r4"), IrValue.Imm(1)]));
        var wrapper = Function("wrapper", new IrCall("", "0x80003000", [IrValue.Register("r3")]));
        var functions = new Dictionary<uint, IrFunction> { [0x80001000] = caller, [0x80002000] = wrapper };
        var contracts = GuestAbiInterproceduralAnalyzer.Analyze(functions).Contracts;

        Assert.True(contracts[0x80002000].HasFullSynchronizationFence);
        Assert.True(contracts[0x80001000].HasFullSynchronizationFence);
        CxxEmissionResult Emit(uint address, IrFunction function) => new CxxLinearCodeGenerator().EmitWithFacts(
            address, new SsaTransformer().Convert(function),
            new FunctionAbiClassification(function.Name, ValueRepresentation.Void),
            new RepresentationEnvironment(new Dictionary<string, ValueRepresentation>()),
            guestAbiContracts: contracts);
        Assert.True(Emit(0x80002000, wrapper).GuestAbiContract.HasFullSynchronizationFence);
        var code = Emit(0x80001000, caller).Code;
        var dispatch = code.IndexOf("InvokeDirectCpu<0x80002000u>(ctx);", StringComparison.Ordinal);
        Assert.True(dispatch > 0, code);
        Assert.Contains("ctx->gpr[11] = r11;", code[..dispatch]);
        Assert.Contains("r11 = ctx->gpr[11];", code[dispatch..]);
        Assert.Contains("SetCRResident(cr, xer, 2,", code[..dispatch]);
        Assert.Contains("const uint64_t ppcCarryWide", code[..dispatch]);

        var external = GuestAbiContractAnalyzer.Analyze(Function("native", new IrAssign("r4", IrValue.Register("r3"))));
        var resolved = GuestAbiInterproceduralAnalyzer.Analyze(functions,
            new Dictionary<uint, GuestAbiContract> { [0x80003000] = external }).Contracts;
        Assert.False(resolved[0x80002000].HasFullSynchronizationFence);
        Assert.False(resolved[0x80001000].HasFullSynchronizationFence);
    }

    [Fact]
    public void InlinedSaveThunkDoesNotNeedADispatchContract()
    {
        var thunk = Assert.IsType<GuestSaveRestoreThunkRange>(GuestSaveRestoreThunks.Current.SaveGpr);
        var function = Function("caller", new IrCall("", $"0x{thunk.BaseAddress:X8}", []));
        var contract = GuestAbiInterproceduralAnalyzer.Analyze(
            new Dictionary<uint, IrFunction> { [0x80001000] = function }).Contracts[0x80001000];

        Assert.False(contract.HasFullSynchronizationFence);
        Assert.NotEqual(0u, contract.GprReadBeforeWriteMask & (1u << 11));
    }

    [Theory]
    [InlineData(0x7C642E14u, "PPC_Addo")]
    [InlineData(0x7C642C14u, "PPC_Addco")]
    [InlineData(0x7C642D14u, "PPC_Addeo")]
    [InlineData(0x7C6405D4u, "PPC_Addmeo")]
    [InlineData(0x7C640594u, "PPC_Addzeo")]
    [InlineData(0x7C642C50u, "PPC_Subfo")]
    [InlineData(0x7C642C10u, "PPC_Subfco")]
    [InlineData(0x7C642D10u, "PPC_Subfeo")]
    [InlineData(0x7C6405D0u, "PPC_Subfmeo")]
    [InlineData(0x7C640590u, "PPC_Subfzeo")]
    [InlineData(0x7C642FD6u, "PPC_Divwo")]
    [InlineData(0x7C642F96u, "PPC_Divwuo")]
    [InlineData(0x7C642DD6u, "PPC_Mullwo")]
    [InlineData(0x7C6404D0u, "PPC_Nego")]
    public void OverflowHelpersNeedTheContextThatReceivesTheirXerUpdates(uint word, string helper)
    {
        var lifted = new PpcLifter().Lift([PpcDecoder.Decode(0x80001000, word)]);
        var call = Assert.IsType<IrCall>(Assert.Single(lifted[0].Ir));
        Assert.Equal(helper, call.Target);
        var function = Function("overflow", call);
        Assert.False(GuestStateLivenessAnalyzer.CanDeconstructWithoutContext(function));
        var contract = GuestAbiContractAnalyzer.Analyze(function);
        Assert.True(contract.ReadsXerBeforeWrite);
        Assert.True(contract.MayWriteXer);
        Assert.False(contract.HasFullSynchronizationFence);
    }

    [Fact]
    public void InlinedCarryStillWorksWithoutAContext()
    {
        var function = Function("carry",
            new IrCall("xer", "PPC_UpdateCarryAdd", [IrValue.Register("r3"), IrValue.Imm(1), IrValue.Imm(0)]),
            new IrCall("r4", "PPC_GetCarry", []));

        Assert.True(GuestStateLivenessAnalyzer.CanDeconstructWithoutContext(function));
    }

    private static IrFunction Function(string name, params IrInstruction[] body) =>
        new(name, "entry", [new IrBasicBlock("entry", [.. body, new IrReturn(null)])]);
}
