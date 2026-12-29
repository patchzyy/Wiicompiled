using System.Buffers.Binary;
using Translator.Core.CodeGen;
using Translator.Core.Loading;
using Translator.Core.NewGame;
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
    public void ReferenceMarkersAdvanceTheCursorWithoutPatchingOrImporting()
    {
        var bytes = CreateBytes(1, [Blr], [1, 2, 3], 0,
            new RelRelocation(0, R_DOLPHIN_MRKREF, Data, 4, 0, 0),
            new RelRelocation(0, R_PPC_ADDR32, Data, 8, 0, 0x80004000),
            new RelRelocation(9, R_DOLPHIN_MRKREF, Data, 12, 0, 0));
        var image = RelFile.Parse("markers.rel", bytes).BuildImage(0x80500000);
        Assert.Equal(2u, Word(image, CodeOffset + 8));
        Assert.Equal(0x80004000u, Word(image, CodeOffset + 12));
    }

    [Fact]
    public void SelfRelocationsFollowDolAndLoadedProvidersRegardlessOfTableOrder()
    {
        var bytes = CreateBytes(1, [Blr], [0, 0], 0,
            new RelRelocation(1, R_PPC_ADDR16_LO, Data, 2, Code, 0),
            new RelRelocation(1, R_PPC_ADDR16_LO, Data, 6, Code, 0),
            new RelRelocation(2, R_PPC_ADDR32, Data, 4, Code, 4),
            new RelRelocation(0, R_PPC_ADDR32, Data, 0, 0, 0xABCD1234));
        var provider = RelFile.Parse("provider.rel", CreateBytes(2, [Blr, Blr], [0]));
        var consumer = RelFile.Parse("order.rel", bytes);
        var image = RelLinker.Link([(provider, 0x80600000), (consumer, 0x80500000)])[1];
        Assert.Equal(0xABCD0080u, Word(image, CodeOffset + 4));
        Assert.Equal(0x80600080u, Word(image, CodeOffset + 8));
    }

    [Fact]
    public void OnlyTheFirstStreamForAnImportedModuleIsApplied()
    {
        var bytes = CreateBytes(1, [Blr], [0], 0,
            new RelRelocation(0, R_PPC_ADDR32, Data, 0, 0, 0x80004000),
            new RelRelocation(1, R_PPC_ADDR32, Data, 0, 0, 0x80005000));
        var imports = BinaryPrimitives.ReadInt32BigEndian(bytes.AsSpan(0x28));
        BinaryPrimitives.WriteUInt32BigEndian(bytes.AsSpan(imports + 8), 0);
        var image = RelFile.Parse("duplicate.rel", bytes).BuildImage(0x80500000);
        Assert.Equal(0x80004000u, Word(image, CodeOffset + 4));
    }

    [Fact]
    public void BssIsZeroAfterAllInitialRelocations()
    {
        var bytes = CreateBytes(1, [Blr], [0], 12,
            new RelRelocation(0, R_PPC_ADDR32, Bss, 0, 0, 0x80004000),
            new RelRelocation(1, R_PPC_ADDR32, Bss, 4, Code, 0),
            new RelRelocation(2, R_PPC_ADDR32, Bss, 8, Code, 0));
        var consumer = RelFile.Parse("consumer.rel", bytes, floating: true);
        var provider = RelFile.Parse("provider.rel", CreateBytes(2, [Blr], [0]), floating: true);
        var images = RelLinker.Link([(consumer, null), (provider, null)]);
        Assert.Equal(0u, Word(images[0], consumer.BssOffset));
        Assert.Equal(0u, Word(images[0], consumer.BssOffset + 4));
        Assert.Equal(0u, Word(images[0], consumer.BssOffset + 8));
    }

    [Fact]
    public void SkipsLongGapsAndResetsTheOffsetAtEachSection()
    {
        var rel = Load(1, [Blr], new uint[0x4001], relocations:
        [
            new(0, R_RVL_NONE, Data, 0xFFFF, 0, 0),
            new(0, R_PPC_ADDR32, Data, 0x10000, 0, 0x80201234),
            new(0, R_PPC_ADDR16_LO, Code, 2, 0, 0x80205678)
        ]);
        var image = rel.BuildImage(0x80500000);
        Assert.Equal(0x80201234u, Word(image, CodeOffset + 4 + 0x10000));
        Assert.Equal(0x4E805678u, Word(image, CodeOffset));
    }

    [Theory]
    [InlineData(0x1C, 4u)] // unknown header version
    [InlineData(0x2C, 7u)] // partial import
    [InlineData(0x30, 0xFF000000u)] // missing entry section
    [InlineData(0x34, 4u)] // prolog one past text
    [InlineData(0x4C, 0x80u)] // reserved section zero
    [InlineData(0x54, 0x59u)] // text overlaps the section table
    [InlineData(0x5C, 0u)] // second bss section
    [InlineData(0x8C, uint.MaxValue)] // bad stream offset
    [InlineData(0x90, 0x0000CAFFu)] // missing patch section
    [InlineData(0x90, 0x0000C900u)] // no section selected
    [InlineData(0x98, 0x00020102u)] // word spills into the next section
    [InlineData(0x98, 0x00030402u)] // halfword spills into the next section
    [InlineData(0x98, 0x000001FFu)] // missing symbol section
    [InlineData(0xA0, 0u)] // no stop record
    public void InvalidRelocationsAndLayoutsReportTheModule(int offset, uint value)
    {
        var bytes = CreateBytes(1, [Blr], [0], 0x20, new RelRelocation(1, R_PPC_ADDR32, Code, 0, Data, 0));
        BinaryPrimitives.WriteUInt32BigEndian(bytes.AsSpan(offset), value);
        var error = Assert.Throws<InvalidDataException>(() =>
            RelFile.Parse("broken.rel", bytes, floating: true).BuildImage(0x80500000));
        Assert.Contains("broken", error.Message);
    }

    [Fact]
    public void RequiresACompleteVersionedHeaderAndStopRecord()
    {
        var header = new byte[0x48];
        BinaryPrimitives.WriteUInt32BigEndian(header.AsSpan(0x1C), 3);
        Assert.Throws<InvalidDataException>(() => RelFile.Parse("truncated.rel", header));
        var bytes = CreateBytes(1, [Blr], [0], 0, new RelRelocation(0, R_PPC_ADDR32, Data, 0, 0, 0));
        Assert.Throws<InvalidDataException>(() => RelFile.Parse("truncated.rel", bytes[..^1]).BuildImage(0x80500000));
    }

    [Theory]
    [InlineData(1u, 0x40u)]
    [InlineData(2u, 0x48u)]
    public void OlderModulesEndTheRelocationsBeforeTheImportTable(uint version, uint table)
    {
        var bytes = CreateBytes(1, [Blr], [0], 0, new RelRelocation(0, R_PPC_ADDR32, Data, 0, 0, 0x80004000));
        bytes.AsSpan(0x4C, 32).CopyTo(bytes.AsSpan((int)table));
        BinaryPrimitives.WriteUInt32BigEndian(bytes.AsSpan(0x10), table);
        BinaryPrimitives.WriteUInt32BigEndian(bytes.AsSpan(0x1C), version);
        BinaryPrimitives.WriteUInt32BigEndian(bytes.AsSpan(0x28), 0xA0);
        bytes.AsSpan(0x90, 24).CopyTo(bytes.AsSpan(0x88));
        BinaryPrimitives.WriteUInt32BigEndian(bytes.AsSpan(0xA0), 0);
        BinaryPrimitives.WriteUInt32BigEndian(bytes.AsSpan(0xA4), 0x88);
        var image = RelFile.Parse("older.rel", bytes).BuildImage(0x80500000);
        Assert.Equal(0x80004000u, Word(image, CodeOffset + 4));

        // this import id has the same bytes as a stop record.
        bytes.AsSpan(0x90, 16).Clear();
        BinaryPrimitives.WriteUInt32BigEndian(bytes.AsSpan(0xA0), 0x0000CB00);
        var broken = RelFile.Parse("older.rel", bytes);
        Assert.Contains("unterminated", Assert.Throws<InvalidDataException>(() => broken.BuildImage(0x80500000)).Message);
    }

    [Fact]
    public void OneImportCannotUseTheNextImportsStopRecord()
    {
        var bytes = CreateBytes(1, [Blr], [0], 0,
            new RelRelocation(0, R_PPC_ADDR32, Data, 0, 0, 0x80004000),
            new RelRelocation(1, R_PPC_ADDR32, Data, 0, Code, 0));
        var secondStream = BinaryPrimitives.ReadInt32BigEndian(bytes.AsSpan(0x94));
        bytes.AsSpan(secondStream - 8, 8).Clear();
        var rel = RelFile.Parse("two.rel", bytes);
        Assert.Contains("unterminated", Assert.Throws<InvalidDataException>(() => rel.BuildImage(0x80500000)).Message);
    }

    [Theory]
    [InlineData(0x800u, 0x20u)]
    [InlineData(0x20u, 0x800u)]
    public void HomeRespectsBothModuleAndBssAlignment(uint align, uint bssAlign)
    {
        var bytes = CreateBytes(2, [Blr], [0], 0x20, new RelRelocation(2, R_PPC_ADDR32, Data, 0, Bss, 0));
        BinaryPrimitives.WriteUInt32BigEndian(bytes.AsSpan(0x40), align);
        BinaryPrimitives.WriteUInt32BigEndian(bytes.AsSpan(0x44), bssAlign);
        var module = RelFile.Parse("aligned.rel", bytes, floating: true);
        var image = RelLinker.Link([(Load(1, [Blr], [0]), null), (module, null)])[1];
        Assert.Equal(MemoryLayout.RelHomes + 0x800, image.BaseAddress);
        Assert.Equal(image.BaseAddress + module.BssOffset, Word(image, CodeOffset + 4));
        Assert.Equal(0u, Word(image, CodeOffset + 4) % bssAlign);
    }

    [Fact]
    public void FixedBssAlignmentUsesTheActualLoadAddress()
    {
        var bytes = CreateBytes(1, [Blr], [0], 0x20, new RelRelocation(1, R_PPC_ADDR32, Data, 0, Bss, 0));
        BinaryPrimitives.WriteUInt32BigEndian(bytes.AsSpan(0x44), 0x800);
        var module = RelFile.Parse("fixed.rel", bytes);
        var image = module.BuildImage(0x80500100);
        Assert.Equal(0x700u, image.Module.BssOffset);
        Assert.Equal(0x80500800u, Word(image, CodeOffset + 4));
        Assert.Equal(0x800u, module.BssOffset);
        Assert.Throws<InvalidDataException>(() => module.BuildImage(0x80500004));
    }

    [Fact]
    public void BranchTableAccountsForAlignmentPaddingItIntroduces()
    {
        var padding = Load(1, [Blr], [0], bssSize: 0x604000 - 0xA0);
        var bytes = CreateBytes(2, [Bl, Bl], [0], 0,
            new RelRelocation(0, R_PPC_REL24, Code, 0, 0, 0x80004000),
            new RelRelocation(0, R_PPC_REL24, Code, 4, 0, 0x80004400));
        BinaryPrimitives.WriteUInt32BigEndian(bytes.AsSpan(0x40), 0x1000);
        var module = RelFile.Parse("aligned.rel", bytes, floating: true);
        var caller = RelLinker.Link([(padding, null), (module, null)])[1];
        Assert.Equal(0x82005000u, caller.BaseAddress);
        for (uint offset = CodeOffset; offset < CodeOffset + 8; offset += 4)
            Assert.Equal(MemoryLayout.RelHomes + offset - CodeOffset,
                SignatureCode.BranchTarget(caller.BaseAddress + offset, Word(caller, offset)));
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
    public void DistantDolCallsAndTailBranchesShareReachableNonLinkingBranches()
    {
        const uint island = MemoryLayout.RelHomes;
        const uint target = 0x80004000;
        var first = Load(1, [Bl, Blr], [0], bssSize: 0x604000 - 0xA0, name: "rel_branches_2",
            relocations: [new(0, R_PPC_REL24, Code, 0, 0, target)]);
        var second = Load(2, [Bl, 0x48000000, Bl, Bl], [0], name: "REL_BRANCHES", relocations:
        [
            new(0, R_PPC_REL24, Code, 0, 0, target),
            new(0, R_PPC_REL24, Code, 4, 0, target),
            // originally in range until reserving the first branch moved the module.
            new(0, R_PPC_REL24, Code, 8, 0, target + 0x88),
            new(0, R_PPC_REL24, Code, 12, 0, target + 0x18C)
        ]);
        var images = RelLinker.Link([(first, null), (second, null)]);
        var caller = images[1];
        Assert.Equal(0x82004100u, caller.BaseAddress);
        Assert.Equal(new AddressRange(island, island + 8), images[0].ExecutableRanges.First());
        Assert.Contains(island + 4, images[0].EntryPoints);
        Assert.Contains(target + 0x88, images[0].EntryPoints);
        Assert.Equal(target, Branch(images[0], 0, true));
        Assert.Equal(island, Branch(caller, 0, true));
        Assert.Equal(island, Branch(caller, 4, false));
        Assert.Equal(island + 4, Branch(caller, 8, true));
        Assert.Equal(target + 0x18C, Branch(caller, 12, true));

        var dol = SyntheticDolFactory.Create(target, sections: [SyntheticDolFactory.Text(0, target, Blr)]);
        var image = new ProgramImageBuilder().Build(dol, images);
        Assert.Equal(island, image.RelRange.Start);
        var code = image.Memory.AsSpan(image.GetOffset(island), 8).ToArray();
        foreach (var offset in new[] { 0, 4 })
        {
            var word = BinaryPrimitives.ReadUInt32BigEndian(code.AsSpan(offset));
            Assert.Equal(0x48000000u, word & 0xFC000003);
            Assert.Equal(offset == 0 ? target : target + 0x88, SignatureCode.BranchTarget(island + (uint)offset, word));
        }

        var dir = Directory.CreateTempSubdirectory();
        try
        {
            DataSectionGenerator.Generate(dol, images, Path.Combine(dir.FullName, "data.cpp"));
            Assert.Equal(code, File.ReadAllBytes(Path.Combine(dir.FullName, "data_blobs", "rel_branches.bin")));
            Assert.True(File.Exists(Path.Combine(dir.FullName, "data_blobs", "rel_branches_2.bin")));
            Assert.True(File.Exists(Path.Combine(dir.FullName, "data_blobs", "REL_BRANCHES_2_2.bin")));
            Assert.Equal(2, File.ReadLines(Path.Combine(dir.FullName, "rel_modules.inc")).Count(l => l.StartsWith("REL_MODULE(")));
        }
        finally { dir.Delete(recursive: true); }

        static uint Branch(RelImage rel, uint offset, bool link)
        {
            var word = Word(rel, CodeOffset + offset);
            Assert.Equal(link ? Bl : 0x48000000u, word & 0xFC000003);
            return SignatureCode.BranchTarget(rel.BaseAddress + CodeOffset + offset, word);
        }
    }

    [Fact]
    public void DistantCallsChainThroughEveryIslandWithoutChangingLr()
    {
        const uint target = 0x80004000;
        const uint reach = 0x02000000;
        RelFile Padding(uint id) => Load(id, [Blr], [0], bssSize: reach - 0x100 - 0xA0);
        var caller = Load(3, [Bl, 0x48000000], [0], relocations:
        [
            new(0, R_PPC_REL24, Code, 0, 0, target),
            new(0, R_PPC_REL24, Code, 4, 0, target + 4)
        ]);
        var images = RelLinker.Link([(Padding(1), null), (Padding(2), null), (caller, null)]);
        var dol = SyntheticDolFactory.Create(target, sections: [SyntheticDolFactory.Text(0, target,
            0x3C208001, 0x3C408002, 0x3DA08003, Blr)]);
        var layout = new SignatureLayout(dol, images);
        for (uint offset = 0; offset < 8; offset += 4)
        {
            var pc = images[2].BaseAddress + CodeOffset + offset;
            var word = Word(images[2], CodeOffset + offset);
            Assert.Equal(offset == 0 ? Bl : 0x48000000u, word & 0xFC000003);
            Assert.Equal(target + offset, SignatureCode.BranchTarget(pc, word, layout.BranchTargets));
            foreach (var owner in images.Reverse())
            {
                pc = SignatureCode.BranchTarget(pc, word);
                Assert.Equal(MemoryLayout.RelHomes + (owner.Module.Id - 1) * reach + offset, pc);
                Assert.Contains(pc, owner.EntryPoints);
                Assert.Equal(new AddressRange(owner.IslandStart, owner.IslandStart + 8), owner.ExecutableRanges.First());
                word = BinaryPrimitives.ReadUInt32BigEndian(owner.BranchIsland.AsSpan((int)offset));
                Assert.Equal(0x48000000u, word & 0xFC000003);
            }
            Assert.Equal(target + offset, SignatureCode.BranchTarget(pc, word));
        }
    }

    [Fact]
    public void SdkCallsAndGlobalsMatchAcrossNearAndDistantModules()
    {
        const uint callee = 0x80004010;
        var dol = SyntheticDolFactory.Create(0x80004000, sections: [SyntheticDolFactory.Text(0, 0x80004000,
            0x3C208001, 0x3C408002, 0x3DA08003, Blr, 0x38600007, Blr)]);
        var padding = Load(1, [Blr], [0], bssSize: 0x607F00 - 0xA0);
        // the second lis/addi pair has the same bits as the far address but no relocation.
        var module = Load(2, [0x3C600000, 0x38630000, 0x3C808201, 0x38848098, Bl, Blr], [0], relocations:
        [
            new(2, R_PPC_ADDR16_HA, Code, 2, Data, 0),
            new(2, R_PPC_ADDR16_LO, Code, 6, Data, 0),
            new(0, R_PPC_REL24, Code, 16, 0, callee)
        ]);
        var near = RelLinker.Link([(module, null)]);
        var far = RelLinker.Link([(padding, null), (module, null)]);
        Assert.Equal(0x82008000u, far[1].BaseAddress);

        SdkSignature Caller(IReadOnlyList<RelImage> images)
        {
            var start = images[^1].BaseAddress + CodeOffset;
            var map = FunctionMap.Parse(["80004010 callee", $"{start:x8} caller", $"{start + 24:x8} global"], "test");
            var signatures = SdkSignature.Generate(dol, map, ["caller"], images).ToArray();
            Assert.Contains(signatures, signature => signature.Name == "callee");
            var caller = Assert.Single(signatures, signature => signature.Name == "caller");
            Assert.Equal("callee", caller.Calls[4]);
            Assert.Equal("global", caller.Data[1]);
            Assert.False(caller.Data.ContainsKey(3));
            return caller;
        }

        var signature = Caller(near);
        Assert.Equal(signature.Hash, Caller(far).Hash);
        var result = FunctionMap.Parse(SdkMatcher.CreateMap(dol, [signature], far), "target");
        Assert.Equal("caller", result.NameOf(0x82008080));
        Assert.Equal("global", result.NameOf(0x82008098));
        Assert.Equal("callee", result.NameOf(callee));
        Assert.Null(result.NameOf(MemoryLayout.RelHomes));
    }

    [Fact]
    public void RejectsModulesThatCannotBeLinked()
    {
        RelFile Plain(uint id) => Load(id, [Blr], [0]);

        var oversized = Load(1, [Blr], [0], bssSize: MemoryLayout.RelHomesEnd - MemoryLayout.RelHomes - 0xA0 + 1);
        Assert.Contains("before MEM2", Fails((oversized, null)));
        var wide = Load(1, [Blr], [0], bssSize: 0x02000000 - 0xA0);
        var far = Load(2, [Bl], [0], relocations: [new(0, R_PPC_REL24, Code, 0, 0, 0x80004000)]);
        Assert.Contains("too large to reach", Fails((wide, null), (far, null)));
        Assert.Contains("module id 1", Fails((Plain(1), null), (Plain(1), null)));
        Assert.Contains("overlap at 0x80500040", Fails((Plain(1), 0x80500000), (Plain(2), 0x80500040)));
        Assert.Contains("needs module 9", Fails(
            (Load(1, [Blr], [0], relocations: [new(9, R_PPC_ADDR32, Data, 0, Data, 0)]), null)));
        Assert.Contains("cannot reach 0x80004000", Fails(
            (Load(1, [Bl], [0], relocations: [new(0, R_PPC_REL24, Code, 0, 0, 0x80004000)]), 0x82004000)));
        Assert.Contains("cannot reach 0x80004001", Fails(
            (Load(1, [Bl], [0], relocations: [new(0, R_PPC_REL24, Code, 0, 0, 0x80004001)]), null)));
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
