using System.Buffers.Binary;
using Translator.Core.Loading;
using Translator.Core.Parsing.Rel;
using static Translator.Core.Parsing.Rel.RelocationType;
using static Translator.Tests.SyntheticRelFactory;

namespace Translator.Tests;

public sealed class RelLinkerTests
{
    private const uint Blr = 0x4E800020, Bl = 0x48000001;

    [Fact]
    public void ModulesGetTheirOwnHomesAndPointAtEachOther()
    {
        var first = Load(1, [Bl, Blr], [0, 0], bssSize: 0x40, relocations:
        [
            new(2, R_PPC_REL24, Code, 0, Code, 4),
            new(2, R_PPC_ADDR32, Data, 0, Data, 0),
            new(1, R_PPC_ADDR32, Data, 4, Bss, 0x10)
        ]);
        var second = Load(2, [Blr, Blr], [0, 0], relocations:
        [
            new(1, R_PPC_ADDR32, Data, 0, Code, 4),
            new(0, R_PPC_ADDR32, Data, 4, 0, 0x80123456)
        ]);

        var images = RelLinker.Link([(first, null), (second, null)]);

        var a = images[0];
        var b = images[1];
        Assert.Equal(MemoryLayout.RelHomes, a.BaseAddress);
        Assert.Equal(0xA0u, first.BssOffset); // no relocations in between
        Assert.Equal(a.BaseAddress + 0x100, b.BaseAddress);
        Assert.Equal(b.BaseAddress + CodeOffset + 4, a.BaseAddress + CodeOffset + (Word(a, CodeOffset) & 0x03FFFFFC));
        Assert.Equal(b.BaseAddress + CodeOffset + 8, Word(a, CodeOffset + 8));
        Assert.Equal(a.BaseAddress + first.BssOffset + 0x10, Word(a, CodeOffset + 12));
        Assert.Equal(a.BaseAddress + CodeOffset + 4, Word(b, CodeOffset + 8));
        Assert.Equal(0x80123456u, Word(b, CodeOffset + 12));
        Assert.Equal(a.BaseAddress + CodeOffset, Assert.Single(a.EntryPoints));
        Assert.Equal(AddressRange.FromStartAndSize(a.BaseAddress + CodeOffset, 8), Assert.Single(a.ExecutableRanges));
    }

    [Theory]
    [InlineData(R_PPC_NONE, 0x80518004u, 0x48000001u)]
    [InlineData(R_RVL_NONE, 0x80518004u, 0x48000001u)]
    [InlineData(R_PPC_ADDR32, 0x80518004u, 0x80518004u)]
    [InlineData(R_PPC_ADDR24, 0x80518004u, 0x48518005u)]
    [InlineData(R_PPC_ADDR16, 0x80518004u, 0x80040001u)]
    [InlineData(R_PPC_ADDR16_LO, 0x80518004u, 0x80040001u)]
    [InlineData(R_PPC_ADDR16_HI, 0x80518004u, 0x80510001u)]
    [InlineData(R_PPC_ADDR16_HA, 0x80518004u, 0x80520001u)]
    [InlineData(R_PPC_ADDR14, 0x80518004u, 0x48008005u)]
    [InlineData(R_PPC_ADDR14_BRTAKEN, 0x80518004u, 0x48008005u)]
    [InlineData(R_PPC_ADDR14_BRNTAKEN, 0x80518004u, 0x48008005u)]
    [InlineData(R_PPC_REL24, 0x80518004u, 0x48017F85u)]
    [InlineData(R_PPC_REL24, 0x80500000u, 0x4BFFFF81u)]
    [InlineData(R_PPC_REL14, 0x80500090u, 0x48000011u)]
    [InlineData(R_PPC_REL14_BRTAKEN, 0x80500090u, 0x48000011u)]
    [InlineData(R_PPC_REL14_BRNTAKEN, 0x80500000u, 0x4800FF81u)]
    public void AppliesEveryRelocationOfTheSdk(RelocationType type, uint target, uint expected)
    {
        var rel = Load(1, [Bl], [0], relocations: [new(0, type, Code, 0, 0, target)]);
        Assert.Equal(expected, Word(rel.BuildImage(0x80500000), CodeOffset));
    }

