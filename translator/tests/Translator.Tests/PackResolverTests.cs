using System.Text;
using Translator.Core.Mods.Packs;
using Xunit;

namespace Translator.Tests;

public sealed class PackResolverTests
{
    private static readonly (string, byte[])[] Files =
    [
        ("a.bin", "0123456789"u8.ToArray()), ("Sub/b.bin", "bbbb"u8.ToArray()), ("Sub/Deep/c.bin", "cccc"u8.ToArray())
    ];

    private static string Text(PackDescription pack, string path) =>
        Encoding.ASCII.GetString(pack.ReadAllBytes(pack.Find(path)!)).Replace('\0', '.');

    [Fact]
    public void NestedXmlKeepsTheSelectedFolderSeparateFromTheSdCard()
    {
        using var fixture = new PackFixture(files: Files);
        fixture.Add("patch.bin", "XYZ"u8.ToArray());
        fixture.AddPatch("""<file disc="/a.bin" external="/patch.bin"/>""");
        var selected = Directory.CreateDirectory(Path.Combine(fixture.Card, "Example")).FullName;
        Directory.Move(Path.Combine(fixture.Card, "riivolution"), Path.Combine(selected, "xml"));
        Directory.CreateDirectory(Path.Combine(fixture.Card, "riivolution"));
        fixture.AddPatch("""<file disc="/Sub/b.bin" external="/patch.bin"/>""");

        var nested = PackResolver.Resolve(new(fixture.Disc, selected, [], "Other display name", null, null));
        Assert.Equal(fixture.Card, nested.Root);
        Assert.Equal("Example", nested.Subfolder);
        Assert.Equal("XYZ", Text(nested, "a.bin"));
        var card = fixture.Resolve();
        Assert.Null(card.Subfolder);
        Assert.Equal("XYZ", Text(card, "Sub/b.bin"));
    }

    [Theory]
    [InlineData("", "XYZ")]
    [InlineData("resize=\"false\"", "XYZ3456789")]
    [InlineData("offset=\"6\"", "0123XYZ")]
    [InlineData("offset=\"4\" resize=\"false\"", "0123XYZ789")]
    [InlineData("offset=\"12\"", "0123456789..XYZ")]
    [InlineData("fileoffset=\"1\" length=\"1\" resize=\"false\"", "Y123456789")]
    [InlineData("length=\"5\" resize=\"false\"", "XYZ..56789")]
    [InlineData("fileoffset=\"9\" length=\"2\"", "..")]
    public void AFilePatchPutsItsBytesIntoTheDiscFile(string attributes, string expected)
    {
        using var fixture = new PackFixture(files: Files);
        fixture.Add("new.bin", "XYZ"u8.ToArray());
        fixture.AddPatch($"<file disc=\"/A.BIN\" external=\"/NEW.bin\" {attributes}/>");

        var pack = fixture.Resolve();

        var file = Assert.Single(pack.DiscFiles);
        Assert.Equal("a.bin", file.Path);
        Assert.Equal(expected, Text(pack, "a.bin"));
        Assert.Equal(file.Size, file.Parts.Sum(part => part.Size));
        Assert.False(file.Code);
    }

    [Fact]
    public void LaterPatchesSeeTheResultOfEarlierOnes()
    {
        using var fixture = new PackFixture(files: Files);
        fixture.Add("one", "1111"u8.ToArray());
        fixture.Add("two", "22"u8.ToArray());
        fixture.AddPatch("""
            <file disc="/a.bin" external="/one" offset="4" resize="false"/><file disc="/a.bin" external="/two" offset="4" resize="false"/>
            """);
        var pack = fixture.Resolve();
        Assert.Equal("01232211" + "89", Text(pack, "a.bin"));
    }

    [Fact]
    public void FilesAreOnlyAddedWhenThePatchCreatesThem()
    {
        using var fixture = new PackFixture(files: Files);
        fixture.Add("new", "N"u8.ToArray());
        fixture.AddPatch("""
            <file disc="/x/y.bin" external="/new"/><file disc="/Sub/New/z.bin" external="/new" create="true"/>
            <file disc="c.BIN" external="/new"/><file disc="missing.bin" external="/new" create="true"/><file disc="/a.bin" external="/gone"/>
            """);
        var pack = fixture.Resolve();
        Assert.Equal(["Sub/Deep/c.bin", "Sub/New/z.bin"], pack.DiscFiles.Select(file => file.Path));
    }

