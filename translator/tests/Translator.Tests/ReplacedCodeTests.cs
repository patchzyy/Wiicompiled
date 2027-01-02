using Translator.Cli.Configuration;
using Translator.Core.Loading;
using Translator.Core.Mods;
using Translator.Core.Mods.Packs;
using Translator.Core.NewGame;
using Translator.Core.Parsing.Dol;
using Xunit;

namespace Translator.Tests;

/// <summary>Packs that bring their own version of the game's programs and modules.</summary>
public sealed class ReplacedCodeTests
{
    private const uint Main = 0x80004000, Native = 0x80004020, Helper = 0x80004040, Hook = 0x80005000;
    private const string GameSource = "games/TES/native.cpp", SystemSource = "hle/native.cpp";

    // calls the function behind it, which is 7 words away from the call
    private static readonly uint[] NativeCode = [0x7C0802A6, 0x4800001D, 0x38600005, 0x38630001, 0x7C0803A6, 0x4E800020, 0, 0];
    private static readonly uint[] HelperCode = [0x38600007, 0x38630002, 0x38630003, 0x38630004, 0x38630005, 0x4E800020, 0, 0];
    private static readonly uint[] HookCode = [0x38600009, 0x4E800020];

    private static byte[] Game(bool hooked = false, uint[]? start = null)
    {
        uint[] code = [.. start ?? [], 0x3C208001, 0x3C408000, 0x3DA08000, 0x48000015, 0x4E800020, 0, 0, 0, .. NativeCode, .. HelperCode];
        // the call of the native's function goes to the hook
        if (hooked) code[9] = 0x48000FDD;
        var sections = new List<SyntheticDolFactory.SectionSpec>
        {
            SyntheticDolFactory.Text(0, Main, code), SyntheticDolFactory.Data(1, 0x80006000, 0)
        };
        if (hooked) sections.Add(SyntheticDolFactory.Text(1, Hook, HookCode));
        return SyntheticDolFactory.CreateBytes(Main, sections: [.. sections]);
    }

    // has the same functions, and with the hook one that nothing uses
    private static byte[] Module(uint call = 0x4800001D, uint[]? start = null, params uint[] end)
    {
        uint[] code = [.. NativeCode, .. HelperCode, .. HookCode];
        code[1] = call;
        return SyntheticRelFactory.CreateBytes(2, [.. start ?? [], .. code, .. end], [0x11223344]);
    }

    /// <summary>A workspace that knows both functions and has natives for them.</summary>
    private static StepProvenanceWorkspace Workspace(string source)
    {
        var workspace = StepProvenanceWorkspace.Create(prepare: false);
        var dol = DolFile.Load(new MemoryStream(Game()));
        var map = FunctionMap.Parse([$"{Main:x8} 0x{Main:x8}", $"{Native:x8} Test::Native", $"{Helper:x8} Test::Helper"], "test-map");
        SdkSignature.Merge(Path.Combine(workspace.Root, "translator", "src", "Translator.Core", "NewGame", "Signatures.jsonl"),
            SdkSignature.Generate(dol, map, ["Test::Native", "Test::Helper"], []));
        var path = Path.Combine(workspace.Root, "runtime", "src", source);
        Directory.CreateDirectory(Path.GetDirectoryName(path)!);
        File.WriteAllText(path, "REGISTER_NATIVE_FUNCTION(Test::Native, NativeHook);\nREGISTER_NATIVE_FUNCTION(Test::Helper, HelperHook);\n");
        return workspace;
    }

    private static PackFixture Disc(byte[] program, params (string Path, byte[] Data)[] files)
    {
        var fixture = new PackFixture("TEST01");
        PackFixture.WriteDisc(fixture.Disc, "TEST01", program, files);
        return fixture;
    }

