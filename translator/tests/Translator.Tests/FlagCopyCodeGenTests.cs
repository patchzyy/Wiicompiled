using System.Buffers.Binary;
using Translator.Core.Loading;
using Translator.Core.Translation;
using Xunit;

namespace Translator.Tests;

public class FlagCopyCodeGenTests
{
    private static string Translate(int replace = -1, uint word = 0, uint value = 6, uint mask = 0)
    {
        var words = new uint[51];
        for (var i = 0; i < 10; ++i)
        {
            words[i * 5] = 0xA0040000u | (value << 21) | ((uint)i * 2); // lhz value,offset(r4)
            words[i * 5 + 1] = 0xB0050000u | (value << 21) | (8u + (uint)i * 2); // sth value,offset+8(r5)
            words[i * 5 + 2] = 0x2C000000u | (value << 16); // cmpwi value,0
            words[i * 5 + 3] = 0x41820008u; // beq +8
            words[i * 5 + 4] = (i == 2 ? 0x64000000u : 0x60000000u) | (mask << 21) | (mask << 16) | (1u << i);
        }
        words[^1] = 0x4E800020u;
        if (replace >= 0) words[5 * 5 + replace] = word;

        var memory = new byte[words.Length * 4];
        for (var i = 0; i < words.Length; ++i)
            BinaryPrimitives.WriteUInt32BigEndian(memory.AsSpan(i * 4), words[i]);
        var range = AddressRange.FromStartAndSize(MemoryLayout.RamBase, (uint)memory.Length);
        var image = new ProgramImage(memory, range, range, default, "flag-copy");
        return new FunctionTranslator(image).Translate(MemoryLayout.RamBase, TranslationOptions.Default).CxxCode;
    }

    [Fact]
    public void LeavesRangeSetupAndFinalLiveCompareInTranslatedCode()
    {
        var code = Translate();
        Assert.Contains("TryCopy16WithFlags<0x2u, 0x40000u, 0x8u, 0x10u, 0x20u, 0x40u, 0x80u, 0x100u>((r4 + 2), (r5 + 10), r6, r0)", code);
        Assert.Contains("goto loc_800000B4;", code);
        Assert.Contains("ReadResolved16(", code);
        Assert.Contains("WriteResolved16(", code);
        Assert.Contains("SetCRResident(", code);
    }

    [Theory]
    [InlineData(0, 0xA0C4000Cu)] // source gap
    [InlineData(1, 0xB0C50014u)] // destination gap
    [InlineData(1, 0xB0E50012u)] // store r7
    [InlineData(2, 0x2C060001u)] // compare with one
    [InlineData(2, 0x2C860000u)] // compare into a different CR field
    [InlineData(3, 0x40820008u)] // bne
    [InlineData(4, 0x68000020u)] // xori
    [InlineData(4, 0x60060020u)] // change the loaded register
    [InlineData(4, 0x60E00020u)] // another accumulator
    public void RejectsMismatchedLanes(int replace, uint word)
    {
        Assert.DoesNotContain("TryCopy16WithFlags", Translate(replace, word));
    }

    [Theory]
    [InlineData(4u, 0u)]
    [InlineData(5u, 0u)]
    [InlineData(6u, 4u)]
    [InlineData(6u, 5u)]
    [InlineData(6u, 6u)]
    public void RejectsRegisterAliases(uint value, uint mask)
    {
        Assert.DoesNotContain("TryCopy16WithFlags", Translate(value: value, mask: mask));
    }
}