    [Theory]
    [InlineData("<folder disc=\"/\" external=\"mod\"/>", "Sub/b.bin a.bin")]
    [InlineData("<folder disc=\"/\" external=\"mod\" recursive=\"false\"/>", "a.bin")]
    [InlineData("<folder external=\"mod\"/>", "a.bin")]
    [InlineData("<folder disc=\"/Sub\" external=\"mod/sub\" create=\"1\"/>", "Sub/b.bin Sub/extra.bin")]
    public void FoldersPatchTheFilesTheyHave(string patch, string expected)
    {
        using var fixture = new PackFixture(files: Files);
        fixture.Add("mod/a.bin", 1);
        fixture.Add("mod/sub/b.bin", 2);
        fixture.Add("mod/sub/extra.bin", 3);
        fixture.AddPatch(patch, root: "/");
        Assert.Equal(expected, string.Join(' ', fixture.Resolve().DiscFiles.Select(file => file.Path)));
    }

    [Theory]
    [InlineData("../../new")]
    [InlineData("..\\\\new")]
    [InlineData("C:/new")]
    public void APackOnlyReadsItsOwnCard(string external)
    {
        using var fixture = new PackFixture(files: Files);
        fixture.Add("new", 1);
        File.WriteAllBytes(Path.Combine(fixture.Card, "..", "new"), [2]);
        fixture.AddPatch($"<file disc=\"/a.bin\" external=\"{external}\"/>");
        Assert.Empty(fixture.Resolve().DiscFiles);
    }

    [Fact]
    public void TheCodeHashOnlyFollowsWhatIsTranslated()
    {
        using var fixture = new PackFixture(files: Files);
        fixture.Add("track", 1);
        fixture.Add("value", 0x60, 0, 0, 0);
        fixture.AddPatch("""<file disc="/a.bin" external="/track"/><memory offset="0x80004000" valuefile="/value"/>""");
        var first = fixture.Resolve();
        Assert.Equal((first.Code, first.Content), (fixture.Resolve().Code, fixture.Resolve().Content));
        Assert.Null(first.ProjectCode());
        Assert.Equal(["riivolution/pack.xml", "track", "value"], first.Files.Select(file => file.Path));
        Assert.Equal([true, false, true], first.Files.Select(file => file.Code));

        fixture.Add("track", 2);
        var track = fixture.Resolve();
        Assert.Equal(first.Code, track.Code);
        Assert.NotEqual(first.Content, track.Content);

        fixture.Add("value", 0x60, 0, 0, 1);
        var value = fixture.Resolve();
        Assert.NotEqual(track.Code, value.Code);
        Assert.NotEqual(track.Content, value.Content);
    }

    [Fact]
    public void KnownHashesAreKeptForDataButNeverForCode()
    {
        using var fixture = new PackFixture(files: Files);
        fixture.Add("track", 1);
        fixture.Add("value", 0x60, 0, 0, 0);
        fixture.AddPatch("""<file disc="/a.bin" external="/track"/><memory offset="0x80004000" valuefile="/value"/>""");
        var first = fixture.Resolve();
        var old = first with { Files = first.Files.Select(file => file with { Sha256 = "old" }).ToArray() };

        Assert.Equal(["old"], fixture.Resolve(old).Files.Where(file => file.Sha256 == "old").Select(file => file.Sha256));
        File.SetLastWriteTimeUtc(Path.Combine(fixture.Card, "track"), DateTime.UtcNow.AddHours(1));
        Assert.DoesNotContain(fixture.Resolve(old).Files, file => file.Sha256 == "old");
    }

    [Fact]
    public void ADescriptionSurvivesBeingWrittenAndNoticesChangedCode()
    {
        using var fixture = new PackFixture(files: Files);
        fixture.Add("value", 0x60, 0, 0, 0);
        fixture.AddPatch("""<memory offset="0x80004000" valuefile="/value"/><savegame external="/save" clone="0"/>""");
        var pack = fixture.Resolve();
        var path = Path.Combine(fixture.Card, "pack.json");
        pack.Write(path);

        var read = PackDescription.Read(path);

        Assert.Contains("\"save\":{\"path\":\"save\",\"clone\":false}", File.ReadAllText(path));
        Assert.Equal(new PackSave("save", false), read.Save);
        Assert.Equal((pack.Code, pack.Content), (read.Code, read.Content));
        read.CheckCode();
        fixture.Add("value", 0x60, 0, 0, 1);
        Assert.Contains("value changed", Assert.Throws<PackException>(read.CheckCode).Message);
    }