    private static string Replace(PackFixture fixture, string path, byte[] data, string more = "")
    {
        fixture.Add("changed", data);
        fixture.AddPatch($"""<file disc="{path}" external="/changed" create="true"/>{more}""");
        var pack = Path.Combine(fixture.Card, "pack.json");
        fixture.Resolve().Write(pack);
        return pack;
    }

    private static string Project(StepProvenanceWorkspace workspace, string name = "local") =>
        Path.Combine(workspace.Root, "projects", name, "recomp.yml");

    private static string[] Map(StepProvenanceWorkspace workspace, string name = "local") =>
        File.ReadAllLines(TranslationProjectConfig.Load(Project(workspace, name)).FunctionMapPath);

    private static string[] Disabled(StepProvenanceWorkspace workspace) =>
        File.ReadAllLines(Path.Combine(workspace.Root, "generated", "disabled_natives.txt"));

    [Fact]
    public void ANativeStepsBackForAHookInAProgramWithMoreCode()
    {
        using var workspace = Workspace(GameSource);
        using var fixture = Disc(Game());
        var pack = Replace(fixture, "main.dol", Game(hooked: true));
        workspace.RunChecked(["new-game", fixture.Disc, "--name", "local", "--mod", pack]);

        // the hook can't get the name of the function it replaces
        var map = Map(workspace);
        Assert.Contains($"{Native:x8} Test::Native", map);
        Assert.Contains($"{Helper:x8} Test::Helper", map);
        Assert.Contains($"{Hook:x8} 0x{Hook:x8}", map);

        workspace.RunChecked(["translate", "--project", Project(workspace), "--threads", "1", "--mod", pack]);
        Assert.Equal([$"0x{Native:x8}"], Disabled(workspace));
    }

    [Fact]
    public void AProjectOfAModOnlyWorksWithWhatNewGameWroteDown()
    {
        using var workspace = Workspace(GameSource);
        using var fixture = Disc(Game());
        var pack = Replace(fixture, "main.dol", Game(hooked: true));
        workspace.RunChecked(["new-game", fixture.Disc, "--name", "local", "--mod", pack]);
        var manifest = Project(workspace);
        var list = Path.Combine(Path.GetDirectoryName(manifest)!, ReplacedCode.FileName);
        var (yaml, contents) = (File.ReadAllText(manifest), File.ReadAllText(list));
        string[] translate = ["translate", "--project", manifest, "--threads", "1"];
        void Refused(string sentence, params string[] arguments)
        {
            var run = workspace.Run(arguments);
            Assert.Equal(2, run.ExitCode);
            Assert.Contains(sentence, run.Error.TrimEnd().Split('\n')[^1]);
        }
        string Without(string field) => string.Concat(yaml.Split('\n').Where(line => !line.StartsWith(field + ":", StringComparison.Ordinal))
            .Select(static line => line + "\n"));

        // nothing else may use the code of a mod as if it were the game's
        const string madeWithAMod = "was made with a mod", damaged = ReplacedCode.FileName + " is missing or isn't the one";
        Refused(madeWithAMod, translate);
        Refused(madeWithAMod, "generate-data-init", "--project", manifest);
        Refused(madeWithAMod, "make-signatures", "--project", manifest);

        File.Delete(list);
        Refused(damaged, [.. translate, "--mod", pack]);
        Refused(madeWithAMod, translate);
        // the hook would go unnoticed with the first, and the others can't be read
        foreach (var other in new[] { $"added {Hook:x8} {Hook + 8:x8}\n", contents + "80004000\n", "" })
        {
            File.WriteAllText(list, other);
            Refused(damaged, [.. translate, "--mod", pack]);
        }
        // not even when it is the one from recomp.yml
        File.WriteAllText(list, "80004000\n");
        File.WriteAllText(manifest, Without("replaced_code_sha256") + $"replaced_code_sha256: {ChecksumUtilities.Sha256HexOfFile(list)}\n");
        Refused(damaged, [.. translate, "--mod", pack]);

        File.WriteAllText(list, contents);
        File.WriteAllText(manifest, Without("replaced_code_sha256"));
        Refused(damaged, [.. translate, "--mod", pack]);
        File.WriteAllText(manifest, Without("mod_code"));
        Refused("replaces parts of the game's program", [.. translate, "--mod", pack]);
        Refused(madeWithAMod, translate);

        File.WriteAllText(manifest, yaml);
        workspace.RunChecked([.. translate, "--mod", pack]);
    }

