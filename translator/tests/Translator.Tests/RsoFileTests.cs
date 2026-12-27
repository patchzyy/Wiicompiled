using System.Buffers.Binary;
using Translator.Core.Parsing.Rel;
using static Translator.Core.Parsing.Rel.RelocationType;

namespace Translator.Tests;

public sealed class RsoFileTests
{
    [Fact]
    public void ReadsFileRelativeEntriesAndPatchesWithoutMakingDataExecutable()
    {
        var bytes = Module();
        var module = RsoFile.Parse("test.rso", bytes, sel: false);
        Assert.Same(bytes, module.Raw);
        Assert.Equal("test.rso", module.Path);
        Assert.Equal(2, Assert.Single(module.Sections, s => s.Executable).Index);
        Assert.Equal(0x18u, module.BssSize);
        Assert.Equal(0u, module.Sections[3].FileOffset);
        Assert.Equal(new uint[] { 0x88, 0x8c, 0x90 }, module.EntryPoints);
        Assert.Equal(new RsoSymbol("data", 0, 1), module.Exports[0]);
        Assert.Equal(new RsoSymbol("function", 4, 2), module.Exports[1]);
        Assert.Equal(new RsoSymbol("external", 0, 0), Assert.Single(module.Imports));
        Assert.Equal(new RsoRelocation(0x88, 2, R_PPC_REL24, 4, false), module.Relocations[0]);
        Assert.Equal(new RsoRelocation(0x9e, 3, R_PPC_ADDR16_HA, 8, false), module.Relocations[1]);
        Assert.Equal(new RsoRelocation(0x80, 0, R_PPC_ADDR32, 0x7f, true), module.Relocations[2]);
    }

    [Fact]
    public void EpilogAndUnresolvedSelectCodeWhenPrologIsAbsent()
    {
        var bytes = Module();
        Put(bytes, 0x20, 0x00020400, 0, 4, 0);
        var module = RsoFile.Parse("test.rso", bytes, sel: false);
        Assert.Equal(new[] { 2, 4 }, module.Sections.Where(s => s.Executable).Select(s => s.Index));
        Assert.False(module.Sections[1].Executable);
    }

    [Fact]
    public void NoEntryPointsFallsBackToFirstFileBackedSection()
    {
        var bytes = Module();
        bytes.AsSpan(0x20, 16).Clear();
        var module = RsoFile.Parse("test.rso", bytes, sel: false);
        Assert.Empty(module.EntryPoints);
        Assert.Equal(1, Assert.Single(module.Sections, s => s.Executable).Index);
    }

    [Fact]
    public void SkipsDebugNamesForStrippedSections()
    {
        var bytes = Module();
        Put(bytes, 0xb4, 0x4321, 0);
        ".dwarf.x\0"u8.CopyTo(bytes.AsSpan(0xc5));
        var file = RsoFile.Parse("test.rso", bytes, sel: false);
        Assert.Equal("data", Assert.Single(file.Exports).Name);
    }

    [Fact]
    public void AbsoluteSymbolsNeedNoSection()
    {
        var bytes = Module();
        Put(bytes, 0xec, 0xfff101, 0x12345678);
        var module = RsoFile.Parse("test.rso", bytes, sel: false);
        Assert.Equal(new RsoRelocation(0x88, 0xfff1, R_PPC_ADDR32, 0x12345678, false), module.Relocations[0]);
    }

    [Fact]
    public void ShortHeaderReportsInvalidData()
    {
        Assert.Throws<InvalidDataException>(() => RsoFile.Parse("test.rso", new byte[0x57], sel: false));
    }

    [Fact]
    public void MultipleBssSectionsCannotShareOneAddress()
    {
        var bytes = Module();
        Put(bytes, 0x1c, 0x20);
        Put(bytes, 0x58, 0, 8);
        Assert.Throws<InvalidDataException>(() => RsoFile.Parse("test.rso", bytes, sel: false));
    }

    [Fact]
    public void SelExportsUseDolSectionNumbersOrAbsoluteValues()
    {
        var bytes = Module()[..0xd0];
        bytes.AsSpan(0x1c, 0x24).Clear();
        bytes.AsSpan(0x4c, 0x34).Clear();
        Put(bytes, 0xa4, 0x1234);
        Put(bytes, 0xb4, 0x12345678, 0xfff1);
        var sel = RsoFile.Parse("test.sel", bytes, sel: true);
        Assert.DoesNotContain(sel.Sections, s => s.Executable);
        Assert.Equal(new RsoSymbol("data", 0x1234, 1), sel.Exports[0]);
        Assert.Equal(new RsoSymbol("function", 0x12345678, 0xfff1), sel.Exports[1]);
        Assert.Empty(sel.Relocations);
    }

    [Theory]
    [InlineData(0x08, uint.MaxValue)] // overflowing section count
    [InlineData(0x1c, 0u)] // missing bss
    [InlineData(0x1c, uint.MaxValue)] // oversized bss
    [InlineData(0x20, 0xff000000u)] // invalid prolog section
    [InlineData(0x24, 0x10u)] // entry one past text
    [InlineData(0x30, uint.MaxValue)] // relocation table outside file
    [InlineData(0x3c, 11u)] // partial relocation
    [InlineData(0x44, 31u)] // partial export
    [InlineData(0x50, 13u)] // partial import
    [InlineData(0x60, 0x108u)] // truncated section
    [InlineData(0x60, 0x50u)] // section in header
    [InlineData(0x60, 0x7cu)] // section crosses section table
    [InlineData(0xa0, uint.MaxValue)] // overflowing name offset
    [InlineData(0xb8, 5u)] // unknown export section
    [InlineData(0xd8, 1u)] // misaligned import list
    [InlineData(0xd8, 24u)] // beyond external relocations
    [InlineData(0xe4, 0x01010101u)] // import name has no terminator before the next table
    [InlineData(0xec, 0x050au)] // unknown internal section
    [InlineData(0xf4, 0x9fu)] // last byte cannot hold a halfword
    [InlineData(0x100, uint.MaxValue)] // overflowing patch offset
    [InlineData(0x104, 0x101u)] // unknown import
    public void MalformedModulesFailDuringParsing(int offset, uint value)
    {
        var bytes = Module();
        Put(bytes, offset, value);
        var error = Assert.Throws<InvalidDataException>(() => RsoFile.Parse("broken.rso", bytes, sel: false));
        Assert.Contains("broken.rso", error.Message);
    }