    [Fact]
    public void ChoicesComeFromTheFileThenTheCardThenThePlayer()
    {
        using var fixture = new PackFixture(files: Files);
        foreach (var name in new[] { "1", "2", "3" }) fixture.Add(name, Encoding.ASCII.GetBytes(name));
        fixture.AddXml("""
            <options><section name="S"><option name="O" default="1">
              <choice name="One"><patch id="p"><param name="n" value="1"/></patch></choice>
              <choice name="Two"><patch id="p"><param name="n" value="2"/></patch></choice>
              <choice name="Three"><patch id="p"><param name="n" value="3"/></patch></choice>
            </option></section></options>
            <patch id="p"><file disc="/a.bin" external="/{$n}"/></patch>
            """);
        Assert.Equal("1", Text(fixture.Resolve(), "a.bin"));

        fixture.Add("riivolution/config/TESP.xml", Encoding.UTF8.GetBytes("""<riivolution version="2"><option id="SO" default="2"/></riivolution>"""));
        var saved = fixture.Resolve();
        Assert.Equal("2", Text(saved, "a.bin"));
        Assert.Contains(saved.Files, file => file is { Path: "riivolution/config/TESP.xml", Code: true });

        var chosen = fixture.Resolve(choices: new PackChoice("", "O", 3));
        Assert.Equal("3", Text(chosen, "a.bin"));
        Assert.Equal(new PackOption(0, "S", "", "O", 3, "Three"), Assert.Single(chosen.Options));
        Assert.Throws<PackException>(() => fixture.Resolve(choices: new PackChoice("", "O", 0)));
        Assert.Throws<PackException>(() => fixture.Resolve(choices: new PackChoice("", "O", 4)));
    }

    [Fact]
    public void AnOptionInTwoFilesCanBeChosenForEach()
    {
        using var fixture = new PackFixture(files: Files);
        fixture.Add("1", "1"u8.ToArray());
        fixture.Add("2", "2"u8.ToArray());
        foreach (var (name, target) in new[] { ("one", "a.bin"), ("two", "Sub/b.bin") })
            fixture.AddXml($"""
                <options><section name="S"><option id="o" name="O" default="1">
                  <choice name="One"><patch id="1"/></choice><choice name="Two"><patch id="2"/></choice>
                </option></section></options>
                <patch id="1"><file disc="/{target}" external="/1"/></patch><patch id="2"><file disc="/{target}" external="/2"/></patch>
                """, $"riivolution/{name}.xml");

        var one = fixture.Resolve(choices: [new PackChoice("S", "o", 2, "riivolution/one.xml"), new PackChoice("S", "o", 1, "Riivolution/TWO.xml")]);
        Assert.Equal(("2", "1"), (Text(one, "a.bin"), Text(one, "Sub/b.bin")));
        Assert.Equal([2u, 1u], one.Options.Select(option => option.Choice));

        var both = fixture.Resolve(choices: new PackChoice("S", "o", 2));
        Assert.Equal(("2", "2"), (Text(both, "a.bin"), Text(both, "Sub/b.bin")));
        Assert.Throws<PackException>(() => fixture.Resolve(choices: new PackChoice("S", "o", 1, "riivolution/three.xml")));
    }

    [Fact]
    public void AnUpdateOfThePackMayTakeAwayAnOldChoiceButNotANewOne()
    {
        using var fixture = new PackFixture(files: Files);
        fixture.Add("x", "x"u8.ToArray());
        const string patch = """<patch id="p"><file disc="/a.bin" external="/x"/></patch>""";
        fixture.AddXml($"""
            <options><section name="S">
              <option id="main" name="Main"><choice name="On"><patch id="p"/></choice></option>
              <option id="gone" name="Gone"><choice name="Yes"/></option><option id="off" name="Off"><choice name="Yes"/></option>
              <option id="less" name="Less"><choice name="A"/><choice name="B"/></option>
            </section></options>{patch}
            """);
        PackChoice Choose(string option, uint choice) => new("S", option, choice, "riivolution/pack.xml");
        PackChoice[] choices = [Choose("main", 1), Choose("gone", 1), Choose("off", 0), Choose("less", 2)];
        var old = fixture.Resolve(choices: choices);
        Assert.Empty(old.Warnings);

        fixture.AddXml($"""
            <options><section name="S">
              <option id="main" name="Main"><choice name="On"><patch id="p"/></choice></option>
              <option id="less" name="Less" default="1"><choice name="A"/></option>
            </section></options>{patch}
            """);
        var updated = fixture.Resolve(old, choices: choices);

        Assert.Equal(["The mod no longer has \"Yes\" for \"Gone\".", "The mod no longer has \"off\" for \"Off\".",
            "The mod no longer has \"B\" for \"Less\"."], updated.Warnings);
        Assert.Equal([("main", 1u), ("less", 1u)], updated.Options.Select(option => (option.Id, option.Choice)));
        Assert.Throws<PackException>(() => fixture.Resolve(choices: choices));
        // it was never set to this
        Assert.Throws<PackException>(() => fixture.Resolve(old, choices: [Choose("main", 1), Choose("off", 1)]));
        Assert.Throws<PackException>(() => fixture.Resolve(old, choices: [Choose("main", 1), Choose("typo", 1)]));
        // and what the new description no longer has isn't remembered any longer
        Assert.Throws<PackException>(() => fixture.Resolve(updated, choices: choices));
    }

