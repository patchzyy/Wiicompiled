using System.Buffers.Binary;
using System.Text;
using System.Text.Json;
using Translator.Cli.Configuration;
using Translator.Core.Mods;
using Translator.Core.Mods.Packs;
using Translator.Core.Parsing.Kamek;
using Xunit;

namespace Translator.Tests;

/// <summary>The commands both launchers and the builder run, as they run them.</summary>
public sealed class ModCommandsTests
{
    private const string TwoOptions = """
        <options><section name="S">
          <option id="a" name="A" default="1"><choice name="On"><patch id="p"/></choice></option>
          <option id="b" name="B"><choice name="One"/><choice name="Two"/></option>
        </section></options><patch id="p"><file disc="/a.bin" external="/x"/></patch>
        """;

    private static PackFixture Fixture()
    {
        var fixture = new PackFixture("TEST01", ("a.bin", "0123"u8.ToArray()));
        fixture.Add("x", "é"u8.ToArray());
        return fixture;
    }

    private static CliRun Run(PackFixture fixture, string command, params string[] more) =>
        CliRun.Invoke(fixture.Card, [command, "--disc", fixture.Disc, "--pack", fixture.Card, .. more]);

    private static string Choices(PackFixture fixture, string json)
    {
        fixture.Add("choices.json", Encoding.UTF8.GetBytes(json));
        return Path.Combine(fixture.Card, "choices.json");
    }

    [Fact]
    public void ModOptionsPrintsWhatCanBeChosen()
    {
        using var fixture = Fixture();
        fixture.AddXml(TwoOptions.Replace("\"One\"", "\"Één\""));
        fixture.AddXml("<id game=\"XYZ\"/>", "riivolution/wrong.xml");
        var choices = Choices(fixture, """
            [{"xml":"riivolution\\pack.xml","section":"S","option":"b","choice":2},{"section":"S","option":"gone","choice":1}]
            """);

        var run = Run(fixture, "mod-options", "--options", choices);

        Assert.Equal((0, ""), (run.ExitCode, run.Error));
        using var json = JsonDocument.Parse(run.Output);
        var files = json.RootElement.GetProperty("files");
        Assert.Equal(["riivolution/pack.xml", "riivolution/wrong.xml"], files.EnumerateArray().Select(file => file.GetProperty("xml").GetString()));
        Assert.False(files[1].GetProperty("valid").GetBoolean());
        Assert.NotEmpty(files[1].GetProperty("reason").GetString()!);
        var options = files[0].GetProperty("sections")[0].GetProperty("options");
        Assert.Equal([1, 2], options.EnumerateArray().Select(option => option.GetProperty("selected").GetInt32()));
        Assert.Equal(["Één", "Two"], options[1].GetProperty("choices").EnumerateArray().Select(choice => choice.GetString()));
    }

    [Fact]
    public void ResolveModTellsAWrongChoiceFromAnOldOne()
    {
        using var fixture = Fixture();
        fixture.AddXml(TwoOptions);
        var output = Path.Combine(fixture.Card, "out", "pack.json");
        var old = Path.Combine(fixture.Card, "old.json");
        var choices = Choices(fixture, """[{"xml":"riivolution/pack.xml","section":"S","option":"b","choice":2}]""");
        Assert.Equal(1, Run(fixture, "resolve-mod").ExitCode);
        Assert.Equal(1, Run(fixture, "resolve-mod", "--out", output, "--options", Path.Combine(fixture.Card, "missing.json")).ExitCode);
        Assert.Equal(0, Run(fixture, "resolve-mod", "--out", old, "--options", choices).ExitCode);
        Assert.Equal([1u, 2u], PackDescription.Read(old).Options.Select(option => option.Choice));

        fixture.AddXml(TwoOptions.Replace("\"b\"", "\"c\"").Replace("\"B\"", "\"C\""));
        var refused = Run(fixture, "resolve-mod", "--out", output, "--options", choices);
        Assert.Equal(2, refused.ExitCode);
        Assert.Equal("The mod has no choice 2 for \"b\".", refused.Error.TrimEnd().Split('\n')[^1]);
        Assert.False(File.Exists(output));

        var updated = Run(fixture, "resolve-mod", "--out", output, "--options", choices, "--previous", old);
        Assert.Equal((0, ""), (updated.ExitCode, updated.Error));
        Assert.Equal(["The mod no longer has \"Two\" for \"B\"."], PackDescription.Read(output).Warnings);
    }

