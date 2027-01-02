using Translator.Core.Mods.Packs;
using Xunit;

namespace Translator.Tests;

public sealed class RiivolutionXmlTests
{
    private static RiivolutionXml Parse(string body) => RiivolutionXml.Parse($"<wiidisc version=\"1\">{body}</wiidisc>");

    [Theory]
    [InlineData("", true)]
    [InlineData("<id game=\"TES\"/>", true)]
    [InlineData("<id game=\"TESP01\"/>", true)]
    [InlineData("<id game=\"TXS\"/>", false)]
    [InlineData("<id game=\"TES\" developer=\"02\"/>", false)]
    [InlineData("<id game=\"TES\" disc=\"1\"/>", false)]
    [InlineData("<id game=\"TES\" version=\"2\"/>", true)]
    [InlineData("<id game=\"TES\" version=\"0\"/>", false)]
    [InlineData("<id game=\"TES\"><region type=\"E\"/><region type=\"P\"/></id>", true)]
    [InlineData("<id game=\"TES\"><region type=\"E\"/></id>", false)]
    public void TheIdFiltersTheGame(string id, bool expected) => Assert.Equal(expected, Parse(id).IsFor("TESP01", 0, 2));

    [Theory]
    [InlineData("<wiidisc version=\"2\"/>")]
    [InlineData("<other version=\"1\"/>")]
    [InlineData("<wiidisc version=\"1\">")]
    public void RefusesOtherFiles(string text) => Assert.Throws<InvalidDataException>(() => RiivolutionXml.Parse(text));

    [Fact]
    public void ParametersGoFromTheOptionToThePatchAndTheGameWins()
    {
        var xml = Parse("""
            <options><section name="S"><option name="O" default="1">
              <param name="a" value="option"/><param name="b" value="option"/><param name="c" value="option"/><param name="__region" value="X"/>
              <choice name="C"><param name="b" value="choice"/><param name="c" value="choice"/>
                <patch id="p"><param name="c" value="patch"/></patch></choice>
            </option></section></options>
            <patch id="p" root="/{$__gameid}{$__region}{$__maker}">
              <file disc="/{$a}/{$b}/{$c}" external="{$unknown}"/><memory offset="0x80004000" valuefile="{$c}.bin"/>
            </patch>
            """);

        var patch = Assert.Single(xml.ActivePatches("TESP01"));

        Assert.Equal("/TESP01", patch.Root);
        var file = Assert.Single(patch.Files);
        Assert.Equal(("/option/choice/patch", "{$unknown}"), (file.Disc, file.External));
        Assert.Equal("patch.bin", Assert.Single(patch.Memory).ValueFile);
    }

    [Fact]
    public void AMacroAddsACopyOfItsOptionWithItsOwnParameters()
    {
        var xml = Parse("""
            <options>
              <section name="S">
                <option id="o" name="First" default="1"><param name="n" value="1"/><choice name="On"><patch id="p"/></choice></option>
                <option name="Last"/>
              </section>
              <macro id="o" name="Second"><param name="n" value="2"/></macro>
              <macro id="missing" name="Third"/>
            </options>
            <patch id="p"><file disc="/{$n}" external="x"/></patch>
            """);

        Assert.Equal(["First", "Last", "Second"], xml.Options.Select(option => option.Name));
        Assert.Equal(["/1", "/2"], xml.ActivePatches("TESP01").Select(patch => patch.Files[0].Disc));
    }

    [Fact]
    public void ReadsValuesLikeDolphin()
    {
        var xml = Parse("""
            <!-- <not xml -->
            <options><section name="A & B"><option name="O" default="1"><choice><patch id="p"/></choice></option></section></options>
            <patch id="p">
              <file disc="a" external="a"/>
              <file disc="b" external="b" resize="false" create="Yes" offset="0x10zz" fileoffset="12 apples" length="-4"/>
              <folder external="c" recursive="0" length="99999999999"/>
              <memory offset="0x80004000" value="0x4E800020" original="abc" ocarina="1" align="4"/>
              <savegame external="save"/>
            </patch>
            """);

        var patch = Assert.Single(xml.ActivePatches("TESP01"));

        Assert.Equal("A & B", Assert.Single(xml.Sections));
        Assert.Equal(
        [
            new RiivolutionFile("a", "a", true, false, 0, 0, 0),
            new RiivolutionFile("b", "b", false, true, 0x10, 12, 0)
        ], patch.Files);
        Assert.Equal(new RiivolutionFolder("", "c", true, false, false, uint.MaxValue), Assert.Single(patch.Folders));
        Assert.True(Assert.Single(patch.Saves).CopiesOriginal);
        var memory = Assert.Single(patch.Memory);
        Assert.Equal([0x4E, 0x80, 0x00, 0x20], memory.Value);
        Assert.Empty(memory.Original);
        Assert.Equal((true, false, 4u), (memory.Ocarina, memory.Search, memory.Align));
    }

    [Fact]
    public void SavedChoicesFindAnOptionByIdOrSectionAndName()
    {
        const string body = """
            <options><section name="S">
              <option id="x" name="WithId"><choice name="1"/><choice name="2"/></option>
              <option name="Plain"><choice name="1"/></option>
            </section></options>
            """;
        var xml = Parse(body);
        RiivolutionChoices.ApplySaved(xml, """
            <riivolution version="2"><option id="x" default="2"/><option id="SPlain" default="1"/><option id="gone" default="1"/></riivolution>
            """);
        Assert.Equal([2u, 1u], xml.Options.Select(option => option.Selected));

        var older = Parse(body);
        RiivolutionChoices.ApplySaved(older, "<riivolution version=\"1\"><option id=\"x\" default=\"2\"/></riivolution>");
        Assert.Equal([0u, 0u], older.Options.Select(option => option.Selected));
    }

    [Fact]
    public void AChoiceNamesItsOptionAndHasToExist()
    {
        var xml = Parse("""
            <options><section name="A"><option id="x" name="Same"><choice/></option></section>
            <section name="B"><option name="Same"><choice/><choice/></option></section></options>
            """);

        Assert.True(RiivolutionChoices.Apply(xml, new PackChoice("B", "Same", 2)));
        Assert.Equal([0u, 2u], xml.Options.Select(option => option.Selected));
        Assert.True(RiivolutionChoices.Apply(xml, new PackChoice("", "x", 1)));
        Assert.Equal([1u, 2u], xml.Options.Select(option => option.Selected));
        Assert.False(RiivolutionChoices.Apply(xml, new PackChoice("A", "Same", 2)));
        Assert.False(RiivolutionChoices.Apply(xml, new PackChoice("", "Other", 1)));
    }
}
