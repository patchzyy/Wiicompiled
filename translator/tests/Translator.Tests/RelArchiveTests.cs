using System.Buffers.Binary;
using Translator.Core.NewGame;
using Xunit;

namespace Translator.Tests;

public sealed class RelArchiveTests
{
    [Fact]
    public void ReadsOnlyModulesAndPreservesMemberWrappers()
    {
        var archive = Archive();
        var modules = RelArchive.Parse(archive);
        Assert.Equal(2, modules.Count);
        Assert.Equal("rels/a.rel", modules[0].Name);
        Assert.Equal(new byte[] { 1, 2 }, modules[0].Data);
        Assert.Equal("b.REL.lz", modules[1].Name);
        Assert.Equal(new byte[] { 0x10, 1, 0, 0, 0, 3 }, modules[1].Data);
    }

    [Fact]
    public void ReportsUnsupportedArchivesInsteadOfLosingTheirModules()
    {
        var error = Assert.Throws<InvalidDataException>(() => RelArchive.Parse("other"u8.ToArray(), "files/rels.arc"));
        Assert.Contains("files/rels.arc", error.Message);
    }

    [Fact]
    public void RejectsOverlappingPayloadsEvenIfTheirCombinedSizeFits()
    {
        var bytes = Archive();
        BinaryPrimitives.WriteInt32BigEndian(bytes.AsSpan(84), 129);
        Assert.Throws<InvalidDataException>(() => RelArchive.Parse(bytes));
    }

    [Fact]
    public void RejectsPayloadInPaddingBeforeTheDataRegion()
    {
        var bytes = Archive();
        BinaryPrimitives.WriteInt32BigEndian(bytes.AsSpan(60), 124);
        Assert.Throws<InvalidDataException>(() => RelArchive.Parse(bytes));
    }

    [Theory]
    [InlineData(4, int.MaxValue)]
    [InlineData(8, 60)]
    [InlineData(12, 32)]
    [InlineData(12, int.MaxValue)]
    [InlineData(40, int.MaxValue)]
    [InlineData(48, 1)]
    [InlineData(52, 6)]
    [InlineData(56, 0xFFFFFF)]
    [InlineData(60, -1)]
    [InlineData(64, int.MaxValue)]
    [InlineData(68, 0x0200000C)]
    [InlineData(92 + 1, 0x2E2E0000)]
    [InlineData(92 + 6, 0x612F622E)]
    public void RejectsMalformedTablesAndUnsafePaths(int offset, int value)
    {
        var bytes = Archive();
        BinaryPrimitives.WriteInt32BigEndian(bytes.AsSpan(offset), value);
        Assert.Throws<InvalidDataException>(() => RelArchive.Parse(bytes));
    }

    private static byte[] Archive()
    {
        byte[] bytes = [.. new byte[128], 1, 2, 0x10, 1, 0, 0, 0, 3];
        var names = "\0rels\0a.rel\0note\0b.REL.lz\0"u8;
        int[] words =
        [
            0x55AA382D, 32, 60 + names.Length, 128, 0, 0, 0, 0,
            0x01000000, 0, 5,
            0x01000001, 0, 4,
            6, 128, 2,
            12, 130, 0,
            17, 130, 6
        ];
        for (var i = 0; i < words.Length; i++)
            BinaryPrimitives.WriteInt32BigEndian(bytes.AsSpan(i * 4), words[i]);
        names.CopyTo(bytes.AsSpan(92));
        return bytes;
    }
}
