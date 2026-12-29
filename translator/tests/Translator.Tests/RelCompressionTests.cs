using Translator.Core.NewGame;

namespace Translator.Tests;

public sealed class RelCompressionTests
{
    [Theory]
    [InlineData(0x10, 0x30)]
    [InlineData(0x11, 0x50)]
    public void ReadsExtendedSizeAndKeepsTheOriginalRunEncoding(int format, int run)
    {
        byte[] file = [(byte)format, 0, 0, 0, 9, 0, 0, 0, 0x10, 65, 66, 67, (byte)run, 2];
        Assert.Equal("ABCABCABC"u8.ToArray(), RelCompression.Decode(file));
    }

    [Theory]
    [InlineData(0x10)]
    [InlineData(0x11)]
    public void RejectsTruncatedZeroAndOversizedExtendedLengths(int format)
    {
        Assert.Throws<InvalidDataException>(() => RelCompression.Decode([(byte)format, 0, 0, 0, 3, 0, 0]));
        Assert.Throws<InvalidDataException>(() => RelCompression.Decode([(byte)format, 0, 0, 0, 0, 0, 0, 0]));
        Assert.Throws<InvalidDataException>(() => RelCompression.Decode([(byte)format, 0, 0, 0, 1, 0, 0, 4]));
    }
}
