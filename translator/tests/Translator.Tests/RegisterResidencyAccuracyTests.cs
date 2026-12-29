using Translator.Core.Analysis;
using Translator.Core.Analysis.Representation;
using Translator.Core.Analysis.Ssa;
using Translator.Core.CodeGen;
using Translator.Core.Ir;
using Translator.Core.Representation;
using Xunit;

namespace Translator.Tests;

public sealed class RegisterResidencyAccuracyTests
{
    private const uint Target = 0x80002000;

    private static IrFunction Function(params IrInstruction[] instructions) =>
        new("caller", "entry", [new IrBasicBlock("entry", [.. instructions, new IrReturn(null)])]);

    private static string Emit(IrFunction caller, GuestAbiContract? callee = null, bool stateFree = false,
        GuestAbiContract? precedingCall = null)
    {
        var contracts = new Dictionary<uint, GuestAbiContract>();
        if (callee is not null) contracts[Target] = callee;
        if (precedingCall is not null) contracts[0x80003000] = precedingCall;
        return new CxxLinearCodeGenerator().Emit(
            0x80001000, new SsaTransformer().Convert(caller),
            new FunctionAbiClassification(caller.Name, ValueRepresentation.Void),
            new RepresentationEnvironment(new Dictionary<string, ValueRepresentation>()),
            guestAbiContracts: contracts,
            stateFreeAbiContracts: stateFree ? contracts : null,
            stateFreeCallSymbols: stateFree ? new Dictionary<uint, string> { [Target] = "store_native" } : null);
    }

    private static GuestAbiContract StoreContract() => GuestAbiContractAnalyzer.Analyze(
        Function(new IrStore(new IrAddress("r3", 0), IrValue.Register("r4"), 4)));

    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public void InterruptibleCallPublishesBothSmallDataBasesBeforeDispatch(bool stateFree)
    {
        var caller = Function(
            new IrAssign("r2", IrValue.Register("r6")),
            new IrAssign("r13", IrValue.Register("r7")),
            new IrAssign("r14", IrValue.Register("r8")),
            new IrCall("", "0x80002000", []));
        var code = Emit(caller, StoreContract(), stateFree);
        var dispatch = code.IndexOf(stateFree ? "if (MkwStateFreeAbiEnabled(" : "InvokeDirectCpu<0x80002000u>(ctx);",
            StringComparison.Ordinal);
        Assert.True(dispatch > 0, code);
        Assert.Contains("ctx->gpr[2] = r2;", code[..dispatch]);
        Assert.Contains("ctx->gpr[13] = r13;", code[..dispatch]);
        Assert.DoesNotContain("ctx->gpr[14] = r14;", code[..dispatch]);
        Assert.Contains("ctx->gpr[14] = r14;", code[dispatch..]);
    }

    [Fact]
    public void PollBackEdgePublishesInterruptInputsWithoutCleaningTheExitPath()
    {
        var caller = new IrFunction("poll", "entry",
        [
            new IrBasicBlock("entry",
            [
                new IrAssign("r2", IrValue.Register("r6")),
                new IrAssign("r13", IrValue.Register("r7")),
                new IrAssign("xer", IrValue.Register("r8")),
                new IrAssign("r14", IrValue.Register("r9")),
                new IrJump("test")
            ]),
            new IrBasicBlock("test", [new IrBranch("beq", "service", "exit")]),
            new IrBasicBlock("service", [new IrCall("", PollLoops.ServiceHelper, [IrValue.Imm(1)]), new IrJump("test")]),
            new IrBasicBlock("exit", [new IrReturn(null)])
        ]);
        var code = Emit(caller);
        var service = code.IndexOf(PollLoops.ServiceHelper + "(", StringComparison.Ordinal);
        var exit = code.IndexOf("loc_exit:", StringComparison.Ordinal);
        Assert.True(service > 0 && exit > service, code);
        foreach (var store in new[] { "ctx->gpr[2] = r2;", "ctx->gpr[13] = r13;", "ctx->xer = xer;" })
        {
            Assert.Contains(store, code[..service]);
            Assert.Contains(store, code[exit..]);
        }
        Assert.DoesNotContain("ctx->gpr[14] = r14;", code[..service]);
        Assert.Contains("ctx->gpr[14] = r14;", code[exit..]);
    }

    [Fact]
    public void DeadLocalCannotOverwriteTheBaseFromAPrecedingCall()
    {
        var writer = Function(new IrAssign("r13", IrValue.Register("r5")));
        var caller = Function(
            new IrAssign("r13", IrValue.Register("r6")),
            new IrCall("", "0x80003000", []),
            new IrCall("", "0x80002000", []),
            new IrAssign("r13", IrValue.Register("r7")));
        var code = Emit(caller, StoreContract(), precedingCall: GuestAbiContractAnalyzer.Analyze(writer));
        var first = code.IndexOf("InvokeDirectCpu<0x80003000u>(ctx);", StringComparison.Ordinal);
        var second = code.IndexOf("InvokeDirectCpu<0x80002000u>(ctx);", StringComparison.Ordinal);
        Assert.True(first > 0 && second > first, code);
        Assert.Contains("r13 = ctx->gpr[13];", code[first..second]);
        Assert.DoesNotContain("ctx->gpr[13] = r13;", code[first..second]);
    }

    [Fact]
    public void CallbackFreeLeafKeepsUnrelatedBasesResidentUntilReturn()
    {
        var leaf = Function(new IrAssign("r3", IrValue.Register("r4")));
        var contract = CxxLinearCodeGenerator.WithLeafCallFacts(leaf, GuestAbiContractAnalyzer.Analyze(leaf));
        var code = Emit(Function(
            new IrAssign("r2", IrValue.Register("r6")),
            new IrAssign("r13", IrValue.Register("r7")),
            new IrCall("", "0x80002000", [])), contract);
        var dispatch = code.IndexOf("InvokeDirectCpu<0x80002000u>(ctx);", StringComparison.Ordinal);
        Assert.True(dispatch > 0, code);
        foreach (var store in new[] { "ctx->gpr[2] = r2;", "ctx->gpr[13] = r13;" })
        {
            Assert.DoesNotContain(store, code[..dispatch]);
            Assert.Contains(store, code[dispatch..]);
        }
    }
}
