using System.Buffers.Binary;
using Translator.Core.CodeGen;
using Translator.Core.Loading;
using Translator.Core.Parsing.Dol;
using Translator.Core.Parsing.Rel;
using Xunit;

namespace Translator.Tests;

public class DolSectionLoadingTests
{
    private const int DataSizes = 0xAC;
    private const int BssAddress = 0xD8;
    private const int BssSize = 0xDC;

    [Theory]
    [InlineData(BssAddress, 0xFFFFFF00u, BssSize, 0x200u)]
    [InlineData(BssAddress, 0x80009000u, BssSize, 0x80000000u)]
    [InlineData(0x64, 0xFFFFFFFEu, DataSizes, 4u)] // data section 0
    [InlineData(0x1C, 0xFFFFFFFFu, DataSizes, 4u)] // file offset past the end
    [InlineData(DataSizes, 0x7FFFFFFFu, BssSize, 0u)]
    [InlineData(DataSizes, 0xFFFFFFFFu, BssSize, 0u)]
    public void BrokenHeadersAreInvalidData(int firstOffset, uint first, int secondOffset, uint second)
    {
        var bytes = SyntheticDolFactory.CreateBytes(0x80004000, 0x80009000, 0x40,
            SyntheticDolFactory.Data(0, 0x80008000, 1, 2, 3, 4));
        BinaryPrimitives.WriteUInt32BigEndian(bytes.AsSpan(firstOffset), first);
        BinaryPrimitives.WriteUInt32BigEndian(bytes.AsSpan(secondOffset), second);

        Assert.Throws<InvalidDataException>(() => DolFile.Load(new MemoryStream(bytes)));
    }

    [Fact]
    public void SectionMayEndExactlyAtTheEndOfTheFile()
    {
        var dol = SyntheticDolFactory.Create(0x80004000, sections: [SyntheticDolFactory.Data(0, 0x80008000, 1, 2, 3)]);

        Assert.Equal(new byte[] { 1, 2, 3 }, Assert.Single(dol.Sections).Data.ToArray());
    }

    [Theory]
    [InlineData(0x00004000u)]
    [InlineData(0x7FFFFFFEu)]
    [InlineData(0x817FFFFEu)]
    [InlineData(0x90000000u)]
    public void ImageNamesSectionsOutsideRam(uint address)
    {
        var data = SyntheticDolFactory.Create(0x80004000, sections: [SyntheticDolFactory.Data(5, address, 1, 2, 3, 4)]);
        var bss = SyntheticDolFactory.Create(0x80004000, address, 4);

        Assert.Contains(".data", Assert.Throws<InvalidOperationException>(() => new ProgramImageBuilder().Build(data)).Message);
        Assert.Contains(".bss", Assert.Throws<InvalidOperationException>(() => new ProgramImageBuilder().Build(bss)).Message);
    }

    [Fact]
    public void ImageKeepsInitializedBytesInsideBssAndAtTheEndOfRam()
    {
        var dol = SyntheticDolFactory.Create(0x80004000, 0x80008000, 0x100,
            SyntheticDolFactory.Data(5, 0x80008020, 1, 2, 3, 4),
            SyntheticDolFactory.Data(6, 0x817FFFFC, 5, 6, 7, 8));

        var memory = new ProgramImageBuilder().Build(dol).Memory;

        Assert.Equal(new byte[] { 0, 1, 2, 3, 4, 0 }, memory[0x801F..0x8025]);
        Assert.Equal(new byte[] { 5, 6, 7, 8 }, memory[^4..]);
    }

    [Fact]
    public void ModuleSymbolsAreAsciiAndUnique()
    {
        var dol = SyntheticDolFactory.Create(0x80004000, sections: [SyntheticDolFactory.Data(5, 0x80008000, 1, 2, 3, 4)]);
        var rels = RelLinker.Link(
        [
            (SyntheticRelFactory.Load(3, [0x4E800020], [0], name: "\u30B2"), null),
            (SyntheticRelFactory.Load(4, [0x4E800020], [0], name: "\u30E0"), null)
        ]);
        var folder = Directory.CreateTempSubdirectory("dol-section-loading-");
        try
        {
            DataSectionGenerator.Generate(dol, rels, Path.Combine(folder.FullName, "data.cpp"));

            var symbols = File.ReadAllLines(Path.Combine(folder.FullName, "data_blobs.S"))
                .Where(line => line.StartsWith(".globl kData_", StringComparison.Ordinal)).ToArray();
            Assert.Equal(3, symbols.Length);
            Assert.Equal(3, symbols.Distinct().Count());
            Assert.All(symbols, symbol => Assert.All(symbol, c => Assert.True(char.IsAscii(c))));
        }
        finally
        {
            folder.Delete(recursive: true);
        }
    }
}
