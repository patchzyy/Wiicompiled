using System.Linq;
using Translator.Core.Disassembly;
using Translator.Core.Ir;
using Translator.Core.Lifting;
using Xunit;

namespace Translator.Tests;

public sealed class PpcDecoderBranchOptionTests
{
    private const uint Entry = 0x80000000;

    [Theory]
    [InlineData(20u)]
    [InlineData(21u)]
    [InlineData(22u)]
    [InlineData(23u)]
    [InlineData(28u)]
    [InlineData(29u)]
    [InlineData(30u)]
    [InlineData(31u)]
    public void BranchAlwaysIgnoresBiAndUnusedBoBits(uint bo)
    {
        var fields = (bo << 21) | (31u << 16);
        var direct = PpcDecoder.Decode(Entry, 0x4000FFFCu | fields);
        Assert.Equal("b", direct.Mnemonic);
        Assert.True(direct.IsUnconditionalBranch);
        Assert.Equal(Entry - 4, Assert.Single(direct.BranchTargets));
        Assert.IsType<PpcBranchTargetOperand>(Assert.Single(direct.Operands));

        CheckRegisterBranch(0x4C000020u, "blr", false);
        CheckRegisterBranch(0x4C000021u, "blrl", true);
        CheckRegisterBranch(0x4C000420u, "bctr", false);
        CheckRegisterBranch(0x4C000421u, "bctrl", true);

        void CheckRegisterBranch(uint opcode, string mnemonic, bool linked)
        {
            var branch = PpcDecoder.Decode(Entry, opcode | fields);
            Assert.Equal(mnemonic, branch.Mnemonic);
            Assert.Equal(linked, branch.IsCall);
            Assert.Equal(!linked, branch.IsReturn);
            Assert.False(branch.IsConditionalBranch);
            Assert.Empty(branch.Operands);
        }
    }

    [Theory]
    [InlineData(0x40FE0010u, "bne")]
    [InlineData(0x41FE0010u, "beq")]
    [InlineData(0x4CBE0021u, "bnelrl")]
    [InlineData(0x4DFE0020u, "beqlr")]
    public void CrOnlyBranchesKeepTheSelectedFieldWithHints(uint word, string mnemonic)
    {
        var branch = PpcDecoder.Decode(Entry, word);
        Assert.Equal(mnemonic, branch.Mnemonic);
        Assert.True(branch.IsConditionalBranch);
        Assert.Equal("cr7", Assert.IsType<PpcConditionRegisterOperand>(branch.Operands[0]).Name);
    }

    [Theory]
    [InlineData(0x421E0010u, "bdnz")]
    [InlineData(0x431E0010u, "bdnz")]
    [InlineData(0x437E0010u, "bdz")]
    [InlineData(0x4F3E0020u, "bclr")]
    public void CounterOnlyBranchesIgnoreBi(uint word, string mnemonic)
    {
        var branch = PpcDecoder.Decode(Entry, word);
        Assert.Equal(mnemonic, branch.Mnemonic);
        Assert.True(branch.IsConditionalBranch);
        Assert.DoesNotContain(branch.Operands, op => op is PpcConditionRegisterOperand);
    }

    [Fact]
    public void DisassemblySkipsFallthroughAfterUnconditionalBranches()
    {
        var image = TranslatorCppTestHarness.CreateImage(
            (Entry, 0x429F0008u),     // bc 20,31,+8
            (Entry + 4, 0x38600001u),
            (Entry + 8, 0x4EBF0020u), // bclr 21,31
            (Entry + 12, 0x4E800020u));

        using var disassembler = new PpcDisassembler();
        var code = disassembler.DisassembleFunction(image, Entry, maxInstructions: 8, maxBytes: 16);
        Assert.Equal(new[] { Entry, Entry + 8 }, code.Select(ins => ins.Address));
    }

    [Fact]
    public void LinkedLocalBranchKeepsItsTargetAndReturnAddress()
    {
        var image = TranslatorCppTestHarness.CreateImage(
            (Entry, 0x429F0009u),     // bcl 20,31,+8
            (Entry + 4, 0x4E800020u),
            (Entry + 8, 0x7C6802A6u), // mflr r3
            (Entry + 12, 0x4E800020u));

        using var disassembler = new PpcDisassembler();
        var code = disassembler.DisassembleFunction(image, Entry, maxInstructions: 8, maxBytes: 16);
        Assert.True(code[0].IsCall);
        Assert.Equal(new[] { Entry, Entry + 4, Entry + 8, Entry + 12 }, code.Select(ins => ins.Address));
        var link = Assert.Single(new PpcLifter().Lift(code)[0].Ir.OfType<IrAssign>());
        Assert.Equal("lr", link.Destination);
        Assert.Equal(unchecked((int)(Entry + 4)), link.Value.Constant);
    }
}
