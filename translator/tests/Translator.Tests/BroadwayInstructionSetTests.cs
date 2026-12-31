using Translator.Core.Disassembly;
using Translator.Core.Ir;
using Translator.Core.Lifting;
using Xunit;

namespace Translator.Tests;

public sealed class BroadwayInstructionSetTests
{
    [Fact]
    public void EveryInstructionOfTheConsoleIsTranslated()
    {
        var lifter = new PpcLifter();
        var missing = new List<string>();
        for (var primary = 0u; primary < 64; primary++)
        for (var low = 0u; low < 2048; low++)
        foreach (var registers in new[] { 0x00800000u, 0x00840000u, 0x00842800u, 0x02842800u, 0x00802800u })
        {
            var word = (primary << 26) | registers | low;
            if (!BroadwayInstructionSet.Contains(word)) continue;
            var lifted = lifter.Lift([PpcDecoder.Decode(0x80001000u, word)], allowUnsupported: true);
            missing.AddRange(lifted.SelectMany(static ins => ins.Ir).OfType<IrUndefined>()
                .Select(static ins => $"{ins.RawInstruction:X8} {ins.Reason}"));
        }

        Assert.Empty(missing);
    }

    // verified on wii hardware with both values of the length bit, including beanwii's first cmpd.
    [Theory]
    [InlineData(0x7D358000u, false)]
    [InlineData(0x7D358040u, true)]
    [InlineData(0x2D358000u, false, -32768)]
    [InlineData(0x29358000u, true, 32768)]
    public void BroadwayIgnoresCompareLengthBit(uint word, bool isUnsigned, int? immediate = null)
    {
        var right = immediate.HasValue ? IrValue.Imm(immediate.Value) : IrValue.Register("r16");
        var expected = new IrSetCrField(2, IrValue.Register("r21"), right, isUnsigned);
        var lifter = new PpcLifter();
        foreach (var encoding in new[] { word, word & ~0x00200000u })
        {
            Assert.True(BroadwayInstructionSet.Contains(encoding));
            var decoded = PpcDecoder.Decode(0x80004204u, encoding);
            var lifted = Assert.Single(lifter.Lift([decoded]));
            Assert.Equal(expected, Assert.Single(lifted.Ir));
        }
    }

    [Theory]
    [InlineData(0x00000000u)] // padding
    [InlineData(0x04000000u)]
    [InlineData(0x7C0018CEu)] // lvx, an altivec load
    [InlineData(0x84000000u)] // lwzu r0,0(0)
    [InlineData(0x84630000u)] // lwzu r3,0(r3)
    [InlineData(0x2C200000u, true)] // cmpwi r0, 0 with the length bit set
    [InlineData(0xEC000036u)]
    [InlineData(0x10000012u)]
    [InlineData(0x3F800000u, true)] // 1.0f reads as lis r28,0
    [InlineData(0x4E800020u, true)]
    [InlineData(0x7C0004ACu, true)] // sync
    [InlineData(0x7C632615u, true)] // addo. r3,r3,r4
    [InlineData(0x100007ECu, true)] // dcbz_l r0,r0
    public void DataIsToldApartFromInstructions(uint word, bool expected = false) =>
        Assert.Equal(expected, BroadwayInstructionSet.Contains(word));
}
