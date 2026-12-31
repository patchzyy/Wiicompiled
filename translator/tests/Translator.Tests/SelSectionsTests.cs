using System.Buffers.Binary;
using Translator.Core.Parsing.Dol;
using Translator.Core.Parsing.Rel;
using static Translator.Tests.SyntheticDolFactory;

namespace Translator.Tests;

public sealed class SelSectionsTests
{
    private const uint Code = 0x80018040, Table = 0x8002A000, Bss = 0x80038000;

    [Fact]
    public void UsesSwitchIdsAndSplitBssInsteadOfDolSlotOrder()
    {
        var sections = SelSections.Resolve(WithSwitch());
        Assert.Equal(2, sections.Count);
        Assert.Equal(Bss + 0x920, sections[1]);
        Assert.Equal(Code, sections[2]);
    }

    [Fact]
    public void ReadsUnoptimizedSwitches()
    {
        // every case loads its own address, and the table's is loaded after the bgt
        var sections = SelSections.Resolve(WithUnoptimizedSwitch());
        Assert.Equal(2, sections.Count);
        Assert.Equal(Code, sections[1]);
        Assert.Equal(Bss + 0x920, sections[2]);
    }

    [Theory]
    [InlineData(0x00000000u)]
    [InlineData(Code + 1)]
    [InlineData(Table)]
    [InlineData(Code + 92)] // a branch, not a store
    public void RejectsPartlyReadableSwitches(uint target) =>
        Assert.Throws<InvalidDataException>(() => SelSections.Resolve(WithSwitch(secondCase: target)));

    [Fact]
    public void RejectsUnoptimizedCasesWithoutAStore() =>
        Assert.Throws<InvalidDataException>(() => SelSections.Resolve(WithUnoptimizedSwitch(0x4E800020)));

    [Theory]
    [InlineData(0x907F0000u)] // lwzx replaced the table address in r3 with the case address
    [InlineData(0x901F0000u)] // slwi replaced zero in r0 with the scaled index
    public void RejectsCasesThatStoreDispatchRegisters(uint store) =>
        Assert.Throws<InvalidDataException>(() => SelSections.Resolve(WithUnoptimizedSwitch(store, Code + 76)));

    [Fact]
    public void IgnoresUnrelatedSwitchesAndTruncatedTables()
    {
        Assert.Equal(Code, SelSections.Resolve(WithSwitch(related: false))[1]);
        Assert.Equal(Code, SelSections.Resolve(WithSwitch(truncated: true))[1]);
    }

    [Fact]
    public void StandardLayoutUsesOnlyKnownSections()
    {
        var dol = Create(Code, Bss, 0x1000, Text(1, Code, 0x4E800020),
            Data(4, Table, 0), Data(6, Bss + 0x100, 0), Data(7, Bss + 0x800, 0));
        var sections = SelSections.Resolve(dol);
        Assert.Equal(5, sections.Count);
        Assert.Equal(Code, sections[2]);
        Assert.Equal(Table, sections[5]);
        Assert.Equal(Bss, sections[7]);
        Assert.Equal(Bss + 0x100, sections[8]);
        Assert.Equal(Bss + 0x800, sections[9]);
    }

    private static DolFile WithUnoptimizedSwitch(uint lastStore = 0x901F0000, uint secondCase = Code + 68)
    {
        uint[] targets = [0, Code + 52, secondCase, Code + 84];
        var table = new byte[targets.Length * 4];
        for (var i = 0; i < targets.Length; i++)
            BinaryPrimitives.WriteUInt32BigEndian(table.AsSpan(i * 4), targets[i]);

        return Create(Code, Bss, 0x1000, Text(0, Code,
            0x901E000C, 0x901E0040, 0x901E0054, 0x38000000, // li r0, 0
            0x281D0003, 0x41810040, 0x3C608003, 0x3863A000, // cmplwi, bgt, lis and addi r3 for the table
            0x57A0103A, 0x7C63002E, 0x7C6903A6, 0x4E800420, 0x4E800020,
            0x3C608002, 0x38038040, 0x901F0000, 0x4800001C, // lis r3, addi r0, stw r0,0(r31)
            0x3C608004, 0x38038920, lastStore, 0x4800000C,
            0x801F0004, 0x901F0000, 0x48000004, 0x4E800020), // lwz r0,4(r31)
            Data(5, Table, table));
    }

    private static DolFile WithSwitch(uint secondCase = Code + 64, bool related = true, bool truncated = false)
    {
        uint[] targets = [Code + 80, Code + 72, secondCase, Code + 80, Code + 88];
        var table = new byte[targets.Length * 4];
        for (var i = 0; i < targets.Length; i++)
            BinaryPrimitives.WriteUInt32BigEndian(table.AsSpan(i * 4), targets[i]);

        return Create(Code, Bss, 0x1000, Text(0, Code,
            0x3EC08002, 0x3EE08004, 0x3EA08003, 0x3A800000, // lis r22,r23,r21 and li r20,0
            0x3AD68040, 0x3AF78920, // addi with signed low halves
            0x9143000C, 0x90C30040, related ? 0x90030054u : 0x90040054u,
            0x28110004, 0x7E009214, 0x41810024, 0x3875A000, 0x7C63782E, 0x7C6903A6, 0x4E800420,
            0x92D00000, 0x4800001C, 0x92F00000, 0x48000014, // stw r22/r23,0(r16)
            0x80B00004, 0x4800000C, 0x92900000, 0x48000004, 0x4E800020),
            Data(5, Table, truncated ? table[..^1] : table));
    }
}
