using System.Buffers.Binary;
using Translator.Core;
using Translator.Core.Loading;
using Translator.Core.Mods.Mkwii;
using Translator.Core.Parsing.Kamek;

namespace Translator.Tests;

public sealed class PulsarRegionPatchesTests
{
    [Theory]
    [InlineData(GuestRegion.NtscU, 0x808B4D48u, 0x808B0698u, 0x80563BE8u)]
    [InlineData(GuestRegion.NtscU, 0x808B4DFCu, 0x808B074Cu, 0x80563CD8u)]
    [InlineData(GuestRegion.NtscU, 0x808B4E14u, 0x808B0764u, 0x80563CCCu)]
    [InlineData(GuestRegion.NtscU, 0x808CB02Cu, 0x808C5D24u, 0x8072E068u)]
    [InlineData(GuestRegion.NtscU, 0x808DBCD8u, 0x808D7580u, 0x806FAB44u)]
    [InlineData(GuestRegion.NtscU, 0x808B6C80u, 0x808B2148u, 0x8059EBB4u)]
    [InlineData(GuestRegion.NtscJ, 0x808B6C80u, 0x808B5DE0u, 0x805A956Cu)]
    [InlineData(GuestRegion.NtscU, 0x808B6C00u, 0x808B20C8u, 0x8059EBB4u)]
    [InlineData(GuestRegion.NtscU, 0x808B5E48u, 0x808B1588u, 0x80577024u)]
    public void PortsBySlotEvenWhenCommandsMoveOrFunctionsRepeat(GuestRegion region, uint source, uint slot, uint target)
    {
        var ported = Hook(0x807B9F34) with { Id = KamekCommandId.Branch };
        var original = Hook(source);
        var selected = Chunk(ported, original);
        var result = Correct(selected, Chunk(original), region, (slot, target));
        Assert.Same(ported, result.Commands[0]);
        Assert.Equal(original with { Address = slot }, result.Commands[1]);
        Assert.Equal(source, selected.Commands[1].Address);
        Assert.Same(selected.CodeBlob, result.CodeBlob);
    }

    [Fact]
    public void DoesNotPortADestinationTwice()
    {
        var chunk = Chunk(Hook(0x808B6C00), Hook(0x808B5D60));
        var result = Correct(chunk, chunk, GuestRegion.NtscJ,
            (0x808B5D60, 0x805A956C), (0x808B4EC0, 0x8057D208));
        Assert.Equal(0x808B5D60u, result.Commands[0].Address);
        Assert.Equal(0x808B4EC0u, result.Commands[1].Address);
    }

    [Fact]
    public void LeavesAlreadyPortedChainsAlone()
    {
        var pal = Chunk(Hook(0x808B6C00), Hook(0x808B5D60));
        var selected = Chunk(Hook(0x808B5D60), Hook(0x808B4EC0));
        Assert.Same(selected, Correct(selected, pal, GuestRegion.NtscJ,
            (0x808B5D60, 0x805A956C), (0x808B4EC0, 0x8057D208)));
    }

    [Fact]
    public void RejectsUnresolvedRegionalOffsets()
    {
        var hook = Hook(0x808B6C80);
        var selected = Chunk(hook with { Arguments = [0x120u] });
        Assert.Throws<InvalidDataException>(() =>
            Correct(selected, Chunk(hook), GuestRegion.NtscU, (0x808B2148, 0x8059EBB4)));
    }

    [Theory]
    [InlineData(KamekCommandId.Write16, 0x808B214Au)]
    [InlineData(KamekCommandId.Write8, 0x808B2149u)]
    [InlineData(KamekCommandId.Write32, 0x808B2146u)]
    public void RejectsOverlappingDestinations(KamekCommandId id, uint address)
    {
        var hook = Hook(0x808B6C80);
        var selected = Chunk(hook, Hook(address) with { Id = id });
        Assert.Throws<InvalidDataException>(() =>
            Correct(selected, Chunk(hook), GuestRegion.NtscU, (0x808B2148, 0x8059EBB4)));
    }

    [Fact]
    public void IgnoresSharedAddressesAboveTheDataSection()
    {
        var chunk = Chunk(Hook(0x808E2BBC) with { Id = KamekCommandId.Write8 });
        Assert.Same(chunk, Correct(chunk, chunk, GuestRegion.NtscU));
    }

    [Fact]
    public void LeavesPalPortedAndUnrelatedWritesAlone()
    {
        var hook = Hook(0x808B6C80);
        var pal = Chunk(hook, Hook(0x80001A80), hook with { AddressIsAbsolute = false });
        var selected = Chunk(Hook(0x808B2148), Hook(0x80001A80), hook with { AddressIsAbsolute = false },
            hook with { Arguments = [0x120u] });
        Assert.Same(pal, Correct(pal, pal, GuestRegion.Pal));
        Assert.Same(selected, Correct(selected, pal, GuestRegion.NtscU));
    }

    [Fact]
    public void RejectsUnknownAmbiguousAndInvalidHooks()
    {
        var hook = Hook(0x808B6C80);
        foreach (var command in new[]
        {
            Hook(0x808B3F30), Hook(0x808B6C81), hook with { Id = KamekCommandId.Write32 },
            hook with { Arguments = [] }, hook with { Arguments = [0x200u] }, hook with { Arguments = [1u] }
        })
        {
            var chunk = Chunk(command);
            Assert.Throws<InvalidDataException>(() =>
                Correct(chunk, chunk, GuestRegion.NtscU, (0x808B2148, 0x8059EBB4)));
        }
        Assert.Throws<InvalidDataException>(() => Correct(Chunk(hook), Chunk(hook), GuestRegion.NtscU));
        Assert.Throws<InvalidDataException>(() => Correct(Chunk(hook), Chunk(hook), GuestRegion.NtscU,
            (0x808B2148, 0x8059EBB5)));
        Assert.Throws<InvalidDataException>(() => Correct(Chunk(hook, Hook(0x808B2148)), Chunk(hook),
            GuestRegion.NtscU, (0x808B2148, 0x8059EBB4)));
    }

    private static KamekCommand Hook(uint address) =>
        new(0, 0, KamekCommandId.Addr32, true, address, [0x100u]);

    private static KamekChunk Chunk(params KamekCommand[] commands) =>
        new(1, 0, 0x20, 0x200, 0, 0, 0x220, new byte[0x200], commands);

    private static KamekChunk Correct(KamekChunk selected, KamekChunk pal, GuestRegion region,
        params (uint Slot, uint Target)[] entries)
    {
        const uint start = 0x808B0000;
        var memory = new byte[0x28000];
        foreach (var (slot, target) in entries)
            BinaryPrimitives.WriteUInt32BigEndian(memory.AsSpan((int)(slot - start), 4), target);
        var rel = new AddressRange(0x80500000, 0x80900000);
        var image = new ProgramImage(memory, rel, default, rel, "fixture", start);
        var functions = FunctionMap.Parse(["80563BE8", "80563CD8", "80563CCC", "8072E068", "806FAB44",
            "8059EBB4", "805A956C", "80577024", "8057D208"], "fixture");
        return PulsarRegionPatches.CorrectUnportedHooks(selected, pal, region, image, functions);
    }
}