    [Fact]
    public void ModuleAtAKnownAddressKeepsTheLayoutOfItsHeapBlock()
    {
        RelRelocation[] relocations = [new(1, R_PPC_ADDR32, Data, 0, Bss, 0)];
        var bytes = CreateBytes(1, [Blr], [0], 0x20, relocations);
        var rel = Load(1, [Blr], [0], 0x20, floating: false, relocations: relocations);
        var image = RelLinker.Link([(rel, 0x80500000)])[0];

        var bss = ((uint)bytes.Length + 0x20 + 0x1F) & ~0x1Fu;
        Assert.Equal(bss, rel.BssOffset);
        Assert.Equal(0x80500000 + bss, Word(image, CodeOffset + 4));
        Assert.Equal(bytes[0x88..], image.Data[0x88..bytes.Length]);
        Assert.Equal((int)bss + 0x20, image.Data.Length);
    }

    [Fact]
    public void ImageGrowsOnlyForModulesPastRam()
    {
        const int ramSize = 0x01A00000;
        var dol = SyntheticDolFactory.Create(0x80004000, sections: [SyntheticDolFactory.Text(0, 0x80004000, Blr)]);
        var images = RelLinker.Link([(Load(1, [Blr], [0]), 0x80500000), (Load(2, [Blr], [0]), null)]);

        Assert.Equal(ramSize, new ProgramImageBuilder().Build(dol, [images[0]], ramSize: ramSize).Memory.Length);
        var image = new ProgramImageBuilder().Build(dol, images, ramSize: ramSize);
        Assert.Equal(images[1].Range.End, image.MemoryEnd);
        Assert.Equal(new AddressRange(0x80500000, images[1].Range.End), image.RelRange);
        var code = image.GetOffset(images[1].BaseAddress + CodeOffset);
        Assert.Equal(Blr, BinaryPrimitives.ReadUInt32BigEndian(image.Memory.AsSpan(code)));
    }

    [Fact]
    public void RejectsModulesThatCannotBeLinked()
    {
        RelFile Plain(uint id) => Load(id, [Blr], [0]);

        Assert.Contains("module id 1", Fails((Plain(1), null), (Plain(1), null)));
        Assert.Contains("overlap at 0x80500040", Fails((Plain(1), 0x80500000), (Plain(2), 0x80500040)));
        Assert.Contains("needs module 9", Fails(
            (Load(1, [Blr], [0], relocations: [new(9, R_PPC_ADDR32, Data, 0, Data, 0)]), null)));
        Assert.Contains("cannot reach 0x80004000", Fails(
            (Load(1, [Bl], [0], relocations: [new(0, R_PPC_REL24, Code, 0, 0, 0x80004000)]), 0x82004000)));
        var unknown = Load(1, [Blr], [0], relocations: [new(0, (RelocationType)42, Data, 0, 0, 0)]);
        Assert.Throws<NotSupportedException>(() => unknown.BuildImage(0x80500000));

        static string Fails(params (RelFile, uint?)[] rels) =>
            Assert.Throws<InvalidDataException>(() => RelLinker.Link(rels)).Message;
    }

    [Fact]
    public void CompressedFilesAreExplained()
    {
        var path = Path.GetTempFileName();
        try
        {
            File.WriteAllBytes(path, [.. "Yaz0"u8, .. Enumerable.Repeat((byte)0xFF, 0x100)]);
            Assert.Contains("decompressed", Assert.Throws<InvalidDataException>(() => RelFile.Load(path)).Message);
        }
        finally
        {
            File.Delete(path);
        }
    }

    private static uint Word(RelImage image, uint offset) =>
        BinaryPrimitives.ReadUInt32BigEndian(image.Data.AsSpan((int)offset));
}
