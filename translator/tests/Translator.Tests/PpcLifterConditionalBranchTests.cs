using System.Buffers.Binary;
using System.Linq;
using Translator.Core.Disassembly;
using Translator.Core.Ir;
using Translator.Core.Lifting;
using Translator.Core.Loading;
using Translator.Core.Translation;
using Xunit;

namespace Translator.Tests;

public class PpcLifterConditionalBranchTests
{
    private const uint Entry = 0x80001000;

    private static IrInstruction[] Lift(uint word) =>
        Assert.Single(new PpcLifter().Lift(new[] { PpcDecoder.Decode(Entry, word) })).Ir.ToArray();

    [Theory]
    [InlineData(0x41830010u, "bso", "cr0")]
    [InlineData(0x40830010u, "bns", "cr0")]
    [InlineData(0x419B0010u, "bso", "cr6")]
    [InlineData(0x40BB0010u, "bns", "cr6")] // hint bit set
    public void SummaryOverflowBranchesAreLifted(uint word, string condition, string field)
    {
        var branch = Assert.IsType<IrBranch>(Assert.Single(Lift(word)));

        Assert.Equal(condition, branch.Condition);
        Assert.Equal(field, branch.ConditionRegister);
        Assert.Equal("0x80001010", branch.TrueLabel);
        Assert.Equal("0x80001004", branch.FalseLabel);
    }

    [Theory]
    [InlineData(0x41020010u, 0, false, true)] // bdnzt eq
    [InlineData(0x41060010u, 1, false, true)] // bdnzt cr1.eq
    [InlineData(0x40060010u, 1, false, false)] // bdnzf cr1.eq
    [InlineData(0x415E0010u, 7, true, true)] // bdzt cr7.eq
    [InlineData(0x405E0010u, 7, true, false)] // bdzf cr7.eq
    public void CounterAndConditionBranchKeepsItsTarget(uint word, int field, bool ctrZero, bool bitSet)
    {
        var ir = Lift(word);

        Assert.Equal(2, ir.Length);
        AssertDecrementsCtr(ir[0]);
        var branch = Assert.IsType<IrBranch>(ir[1]);
        Assert.Equal("raw", branch.Condition);
        Assert.Equal("0x80001010", branch.TrueLabel);
        Assert.Equal("0x80001004", branch.FalseLabel);
        Assert.Contains($"(ctx->ctr != 0) ^ {(ctrZero ? "true" : "false")}", branch.ConditionRegister);
        Assert.Contains($"GetCRBit(ctx, {field}, 2) == {(bitSet ? "true" : "false")}", branch.ConditionRegister);
    }

    [Theory]
    [InlineData(0x42000010u, "bdnz")]
    [InlineData(0x42060010u, "bdnz")]
    [InlineData(0x42400010u, "bdz")]
    [InlineData(0x425E0010u, "bdz")]
    public void CounterBranchIgnoresTheConditionBitField(uint word, string condition)
    {
        var ir = Lift(word);

        Assert.Equal(2, ir.Length);
        AssertDecrementsCtr(ir[0]);
        var branch = Assert.IsType<IrBranch>(ir[1]);
        Assert.Equal(condition, branch.Condition);
        Assert.Equal("ctr", branch.ConditionRegister);
        Assert.Equal("0x80001010", branch.TrueLabel);
        Assert.Equal("0x80001004", branch.FalseLabel);
    }

    [Theory]
    [InlineData(0x41830008u)] // bso
    [InlineData(0x41060008u)] // bdnzt cr1.eq
    [InlineData(0x42060008u)] // bdnz with a nonzero bi
    public void TranslatedConditionalBranchReachesItsLocalTarget(uint word)
    {
        var memory = new byte[MemoryLayout.RamSize];
        var code = new[] { word, 0x38600001u, 0x4E800020u }; // branch, li r3, 1, blr
        for (var i = 0; i < code.Length; i++)
        {
            var offset = (int)(Entry - MemoryLayout.RamBase) + i * 4;
            BinaryPrimitives.WriteUInt32BigEndian(memory.AsSpan(offset, 4), code[i]);
        }

        var range = AddressRange.FromStartAndSize(Entry, 0xC);
        var image = new ProgramImage(memory, range, range, default, "test");
        var discovery = new FunctionTranslator(image).Discover(
            Entry, TranslationOptions.Default with { MaxBytes = 0xC });

        var blocks = discovery.Ssa.Function.Blocks;
        var branch = Assert.Single(blocks.SelectMany(block => block.Instructions).OfType<IrBranch>());
        Assert.Equal("0x80001008", branch.TrueLabel);
        var target = Assert.Single(blocks, block => block.Label == branch.TrueLabel);
        Assert.Contains(target.Instructions, instruction => instruction is IrReturn);
    }

    private static void AssertDecrementsCtr(IrInstruction instruction)
    {
        var decrement = Assert.IsType<IrBinary>(instruction);
        Assert.Equal("ctr", decrement.Destination);
        Assert.Equal("add", decrement.Op);
        Assert.Equal(-1, decrement.Right.Constant);
    }
}