    [Fact]
    public void AnOptionThatIsOffInsteadOfItsDefaultStaysOff()
    {
        using var fixture = new PackFixture(files: Files);
        fixture.Add("x", "x"u8.ToArray());
        fixture.AddXml("""
            <options><section name="S"><option id="a" name="A" default="1"><choice name="On"><patch id="a"/></choice></option>
            <option id="b" name="B" default="1"><choice name="On"><patch id="b"/></choice></option></section></options>
            <patch id="a"><file disc="/a.bin" external="/x"/></patch><patch id="b"><file disc="/Sub/b.bin" external="/x"/></patch>
            """);
        var first = fixture.Resolve(choices: new PackChoice("", "b", 0));
        Assert.Equal([1u, 0u], first.Options.Select(option => option.Choice));

        var again = fixture.Resolve(first, choices: first.Options.Select(option =>
            new PackChoice(option.Section, option.Id, option.Choice, first.Xml[option.Xml])).ToArray());

        Assert.Equal("a.bin", Assert.Single(again.DiscFiles).Path);
        Assert.Equal(first.Content, again.Content);
    }

    [Fact]
    public void EditingAPatchFileWithoutChangingTheCodeKeepsTheCodeHash()
    {
        using var fixture = new PackFixture(files: Files);
        fixture.Add("x", "x"u8.ToArray());
        fixture.AddPatch("""<file disc="/a.bin" external="/x"/><memory offset="0x80004000" value="60000000"/>""");
        var first = fixture.Resolve();
        fixture.AddPatch("""<file disc="/Sub/b.bin" external="/x"/><memory offset="0x80004000" value="60000000"/>""");
        var edited = fixture.Resolve(first);
        Assert.Equal(first.Code, edited.Code);
        Assert.NotEqual(first.Content, edited.Content);
        Assert.NotEqual(first.Files[0].Sha256, edited.Files[0].Sha256);
    }

    [Fact]
    public void TheLoaderOfAKamekModuleIsReplacedByTheModule()
    {
        using var fixture = new PackFixture(files: Files);
        fixture.Add("Code.pul", PackFixture.Words(0x4B616D65, 0x6B000003, 0, 0, 0, 0, 0x20, 0));
        var loader = Convert.ToHexString([.. PackFixture.Words(0x4E800020), .. "/Binaries/Code.pul\0"u8]);
        fixture.AddPatch($"""
            <file disc="/Binaries/Code.pul" external="/Code.pul" create="true"/>
            <memory offset="0x80001800" value="{loader}"/><memory offset="0x80004004" value="4BFFD7FC"/><memory offset="0x80004008" value="60000000"/>
            """);

        var pack = fixture.Resolve();

        Assert.Equal("Binaries/Code.pul", pack.Kamek);
        Assert.True(Assert.Single(pack.DiscFiles).Code);
        Assert.Equal("0x80004008", Assert.Single(pack.Memory).Address);
        Assert.Null(pack.ProjectCode());
    }

    [Fact]
    public void CodeThatNothingLoadsIsRefused()
    {
        using var fixture = new PackFixture(files: Files);
        fixture.Add("Code.pul", PackFixture.Words(0x4B616D65, 0x6B000003, 0, 0, 0, 0, 0x20, 0));
        fixture.AddPatch("""<file disc="/Code.pul" external="/Code.pul" create="true"/>""");
        Assert.Throws<PackException>(() => fixture.Resolve());
    }

    [Fact]
    public void CheatCodesAndEmptyPacksAreRefused()
    {
        using var fixture = new PackFixture(files: Files);
        fixture.AddPatch("""<memory offset="0x80001800" value="00D0C0DE00D0C0DE"/>""");
        Assert.Contains("cheat codes", Assert.Throws<PackException>(() => fixture.Resolve()).Message);
        fixture.AddXml("<patch id=\"p\"/>");
        Assert.Contains("turned on", Assert.Throws<PackException>(() => fixture.Resolve()).Message);
        fixture.AddXml("<id game=\"ABC\"/>");
        Assert.Contains("another game", Assert.Throws<PackException>(() => fixture.Resolve()).Message);
    }

    [Fact]
    public void AReplacedProgramNeedsAProjectOfItsOwn()
    {
        using var fixture = new PackFixture(files: Files);
        fixture.Add("main.dol", 1, 2, 3);
        fixture.AddPatch("""<file disc="main.dol" external="/main.dol"/>""");
        var pack = fixture.Resolve();
        Assert.Equal("sys/main.dol", Assert.Single(pack.DiscFiles).Path);
        Assert.Equal(pack.Code, pack.ProjectCode());
    }
}
