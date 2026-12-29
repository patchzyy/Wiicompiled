using System.Buffers.Binary;
using Translator.Core.Loading;
using Translator.Core.NewGame;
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
    public void InternalSda21IsIgnoredOnlyAfterValidatingTheInstruction()
    {
        var bytes = Module();
        Put(bytes, 0xe8, 0x8b, 0x200 | (uint)R_PPC_EMB_SDA21);
        var module = RsoFile.Parse("test.rso", bytes, sel: false);
        Assert.DoesNotContain(module.Relocations, r => r.Type == R_PPC_EMB_SDA21);
        Put(bytes, 0xe8, 0xa1);
        var error = Assert.Throws<InvalidDataException>(() => RsoFile.Parse("test.rso", bytes, sel: false));
        Assert.Contains("file-backed section", error.Message);
    }

    [Fact]
    public void EmptyTablesMayPointToTheEndOfTheFile()
    {
        var bytes = Module();
        var end = (uint)bytes.Length;
        Put(bytes, 0x30, end, 0);
        Put(bytes, 0x40, end, 0, end);
        var file = RsoFile.Parse("test.rso", bytes, sel: false);
        Assert.Empty(file.Exports);
        Assert.True(Assert.Single(file.Relocations).External);
        Put(bytes, 0x48, end + 1);
        Assert.Throws<InvalidDataException>(() => RsoFile.Parse("test.rso", bytes, sel: false));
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
        Put(bytes, 0x78, 0, 8);
        var error = Assert.Throws<InvalidDataException>(() => RsoFile.Parse("test.rso", bytes, sel: false));
        Assert.Contains("single section", error.Message);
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
    [InlineData(0x14, 4u)] // nonempty module name in header
    [InlineData(0x18, 2u)] // unknown rso version
    [InlineData(0x1c, 0u)] // missing bss
    [InlineData(0x1c, uint.MaxValue)] // oversized bss
    [InlineData(0x20, 0xff000000u)] // invalid prolog section
    [InlineData(0x24, 0x10u)] // entry one past text
    [InlineData(0x30, uint.MaxValue)] // relocation table outside file
    [InlineData(0x38, 0x58u)] // no-op relocation overlaps section entries
    [InlineData(0x3c, 11u)] // partial relocation
    [InlineData(0x44, 31u)] // partial export
    [InlineData(0x50, 13u)] // partial import
    [InlineData(0x58, 0x80u)] // reserved section zero
    [InlineData(0x60, 0x108u)] // truncated section
    [InlineData(0x60, 0x50u)] // section in header
    [InlineData(0x60, 0x7cu)] // section crosses section table
    [InlineData(0xa0, uint.MaxValue)] // overflowing name offset
    [InlineData(0xb8, 5u)] // unknown export section
    [InlineData(0xb8, 0xf1u)] // special extabindex id is only for sels
    [InlineData(0xd8, 1u)] // misaligned import list
    [InlineData(0xd8, 12u)] // list skips its only relocation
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
    public void ExternalPatchesMustBeReachableFromTheirImportList()
    {
        var bytes = new byte[0x13c];
        Module().CopyTo(bytes, 0);
        Put(bytes, 0x3c, 36);
        Put(bytes, 0x4c, 0x124, 24, 0xdc);
        Put(bytes, 0x10c, 0x84, 1, 0, 0x8c, 0x101, 0);
        Put(bytes, 0x124, 0, 0, 0, 9, 0, 24);
        "b\0"u8.CopyTo(bytes.AsSpan(0xe5));
        var file = RsoFile.Parse("grouped.rso", bytes, sel: false);
        Assert.Equal(new uint[] { 0, 0, 1 }, file.Relocations.Where(r => r.External).Select(r => r.Index));

        Put(bytes, 0x110, 0x101);
        Put(bytes, 0x11c, 1);
        Put(bytes, 0x138, 12);
        var error = Assert.Throws<InvalidDataException>(() => RsoFile.Parse("split.rso", bytes, sel: false));
        Assert.Contains("outside its import list", error.Message);
    }

    private static byte[] Sel()
    {
        var sel = new byte[0xa0];
        Put(sel, 8, 2, 0x58);
        Put(sel, 0x40, 0x68, 16, 0x78);
        Put(sel, 0x68, 0, 0, 1, 0);
        "external"u8.CopyTo(sel.AsSpan(0x78));
        return sel;
    }

    private static byte[] SmallDataSel()
    {
        var sel = new byte[0x120];
        Put(sel, 8, 14, 0x58);
        Put(sel, 0x40, 0xc8, 48, 0xf8);
        Put(sel, 0xc8, 0, 0, 8, 0, 9, 0x80018000, 0xfff1, 0, 20, 0x80027ffc, 0xfff1, 0);
        "external\0_SDA_BASE_\0_SDA2_BASE_\0"u8.CopyTo(sel.AsSpan(0xf8));
        return sel;
    }

    [Theory]
    [InlineData(true, false)]
    [InlineData(false, false)]
    [InlineData(true, true)]
    [InlineData(false, true)]
    public void ConflictingSmallDataExportsAreAmbiguousOnlyForSda21(bool reverse, bool differentSection)
    {
        var dol = SyntheticDolFactory.Create(0x80004000, 0, 0,
            SyntheticDolFactory.Text(0, 0x80004000, 0x4e800020),
            SyntheticDolFactory.Data(6, 0x80010000, new byte[8]),
            SyntheticDolFactory.Data(7, 0x80010008, new byte[8]));
        var first = SmallDataSel();
        var reduced = SmallDataSel();
        Put(reduced, 0x44, 16);
        if (differentSection)
        {
            // the end of sdata and start of sdata2 share an address but require different registers.
            Put(first, 0x44, 16);
            Put(first, 0xcc, 8);
            Put(reduced, 0xd0, 9);
        }
        (string, byte[])[] sels = [("first.sel", first), ("reduced.sel", reduced)];
        if (reverse) Array.Reverse(sels);
        var raw = Module();
        var image = Assert.Single(RsoLinker.Link(dol, [], [("caller.rso", raw)], sels));
        Assert.Equal(differentSection ? 0x80010087u : 0x8001007fu, BinaryPrimitives.ReadUInt32BigEndian(image.Data.AsSpan(0x80)));
        Put(raw, 0x94, 0x807fabcd);
        Put(raw, 0x100, 0x94, (uint)R_PPC_EMB_SDA21, 4);
        var error = Assert.Throws<InvalidDataException>(() => RsoLinker.Link(dol, [], [("caller.rso", raw)], sels));
        Assert.Contains("ambiguous RSO import 'external'", error.Message);
    }

    [Fact]
    public void SmallDataImportsPatchTheContainingInstructionUsingTheExportersBase()
    {
        var dol = SyntheticDolFactory.Create(0x80004000, 0, 0,
            SyntheticDolFactory.Text(0, 0x80004000, 0x4e800020),
            SyntheticDolFactory.Data(6, 0x80010000, new byte[8]),
            SyntheticDolFactory.Data(7, 0x80020000, new byte[8]));
        var sel = SmallDataSel();
        var raw = Module();
        Put(raw, 0x94, 0x807fabcd);
        uint Link(uint section, uint offset)
        {
            Put(sel, 0xd0, section);
            Put(raw, 0x100, offset, (uint)R_PPC_EMB_SDA21, 4);
            var image = Assert.Single(RsoLinker.Link(dol, [], [("caller.rso", raw)], [("symbols.sel", sel)]));
            return BinaryPrimitives.ReadUInt32BigEndian(image.Data.AsSpan(0x94));
        }

        Assert.Equal(0x806d8004u, Link(8, 0x94));
        Assert.Equal(0x80628008u, Link(9, 0x95));
        Assert.Equal(0x80600004u, Link(10, 0x96));
        Assert.Equal(0x80600004u, Link(13, 0x97));
        Put(sel, 0x44, 16);
        Assert.Equal(0x806dabcdu, Link(8, 0x97));
        Put(raw, 0xf4, 0x96, (uint)R_PPC_ADDR16_LO, 0x1234);
        Assert.Equal(0x806d1234u, Link(8, 0x97));
        Assert.Throws<InvalidDataException>(() => Link(1, 0x94));
    }

    [Fact]
    public void ExternalRelocationsFollowImportOrderEvenWhenTheirListsAreReversed()
    {
        var dol = SyntheticDolFactory.Create(0x80004000, 0, 0,
            SyntheticDolFactory.Text(0, 0x80004000, 0x4e800020),
            SyntheticDolFactory.Data(6, 0x80010000, new byte[8]));
        var raw = new byte[0x150];
        Module().CopyTo(raw, 0);
        Put(raw, 0x3c, 24);
        Put(raw, 0x4c, 0x118, 24, 0x130);
        Put(raw, 0x100, 0x80, 0x101, 0, 0x80, 1, 4);
        Put(raw, 0x118, 0, 0, 12, 9, 0, 0);
        "external\0_SDA_BASE_\0"u8.CopyTo(raw.AsSpan(0x130));
        var image = Assert.Single(RsoLinker.Link(dol, [], [("caller.rso", raw)], [("symbols.sel", SmallDataSel())]));
        Assert.Equal(0x80018000u, BinaryPrimitives.ReadUInt32BigEndian(image.Data.AsSpan(0x80)));
    }

    [Fact]
    public void SmallDataRelocationsPrecedeOrdinaryPatchesForTheSameImport()
    {
        var dol = SyntheticDolFactory.Create(0x80004000, 0, 0,
            SyntheticDolFactory.Text(0, 0x80004000, 0x4e800020),
            SyntheticDolFactory.Data(6, 0x80010000, new byte[8]));
        var raw = new byte[0x118];
        Module().CopyTo(raw, 0);
        Put(raw, 0x3c, 24);
        Put(raw, 0x94, 0x807fabcd);
        foreach (var first in new[] { 0x100, 0x10c })
        {
            Put(raw, first, 0x94, (uint)R_PPC_EMB_SDA21, 4);
            Put(raw, first == 0x100 ? 0x10c : 0x100, 0x96, (uint)R_PPC_ADDR16_LO, 4);
            var image = Assert.Single(RsoLinker.Link(dol, [], [("caller.rso", raw)], [("symbols.sel", SmallDataSel())]));
            Assert.Equal(0x806d0004u, BinaryPrimitives.ReadUInt32BigEndian(image.Data.AsSpan(0x94)));
        }
    }

    [Fact]
    public void DistantRsoImportsReachDolFunctionsThroughTheSharedBranchTable()
    {
        var dol = SyntheticDolFactory.Create(0x80004000, 0, 0, SyntheticDolFactory.Text(0, 0x80004000, 0x60000000, 0x4e800020));
        var padding = SyntheticRelFactory.Load(1, [0x4e800020], [0], bssSize: 0x604000 - 0xa0);
        var raw = Module();
        Put(raw, 0x94, 0x48000001);
        Put(raw, 0x100, 0x94, (uint)R_PPC_REL24, 4);
        var images = RsoLinker.Link(dol, [(padding, null)], [("caller.rso", raw)], [("symbols.sel", Sel())]);
        var caller = images[1];
        var call = BinaryPrimitives.ReadUInt32BigEndian(caller.Data.AsSpan(0x94));
        Assert.Equal(0x48000001u, call & 0xfc000003);
        Assert.Equal(MemoryLayout.RelHomes, SignatureCode.BranchTarget(caller.BaseAddress + 0x94, call));
        var branch = BinaryPrimitives.ReadUInt32BigEndian(images[0].BranchIsland);
        Assert.Equal(0x48000000u, branch & 0xfc000003);
        Assert.Equal(0x80004004u, SignatureCode.BranchTarget(MemoryLayout.RelHomes, branch));
    }

    [Fact]
    public void LinkedImagesUseTheDolExportAndRelocateCodeAndBssAtTheirOwnHomes()
    {
        var dol = SyntheticDolFactory.Create(0x80004000, 0, 0, SyntheticDolFactory.Text(0, 0x80004000, 0x4e800020));
        var sel = Sel();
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
    public void SelExtabIndexExportsAreRelativeToTheDolExceptionTableIndex()
    {
        var dol = SyntheticDolFactory.Create(0x80004000, 0, 0,
            SyntheticDolFactory.Text(0, 0x80004000, 0x4e800020),
            SyntheticDolFactory.Data(1, 0x80008000, new byte[0x20]));
        var sel = Sel();
        Put(sel, 0x6c, 0x10, 0xf1);
        var image = Assert.Single(RsoLinker.Link(dol, [], [("a.rso", Module())], [("symbols.sel", sel)]));
        Assert.Equal(0x8000808fu, BinaryPrimitives.ReadUInt32BigEndian(image.Data.AsSpan(0x80)));
    }

    [Fact]
    public void AdjacentSectionExportsOfTheSameAddressAreNotAmbiguous()
    {
        var dol = SyntheticDolFactory.Create(0x80004000, 0, 0, SyntheticDolFactory.Text(0, 0x80004000, 0x4e800020));
        var provider = Module();
        Put(provider, 0x38, 0, 0);
        Put(provider, 0xa0, 5, 8, 1);
        Put(provider, 0xb0, 5, 0, 2);
        "external\0"u8.CopyTo(provider.AsSpan(0xc5));
        var images = RsoLinker.Link(dol, [], [("provider.rso", provider), ("caller.rso", Module())], []);
        Assert.Equal(images[0].BaseAddress + 0x88u + 0x7fu, BinaryPrimitives.ReadUInt32BigEndian(images[1].Data.AsSpan(0x80)));
    }

    [Fact]
    public void RelModuleIdsAndRsoHashesDoNotResolveEachOthersImports()
    {
        var dol = SyntheticDolFactory.Create(0x80004000, 0, 0, SyntheticDolFactory.Text(0, 0x80004000, 0x4e800020));
        var provider = Module();
        "external\0"u8.CopyTo(provider.AsSpan(0xc5));
        Put(provider, 0x38, 0, 0);
        var id = Assert.Single(RsoLinker.Link(dol, [], [("provider.rso", provider)], [])).Module.Id;
        var rel = RelFile.Parse("provider.rel", SyntheticRelFactory.CreateBytes(id, [0x4e800020], [0]), floating: true);
        var caller = RelFile.Parse("caller.rel", SyntheticRelFactory.CreateBytes(id == 1 ? 2u : 1u, [0x4e800020], [0], 0,
            new RelRelocation(id, R_PPC_ADDR32, SyntheticRelFactory.Data, 0, SyntheticRelFactory.Code, 0)), floating: true);
        (string, byte[])[] rsos = [("provider.rso", provider), ("caller.rso", Module())];

        var error = Assert.Throws<InvalidDataException>(() => RsoLinker.Link(dol, [(caller, null)], rsos, []));
        Assert.Contains($"needs module {id}", error.Message);
        var images = RsoLinker.Link(dol, [(rel, null), (caller, null)], rsos, []);
        Assert.Equal(images[0].BaseAddress + SyntheticRelFactory.CodeOffset,
            BinaryPrimitives.ReadUInt32BigEndian(images[1].Data.AsSpan((int)SyntheticRelFactory.CodeOffset + 4)));
        Assert.Equal(images[2].BaseAddress + 0x8cu + 0x7fu, BinaryPrimitives.ReadUInt32BigEndian(images[3].Data.AsSpan(0x80)));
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
