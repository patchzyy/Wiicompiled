using Translator.Core.Analysis;
using Xunit;

namespace Translator.Tests;

public class GuestJumpsTests
{
    [Fact]
    public void ContextSavesCanBeReturnedToLikeSetjmp()
    {
        var jumps = new GuestJumps([0x80001000], [0x80002000], [0x80003000]);

        Assert.True(jumps.TryGetSave(0x80001000, out var jumpBuffer));
        Assert.False(jumps.SavesContext(jumpBuffer));
        Assert.True(jumps.TryGetSave(0x80003000, out var context));
        Assert.True(jumps.SavesContext(context));
        Assert.True(jumps.Contains(0x80003000));
        Assert.False(jumps.TryGetRestore(0x80003000, out _));
    }
}