    [Fact]
    public void TranslateWritesWhatTheRuntimeNeedsForEveryMod()
    {
        using var workspace = StepProvenanceWorkspace.Create(prepare: false);
        using var fixture = Fixture();
        var project = NewGame(workspace, fixture.Disc);
        var generated = Path.Combine(workspace.Root, "generated");
        var natives = Path.Combine(generated, "disabled_natives.txt");
        var data = Path.Combine(generated, "build_shards", ModData.FileName);
        string[] translate = ["translate", "--project", project, "--threads", "1"];

        var sources = Path.Combine(generated, "base_translation_sources.bin");
        workspace.RunChecked(translate);
        var plain = File.ReadAllBytes(sources);
        Assert.Empty(File.ReadAllText(natives));
        Assert.False(File.Exists(data));

        // only files
        fixture.AddPatch("""<file disc="/a.bin" external="/x"/>""");
        var pack = Write(fixture);
        workspace.RunChecked([.. translate, "--mod", pack]);
        Assert.True(File.Exists(data));
        var unpatched = File.ReadAllBytes(sources);

        // code as well
        fixture.Add("value", PackFixture.Words(0x38600007));
        fixture.AddPatch("""<memory offset="0x8000400C" valuefile="/value"/>""");
        Write(fixture);
        workspace.RunChecked([.. translate, "--mod", pack]);
        Assert.True(File.Exists(data));
        Assert.NotEqual(unpatched, File.ReadAllBytes(sources));

        // the files of the mod changed after it was resolved
        fixture.Add("value", PackFixture.Words(0x38600008));
        var changed = workspace.Run([.. translate, "--mod", pack]);
        Assert.Equal(2, changed.ExitCode);
        Assert.Contains("value changed", changed.Error.TrimEnd().Split('\n')[^1]);

        workspace.RunChecked(translate);
        Assert.False(File.Exists(data));
        Assert.Equal(plain, File.ReadAllBytes(sources));
        Assert.Equal(1, workspace.Run([.. translate, "--payload", "payload.bin"]).ExitCode);
        Assert.Equal(1, workspace.Run([.. translate, "--program", "player"]).ExitCode);
    }

    [Fact]
    public void AModWithItsOwnProgramOnlyWorksWithTheProjectMadeForIt()
    {
        using var workspace = StepProvenanceWorkspace.Create(prepare: false);
        using var fixture = Fixture();
        var project = NewGame(workspace, fixture.Disc);
        fixture.Add("main.dol", PackFixture.Program(0x38600002));
        fixture.AddPatch("""<file disc="main.dol" external="/main.dol"/>""");
        var pack = Write(fixture);

        var refused = workspace.Run(["translate", "--project", project, "--threads", "1", "--mod", pack]);
        Assert.Equal(2, refused.ExitCode);
        Assert.Contains("replaces parts of the game's program", refused.Error);

        workspace.RunChecked(["new-game", fixture.Disc, "--name", "local", "--mod", pack]);
        var own = Path.Combine(workspace.Root, "projects", "local", "recomp.yml");
        var config = TranslationProjectConfig.Load(own);
        Assert.Equal(PackDescription.Read(pack).Code, config.ModCode);
        Assert.Equal(PackFixture.Program(0x38600002), File.ReadAllBytes(config.Inputs.Dol.Path));
        workspace.RunChecked(["translate", "--project", own, "--threads", "1", "--mod", pack]);
        // and the project is of no use without the mod's files
        fixture.AddPatch("""<file disc="/a.bin" external="/x"/>""");
        Assert.Equal(2, workspace.Run(["translate", "--project", own, "--threads", "1", "--mod", Write(fixture)]).ExitCode);
    }

    [Fact]
    public void AFailedModTranslationNamesItsReason()
    {
        using var workspace = StepProvenanceWorkspace.Create(prepare: false);
        // a conditional write that expects another word than the game has
        var module = File.ReadAllBytes(workspace.CodePul)
            .Concat(PackFixture.Words((uint)KamekCommandId.CondWrite32 << 24 | 0x00FFFFFE, 0x80004010, 0x60000000, 0)).ToArray();
        BinaryPrimitives.WriteUInt32BigEndian(module.AsSpan(24), (uint)module.Length);
        File.WriteAllBytes(workspace.CodePul, module);

        var failed = workspace.RunStep(StepProvenanceWorkspace.TranslateMod, gated: false);

        Assert.Equal(3, failed.ExitCode);
        Assert.DoesNotContain("translate-mod complete", failed.Output);
        var reason = failed.Error.TrimEnd().Split('\n')[^1];
        Assert.StartsWith("translate-mod failed: 0x80004010 CondWrite32 ", reason);
        Assert.Contains("actual 0x38630001", reason);
        Assert.Contains("actual 0x38630001", File.ReadAllText(Path.Combine(workspace.ModOutput + ".failed", "translation_failures.txt")));
        Assert.False(Directory.Exists(workspace.ModOutput));
    }

    private static string NewGame(StepProvenanceWorkspace workspace, string disc)
    {
        workspace.RunChecked(["make-signatures", "--project", workspace.Project]);
        workspace.RunChecked(["new-game", disc]);
        return Path.Combine(workspace.Root, "projects", "test01", "recomp.yml");
    }

    private static string Write(PackFixture fixture)
    {
        var path = Path.Combine(fixture.Card, "pack.json");
        fixture.Resolve().Write(path);
        return path;
    }
}
