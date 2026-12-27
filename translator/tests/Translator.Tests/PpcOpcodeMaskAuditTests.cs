using System.Collections.Generic;
using System.Linq;
using Translator.Core.Disassembly;
using Xunit;

namespace Translator.Tests;

public sealed class PpcOpcodeMaskAuditTests
{
    private const uint Base = 0x80000000;

    private static PpcInstruction Decode(uint word) => PpcDecoder.Decode(Base, word);

    private static uint XForm(uint rt, uint ra, uint rb, uint xo, uint primary = 31) =>
        (primary << 26) | (rt << 21) | (ra << 16) | (rb << 11) | (xo << 1);

    [Theory]
    [InlineData(0x7C642914u, "adde", "r3, r4, r5")]
    [InlineData(0x7C642915u, "adde.", "r3, r4, r5")]
    [InlineData(0x7C642D14u, "addeo", "r3, r4, r5")]
    [InlineData(0x7C642D15u, "addeo.", "r3, r4, r5")]
    [InlineData(0x7C640190u, "subfze", "r3, r4")]
    [InlineData(0x7C640191u, "subfze.", "r3, r4")]
    [InlineData(0x7C640590u, "subfzeo", "r3, r4")]
    [InlineData(0x7C640591u, "subfzeo.", "r3, r4")]
    [InlineData(0x7C6428EEu, "lbzux", "r3, r4, r5")]
    public void DecodesCarryArithmeticAndByteUpdateLoads(uint word, string mnemonic, string operands)
    {
        var ins = Decode(word);
        Assert.Equal(mnemonic, ins.Mnemonic);
        Assert.Equal(operands, ins.OperandText);
    }

    [Theory]
    [InlineData(4u)] // tw
    [InlineData(19u)] // mfcr
    [InlineData(20u)] // lwarx
    [InlineData(26u)] // cntlzw
    [InlineData(28u)] // and
    [InlineData(32u)] // cmplw
    [InlineData(60u)] // andc
    [InlineData(124u)] // nor
    [InlineData(144u)] // mtcrf
    [InlineData(146u)] // mtmsr
    [InlineData(210u)] // mtsr
    [InlineData(242u)] // mtsrin
    [InlineData(284u)] // eqv
    [InlineData(316u)] // xor
    [InlineData(339u)] // mfspr
    [InlineData(412u)] // orc
    [InlineData(444u)] // or
    [InlineData(467u)] // mtspr
    [InlineData(476u)] // nand
    public void XFormOpcodesMatchAllTenBits(uint xo)
    {
        Assert.DoesNotContain("xo_", Decode(XForm(3, 4, 5, xo)).Mnemonic);

        var reserved = Decode(XForm(3, 4, 5, xo | 512));
        Assert.Equal($"xo_{xo | 512}", reserved.Mnemonic);
        Assert.Empty(reserved.Operands);
        Assert.False(reserved.IsConditionalBranch);
    }

    [Theory]
    [InlineData(0u, "cmpw")]
    [InlineData(512u, "mcrxr")]
    [InlineData(83u, "mfmsr")]
    [InlineData(595u, "mfsr")]
    [InlineData(22u, "xo_22")]
    [InlineData(534u, "lwbrx")]
    [InlineData(24u, "slw")]
    [InlineData(536u, "srw")]
    [InlineData(11u, "mulhwu")]
    [InlineData(523u, "mulhwu")]
    [InlineData(75u, "mulhw")]
    [InlineData(587u, "mulhw")]
    public void OpcodesSharingNineBitsStayDistinct(uint xo, string mnemonic) =>
        Assert.Equal(mnemonic, Decode(XForm(4, 4, 5, xo)).Mnemonic);

    [Theory]
    [InlineData(38u, true)] // psq_lux
    [InlineData(39u, true)] // psq_stux
    [InlineData(6u, false)] // psq_lx
    [InlineData(7u, false)] // psq_stx
    [InlineData(21u, false)] // ps_add
    public void IndexedQuantizedUpdatesWriteTheBase(uint xo, bool writesBase)
    {
        // w and gqr sit above the six-bit opcode
        foreach (var format in new uint[] { 0, 0x380, 0x400, 0x780 })
        {
            if (xo == 21 && format != 0) continue;
            var word = XForm(3, 4, 5, xo, primary: 4) | format;
            Assert.Equal(writesBase, PpcRegisterEffects.MayWriteGpr(word, 4));
            Assert.False(PpcRegisterEffects.MayWriteGpr(word, 3));
            Assert.False(PpcRegisterEffects.MayWriteGpr(word, 5));
        }
    }

    [Theory]
    [InlineData(5u, 4u, new[] { 5 })]
    [InlineData(5u, 5u, new[] { 5, 6 })]
    [InlineData(5u, 12u, new[] { 5, 6, 7 })]
    [InlineData(30u, 16u, new[] { 0, 1, 30, 31 })]
    [InlineData(5u, 0u, new[] { 5, 6, 7, 8, 9, 10, 11, 12 })]
    public void StringLoadImmediateWritesEveryLoadedRegister(uint first, uint count, int[] loaded)
    {
        var word = XForm(first, 20, count, 597);
        var written = Enumerable.Range(0, 32).Where(r => PpcRegisterEffects.MayWriteGpr(word, r));
        Assert.Equal(loaded.Append(20).Order(), written);
    }

    [Fact]
    public void StringLoadIndexedCanWriteAnyRegister()
    {
        var word = XForm(5, 20, 21, 533);
        Assert.All(Enumerable.Range(0, 32), r => Assert.True(PpcRegisterEffects.MayWriteGpr(word, r)));
    }

    [Theory]
    [InlineData(0x60000000u, false)] // nop
    [InlineData(0x7C632914u, true)] // adde r3,r3,r5
    [InlineData(0x7C630190u, true)] // subfze r3,r3
    [InlineData(0x7C6428EEu, true)] // lbzux r3,r4,r5
    [InlineData(0x7CC328EEu, true)] // lbzux r6,r3,r5
    [InlineData(0x7C4644AAu, true)] // lswi r2,r6,8
    [InlineData(0x10C3284Cu, true)] // psq_lux f6,r3,r5
    public void JumpTableBoundIsNotProvenAfterTheIndexIsRewritten(uint rewrite, bool expectGuessed)
    {
        // cmplwi r3,2 / bgt +0x7C / rewrite / slwi r3,r3,2 / lis r12 / addi r12 / lwzx r0,r12,r3 / mtctr r0 / bctr
        uint[] words = [0x28030002u, 0x4181007Cu, rewrite, 0x5463103Au, 0x3D808000u, 0x398C0100u, 0x7C0C182Eu, 0x7C0903A6u, 0x4E800420u];
        var ordered = words.Select((word, i) => PpcDecoder.Decode(Base + (uint)(i * 4), word)).ToList();
        var index = ordered.Select((ins, i) => (ins.Address, i)).ToDictionary(x => x.Address, x => x.i);
        var image = TranslatorCppTestHarness.CreateImage(
            (Base + 0x100, Base + 0x40),
            (Base + 0x104, Base + 0x50),
            (Base + 0x108, Base + 0x60));

        Assert.True(JumpTableDetector.TryRecognize(
            ordered, index, ordered[^1].Address, Base, Base + 0x100, image, out _, out var guessed));
        Assert.Equal(expectGuessed, guessed);
    }
}
