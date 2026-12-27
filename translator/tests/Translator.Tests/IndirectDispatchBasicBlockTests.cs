using Translator.Core.Analysis.BasicBlocks;
using Translator.Core.Disassembly;
using Xunit;

namespace Translator.Tests;

public class IndirectDispatchBasicBlockTests
{
    [Theory]
    [InlineData(0x4E800421u)] // bctrl
    [InlineData(0x4E800021u)] // blrl
    [InlineData(0x48000101u)] // bl +0x100
    public void CallReturnsToNextCaseWhenItIsAlsoATableTarget(uint call)
    {
        var blocks = BasicBlockBuilder.Build([
            PpcDecoder.Decode(0x1000, 0x41810008), // bgt default
            new PpcInstruction(0x1004, 0x4E800420, "bctr", [], [0x100C, 0x1010, 0x1010],
                isReturn: false, isCall: false, isConditionalBranch: false),
            PpcDecoder.Decode(0x1008, 0x4E800020), // default
            PpcDecoder.Decode(0x100C, call),
            PpcDecoder.Decode(0x1010, 0x4E800020)
        ]);

        var byAddress = blocks.ToDictionary(block => block.StartAddress);
        Assert.Equal(new uint[] { 0x100C, 0x1010 }, byAddress[0x1004].Successors);
        Assert.Equal(0x1000u, Assert.Single(byAddress[0x1008].Predecessors));
        Assert.Equal(0x1010u, Assert.Single(byAddress[0x100C].Successors));
        Assert.Equal(new uint[] { 0x1004, 0x100C }, byAddress[0x1010].Predecessors);
    }

    [Fact]
    public void UnlinkedIndirectJumpDoesNotFallThroughToAdjacentBlock()
    {
        var blocks = BasicBlockBuilder.Build([
            PpcDecoder.Decode(0x1000, 0x41810008), // bgt +8
            PpcDecoder.Decode(0x1004, 0x4E800420), // bctr
            PpcDecoder.Decode(0x1008, 0x4E800020)
        ]);

        Assert.Empty(blocks[1].Successors);
        Assert.Equal(0x1000u, Assert.Single(blocks[2].Predecessors));
    }
}
