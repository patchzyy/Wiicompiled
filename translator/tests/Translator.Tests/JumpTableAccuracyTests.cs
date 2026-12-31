using Translator.Core.Disassembly;
using Translator.Core.Loading;
using Xunit;

namespace Translator.Tests;

public class JumpTableAccuracyTests
{
    private const uint Entry = 0x80000000;
    private const uint Table = Entry + 0x100;
    private const uint Bctr = 0x4E800420;
    private const uint Mtctr = 0x7C0903A6;
    private const uint Load = 0x7C0C182E; // lwzx r0,r12,r3
    private static readonly uint[] Guard = [0x28030001, 0x4181007C, 0x5463103A]; // cmplwi / bgt / slwi
    private static readonly uint[] Base = [0x3D808000, 0x398C0100]; // lis / addi r12

    private static bool Recognize(uint[] words, out IReadOnlyList<uint> targets, out bool guessed,
        ProgramImage? image = null)
    {
        var ordered = words.Select((word, i) => PpcDecoder.Decode(Entry + (uint)i * 4, word)).ToArray();
        var index = ordered.Select((ins, i) => (ins.Address, i)).ToDictionary(x => x.Address, x => x.i);
        image ??= TranslatorCppTestHarness.CreateImage((Table, Entry + 0x40), (Table + 4, Entry + 0x50));
        return JumpTableDetector.TryRecognize(ordered, index, ordered[^1].Address, Entry, Table, image,
            out targets, out guessed);
    }

    [Theory]
    [InlineData(0x39800000u)] // li r12,0
    [InlineData(0x958C0004u)] // stwu r12,4(r12)
    [InlineData(0x7C8C2378u)] // mr r12,r4
    [InlineData(0x48000041u)] // bl
    public void DoesNotReuseAnOverwrittenTableBase(uint rewrite)
    {
        Assert.False(Recognize([.. Guard, .. Base, rewrite, Load, Mtctr, Bctr], out _, out _));
    }

    [Fact]
    public void IndexedLoadWithZeroRaIgnoresTheContentsOfR0()
    {
        // lis r12 / addi r0,r12,0x100 / lwzx r0,0,r3
        Assert.False(Recognize([.. Guard, 0x3D808000, 0x380C0100, 0x7C00182E, Mtctr, Bctr], out _, out _));
    }

    [Theory]
    [InlineData(0x3D808000u, 0x618C8100u)] // lis / ori
    [InlineData(0x3D608001u, 0x398B8100u)] // lis / addi with a negative displacement
    public void ResolvesTheCorrectLowHalfOfTheAddress(uint high, uint low)
    {
        var image = TranslatorCppTestHarness.CreateImage(
            (Entry, Entry + 0x60), (Entry + 4, Entry + 0x70),
            (Entry + 0x8100, Entry + 0x40), (Entry + 0x8104, Entry + 0x50));
        Assert.True(Recognize([.. Guard, high, low, Load, Mtctr, Bctr], out var targets, out var guessed, image));
        Assert.False(guessed);
        Assert.Equal(new[] { Entry + 0x40, Entry + 0x50 }, targets);
    }

    [Fact]
    public void RelativeWordTableCanOverwriteItsBaseWithTheTarget()
    {
        const uint table = Entry + 0xA220;
        var image = TranslatorCppTestHarness.CreateImage(
            (Entry, 0x28050001), (Entry + 4, 0x4181003C), // cmplwi r5,1 / bgt default
            (Entry + 8, 0x3D208001), (Entry + 0x0C, 0x54A5103A), // lis r9 / slwi r5,r5,2
            (Entry + 0x10, 0x3929A220), (Entry + 0x14, 0x7CE9282E), // addi r9 / lwzx r7,r9,r5
            (Entry + 0x18, 0x7D274A14), (Entry + 0x1C, 0x7D2903A6), // add r9,r7,r9 / mtctr r9
            (Entry + 0x20, Bctr), (Entry + 0x40, 0x4E800020), (Entry + 0x50, 0x4E800020),
            (table, unchecked(Entry + 0x40 - table)), (table + 4, unchecked(Entry + 0x50 - table)));

        using var disassembler = new PpcDisassembler();
        var instructions = disassembler.DisassembleFunction(image, Entry);
        var dispatch = instructions.Single(i => i.Address == Entry + 0x20);
        Assert.False(dispatch.JumpTableBoundIsGuessed);
        Assert.Equal(new[] { Entry + 0x40, Entry + 0x50 }, dispatch.BranchTargets);
        Assert.Contains(instructions, i => i.Address == Entry + 0x50);
    }