    [Fact]
    public void AHookInAFunctionThatNeedsTheConsoleIsRefused()
    {
        using var workspace = Workspace(SystemSource);
        using var fixture = Disc(Game());
        var pack = Replace(fixture, "main.dol", Game(hooked: true));
        workspace.RunChecked(["new-game", fixture.Disc, "--name", "local", "--mod", pack]);

        var refused = workspace.Run(["translate", "--project", Project(workspace), "--threads", "1", "--mod", pack]);

        Assert.Equal(2, refused.ExitCode);
        Assert.Contains($"Test::Native (0x{Native:X8})", refused.Error.TrimEnd().Split('\n')[^1]);
    }

    [Fact]
    public void AProgramWhoseCodeMovedIsRefused()
    {
        using var workspace = Workspace(GameSource);
        using var fixture = Disc(Game());
        var pack = Replace(fixture, "main.dol", Game(start: [0x60000000]));

        var refused = workspace.Run(["new-game", fixture.Disc, "--mod", pack]);

        Assert.Equal(2, refused.ExitCode);
        Assert.Contains("made again from scratch", refused.Error);
    }

    [Theory]
    // the same size, and with more code behind it
    [InlineData(0x4800003Du, false)]
    [InlineData(0x48000045u, true)]
    public void ANativeStepsBackForAHookInAModule(uint call, bool larger)
    {
        using var workspace = Workspace(GameSource);
        using var fixture = Disc(PackFixture.Program(), ("level.rel", Module()), ("menu.rel", SyntheticRelFactory.CreateBytes(3, [0x4E800020], [0])));
        var pack = Replace(fixture, "/level.rel", Module(call, end: larger ? HookCode : []));
        workspace.RunChecked(["new-game", fixture.Disc, "--name", "local", "--mod", pack]);

        // the unchanged module goes first when the other one is larger
        string[] order = larger ? ["menu.rel", "level.rel"] : ["level.rel", "menu.rel"];
        Assert.Equal(order, TranslationProjectConfig.Load(Project(workspace)).Inputs.Rels.Select(rel => Path.GetFileName(rel.Path)));
        var native = uint.Parse(Assert.Single(Map(workspace), line => line.EndsWith(" Test::Native", StringComparison.Ordinal))[..8],
            System.Globalization.NumberStyles.HexNumber);

        workspace.RunChecked(["translate", "--project", Project(workspace), "--threads", "1", "--mod", pack]);
        Assert.Equal([$"0x{native:x8}"], Disabled(workspace));
    }

    [Fact]
    public void AModuleWhoseCodeMovedIsOnlyRefusedForANative()
    {
        using var workspace = Workspace(GameSource);
        using var fixture = Disc(PackFixture.Program(), ("level.rel", Module()));
        var pack = Replace(fixture, "/level.rel", Module(start: [0x60000000]));
        var refused = workspace.Run(["new-game", fixture.Disc, "--name", "local", "--mod", pack]);
        Assert.Equal(2, refused.ExitCode);
        Assert.Contains("another version of level.rel", refused.Error);

        uint[] plain = [0x38600001, 0x38630002, 0x38630003, 0x4E800020];
        PackFixture.WriteDisc(fixture.Disc, "TEST01", PackFixture.Program(), ("level.rel", SyntheticRelFactory.CreateBytes(2, plain, [0])));
        pack = Replace(fixture, "/level.rel", SyntheticRelFactory.CreateBytes(2, [0x60000000, .. plain], [0]));
        workspace.RunChecked(["new-game", fixture.Disc, "--name", "local", "--mod", pack]);
        workspace.RunChecked(["translate", "--project", Project(workspace), "--threads", "1", "--mod", pack]);
        Assert.Empty(Disabled(workspace));
    }

