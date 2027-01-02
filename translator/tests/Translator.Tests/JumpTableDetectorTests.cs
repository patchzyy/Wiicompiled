using System.Collections.Generic;
using Translator.Core.Disassembly;
using Xunit;

namespace Translator.Tests;

public class JumpTableDetectorTests
{
    private static IReadOnlyDictionary<uint, int> BuildIndex(IReadOnlyList<PpcInstruction> ordered)
        => ordered.Select((ins, idx) => new { ins.Address, idx }).ToDictionary(x => x.Address, x => x.idx);

    // three cases inside the function and a fourth entry that points outside it
    private static bool TryDecoded(uint baseAddr, uint[] words, out IReadOnlyList<uint> targets, out bool guessed)
    {
        var ordered = words.Select((word, i) => PpcDecoder.Decode(baseAddr + (uint)(i * 4), word)).ToList();
        var image = TranslatorCppTestHarness.CreateImage(
            (baseAddr + 0x100, baseAddr + 0x40),
            (baseAddr + 0x104, baseAddr + 0x50),
            (baseAddr + 0x108, baseAddr + 0x60),
            (baseAddr + 0x10C, baseAddr + 0x200));
        var bctr = ordered.Last(i => i.Mnemonic == "bctr").Address;
        return JumpTableDetector.TryRecognize(
            ordered, BuildIndex(ordered), bctr, baseAddr, baseAddr + 0x100, image, out targets, out guessed);
    }

    private static bool RecognizeDecoded(uint baseAddr, uint[] words, out IReadOnlyList<uint> targets)
    {
        Assert.True(TryDecoded(baseAddr, words, out targets, out var boundIsGuessed));
        return boundIsGuessed;
    }

    // cmplwi r3,2 / bgt +0x7C / <shift> / lis r12,0x8000 / addi r12,r12,0x100 / lwzx r0,r12,r3 / mtctr r0 / bctr
    private static uint[] GuardedDispatch(uint shift) =>
        [0x28030002u, 0x4181007Cu, shift, 0x3D808000u, 0x398C0100u, 0x7C0C182Eu, 0x7C0903A6u, 0x4E800420u];

    [Theory]
    [InlineData(0x5463177Au, 0x60000000u)] // rlwinm r3,r3,2,29,29
    [InlineData(0x70630001u, 0x5463103Au)] // andi. r3,r3,1 then slwi
    [InlineData(0x70630004u, 0x60000000u)] // mask the byte offset directly
    public void MaskBoundsIndexWithoutCompare(uint mask, uint scale)
    {
        uint[] words = [mask, scale, .. GuardedDispatch(0)[3..]];
        Assert.False(RecognizeDecoded(0x80000000, words, out var targets));
        Assert.Equal(new uint[] { 0x80000040, 0x80000050 }, targets);
    }

    [Fact]
    public void ZeroCheckBeforeAMaskIsNotTheBound()
    {
        uint[] words = [0x2C030000u, 0x41820078u, 0x5463177Au, .. GuardedDispatch(0)[3..]]; // cmpwi r3,0 / beq
        RecognizeDecoded(0x80000000, words, out var targets);
        Assert.Equal(new uint[] { 0x80000040, 0x80000050 }, targets);
    }

    [Theory]
    [InlineData(0x60000000u, 0x7C6B18AEu, 0x02000000u)] // lbzx r3,r11,r3
    [InlineData(0x5463083Cu, 0x7C6B1A2Eu, 0x00020000u)] // slwi then lhzx
    public void RemapsSelectorsThroughCompactIndexTable(uint scale, uint load, uint indices)
    {
        const uint entry = 0x80000000;
        uint[] words = [0x28030001, 0x4181007C, 0x3D608000, 0x396B0200, scale, load, .. GuardedDispatch(0x5463103A)[2..]];
        var ordered = words.Select((word, i) => PpcDecoder.Decode(entry + (uint)i * 4, word)).ToArray();
        var image = TranslatorCppTestHarness.CreateImage(
            (entry + 0x100, entry + 0x40), (entry + 0x108, entry + 0x60), (entry + 0x200, indices));

        Assert.True(JumpTableDetector.TryRecognize(ordered, BuildIndex(ordered), ordered[^1].Address,
            entry, entry + 0x100, image, out var targets, out var guessed));
        Assert.False(guessed);
        Assert.Equal(new uint[] { entry + 0x60, entry + 0x40 }, targets);
    }

