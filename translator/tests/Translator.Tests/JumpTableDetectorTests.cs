using System.Collections.Generic;
using Translator.Core.Disassembly;
using Xunit;

namespace Translator.Tests;

public class JumpTableDetectorTests
{
    private static IReadOnlyDictionary<uint, int> BuildIndex(IReadOnlyList<PpcInstruction> ordered)
        => ordered.Select((ins, idx) => new { ins.Address, idx }).ToDictionary(x => x.Address, x => x.idx);

    [Fact]
    public void RecognizesLwzxBackedSwitchTable()
    {
        const uint baseAddr = 0x80000000;
        const uint tableAddr = 0x80000100;
        var ordered = new List<PpcInstruction>
        {
            PpcInstruction.Synthetic(baseAddr + 0x00, 0, "cmplwi", new PpcOperand[] { new PpcRegisterOperand("r3", 3), new PpcImmediateOperand(2) }),
            PpcInstruction.Synthetic(baseAddr + 0x04, 0, "bgt", new PpcOperand[] { new PpcBranchTargetOperand(baseAddr + 0x80) }, [baseAddr + 0x80], isConditional: true),
            PpcDecoder.Decode(baseAddr + 0x08, 0x5463103Au), // rlwinm r3,r3,2,0,29
            PpcInstruction.Synthetic(baseAddr + 0x0C, 0, "lis", new PpcOperand[] { new PpcRegisterOperand("r12", 12), new PpcImmediateOperand(unchecked((short)0x8000)) }),
            PpcInstruction.Synthetic(baseAddr + 0x10, 0, "addi", new PpcOperand[] { new PpcRegisterOperand("r12", 12), new PpcRegisterOperand("r12", 12), new PpcImmediateOperand(0x0100) }),
            PpcInstruction.Synthetic(baseAddr + 0x14, 0, "lwzx", new PpcOperand[] { new PpcRegisterOperand("r0", 0), new PpcRegisterOperand("r12", 12), new PpcRegisterOperand("r3", 3) }),
            PpcInstruction.Synthetic(baseAddr + 0x18, 0, "mtctr", new PpcOperand[] { new PpcRegisterOperand("r0", 0) }),
            PpcInstruction.Synthetic(baseAddr + 0x1C, 0, "bctr", System.Array.Empty<PpcOperand>(), isReturn: false, isCall: false, isConditional: false),
        };

        var indexByAddress = BuildIndex(ordered);

        var image = TranslatorCppTestHarness.CreateImage(
            (tableAddr + 0x00, baseAddr + 0x40),
            (tableAddr + 0x04, baseAddr + 0x50),
            (tableAddr + 0x08, baseAddr + 0x60));

        var recognized = JumpTableDetector.TryRecognize(
            ordered,
            indexByAddress,
            baseAddr + 0x1C,
            baseAddr,
            baseAddr + 0x100,
            image,
            out var targets,
            out var boundIsGuessed);

        Assert.True(recognized);
        Assert.Equal(new uint[] { baseAddr + 0x40, baseAddr + 0x50, baseAddr + 0x60 }, targets);
        Assert.False(boundIsGuessed);
    }

    private static bool RecognizeDecoded(uint baseAddr, uint[] words, out IReadOnlyList<uint> targets)
    {
        var ordered = words.Select((word, i) => PpcDecoder.Decode(baseAddr + (uint)(i * 4), word)).ToList();
        var image = TranslatorCppTestHarness.CreateImage(
            (baseAddr + 0x100, baseAddr + 0x40),
            (baseAddr + 0x104, baseAddr + 0x50),
            (baseAddr + 0x108, baseAddr + 0x60));
        var bctr = ordered.Last(i => i.Mnemonic == "bctr").Address;
        Assert.True(JumpTableDetector.TryRecognize(
            ordered, BuildIndex(ordered), bctr, baseAddr, baseAddr + 0x100, image,
            out targets, out var boundIsGuessed));
        return boundIsGuessed;
    }

    // cmplwi r3,2 / bgt +0x7C / <shift> / lis r12,0x8000 / addi r12,r12,0x100 / lwzx r0,r12,r3 / mtctr r0 / bctr
    private static uint[] GuardedDispatch(uint shift, uint guard = 0x4181007Cu) =>
        [0x28030002u, guard, shift, 0x3D808000u, 0x398C0100u, 0x7C0C182Eu, 0x7C0903A6u, 0x4E800420u];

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