    [Fact]
    public void LinkedImagesUseTheDolExportAndRelocateCodeAndBssAtTheirOwnHomes()
    {
        var dol = SyntheticDolFactory.Create(0x80004000, 0, 0, SyntheticDolFactory.Text(0, 0x80004000, 0x4e800020));
        var sel = new byte[0xa0];
        Put(sel, 8, 2, 0x58);
        Put(sel, 0x40, 0x68, 16, 0x78);
        Put(sel, 0x68, 0, 0, 1, 0);
        "external"u8.CopyTo(sel.AsSpan(0x78));
        var raw = Module();
        Put(raw, 0x88, 0x48000001);
        var image = Assert.Single(RsoLinker.Link(dol, [], [("a.rso", raw)], [("symbols.sel", sel)]));
        Assert.Equal(0x8000407fu, BinaryPrimitives.ReadUInt32BigEndian(image.Data.AsSpan(0x80)));
        Assert.Equal(0x48000005u, BinaryPrimitives.ReadUInt32BigEndian(image.Data.AsSpan(0x88)));
        var bss = image.BaseAddress + image.Module.BssOffset;
        Assert.Equal((ushort)((bss + 8 + 0x8000) >> 16), BinaryPrimitives.ReadUInt16BigEndian(image.Data.AsSpan(0x9e)));
        Assert.Equal(0u, BinaryPrimitives.ReadUInt32BigEndian(raw.AsSpan(0x80)));
        Assert.Contains(image.BaseAddress + 0x8c, image.EntryPoints);
        Put(sel, 0x68, 0, 0x80123456, 0xfff1);
        var absolute = Assert.Single(RsoLinker.Link(dol, [], [("a.rso", raw)], [("symbols.sel", sel)]));
        Assert.Equal(0x801234d5u, BinaryPrimitives.ReadUInt32BigEndian(absolute.Data.AsSpan(0x80)));
    }

    [Fact]
    public void ResolvesOtherModulesInEitherOrderAndRejectsMissingOrAmbiguousImports()
    {
        var dol = SyntheticDolFactory.Create(0x80004000, 0, 0, SyntheticDolFactory.Text(0, 0x80004000, 0x4e800020));
        var consumer = Module();
        var provider = Module();
        "external\0"u8.CopyTo(provider.AsSpan(0xc5));
        Put(provider, 0x38, 0, 0);
        foreach (var reverse in new[] { true, false })
        {
            (string, byte[])[] inputs = [("a.rso", consumer), ("b.rso", provider)];
            if (reverse) Array.Reverse(inputs);
            var pair = RsoLinker.Link(dol, [], inputs, []);
            var source = pair[reverse ? 1 : 0];
            var dest = pair[reverse ? 0 : 1];
            Assert.Equal(dest.BaseAddress + 0x8cu + 0x7fu, BinaryPrimitives.ReadUInt32BigEndian(source.Data.AsSpan(0x80)));
        }
        Assert.Contains("missing", Assert.Throws<InvalidDataException>(() =>
            RsoLinker.Link(dol, [], [("a.rso", consumer)], [])).Message);
        Assert.Throws<InvalidDataException>(() => RsoLinker.Link(dol, [], [("a.rso", provider), ("copy.rso", provider)], []));
        var different = provider.ToArray();
        different[0x90] = 1;
        Assert.Contains("ambiguous", Assert.Throws<InvalidDataException>(() =>
            RsoLinker.Link(dol, [], [("a.rso", consumer), ("b.rso", provider), ("c.rso", different)], [])).Message);
    }

    private static byte[] Module()
    {
        var bytes = new byte[0x10c];
        Put(bytes, 8, 5, 0x58);
        Put(bytes, 0x18, 1, 0x18, 0x02020200, 0, 4, 8);
        Put(bytes, 0x30, 0xe8, 24, 0x100, 12, 0xa0, 32, 0xc0, 0xd0, 12, 0xdc);
        Put(bytes, 0x60, 0x80, 8, 0x88, 16, 0, 0x18, 0x98, 8);
        Put(bytes, 0xa0, 0, 0, 1, 0, 5, 4, 2, 0);
        "data\0function\0"u8.CopyTo(bytes.AsSpan(0xc0));
        "external\0"u8.CopyTo(bytes.AsSpan(0xdc));
        Put(bytes, 0xe8, 0x88, 0x20a, 4, 0x9e, 0x306, 8);
        Put(bytes, 0x100, 0x80, 1, 0x7f);
        return bytes;
    }

    private static void Put(byte[] bytes, int offset, params uint[] words)
    {
        foreach (var word in words)
        {
            BinaryPrimitives.WriteUInt32BigEndian(bytes.AsSpan(offset), word);
            offset += 4;
        }
    }
}