    [Theory]
    [InlineData(0x60000000u, 0x7C0C18AEu, 0x10140000u)]
    [InlineData(0x5463083Cu, 0x7C0C1A2Eu, 0x00100014u)]
    public void ReadsCompactRelativeOffsetsInInstructionUnits(uint scale, uint load, uint offsets)
    {
        const uint entry = 0x80000000;
        uint[] words = [0x28030001, 0x4181007C, scale, 0x3D808000, 0x398C0100, load,
            0x5400103A, 0x7C006214, 0x7C0903A6, 0x4E800420];
        var ordered = words.Select((word, i) => PpcDecoder.Decode(entry + (uint)i * 4, word)).ToArray();
        var image = TranslatorCppTestHarness.CreateImage((entry + 0x100, offsets));

        Assert.True(JumpTableDetector.TryRecognize(ordered, BuildIndex(ordered), ordered[^1].Address,
            entry, entry + 0x200, image, out var targets, out var guessed));
        Assert.False(guessed);
        Assert.Equal(new uint[] { entry + 0x140, entry + 0x150 }, targets);
    }

    [Fact]
    public void RecognizesLargeGuardedTableWithRepeatedCases()
    {
        const uint entry = 0x80000000;
        var words = GuardedDispatch(0x5463103A);
        words[0] = 0x28030200;
        var ordered = words.Select((word, i) => PpcDecoder.Decode(entry + (uint)i * 4, word)).ToArray();
        var image = TranslatorCppTestHarness.CreateImage(Enumerable.Range(0, 513)
            .Select(i => (entry + 0x100 + (uint)i * 4, i == 512 ? entry + 0x60 : entry + 0x40)).ToArray());

        Assert.True(JumpTableDetector.TryRecognize(ordered, BuildIndex(ordered), ordered[^1].Address,
            entry, entry + 0x100, image, out var targets, out var guessed));
        Assert.False(guessed);
        Assert.Equal(new uint[] { entry + 0x40, entry + 0x60 }, targets);
    }

    [Fact]
    public void GuardedShiftByTwoIsProvenBound()
    {
        Assert.False(RecognizeDecoded(0x80000000, GuardedDispatch(0x5463103Au), out var targets));
        Assert.Equal(new uint[] { 0x80000040, 0x80000050, 0x80000060 }, targets);
    }

    [Theory]
    [InlineData(3, new[] { 0x28030002u, 0x60000000u, 0x5463103Au })] // nothing leaves when the index is too large
    [InlineData(3, new[] { 0x2C030002u, 0x4181007Cu, 0x5463103Au })] // signed compare lets negative indexes through
    [InlineData(3, new[] { 0x28030002u, 0x28040009u, 0x41810078u, 0x5463103Au })] // cr0 is rewritten before the guard
    [InlineData(2, new[] { 0x28120001u, 0x4181007Cu, 0x5463103Au })] // the compare is on another register
    [InlineData(3, new[] { 0x28030002u, 0x4181007Cu, 0x54631838u })] // shift by three: r3 = 1 selects entry 2
    [InlineData(3, new[] { 0x28030002u, 0x41810004u, 0x5463103Au })] // the taken guard still reaches the load
    [InlineData(3, new[] { 0x28030002u, 0x41810080u, 0x41860010u, 0x5463103Au })] // beq cr1 skips the shift
    [InlineData(3, new[] { 0x28030002u, 0x4181007Cu, 0x5463103Au }, 0x4BFFFFE8u)] // a later branch skips the guard
    [InlineData(2, new[] { 0x70630001u, 0x5463103Au }, 0x4BFFFFE8u)] // a later branch skips the mask
    public void BoundIsGuessedWhenAnUncheckedIndexCanReachTheLoad(int entries, uint[] selector, uint after = 0x60000000u)
    {
        uint[] words = [.. selector, .. GuardedDispatch(0)[3..], after];
        Assert.True(RecognizeDecoded(0x80000000, words, out var targets));
        Assert.Equal(new uint[] { 0x80000040, 0x80000050, 0x80000060 }.Take(entries), targets);
    }