    private static ProgramImage RelativeTable() => TranslatorCppTestHarness.CreateImage(
        (Table, unchecked(Entry + 0x40 - Table)), (Table + 4, unchecked(Entry + 0x50 - Table)));

    [Theory]
    [InlineData(0x7D8C3A14u, 0x7D8903A6u)] // add r12,r12,r7 / mtctr r12
    [InlineData(0x7D076214u, 0x7D0903A6u)] // add r8,r7,r12 / mtctr r8
    public void FollowsBothOperandsOfTheRelativeAdd(uint add, uint mtctr)
    {
        Assert.True(Recognize([.. Guard, .. Base, 0x7CEC182E, add, mtctr, Bctr],
            out var targets, out var guessed, RelativeTable()));
        Assert.False(guessed);
        Assert.Equal(new[] { Entry + 0x40, Entry + 0x50 }, targets);
    }

    [Theory]
    [InlineData(0x38E00000u, 0x7D876214u, 0x60000000u)] // li r7,0
    [InlineData(0x39800000u, 0x7D876214u, 0x60000000u)] // li r12,0
    [InlineData(0x558C103Au, 0x7D876214u, 0x60000000u)] // slwi r12,r12,2 scales the base
    [InlineData(0x60000000u, 0x7D875A14u, 0x60000000u)] // add r12,r7,r11 uses a different base
    [InlineData(0x60000000u, 0x7D873A14u, 0x60000000u)] // add r12,r7,r7
    [InlineData(0x60000000u, 0x7D876214u, 0x39800000u)] // li r12,0 after the add
    public void RejectsBrokenRelativeAddressChains(uint before, uint add, uint after)
    {
        // lwzx r7,r12,r3 / ... / mtctr r12
        Assert.False(Recognize([.. Guard, .. Base, 0x7CEC182E, before, add, after, 0x7D8903A6, Bctr],
            out _, out _, RelativeTable()));
    }

    [Theory]
    [InlineData(0x94850004u)] // stwu r4,4(r5)
    [InlineData(0xB8810010u)] // lmw r4,16(r1)
    [InlineData(0x7C8144AAu)] // lswi r4,r1,8
    [InlineData(0x7CC538EEu)] // lbzux r6,r5,r7
    public void RejectsImplicitWritesToTheLoadedTarget(uint rewrite)
    {
        // lwzx r5,r12,r3 / rewrite / mtctr r5
        Assert.False(Recognize([.. Guard, .. Base, 0x7CAC182E, rewrite, 0x7CA903A6, Bctr], out _, out _));
    }

    [Theory]
    [InlineData(0x4E800421u)] // bctrl
    [InlineData(0x4D820420u)] // beqctr
    [InlineData(0x4D820421u)] // beqctrl
    public void DoesNotTurnCallsOrConditionalBranchesIntoSwitches(uint branch)
    {
        Assert.False(Recognize([.. Guard, .. Base, Load, Mtctr, branch], out _, out _));
    }

    [Theory]
    [InlineData(0x4E000020u)] // bdnzlr
    [InlineData(0x42000040u)] // bdnz
    [InlineData(0x40010040u)] // decrement ctr and test cr
    [InlineData(0x48000041u)] // bl
    public void RejectsStaleCtrAfterACountedBranchOrCall(uint branch)
    {
        Assert.False(Recognize([.. Guard, .. Base, Load, Mtctr, branch, Bctr], out _, out _));
    }

    [Fact]
    public void DoesNotJoinAnUnrelatedLoadAcrossAReturn()
    {
        Assert.False(Recognize([.. Guard, .. Base, Load, 0x4E800020, Mtctr, Bctr], out _, out _));
    }

    [Fact]
    public void ConditionalReturnWithoutDecrementKeepsFallthroughTargets()
    {
        Assert.True(Recognize([.. Guard, .. Base, Load, Mtctr, 0x4D820020, Bctr], out var targets, out var guessed));
        Assert.True(guessed);
        Assert.Equal(new[] { Entry + 0x40, Entry + 0x50 }, targets);
    }