    [Fact]
    public void AChangedModuleKeepsTheGamesVersion()
    {
        using var workspace = Workspace(GameSource);
        var original = Module();
        using var fixture = Disc(PackFixture.Program(), ("rel/level.rel", original));
        var version = Directory.CreateDirectory(Path.Combine(workspace.Root, "runtime", "src", "games", "TES", "TEST01-0")).FullName;
        File.WriteAllText(Path.Combine(version, "recomp.yml"), $"""
            game_id: TEST01
            dol_sha256: {ChecksumUtilities.Sha256Hex(PackFixture.Program())}
            rels:
              - path: rel/level.rel
                sha256: {ChecksumUtilities.Sha256Hex(original)}
                address: 0x80500000

            """);
        // a module of Kamek starts at this one
        File.WriteAllText(Path.Combine(version, MapFixes.FileName), "80500080 RelProlog\n");
        var changed = Module(call: 0x4800003D);
        var pack = Replace(fixture, "/rel/level.rel", changed);

        workspace.RunChecked(["new-game", fixture.Disc, "--name", "local", "--mod", pack]);

        var rel = Assert.Single(TranslationProjectConfig.Load(Project(workspace)).Inputs.Rels);
        Assert.Equal(0x80500000u, rel.LoadAddress);
        Assert.Equal(changed, File.ReadAllBytes(rel.Path));
        Assert.Contains("80500080 RelProlog", Map(workspace));
        Assert.Equal("TEST01-0", File.ReadAllText(Path.Combine(workspace.Root, "projects", "local", "game-version.txt")));
    }

    [Fact]
    public void AnotherProgramGetsTheSameChecksButNotThePatchesInMemory()
    {
        using var workspace = Workspace(GameSource);
        using var fixture = Disc(NewGameRelTests.Dol("/movie/player.dol"), ("movie/player.dol", Game()));
        // would change the helper of the player
        var pack = Replace(fixture, "/movie/player.dol", Game(hooked: true), $"""<memory offset="0x{Helper:X8}" value="4E800020"/>""");
        workspace.RunChecked(["new-game", fixture.Disc, "--name", "local", "--mod", pack]);
        Assert.Equal("movie/player.dol", TranslationProjectConfig.Load(Project(workspace, "local-player")).Program);
        Assert.Null(TranslationProjectConfig.Load(Project(workspace)).Program);
        CliRun Translate(string name, params string[] more) =>
            workspace.Run(["translate", "--project", Project(workspace, name), "--threads", "1", .. more]);

        var run = Translate("local-player", "--mod", pack, "--program", "player");
        Assert.True(run.ExitCode == 0, run.Error);
        Assert.Equal([$"0x{Native:x8}"], Disabled(workspace));
        Assert.True(File.Exists(Path.Combine(workspace.Root, "generated", "build_shards", ModData.FileName)));

        Assert.Equal(2, Translate("local-player", "--mod", pack).ExitCode);
        Assert.Equal(2, Translate("local-player", "--mod", pack, "--program", "other").ExitCode);
        Assert.Equal(2, Translate("local", "--mod", pack, "--program", "player").ExitCode);
        Assert.Equal(2, Translate("local-player").ExitCode);
    }

    [Fact]
    public void AProgramOnlyThePackHasIsRefused()
    {
        using var workspace = Workspace(GameSource);
        using var fixture = Disc(NewGameRelTests.Dol("/new.dol"));
        var pack = Replace(fixture, "/new.dol", Game());

        var refused = workspace.Run(["new-game", fixture.Disc, "--mod", pack]);

        Assert.Equal(2, refused.ExitCode);
        Assert.Contains("adds the program new.dol", refused.Error);
    }
}