    [Theory]
    [InlineData(6, 0x60000000u)] // ctr is never loaded
    [InlineData(5, 0x7C0C18AEu)] // a byte load cannot hold an absolute target
    [InlineData(4, 0x398B0100u)] // the table base comes from an unknown r11
    [InlineData(0, 0x60000000u)] // no compare at all
    [InlineData(0, 0x2C03FFFFu)] // negative bound
    [InlineData(0, 0x28030003u)] // the last entry points outside the function
    [InlineData(0, 0x28030004u)] // the last entry is not in the image
    public void DispatchIsNotATableWhenOnePartCannotBeProven(int index, uint replacement)
    {
        var words = GuardedDispatch(0x5463103Au);
        words[index] = replacement;
        Assert.False(TryDecoded(0x80000000, words, out _, out _));
    }

    // cmplwi r3,2 / bgt default / rlwinm r3,r3,2,0,29 / lis+addi table / lwzx / mtctr / bctr,
    // case 0 at +0x20 (two words), cases 1 and 2 return, default at +0x40 returns.
    private static PpcInstruction DisassembleDispatch(uint case0Second)
    {
        const uint b = 0x80000000;
        var image = TranslatorCppTestHarness.CreateImage(
            (b + 0x00, 0x28030002u), (b + 0x04, 0x4181003Cu), (b + 0x08, 0x5463103Au), (b + 0x0C, 0x3D808000u),
            (b + 0x10, 0x398C0100u), (b + 0x14, 0x7C0C182Eu), (b + 0x18, 0x7C0903A6u), (b + 0x1C, 0x4E800420u),
            (b + 0x20, 0x38600001u), (b + 0x24, case0Second), (b + 0x28, 0x4E800020u), (b + 0x2C, 0x4E800020u),
            (b + 0x40, 0x4E800020u),
            (b + 0x100, b + 0x20), (b + 0x104, b + 0x28), (b + 0x108, b + 0x2C));
        using var disassembler = new PpcDisassembler();
        var instructions = disassembler.DisassembleFunction(image, b, maxInstructions: 64);
        return instructions.Single(i => i.Mnemonic == "bctr");
    }

    [Fact]
    public void DisassemblerKeepsProvenBoundWithoutBackedge()
    {
        var bctr = DisassembleDispatch(0x4E800020u); // blr
        Assert.Equal(3, bctr.BranchTargets.Count);
        Assert.False(bctr.JumpTableBoundIsGuessed);
    }

    [Fact]
    public void DisassemblerRechecksBoundAfterLaterCaseBranchesBack()
    {
        // Case 0 is decoded after the table was recognized and branches back to the shift
        // with r3 = 1 replaced, so the guard no longer covers every path to the load.
        var bctr = DisassembleDispatch(0x4BFFFFE4u); // b +0x08
        Assert.True(bctr.JumpTableBoundIsGuessed);
    }

    [Fact]
    public void RecognizesPcRelativeTablePointerWhenTocSetupIsFarBack()
    {
        const uint entry = 0x80018000;
        const uint link = entry + 4;
        const uint picBase = 0x8001A000;
        const uint table = 0x8001B000;
        uint[] words =
        [
            0x48000005, 0x7FC802A6, 0x801EFFEC, 0x7FC0F214, // bl +4 / mflr r30 / lwz r0,-20(r30) / add r30,r0,r30
            .. Enumerable.Repeat(0x60000000u, 76),
            0x28090001, 0x5529103A, 0x815EFFE0, // cmplwi r9,1 / slwi r9,r9,2 / lwz r10,-0x20(r30)
            0x7D2A482E, 0x7D295214, 0x7D2903A6, 0x4E800420 // lwzx r9,r10,r9 / add r9,r9,r10 / mtctr r9 / bctr
        ];
        var ordered = words.Select((word, i) => PpcDecoder.Decode(entry + (uint)i * 4, word)).ToArray();
        var image = TranslatorCppTestHarness.CreateImage(
            (link - 20, picBase - link),
            (picBase - 0x20, table),
            (table, unchecked(entry + 0x180 - table)),
            (table + 4, unchecked(entry + 0x190 - table)));

        Assert.True(JumpTableDetector.TryRecognize(ordered, BuildIndex(ordered), ordered[^1].Address,
            entry, entry + 0x200, image, out var targets, out _));
        Assert.Equal(new uint[] { entry + 0x180, entry + 0x190 }, targets);
    }
}
