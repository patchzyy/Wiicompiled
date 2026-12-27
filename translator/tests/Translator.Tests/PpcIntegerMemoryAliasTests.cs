using Translator.Core.Disassembly;
using Translator.Core.Ir;
using Translator.Core.Lifting;

namespace Translator.Tests;

public sealed class PpcIntegerMemoryAliasTests
{
    private const uint Address = 0x80001000;

    private static uint D(uint opcode, uint rt, uint ra) =>
        (opcode << 26) | (rt << 21) | (ra << 16) | 0xFFFCu;

    private static IReadOnlyList<IrInstruction> Lift(uint word) =>
        Assert.Single(new PpcLifter().Lift([PpcDecoder.Decode(Address, word)])).Ir;

    [Theory]
    [InlineData(0u, 3u)]
    [InlineData(29u, 29u)]
    [InlineData(29u, 30u)]
    public void MultipleLoadsKeepTheOriginalBaseWhenItIsOverwritten(uint first, uint ra)
    {
        var ir = Lift(D(46, first, ra));
        var saved = Assert.IsType<IrAssign>(ir[0]);
        Assert.Equal(IrValue.Register($"r{ra}"), saved.Value);
        Assert.Equal(33 - (int)first, ir.Count);
        for (int i = 1; i < ir.Count; ++i)
            Assert.Equal(new IrLoad($"r{first + i - 1}", new IrAddress(saved.Destination, (i - 2) * 4), 4), ir[i]);
    }

    [Fact]
    public void MultipleLoadsAvoidCopiesWhenTheBaseIsNotReadAfterItChanges()
    {
        Assert.Equal(new IrLoad("r31", new IrAddress("r28", 4), 4), Lift(D(46, 29, 28))[^1]);
        Assert.Equal(new IrLoad("r31", new IrAddress("r31", 4), 4), Lift(D(46, 29, 31))[^1]);
        Assert.Equal(new IrStore(new IrAddress("r31", 4), IrValue.Register("r31"), 4), Lift(D(47, 29, 31))[^1]);
    }
}
