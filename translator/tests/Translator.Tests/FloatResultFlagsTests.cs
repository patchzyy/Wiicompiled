using System.Linq;
using Translator.Core.Ir;
using Translator.Core.Translation;
using Xunit;

namespace Translator.Tests;

public class FloatResultFlagsTests
{
    private static IrValue Reg(string name) => IrValue.Register(name);

    private static readonly IrCall ReadClass = new("cr", "PPC_Mcrfs", [IrValue.Imm(0), IrValue.Imm(3)]);
    private static readonly IrCall ReadCondition = new("cr", "PPC_Mcrfs", [IrValue.Imm(1), IrValue.Imm(4)]);
    private static readonly IrCall ReadAll = new("f0", "PPC_Mffs", []);
    private static readonly IrBinary Add = new("f1", Reg("f2"), Reg("f3"), "add");
    private static readonly IrCall Mul = new("f4", "PPC_Fmuls", [Reg("f1"), Reg("f2")]);
    private static readonly IrSetCrField Compare = new(6, Reg("f1"), Reg("f2"), false);
    private static readonly IrReturn Return = new((IrValue?)null);

    private static IrFunction Function(params IrInstruction[] instructions) =>
        new("Test", "entry", [new IrBasicBlock("entry", instructions)]);

    private static string[] Setters(IrBasicBlock block) => block.Instructions.OfType<IrCall>()
        .Where(call => call.Target.EndsWith("Flags"))
        .Select(call => $"{call.Target} {call.Arguments[0].Constant} {call.Arguments[1].RegisterName}")
        .ToArray();

    private static string[] Setters(params IrInstruction[] instructions) =>
        Setters(FloatResultFlags.Apply(Function(instructions)).Blocks[0]);

    [Fact]
    public void FunctionsThatNeverReadTheFlagsStayAsTheyAre()
    {
        var function = Function(Add, Mul, Compare, new IrCall("cr", "PPC_Mcrfs", [IrValue.Imm(0), IrValue.Imm(1)]), Return);
        Assert.Same(function, FloatResultFlags.Apply(function));
    }

    [Fact]
    public void ContextSavesGetNoFlags()
    {
        IrInstruction[] save = [ReadAll, Add, new IrCall("", "PPC_Mtfsf", [IrValue.Imm(0xFF), Reg("f0")]), Return];
        Assert.Equal(save, FloatResultFlags.Apply(Function(save)).Blocks[0].Instructions);
    }

    [Fact]
    public void OnlyTheLastOperationBeforeAReadSetsTheFlags()
    {
        var ir = FloatResultFlags.Apply(Function(Add, Mul, ReadCondition, ReadClass, Add, Return)).Blocks[0].Instructions;
        Assert.Same(Mul, ir[1]);
        Assert.Equal("PPC_SetResultFlags", Assert.IsType<IrCall>(ir[2]).Target);
        Assert.Same(ReadCondition, ir[3]);
        Assert.Equal(7, ir.Count);
        Assert.Equal(["PPC_SetResultFlags 1 f4"], Setters(Add, Mul, ReadAll, Return));
        Assert.Equal(["PPC_SetResultFlags 0 f1"], Setters(Mul, Add, ReadAll, Return));
    }

    [Fact]
    public void ComparesOnlyReplaceTheConditionPart()
    {
        Assert.Equal(["PPC_SetResultFlags 1 f4", "PPC_SetCompareFlags 6 cr"], Setters(Mul, Compare, ReadAll, Return));
        Assert.Equal(["PPC_SetCompareFlags 6 cr"], Setters(Mul, Compare, ReadCondition, Return));
        Assert.Equal(["PPC_SetResultFlags 1 f4"], Setters(Mul, Compare, ReadClass, Return));
    }

    [Fact]
    public void PairedSumUsesTheLaneItWrites()
    {
        IrCall Sum(string target) => new("f5", target, [Reg("f1"), Reg("f2"), Reg("f3")]);
        Assert.Equal(["PPC_PsSetResultFlags 0 f5"], Setters(Sum("PPC_PsSum0"), ReadAll, Return));
        Assert.Equal(["PPC_PsSetResultFlags 1 f5"], Setters(Sum("PPC_PsSum1"), ReadAll, Return));
    }

    [Fact]
    public void CacheLineZeroPreservesResultFlags()
    {
        var zero = new IrCall("", "memset_zero_32", [Reg("r4")]);
        Assert.Equal(["PPC_SetResultFlags 1 f4"], Setters(Mul, zero, ReadAll, Return));
    }

    [Fact]
    public void CallsAndFieldWritesEndTheSearch()
    {
        Assert.Empty(Setters(Mul, new IrCall("", "func_80001000", []), ReadAll, Return));
        Assert.Empty(Setters(Mul, new IrIndirectCall("lr", Reg("ctr"), []), ReadAll, Return));
        Assert.Empty(Setters(Mul, new IrCall("", "PPC_Mtfsf", [IrValue.Imm(0x18), Reg("f0")]), ReadAll, Return));
        Assert.Empty(Setters(Mul, new IrCall("", "PPC_Mtfsfi", [IrValue.Imm(4), IrValue.Imm(0)]), ReadCondition, Return));
        Assert.Single(Setters(Mul, new IrCall("", "PPC_Mtfsfi", [IrValue.Imm(7), IrValue.Imm(0)]), ReadAll, Return));
    }

    [Theory]
    [InlineData("PPC_Mtfsb0")]
    [InlineData("PPC_Mtfsb1")]
    public void BitWritesOnlyReplaceTheFlagsTheyCover(string target)
    {
        IrCall Bit(int bit) => new("", target, [IrValue.Imm(bit)]);
        Assert.Empty(Setters(Mul, Bit(15), ReadClass, Return));
        Assert.Single(Setters(Mul, Bit(15), ReadAll, Return));
        Assert.Single(Setters(Compare, Bit(16), Bit(17), Bit(18), ReadCondition, Return));
        Assert.Empty(Setters(Compare, Bit(16), Bit(17), Bit(18), Bit(19), ReadCondition, Return));
        Assert.Single(Setters(Mul, Bit(14), Bit(20), ReadClass, Return));
    }

    [Fact]
    public void ReadsBehindBranchesAndLoopsAreFound()
    {
        var function = new IrFunction("Test", "entry",
        [
            new IrBasicBlock("entry", [Add, new IrBranch("eq", "loop", "other")]),
            new IrBasicBlock("other", [Mul, new IrJump("loop")]),
            new IrBasicBlock("loop", [ReadAll, Mul, new IrBranch("eq", "loop", "done")]),
            new IrBasicBlock("done", [Add, Return])
        ]);
        var blocks = FloatResultFlags.Apply(function).Blocks;
        Assert.Equal([1, 1, 1, 0], blocks.Select(block => Setters(block).Length));
        Assert.IsType<IrBranch>(blocks[0].Instructions[^1]);
    }
}