    [Fact]
    public void BranchAroundMaskKeepsFallbackDispatch()
    {
        uint[] words = [0x70630001u, 0x5463103Au, .. GuardedDispatch(0)[3..], 0x4BFFFFE8u];
        Assert.True(RecognizeDecoded(0x80000000, words, out _));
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

    [Fact]
    public void GuardedShiftByThreeIsGuessedBound()
    {
        // rlwinm r3,r3,3,0,28: r3 = 1 passes the guard but selects entry 2.
        Assert.True(RecognizeDecoded(0x80000000, GuardedDispatch(0x54631838u), out _));
    }

    [Fact]
    public void GuardBranchIntoDispatchRangeIsGuessedBound()
    {
        // bgt +4 lands on the shift, so the taken edge still reaches the load.
        Assert.True(RecognizeDecoded(0x80000000, GuardedDispatch(0x5463103Au, guard: 0x41810004u), out _));
    }

    [Fact]
    public void BranchIntoGuardedRangeFromElsewhereIsGuessedBound()
    {
        // A later "b" back into the shift reaches the load without passing the guard.
        var words = GuardedDispatch(0x5463103Au).Append(0x4BFFFFE8u).ToArray(); // b -0x18 -> +0x08
        Assert.True(RecognizeDecoded(0x80000000, words, out _));
    }

    [Fact]
    public void BranchInsideGuardedRangeIsGuessedBound()
    {
        // beq cr1 skips the shift: r3 = 1 passes the guard but the unshifted offset picks another entry.
        uint[] words = [0x28030002u, 0x41810080u, 0x41860010u, 0x5463103Au, 0x3D808000u, 0x398C0100u, 0x7C0C182Eu, 0x7C0903A6u, 0x4E800420u];
        Assert.True(RecognizeDecoded(0x80000000, words, out _));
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
    public void TreatsCompareWithoutGuardBranchAsGuessedBound()
    {
        const uint baseAddr = 0x80000000;
        const uint tableAddr = 0x80000100;
        var ordered = new List<PpcInstruction>
        {
            PpcInstruction.Synthetic(baseAddr + 0x00, 0, "cmplwi", new PpcOperand[] { new PpcRegisterOperand("r3", 3), new PpcImmediateOperand(2) }),
            PpcInstruction.Synthetic(baseAddr + 0x04, 0, "slwi", new PpcOperand[] { new PpcRegisterOperand("r3", 3), new PpcRegisterOperand("r3", 3), new PpcImmediateOperand(2) }),
            PpcInstruction.Synthetic(baseAddr + 0x08, 0, "lis", new PpcOperand[] { new PpcRegisterOperand("r12", 12), new PpcImmediateOperand(unchecked((short)0x8000)) }),
            PpcInstruction.Synthetic(baseAddr + 0x0C, 0, "addi", new PpcOperand[] { new PpcRegisterOperand("r12", 12), new PpcRegisterOperand("r12", 12), new PpcImmediateOperand(0x0100) }),
            PpcInstruction.Synthetic(baseAddr + 0x10, 0, "lwzx", new PpcOperand[] { new PpcRegisterOperand("r0", 0), new PpcRegisterOperand("r12", 12), new PpcRegisterOperand("r3", 3) }),
            PpcInstruction.Synthetic(baseAddr + 0x14, 0, "mtctr", new PpcOperand[] { new PpcRegisterOperand("r0", 0) }),
            PpcInstruction.Synthetic(baseAddr + 0x18, 0, "bctr", System.Array.Empty<PpcOperand>(), isReturn: false, isCall: false, isConditional: false),
        };

        var indexByAddress = BuildIndex(ordered);

        var image = TranslatorCppTestHarness.CreateImage(
            (tableAddr + 0x00, baseAddr + 0x40),
            (tableAddr + 0x04, baseAddr + 0x50),
            (tableAddr + 0x08, baseAddr + 0x60));

        var recognized = JumpTableDetector.TryRecognize(
            ordered,
            indexByAddress,
            baseAddr + 0x18,
            baseAddr,
            baseAddr + 0x100,
            image,
            out var targets,
            out var boundIsGuessed);

        Assert.True(recognized);
        Assert.Equal(new uint[] { baseAddr + 0x40, baseAddr + 0x50, baseAddr + 0x60 }, targets);
        Assert.True(boundIsGuessed);
    }

    [Fact]
    public void TreatsSignedCompareAsGuessedBound()
    {
        const uint baseAddr = 0x80000000;
        const uint tableAddr = 0x80000100;
        var ordered = new List<PpcInstruction>
        {
            PpcInstruction.Synthetic(baseAddr + 0x00, 0, "cmpwi", new PpcOperand[] { new PpcRegisterOperand("r3", 3), new PpcImmediateOperand(2) }),
            PpcInstruction.Synthetic(baseAddr + 0x02, 0, "bgt", new PpcOperand[] { new PpcBranchTargetOperand(baseAddr + 0x80) }, [baseAddr + 0x80], isConditional: true),
            PpcInstruction.Synthetic(baseAddr + 0x04, 0, "slwi", new PpcOperand[] { new PpcRegisterOperand("r3", 3), new PpcRegisterOperand("r3", 3), new PpcImmediateOperand(2) }),
            PpcInstruction.Synthetic(baseAddr + 0x08, 0, "lis", new PpcOperand[] { new PpcRegisterOperand("r12", 12), new PpcImmediateOperand(unchecked((short)0x8000)) }),
            PpcInstruction.Synthetic(baseAddr + 0x0C, 0, "addi", new PpcOperand[] { new PpcRegisterOperand("r12", 12), new PpcRegisterOperand("r12", 12), new PpcImmediateOperand(0x0100) }),
            PpcInstruction.Synthetic(baseAddr + 0x10, 0, "lwzx", new PpcOperand[] { new PpcRegisterOperand("r0", 0), new PpcRegisterOperand("r12", 12), new PpcRegisterOperand("r3", 3) }),
            PpcInstruction.Synthetic(baseAddr + 0x14, 0, "mtctr", new PpcOperand[] { new PpcRegisterOperand("r0", 0) }),
            PpcInstruction.Synthetic(baseAddr + 0x18, 0, "bctr", System.Array.Empty<PpcOperand>(), isReturn: false, isCall: false, isConditional: false),
        };

        var indexByAddress = BuildIndex(ordered);

        var image = TranslatorCppTestHarness.CreateImage(
            (tableAddr + 0x00, baseAddr + 0x40),
            (tableAddr + 0x04, baseAddr + 0x50),
            (tableAddr + 0x08, baseAddr + 0x60));

        var recognized = JumpTableDetector.TryRecognize(
            ordered,
            indexByAddress,
            baseAddr + 0x18,
            baseAddr,
            baseAddr + 0x100,
            image,
            out var targets,
            out var boundIsGuessed);

        Assert.True(recognized);
        Assert.Equal(new uint[] { baseAddr + 0x40, baseAddr + 0x50, baseAddr + 0x60 }, targets);
        Assert.True(boundIsGuessed);
    }

    [Fact]
    public void TreatsGuardOnRewrittenCrFieldAsGuessedBound()
    {
        const uint baseAddr = 0x80000000;
        const uint tableAddr = 0x80000100;
        var ordered = new List<PpcInstruction>
        {
            PpcInstruction.Synthetic(baseAddr + 0x00, 0, "cmplwi", new PpcOperand[] { new PpcRegisterOperand("r3", 3), new PpcImmediateOperand(2) }),
            PpcInstruction.Synthetic(baseAddr + 0x01, 0, "cmplwi", new PpcOperand[] { new PpcRegisterOperand("r4", 4), new PpcImmediateOperand(9) }),
            PpcInstruction.Synthetic(baseAddr + 0x02, 0, "bgt", new PpcOperand[] { new PpcBranchTargetOperand(baseAddr + 0x80) }, [baseAddr + 0x80], isConditional: true),
            PpcInstruction.Synthetic(baseAddr + 0x04, 0, "slwi", new PpcOperand[] { new PpcRegisterOperand("r3", 3), new PpcRegisterOperand("r3", 3), new PpcImmediateOperand(2) }),
            PpcInstruction.Synthetic(baseAddr + 0x08, 0, "lis", new PpcOperand[] { new PpcRegisterOperand("r12", 12), new PpcImmediateOperand(unchecked((short)0x8000)) }),
            PpcInstruction.Synthetic(baseAddr + 0x0C, 0, "addi", new PpcOperand[] { new PpcRegisterOperand("r12", 12), new PpcRegisterOperand("r12", 12), new PpcImmediateOperand(0x0100) }),
            PpcInstruction.Synthetic(baseAddr + 0x10, 0, "lwzx", new PpcOperand[] { new PpcRegisterOperand("r0", 0), new PpcRegisterOperand("r12", 12), new PpcRegisterOperand("r3", 3) }),
            PpcInstruction.Synthetic(baseAddr + 0x14, 0, "mtctr", new PpcOperand[] { new PpcRegisterOperand("r0", 0) }),
            PpcInstruction.Synthetic(baseAddr + 0x18, 0, "bctr", System.Array.Empty<PpcOperand>(), isReturn: false, isCall: false, isConditional: false),
        };

        var indexByAddress = BuildIndex(ordered);

        var image = TranslatorCppTestHarness.CreateImage(
            (tableAddr + 0x00, baseAddr + 0x40),
            (tableAddr + 0x04, baseAddr + 0x50),
            (tableAddr + 0x08, baseAddr + 0x60));

        var recognized = JumpTableDetector.TryRecognize(
            ordered,
            indexByAddress,
            baseAddr + 0x18,
            baseAddr,
            baseAddr + 0x100,
            image,
            out var targets,
            out var boundIsGuessed);

        Assert.True(recognized);
        Assert.Equal(new uint[] { baseAddr + 0x40, baseAddr + 0x50, baseAddr + 0x60 }, targets);
        Assert.True(boundIsGuessed);
    }

    [Fact]
    public void UsesFallbackUpperBoundWhenCompareUsesLogicalCounter()
    {
        const uint baseAddr = 0x80001000;
        const uint tableAddr = 0x80001200;
        var ordered = new List<PpcInstruction>
        {
            PpcInstruction.Synthetic(baseAddr + 0x00, 0, "cmplwi", new PpcOperand[] { new PpcRegisterOperand("r18", 18), new PpcImmediateOperand(1) }),
            PpcInstruction.Synthetic(baseAddr + 0x04, 0, "slwi", new PpcOperand[] { new PpcRegisterOperand("r30", 30), new PpcRegisterOperand("r18", 18), new PpcImmediateOperand(2) }),
            PpcInstruction.Synthetic(baseAddr + 0x08, 0, "lis", new PpcOperand[] { new PpcRegisterOperand("r12", 12), new PpcImmediateOperand(unchecked((short)0x8000)) }),
            PpcInstruction.Synthetic(baseAddr + 0x0C, 0, "addi", new PpcOperand[] { new PpcRegisterOperand("r12", 12), new PpcRegisterOperand("r12", 12), new PpcImmediateOperand(0x1200) }),
            PpcInstruction.Synthetic(baseAddr + 0x10, 0, "lwzx", new PpcOperand[] { new PpcRegisterOperand("r0", 0), new PpcRegisterOperand("r12", 12), new PpcRegisterOperand("r30", 30) }),
            PpcInstruction.Synthetic(baseAddr + 0x14, 0, "mtctr", new PpcOperand[] { new PpcRegisterOperand("r0", 0) }),
            PpcInstruction.Synthetic(baseAddr + 0x18, 0, "bctr", System.Array.Empty<PpcOperand>(), isReturn: false, isCall: false, isConditional: false),
        };

        var indexByAddress = BuildIndex(ordered);

        var image = TranslatorCppTestHarness.CreateImage(
            (tableAddr + 0x00, baseAddr + 0x30),
            (tableAddr + 0x04, baseAddr + 0x34));

        var recognized = JumpTableDetector.TryRecognize(
            ordered,
            indexByAddress,
            baseAddr + 0x18,
            baseAddr,
            baseAddr + 0x100,
            image,
            out var targets,
            out var boundIsGuessed);

        Assert.True(recognized);
        Assert.Equal(new uint[] { baseAddr + 0x30, baseAddr + 0x34 }, targets);
        // The compare is on another register, so the default dispatch may still be a real case.
        Assert.True(boundIsGuessed);
    }

    [Fact]
    public void RecognizesPcRelativeTablePointerWithRelativeEntries()
    {
        const uint baseAddr = 0x80010000;
        const uint linkAddress = baseAddr + 0x04;
        const uint picBase = 0x80011000;
        const uint tableAddr = 0x80012000;
        var ordered = new List<PpcInstruction>
        {
            PpcInstruction.Synthetic(baseAddr + 0x00, 0, "bl", new PpcOperand[] { new PpcBranchTargetOperand(linkAddress) }, [linkAddress], isCall: true),
            PpcInstruction.Synthetic(baseAddr + 0x04, 0, "mflr", new PpcOperand[] { new PpcRegisterOperand("r30", 30) }),
            PpcInstruction.Synthetic(baseAddr + 0x08, 0, "lwz", new PpcOperand[] { new PpcRegisterOperand("r0", 0), new PpcDisplacementOperand(-20, "r30", 30) }),
            PpcInstruction.Synthetic(baseAddr + 0x0C, 0, "add", new PpcOperand[] { new PpcRegisterOperand("r30", 30), new PpcRegisterOperand("r0", 0), new PpcRegisterOperand("r30", 30) }),
            PpcInstruction.Synthetic(baseAddr + 0x10, 0, "cmplwi", new PpcOperand[] { new PpcRegisterOperand("r9", 9), new PpcImmediateOperand(1) }),
            PpcInstruction.Synthetic(baseAddr + 0x14, 0, "slwi", new PpcOperand[] { new PpcRegisterOperand("r9", 9), new PpcRegisterOperand("r9", 9), new PpcImmediateOperand(2) }),
            PpcInstruction.Synthetic(baseAddr + 0x18, 0, "lwz", new PpcOperand[] { new PpcRegisterOperand("r10", 10), new PpcDisplacementOperand(-0x20, "r30", 30) }),
            PpcInstruction.Synthetic(baseAddr + 0x1C, 0, "lwzx", new PpcOperand[] { new PpcRegisterOperand("r9", 9), new PpcRegisterOperand("r10", 10), new PpcRegisterOperand("r9", 9) }),
            PpcInstruction.Synthetic(baseAddr + 0x20, 0, "add", new PpcOperand[] { new PpcRegisterOperand("r9", 9), new PpcRegisterOperand("r9", 9), new PpcRegisterOperand("r10", 10) }),
            PpcInstruction.Synthetic(baseAddr + 0x24, 0, "mtctr", new PpcOperand[] { new PpcRegisterOperand("r9", 9) }),
            PpcInstruction.Synthetic(baseAddr + 0x28, 0, "bctr", System.Array.Empty<PpcOperand>(), isReturn: false, isCall: false, isConditional: false),
        };

        var image = TranslatorCppTestHarness.CreateImage(
            (linkAddress - 20, unchecked(picBase - linkAddress)),
            (picBase - 0x20, tableAddr),
            (tableAddr + 0x00, unchecked((baseAddr + 0x40) - tableAddr)),
            (tableAddr + 0x04, unchecked((baseAddr + 0x50) - tableAddr)));

        var recognized = JumpTableDetector.TryRecognize(
            ordered,
            BuildIndex(ordered),
            baseAddr + 0x28,
            baseAddr,
            baseAddr + 0x100,
            image,
            out var targets,
            out var boundIsGuessed);

        Assert.True(recognized);
        Assert.Equal(new uint[] { baseAddr + 0x40, baseAddr + 0x50 }, targets);
    }

    [Fact]
    public void RecognizesPcRelativeTablePointerWhenTocSetupIsFarBack()
    {
        const uint baseAddr = 0x80018000;
        const uint linkAddress = baseAddr + 0x04;
        const uint picBase = 0x8001A000;
        const uint tableAddr = 0x8001B000;
        var ordered = new List<PpcInstruction>
        {
            PpcInstruction.Synthetic(baseAddr + 0x00, 0, "bl", new PpcOperand[] { new PpcBranchTargetOperand(linkAddress) }, [linkAddress], isCall: true),
            PpcInstruction.Synthetic(baseAddr + 0x04, 0, "mflr", new PpcOperand[] { new PpcRegisterOperand("r30", 30) }),
            PpcInstruction.Synthetic(baseAddr + 0x08, 0, "lwz", new PpcOperand[] { new PpcRegisterOperand("r0", 0), new PpcDisplacementOperand(-20, "r30", 30) }),
            PpcInstruction.Synthetic(baseAddr + 0x0C, 0, "add", new PpcOperand[] { new PpcRegisterOperand("r30", 30), new PpcRegisterOperand("r0", 0), new PpcRegisterOperand("r30", 30) }),
        };

        for (var i = 0; i < 76; i++)
        {
            ordered.Add(PpcInstruction.Synthetic(baseAddr + 0x10 + (uint)(i * 4), 0, "nop", System.Array.Empty<PpcOperand>()));
        }

        var switchBase = baseAddr + 0x10 + (76u * 4);
        ordered.AddRange(new[]
        {
            PpcInstruction.Synthetic(switchBase + 0x00, 0, "cmplwi", new PpcOperand[] { new PpcRegisterOperand("r9", 9), new PpcImmediateOperand(1) }),
            PpcInstruction.Synthetic(switchBase + 0x04, 0, "slwi", new PpcOperand[] { new PpcRegisterOperand("r9", 9), new PpcRegisterOperand("r9", 9), new PpcImmediateOperand(2) }),
            PpcInstruction.Synthetic(switchBase + 0x08, 0, "lwz", new PpcOperand[] { new PpcRegisterOperand("r10", 10), new PpcDisplacementOperand(-0x20, "r30", 30) }),
            PpcInstruction.Synthetic(switchBase + 0x0C, 0, "lwzx", new PpcOperand[] { new PpcRegisterOperand("r9", 9), new PpcRegisterOperand("r10", 10), new PpcRegisterOperand("r9", 9) }),
            PpcInstruction.Synthetic(switchBase + 0x10, 0, "add", new PpcOperand[] { new PpcRegisterOperand("r9", 9), new PpcRegisterOperand("r9", 9), new PpcRegisterOperand("r10", 10) }),
            PpcInstruction.Synthetic(switchBase + 0x14, 0, "mtctr", new PpcOperand[] { new PpcRegisterOperand("r9", 9) }),
            PpcInstruction.Synthetic(switchBase + 0x18, 0, "bctr", System.Array.Empty<PpcOperand>(), isReturn: false, isCall: false, isConditional: false),
        });

        var image = TranslatorCppTestHarness.CreateImage(
            (linkAddress - 20, unchecked(picBase - linkAddress)),
            (picBase - 0x20, tableAddr),
            (tableAddr + 0x00, unchecked((baseAddr + 0x180) - tableAddr)),
            (tableAddr + 0x04, unchecked((baseAddr + 0x190) - tableAddr)));

        var recognized = JumpTableDetector.TryRecognize(
            ordered,
            BuildIndex(ordered),
            switchBase + 0x18,
            baseAddr,
            baseAddr + 0x200,
            image,
            out var targets,
            out var boundIsGuessed);

        Assert.True(recognized);
        Assert.Equal(new uint[] { baseAddr + 0x180, baseAddr + 0x190 }, targets);
    }

    [Fact]
    public void RejectsWhenEntryPointOrMtctrChainIsMissing()
    {
        const uint baseAddr = 0x80002000;
        var ordered = new List<PpcInstruction>
        {
            PpcInstruction.Synthetic(baseAddr + 0x00, 0, "lwzx", new PpcOperand[] { new PpcRegisterOperand("r0", 0), new PpcRegisterOperand("r12", 12), new PpcRegisterOperand("r3", 3) }),
            PpcInstruction.Synthetic(baseAddr + 0x04, 0, "bctr", System.Array.Empty<PpcOperand>(), isReturn: false, isCall: false, isConditional: false),
        };

        var image = TranslatorCppTestHarness.CreateImage((0x80002100u, baseAddr + 0x20));

        Assert.False(JumpTableDetector.TryRecognize(
            ordered,
            BuildIndex(ordered),
            baseAddr + 0x10,
            baseAddr,
            baseAddr + 0x100,
            image,
            out _,
            out _));

        Assert.False(JumpTableDetector.TryRecognize(
            ordered,
            BuildIndex(ordered),
            baseAddr + 0x04,
            baseAddr,
            baseAddr + 0x100,
            image,
            out _,
            out _));
    }

    [Fact]
    public void RejectsWhenCtrLoadChainIsInvalid()
    {
        const uint baseAddr = 0x80003000;
        const uint tableAddr = 0x80003100;
        var image = TranslatorCppTestHarness.CreateImage((tableAddr + 0x00, baseAddr + 0x20));

        var wrongMtctrOperand = new List<PpcInstruction>
        {
            PpcInstruction.Synthetic(baseAddr + 0x00, 0, "cmplwi", new PpcOperand[] { new PpcRegisterOperand("r3", 3), new PpcImmediateOperand(0) }),
            PpcInstruction.Synthetic(baseAddr + 0x04, 0, "lis", new PpcOperand[] { new PpcRegisterOperand("r12", 12), new PpcImmediateOperand(unchecked((short)0x8000)) }),
            PpcInstruction.Synthetic(baseAddr + 0x08, 0, "addi", new PpcOperand[] { new PpcRegisterOperand("r12", 12), new PpcRegisterOperand("r12", 12), new PpcImmediateOperand(0x0100) }),
            PpcInstruction.Synthetic(baseAddr + 0x0C, 0, "lwzx", new PpcOperand[] { new PpcRegisterOperand("r0", 0), new PpcRegisterOperand("r12", 12), new PpcRegisterOperand("r3", 3) }),
            PpcInstruction.Synthetic(baseAddr + 0x10, 0, "mtctr", System.Array.Empty<PpcOperand>()),
            PpcInstruction.Synthetic(baseAddr + 0x14, 0, "bctr", System.Array.Empty<PpcOperand>(), isReturn: false, isCall: false, isConditional: false),
        };

        Assert.False(JumpTableDetector.TryRecognize(
            wrongMtctrOperand,
            BuildIndex(wrongMtctrOperand),
            baseAddr + 0x14,
            baseAddr,
            baseAddr + 0x100,
            image,
            out _,
            out _));

        var wrongLoadDest = new List<PpcInstruction>
        {
            PpcInstruction.Synthetic(baseAddr + 0x00, 0, "cmplwi", new PpcOperand[] { new PpcRegisterOperand("r3", 3), new PpcImmediateOperand(0) }),
            PpcInstruction.Synthetic(baseAddr + 0x04, 0, "lis", new PpcOperand[] { new PpcRegisterOperand("r12", 12), new PpcImmediateOperand(unchecked((short)0x8000)) }),
            PpcInstruction.Synthetic(baseAddr + 0x08, 0, "addi", new PpcOperand[] { new PpcRegisterOperand("r12", 12), new PpcRegisterOperand("r12", 12), new PpcImmediateOperand(0x0100) }),
            PpcInstruction.Synthetic(baseAddr + 0x0C, 0, "lbzx", new PpcOperand[] { new PpcRegisterOperand("r0", 0), new PpcRegisterOperand("r12", 12), new PpcRegisterOperand("r3", 3) }),
            PpcInstruction.Synthetic(baseAddr + 0x10, 0, "mtctr", new PpcOperand[] { new PpcRegisterOperand("r0", 0) }),
            PpcInstruction.Synthetic(baseAddr + 0x14, 0, "bctr", System.Array.Empty<PpcOperand>(), isReturn: false, isCall: false, isConditional: false),
        };

        Assert.False(JumpTableDetector.TryRecognize(
            wrongLoadDest,
            BuildIndex(wrongLoadDest),
            baseAddr + 0x14,
            baseAddr,
            baseAddr + 0x100,
            image,
            out _,
            out _));
    }

    [Fact]
    public void RejectsWhenTableBaseOrUpperBoundCannotBeResolved()
    {
        const uint baseAddr = 0x80004000;
        const uint tableAddr = 0x80004100;
        var image = TranslatorCppTestHarness.CreateImage((tableAddr + 0x00, baseAddr + 0x20));

        var unresolvedBase = new List<PpcInstruction>
        {
            PpcInstruction.Synthetic(baseAddr + 0x00, 0, "cmplwi", new PpcOperand[] { new PpcRegisterOperand("r3", 3), new PpcImmediateOperand(0) }),
            PpcInstruction.Synthetic(baseAddr + 0x04, 0, "addi", new PpcOperand[] { new PpcRegisterOperand("r12", 12), new PpcRegisterOperand("r11", 11), new PpcImmediateOperand(0x0100) }),
            PpcInstruction.Synthetic(baseAddr + 0x08, 0, "lwzx", new PpcOperand[] { new PpcRegisterOperand("r0", 0), new PpcRegisterOperand("r12", 12), new PpcRegisterOperand("r3", 3) }),
            PpcInstruction.Synthetic(baseAddr + 0x0C, 0, "mtctr", new PpcOperand[] { new PpcRegisterOperand("r0", 0) }),
            PpcInstruction.Synthetic(baseAddr + 0x10, 0, "bctr", System.Array.Empty<PpcOperand>(), isReturn: false, isCall: false, isConditional: false),
        };

        Assert.False(JumpTableDetector.TryRecognize(
            unresolvedBase,
            BuildIndex(unresolvedBase),
            baseAddr + 0x10,
            baseAddr,
            baseAddr + 0x100,
            image,
            out _,
            out _));

        var oversizeBound = new List<PpcInstruction>
        {
            PpcInstruction.Synthetic(baseAddr + 0x00, 0, "cmplwi", new PpcOperand[] { new PpcRegisterOperand("r3", 3), new PpcImmediateOperand(600) }),
            PpcInstruction.Synthetic(baseAddr + 0x04, 0, "lis", new PpcOperand[] { new PpcRegisterOperand("r12", 12), new PpcImmediateOperand(unchecked((short)0x8000)) }),
            PpcInstruction.Synthetic(baseAddr + 0x08, 0, "addi", new PpcOperand[] { new PpcRegisterOperand("r12", 12), new PpcRegisterOperand("r12", 12), new PpcImmediateOperand(0x0100) }),
            PpcInstruction.Synthetic(baseAddr + 0x0C, 0, "lwzx", new PpcOperand[] { new PpcRegisterOperand("r0", 0), new PpcRegisterOperand("r12", 12), new PpcRegisterOperand("r3", 3) }),
            PpcInstruction.Synthetic(baseAddr + 0x10, 0, "mtctr", new PpcOperand[] { new PpcRegisterOperand("r0", 0) }),
            PpcInstruction.Synthetic(baseAddr + 0x14, 0, "bctr", System.Array.Empty<PpcOperand>(), isReturn: false, isCall: false, isConditional: false),
        };

        Assert.False(JumpTableDetector.TryRecognize(
            oversizeBound,
            BuildIndex(oversizeBound),
            baseAddr + 0x14,
            baseAddr,
            baseAddr + 0x100,
            image,
            out _,
            out _));
    }

    [Fact]
    public void RejectsUnreadableAndOutOfWindowTargets()
    {
        const uint baseAddr = 0x80005000;
        const uint tableAddr = 0x80005100;
        var ordered = new List<PpcInstruction>
        {
            PpcInstruction.Synthetic(baseAddr + 0x00, 0, "cmplwi", new PpcOperand[] { new PpcRegisterOperand("r3", 3), new PpcImmediateOperand(1) }),
            PpcInstruction.Synthetic(baseAddr + 0x04, 0, "lis", new PpcOperand[] { new PpcRegisterOperand("r12", 12), new PpcImmediateOperand(unchecked((short)0x8000)) }),
            PpcInstruction.Synthetic(baseAddr + 0x08, 0, "addi", new PpcOperand[] { new PpcRegisterOperand("r12", 12), new PpcRegisterOperand("r12", 12), new PpcImmediateOperand(0x0100) }),
            PpcInstruction.Synthetic(baseAddr + 0x0C, 0, "lwzx", new PpcOperand[] { new PpcRegisterOperand("r0", 0), new PpcRegisterOperand("r12", 12), new PpcRegisterOperand("r3", 3) }),
            PpcInstruction.Synthetic(baseAddr + 0x10, 0, "mtctr", new PpcOperand[] { new PpcRegisterOperand("r0", 0) }),
            PpcInstruction.Synthetic(baseAddr + 0x14, 0, "bctr", System.Array.Empty<PpcOperand>(), isReturn: false, isCall: false, isConditional: false),
        };

        var missingEntryImage = TranslatorCppTestHarness.CreateImage((tableAddr + 0x00, baseAddr + 0x20));
        Assert.False(JumpTableDetector.TryRecognize(
            ordered,
            BuildIndex(ordered),
            baseAddr + 0x14,
            baseAddr,
            baseAddr + 0x100,
            missingEntryImage,
            out _,
            out _));

        var outOfWindowImage = TranslatorCppTestHarness.CreateImage(
            (tableAddr + 0x00, 0x90000000u),
            (tableAddr + 0x04, baseAddr + 0x20));
        Assert.False(JumpTableDetector.TryRecognize(
            ordered,
            BuildIndex(ordered),
            baseAddr + 0x14,
            baseAddr,
            baseAddr + 0x100,
            outOfWindowImage,
            out _,
            out _));
    }
}
