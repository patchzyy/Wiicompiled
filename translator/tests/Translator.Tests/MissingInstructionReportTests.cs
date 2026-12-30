using System.IO;
using System.Linq;
using Translator.Core.Ir;
using Xunit;

namespace Translator.Tests;

public sealed class MissingInstructionReportTests
{
    [Fact]
    public void NothingMissingLetsTheTranslationGoOn()
    {
        var (stop, text) = Print();

        Assert.False(stop);
        Assert.Empty(text);
    }

    [Fact]
    public void EveryMissingInstructionIsNamedOnceInAddressOrder()
    {
        var late = new IrUndefined(0x80002000, 0x7C0004AC, "sync");
        var early = new IrUndefined(0x80001000, 0x7C00FFEC, "dcbz r0, r31");

        // functions that share code report it more than once
        var (stop, text) = Print(late, early, late);

        Assert.True(stop);
        Assert.Contains("Translation stopped: 2 unsupported instruction(s)", text);
        var lines = text.Split('\n').Where(static line => line.Contains(" at 0x")).ToArray();
        Assert.Equal(2, lines.Length);
        Assert.Contains("0x80001000: dcbz r0, r31 (0x7C00FFEC)", lines[0]);
        Assert.Contains("0x80002000: sync (0x7C0004AC)", lines[1]);
    }

    [Fact]
    public void ALongListIsCutButCounted()
    {
        var (stop, text) = Print(Enumerable.Range(0, 60)
            .Select(static i => new IrUndefined(0x80001000 + (uint)i * 4, 0x7C0004AC, "sync")).ToArray());

        Assert.True(stop);
        Assert.Contains("Translation stopped: 60 ", text);
        Assert.Equal(50, text.Split('\n').Count(static line => line.Contains(" at 0x")));
        Assert.Contains("and 10 more", text);
    }

    private static (bool Stop, string Text) Print(params IrUndefined[] missing)
    {
        using var writer = new StringWriter();
        return (MissingInstructionReport.Print(missing, writer), writer.ToString());
    }
}
