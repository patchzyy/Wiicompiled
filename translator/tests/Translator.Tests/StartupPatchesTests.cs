using Translator.Core.Mods.Packs;
using Translator.Core.Parsing.Dol;
using Xunit;

namespace Translator.Tests;

public sealed class StartupPatchesTests
{
    private const uint Code = 0x80004000, Data = 0x80006000;

    private static DolFile Program() => SyntheticDolFactory.Create(Code, 0x80007000, 0x100,
        SyntheticDolFactory.Text(0, Code, 0x3C208001, 0x3C408000, 0x3DA08000, 0x4E800020),
        SyntheticDolFactory.Data(1, Data, 1, 2, 3, 4));

    private static PackMemory Write(uint address, string value, string original = "") =>
        new(PackMemory.Write, $"0x{address:X8}", value, original, 1);

    private static PackMemory Search(string original, string value, uint align = 4) =>
        new(PackMemory.Search, "0x00000000", value, original, align);

    private static string Bytes(DolFile dol, uint address) =>
        Convert.ToHexString(dol.Sections.Single(section => section.HasData && section.VirtualAddress == address).Data.Span);

    [Fact]
    public void PatchesAreAppliedInOrderAndTheOriginalStaysAsItIs()
    {
        var original = Program();
        var patched = StartupPatches.Apply(original,
        [
            Write(Code, "60000000", "3C208001"),
            Write(Code, "38600001", "60000000"),
            // not what the game has
            Write(Code + 4, "60000000", "3C208001"),
            // the same memory without a cache
            Write(0xC0000000 | Data & 0xFFFF, "AA")
        ]);

        Assert.Equal("386000013C4080003DA080004E800020", Bytes(patched.Dol, Code));
        Assert.Equal("AA020304", Bytes(patched.Dol, Data));
        Assert.Equal("0x80004004", Assert.Single(patched.Skipped).Address);
        Assert.Equal("3C2080013C4080003DA080004E800020", Bytes(original, Code));
        Assert.Empty(patched.AddedCode);
        Assert.Same(patched.Dol, patched.WithStartup());
    }

    [Fact]
    public void ASearchOnlyMatchesAtItsAlignment()
    {
        var aligned = StartupPatches.Apply(Program(), [Search("3DA08000", "60000000")]);
        Assert.Equal("3C2080013C408000600000004E800020", Bytes(aligned.Dol, Code));

        var between = StartupPatches.Apply(Program(), [Search("80013C40", "00000000")]);
        Assert.Equal("3C2080013C4080003DA080004E800020", Bytes(between.Dol, Code));
        Assert.Single(between.Skipped);
        Assert.Equal("3C20FFFFFFFF80003DA080004E800020",
            Bytes(StartupPatches.Apply(Program(), [Search("80013C40", "FFFFFFFF", 2)]).Dol, Code));
    }

    [Fact]
    public void AnOcarinaPatchTurnsTheNextReturnIntoAJumpToItsCode()
    {
        var patched = StartupPatches.Apply(Program(),
        [
            new PackMemory(PackMemory.Ocarina, "0x80001800", "3C408000", "", 1),
            Write(0x80001800, "600000004E800020")
        ]);
        Assert.Equal("3C2080013C4080003DA080004BFFD7F4", Bytes(patched.Dol, Code));
        var added = Assert.Single(patched.AddedCode);
        Assert.Equal((0x80001800u, 0x80001808u), (added.Start, added.End));
        Assert.Contains(patched.Dol.ExecutableSections, section => section.VirtualAddress == 0x80001800);
        Assert.Empty(patched.Skipped);
    }

    [Fact]
    public void DataOutsideTheProgramIsOnlyThereWhenTheGameStarts()
    {
        var patched = StartupPatches.Apply(Program(), [Write(0x80000800, "12345678"), Write(0x90000000, "AABBCCDD")]);
        Assert.Equal([0x80000800u, 0x90000000u], patched.Startup.Select(section => section.VirtualAddress).Order());
        Assert.DoesNotContain(patched.Dol.Sections, section => section.VirtualAddress is 0x80000800 or 0x90000000);
        Assert.Equal("AABBCCDD", Bytes(patched.WithStartup(), 0x90000000));
        Assert.Empty(patched.AddedCode);
    }

    [Theory]
    // code in the second memory, and no memory at all
    [InlineData(0x90000000u, "4E800020", "")]
    [InlineData(0x95000000u, "00000000", "")]
    // the system's own values
    [InlineData(0x80000020u, "00000000", "0D15EA5E")]
    [InlineData(0x90000000u, "00000000", "00000000")]
    // the game clears this when it starts
    [InlineData(0x80007000u, "4E800020", "")]
    public void WhatCanOnlyBeKnownByARunningConsoleIsRefused(uint address, string value, string original) =>
        Assert.Throws<PackException>(() => StartupPatches.Apply(Program(), [Write(address, value, original)]));

    [Fact]
    public void ASearchForEmptyMemoryIsRefused() =>
        Assert.Throws<PackException>(() => StartupPatches.Apply(Program(), [Search("00000000", "4E800020")]));
}
