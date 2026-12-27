using Translator.Core.Analysis;
using Translator.Core.Analysis.Ssa;
using Translator.Core.Disassembly;
using Translator.Core.Ir;
using Translator.Core.Lifting;
using Xunit;

namespace Translator.Tests;

public sealed class GuestOperandLivenessTests
{
    [Theory]
    [InlineData(0xD8200010u)] // stfd f1,16(0)
    [InlineData(0xF0204010u)] // psq_st f1,16(0),0,4
    public void LifterTemporariesDoNotKillCallResultsReadOnOnePath(uint store)
    {
        var lifted = new PpcLifter().Lift([
            PpcDecoder.Decode(0x80001000, 0x50830A1E), // rlwimi r3,r4,1,8,15
            PpcDecoder.Decode(0x80001004, store)
        ]);
        var caller = new IrFunction("caller", "entry", [
            new IrBasicBlock("entry", [
                new IrCall("", "0x80002000", []),
                new IrBranch("beq", "insert", "store")
            ]),
            new IrBasicBlock("insert", [.. lifted[0].Ir, new IrReturn(null)]),
            new IrBasicBlock("store", [.. lifted[1].Ir, new IrReturn(null)])
        ]);
        var callee = Function(new IrAssign("r3", IrValue.Imm(7)), new IrLoad("f1", new IrAddress("r5", 0), 8));
        var contracts = new Dictionary<uint, GuestAbiContract> { [0x80002000] = GuestAbiContractAnalyzer.Analyze(callee) };

        Check(GuestStateLivenessAnalyzer.Analyze(caller, contracts, GuestStateMask.Empty));
        Check(GuestStateLivenessAnalyzer.Analyze(new SsaTransformer().Convert(caller).Function,
            contracts, GuestStateMask.Empty, new GuestStateLivenessOptions()));

        static void Check(GuestStateLivenessResult result)
        {
            var call = Assert.Single(result.DirectCalls);
            Assert.Equal(1u << 3, call.Outputs.Gpr);
            Assert.Equal(1u << 1, call.Outputs.Fpr);
        }
    }

    [Fact]
    public void PhiOnlyCoalescesVersionsOfTheSameValue()
    {
        var phi = new IrPhi("r3_mrot_2", new Dictionary<string, string>
        {
            ["left"] = "r3_mrot_0",
            ["right"] = "r3_mrot_1"
        });
        Assert.True(GuestStateLivenessAnalyzer.IsCoalescedPhi(phi));
        Assert.False(GuestStateLivenessAnalyzer.IsCoalescedPhi(phi with { Destination = "r3_2" }));
    }

    [Fact]
    public void LocalHelperResultDoesNotKillCarryBeforeGetCarry()
    {
        var function = Function(
            new IrCall("xer_tmp_1", "PPC_Cntlzw", [IrValue.Register("r4")]),
            new IrCall("r3", "PPC_GetCarry", []),
            new IrBinary("r3", IrValue.Register("r3"), IrValue.Register("xer_tmp_1"), "add"));

        var flags = GuestFlagLivenessAnalyzer.Analyze(function, IrCfg.Build(function),
            GuestFlagLivenessContext.Empty, GuestFlagState.None);
        Assert.True(flags.LiveIn["entry"].Carry);
        Assert.True(GuestFlagLivenessAnalyzer.Kills(new IrAssign("xer_1", IrValue.Imm(0))).Carry);
        Assert.Equal(GuestFlagState.None, GuestFlagLivenessAnalyzer.Reads(
            new IrAssign("r5", IrValue.Register("xer_tmp_1")), GuestFlagLivenessContext.Empty));
    }

    [Theory]
    [InlineData("PPC_PsqL", true)]
    [InlineData("PPC_PsqSt", true)]
    [InlineData("PPC_PsqLKnownGuarded_00050004", true)]
    [InlineData("PPC_PsqStKnownGuarded_00050004", true)]
    [InlineData("PPC_PsqLKnown_00050004", false)]
    [InlineData("PPC_PsqStKnown_00050004", false)]
    public void PsqBeforeOverwriteKeepsOnlyTheRuntimeGqrFromTheWriter(string target, bool readsGqr)
    {
        var helper = target.StartsWith("PPC_PsqL", StringComparison.Ordinal)
            ? new IrCall("f1", target, [IrValue.Register("r4"), IrValue.Imm(0), IrValue.Imm(6)])
            : new IrCall("", target, [IrValue.Register("r4"), IrValue.Register("f1"), IrValue.Imm(0), IrValue.Imm(6)]);
        var writer = Function(new IrAssign("gqr6", IrValue.Register("r3")));
        var reader = Function(helper, new IrAssign("gqr6", IrValue.Imm(0)));
        var contracts = new Dictionary<uint, GuestAbiContract>
        {
            [0x80002000] = GuestAbiContractAnalyzer.Analyze(writer),
            [0x80003000] = GuestAbiContractAnalyzer.Analyze(reader)
        };
        var expected = (byte)(readsGqr ? 1 << 6 : 0);
        Assert.Equal(readsGqr ? new[] { "gqr6" } : Array.Empty<string>(),
            IrRegisterDataFlow.Uses(helper).Where(name => name.StartsWith("gqr", StringComparison.Ordinal)));
        Assert.Equal(expected, contracts[0x80003000].GqrReadBeforeWriteMask);
        var exit = GuestStateMask.Empty with { Gqr = 1 << 6 };
        Assert.Equal(expected, GuestStateLivenessAnalyzer.Analyze(reader, contracts, exit).BlockLiveIn["entry"].Gqr);

        var caller = Function(new IrCall("", "0x80002000", []), new IrCall("", "0x80003000", []));
        var calls = GuestStateLivenessAnalyzer.Analyze(caller, contracts, GuestStateMask.Full).DirectCalls;
        Assert.Equal(expected, calls[0].Outputs.Gqr);
    }

    [Fact]
    public void DynamicPsqIndexCanReadEveryGqr()
    {
        var load = new IrCall("f1", "PPC_PsqL", [IrValue.Register("r3"), IrValue.Imm(1), IrValue.Register("r4")]);
        Assert.Equal(byte.MaxValue, GuestAbiContractAnalyzer.Analyze(Function(load)).GqrReadBeforeWriteMask);
        Assert.Equal(Enumerable.Range(0, 8).Select(i => $"gqr{i}"), IrRegisterDataFlow.Uses(load).Skip(2));
    }

    private static IrFunction Function(params IrInstruction[] body) =>
        new("test", "entry", [new IrBasicBlock("entry", [.. body, new IrReturn(null)])]);
}