    [Fact]
    public void GuardDoesNotProveTargetsWhenAnotherPathBypassesTheTableSetup()
    {
        // beq jumps straight to cmplwi with the caller's r12
        Assert.True(Recognize([0x4182000C, .. Base, .. Guard, Load, Mtctr, Bctr], out var targets, out var guessed));
        Assert.True(guessed);
        Assert.Equal(new[] { Entry + 0x40, Entry + 0x50 }, targets);
    }

    [Fact]
    public void NormalizesCtrTargetsBeforeDeduplication()
    {
        var image = TranslatorCppTestHarness.CreateImage((Table, Entry + 0x41), (Table + 4, Entry + 0x43));
        Assert.True(Recognize([.. Guard, .. Base, Load, Mtctr, 0x4EA00420], out var targets, out var guessed, image));
        Assert.False(guessed);
        Assert.Equal(Entry + 0x40, Assert.Single(targets));
    }

    [Theory]
    [InlineData(0x2C0C0000u)] // cmpwi r12,0
    [InlineData(0x91810008u)] // stw r12,8(r1)
    [InlineData(0x7D842C2Eu)] // lfsx f12,r4,r5
    [InlineData(0x7D0C24AAu)] // lswi r8,r12,4
    public void ReadsAndFloatingPointWritesLeaveTheTableBaseIntact(uint instruction)
    {
        Assert.True(Recognize([.. Base, instruction, .. Guard, Load, Mtctr, Bctr], out _, out var guessed));
        Assert.False(guessed);
    }

    [Theory]
    [InlineData(0x60000000u, false)] // nop
    [InlineData(0x4182000Cu, true)] // beq skips the link and reaches mflr
    public void LinkedBranchOverInlineDataInitializesThePicBase(uint first, bool guessed)
    {
        var image = TranslatorCppTestHarness.CreateImage(
            (Entry, first), (Entry + 4, 0x48000009), (Entry + 8, 0x98), // bl / inline offset
            (Entry + 0x0C, 0x7FC802A6), (Entry + 0x10, 0x801E0000), // mflr r30 / lwz r0,0(r30)
            (Entry + 0x14, 0x7FC0F214), (Entry + 0x18, 0x819E0020), // add r30,r0,r30 / lwz r12,0x20(r30)
            (Entry + 0x1C, Guard[0]), (Entry + 0x20, Guard[1]), (Entry + 0x24, Guard[2]),
            (Entry + 0x28, Load), (Entry + 0x2C, Mtctr), (Entry + 0x30, Bctr),
            (Entry + 0x40, 0x4E800020), (Entry + 0x50, 0x4E800020), (Entry + 0x9C, 0x4E800020),
            (Entry + 0xC0, Table), (Table, Entry + 0x40), (Table + 4, Entry + 0x50));

        using var disassembler = new PpcDisassembler();
        var instructions = disassembler.DisassembleFunction(image, Entry);
        var dispatch = instructions.Single(i => i.Address == Entry + 0x30);
        Assert.Equal(new[] { Entry + 0x40, Entry + 0x50 }, dispatch.BranchTargets);
        Assert.Equal(guessed, dispatch.JumpTableBoundIsGuessed);
    }

    [Theory]
    [InlineData(0x48000005u, 0x60000000u, true)] // bl / nop
    [InlineData(0x429F0005u, 0x60000000u, true)] // unconditional bcl
    [InlineData(0x41820005u, 0x60000000u, false)] // beql
    [InlineData(0x48000005u, 0x38000000u, false)] // li r0,0
    [InlineData(0x48000005u, 0x3BC00000u, false)] // li r30,0
    public void TracksInputsToThePicBaseAddition(uint link, uint instruction, bool expected)
    {
        // bl +4 / mflr r30 / lwz r0,0x7c(r30) / instruction / add r30,r0,r30 / lwz r12,0x20(r30)
        uint[] words = [link, 0x7FC802A6, 0x801E007C, instruction, 0x7FC0F214, 0x819E0020,
            .. Guard, Load, Mtctr, Bctr];
        var image = TranslatorCppTestHarness.CreateImage((Entry + 0x80, 0x9C), (Entry + 0xC0, Table),
            (Table, Entry + 0x40), (Table + 4, Entry + 0x50));
        Assert.Equal(expected, Recognize(words, out _, out _, image));
    }
}
