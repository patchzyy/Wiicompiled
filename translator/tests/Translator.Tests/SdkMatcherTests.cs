using Translator.Core.Loading;
using Translator.Core.NewGame;
using Translator.Core.Parsing.Dol;
using Xunit;

namespace Translator.Tests;

public sealed class SdkMatcherTests
{
    [Theory]
    [InlineData(0x90830004u)]
    [InlineData(0x90830010u)]
    public void AUniqueFieldSetterStillNeedsIndependentEvidence(uint store)
    {
        DolFile Program(uint value) => SyntheticDolFactory.Create(0x80004000, sections:
        [
            SyntheticDolFactory.Text(0, 0x80004000,
                0x3C208001, 0x3C408002, 0x3DA08003, 0x4E800020,
                0x38600000 | value, 0x38800002, 0x38A00003, 0x48000009, 0x4E800020,
                store, 0x4E800020)
        ]);
        var map = FunctionMap.Parse(["80004010 caller", "80004024 setter"], "source");
        var signatures = SdkSignature.Generate(Program(1), map, ["caller", "setter"], []).ToArray();

        var known = FunctionMap.Parse(SdkMatcher.CreateMap(Program(1), signatures), "known");
        var unrelated = FunctionMap.Parse(SdkMatcher.CreateMap(Program(2), signatures), "unrelated");
        Assert.Equal("setter", known.NameOf(0x80004024));
        Assert.Null(unrelated.NameOf(0x80004024));
    }

    [Fact]
    public void MatchingContextAloneCanConfirmATextureSetter()
    {
        static DolFile Program(uint after) => SyntheticDolFactory.Create(0x80004000, sections:
        [
            SyntheticDolFactory.Text(0, 0x80004000,
                0x3C208001, 0x3C408002, 0x3DA08003, 0x60000000,
                0x38600001, 0x38800002, 0x38A00003, 0x4E800020,
                0x90830010, 0x4E800020,
                after, 0x38800005, 0x38A00006, 0x60000000,
                0x38600007, 0x38800008, 0x38A00009, 0x4E800020)
        ]);
        var source = Program(0x38600004);
        var map = FunctionMap.Parse(["80004020 GXInitTexObjUserData", "80004028"], "source");
        var signatures = SdkSignature.Generate(source, map, ["GXInitTexObjUserData"], []).ToArray();

        var known = FunctionMap.Parse(SdkMatcher.CreateMap(source, signatures), "known");
        var unrelated = FunctionMap.Parse(SdkMatcher.CreateMap(Program(0x38600005), signatures), "unrelated");
        Assert.Equal("GXInitTexObjUserData", known.NameOf(0x80004020));
        Assert.Null(unrelated.NameOf(0x80004020));
    }

    [Theory]
    [InlineData(true, true)]
    [InlineData(true, false)]
    [InlineData(false, true)]
    [InlineData(false, false)]
    public void RelocationMustPreserveWhichCallsShareACallee(bool sameSource, bool sameTarget)
    {
        static DolFile Program(uint firstCall, uint secondCall) => SyntheticDolFactory.Create(0x80004000, sections:
        [
            SyntheticDolFactory.Text(0, 0x80004000,
                0x3C208001, 0x3C408002, 0x3DA08003, 0x4E800020,
                0x7C0802A6, 0x9421FFF0, 0x90010014, firstCall, secondCall,
                0x80010014, 0x7C0803A6, 0x38210010, 0x4E800020,
                0x38600001, 0x4E800020, 0x38600002, 0x4E800020)
        ]);
        var map = FunctionMap.Parse(["80004010 caller", "80004034 first", "8000403c second"], "source");
        var source = Program(0x48000019, sameSource ? 0x48000015u : 0x4800001Du);
        var caller = Assert.Single(SdkSignature.Generate(source, map, ["caller"], []), s => s.Name == "caller");
        var target = Program(0x48000021, sameTarget ? 0x4800001Du : 0x48000015u);
        var result = FunctionMap.Parse(SdkMatcher.CreateMap(target, [caller]), "target");

        var matches = sameSource == sameTarget;
        Assert.Equal(matches ? "caller" : null, result.NameOf(0x80004010));
        Assert.Equal(matches ? "first" : null, result.NameOf(0x8000403c));
        Assert.Equal(matches && !sameSource ? "second" : null, result.NameOf(0x80004034));
    }
}
