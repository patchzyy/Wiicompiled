using Translator.Core.Mods;
using Xunit;

namespace Translator.Tests;

public sealed class TranslatedCodeRangesTests
{
    [Theory]
    [InlineData(0x80001000u, 0x00001008u)]
    [InlineData(0x80001000u, 0xC0001008u)]
    [InlineData(0x90001000u, 0x10001008u)]
    [InlineData(0x90001000u, 0xD0001008u)]
    [InlineData(0x81A01000u, 0x81A01000u)]
    public void RejectsAliasedOrOverlappingCode(uint first, uint second)
    {
        var error = Assert.Throws<InvalidDataException>(() => TranslatedCodeRanges.Validate(
            [new(first, first + 12, "base"), new(second, second + 4, "overlay")]));
        Assert.Contains("base", error.Message);
        Assert.Contains("overlay", error.Message);
    }

    [Fact]
    public void AdjacentCodeAndFloatingHomesAreIndependent()
    {
        TranslatedCodeRanges.Validate([
            new(0x80001000, 0x80001008, "first"),
            new(0xC0001008, 0xC000100C, "second"),
            new(0x81A01000, 0x81A01008, "module"),
            new(0x01A01000, 0x01A01008, "unrelated")
        ]);
        Assert.Throws<InvalidDataException>(() =>
            TranslatedCodeRanges.Validate([new(0xFFFFFFFC, 0, "wrap")]));
    }
}
