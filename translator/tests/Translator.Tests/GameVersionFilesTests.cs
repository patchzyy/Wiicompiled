using Translator.Cli.Configuration;
using Translator.Core.Loading;
using Translator.Core.NewGame;
using Xunit;

namespace Translator.Tests;

public sealed class GameVersionFilesTests
{
    private static readonly byte[] Level = SyntheticRelFactory.CreateBytes(
        2, [0x60000000, 0x4E800020, 0x38600001, 0x4E800020], [0x11223344]);

    [Fact]
    public void AppliesTheVersionWithTheSameDolWhateverItsFolderIsCalled()
    {
        using var workspace = StepProvenanceWorkspace.Create(prepare: false);
        var disc = PrepareDisc(workspace);
        AddVersion(workspace, "TEST01-0", dolHash: new string('0', 64), fixes: "80004000 Wrong\n");
        AddVersion(workspace, "TEST01-7", modules: $"""
            rels:
              - path: Modules/level.rel
                sha256: {ChecksumUtilities.Sha256Hex(Level)}
                address: 0x80500000
            profiles:
              hack:
                mod_root: mods/hack
                riivolution:
                  xml: riivolution/hack.xml
                  options:
                    - option: Pack
                      choice: 2

            """, fixes: """
            # names can have spaces
            80004000 Engine::Start(no heap)
            80004008
            -80004004

            8050008c Level::Update
            -80500080
            """);

        var run = workspace.RunChecked(["new-game", disc]);

        Assert.Contains("Using TEST01-7 from games/TES.", run.Output);
        Assert.Contains("removes 80004004, but the automatic map does not have it", run.Output);
        var directory = Path.Combine(workspace.Root, "projects", "test01");
        Assert.Equal("TEST01-7", File.ReadAllText(Path.Combine(directory, "game-version.txt")));
        var project = TranslationProjectConfig.Load(Path.Combine(directory, "recomp.yml"));
        Assert.Equal(["menu.rel", "level.rel"], project.Inputs.Rels.Select(rel => Path.GetFileName(rel.Path)));
        Assert.Equal(new uint?[] { null, 0x80500000 }, project.Inputs.Rels.Select(rel => rel.LoadAddress));
        var profile = Assert.Single(project.Profiles).Value;
        Assert.Equal(Path.Combine(workspace.Root, "mods", "hack"), profile.ModRoot);
        Assert.Equal("riivolution/hack.xml", profile.Riivolution!.Xml);
        Assert.Equal(new ProjectRiivolutionOption("", "Pack", 2), Assert.Single(profile.Riivolution.Options));

        var lines = File.ReadAllLines(project.FunctionMapPath);
        Assert.Contains("80004000 Engine::Start(no heap)", lines);
        Assert.Contains("80004008 0x80004008", lines);
        Assert.Contains("8050008c Level::Update", lines);
        Assert.DoesNotContain(lines, line => line.StartsWith("80500080", StringComparison.Ordinal));
        // the other module takes the first free place, as if the pinned one was not there
        Assert.Contains(lines, line => line.StartsWith($"{MemoryLayout.RelHomes + SyntheticRelFactory.CodeOffset:x8}", StringComparison.Ordinal));
        Assert.Equal(lines.Order(StringComparer.Ordinal), lines);
    }

    [Theory]
    [InlineData("dol", "No version in games/TES has this main.dol")]
    [InlineData("game id", "it is for TEST02 and this disc is TEST01")]
    [InlineData("module", "modules/level.rel is different on this disc")]
    [InlineData("missing module", "modules/other.rel is not on this disc")]
    public void AVersionForOtherFilesIsNotUsedAtAll(string difference, string message)
    {
        using var workspace = StepProvenanceWorkspace.Create(prepare: false);
        var disc = PrepareDisc(workspace);
        workspace.RunChecked(["new-game", disc, "--name", "automatic"]);
        var hash = difference == "module" ? new string('0', 64) : ChecksumUtilities.Sha256Hex(Level);
        AddVersion(workspace, "TEST01-0",
            gameId: difference == "game id" ? "TEST02" : "TEST01",
            dolHash: difference == "dol" ? new string('0', 64) : null,
            modules: $"""
                rels:
                  - path: modules/{(difference == "missing module" ? "other" : "level")}.rel
                    sha256: {hash}
                    address: 0x80500000

                """,
            fixes: "80004000 Engine::Start\n");

        var run = workspace.RunChecked(["new-game", disc, "--name", "fallback"]);

        Assert.Contains(message, run.Output);
        var projects = Path.Combine(workspace.Root, "projects");
        var automatic = ReadFiles(Path.Combine(projects, "automatic"));
        Assert.Equal(["Assets/main.dol", "Assets/menu.rel", "Assets/modules/level.rel", "MAP.txt", "recomp.yml"], automatic.Keys.ToArray());
        Assert.Equal(automatic, ReadFiles(Path.Combine(projects, "fallback")));
    }

    [Theory]
    [InlineData("80004000 First\n\n80004000 Second", "line 3: 80004000 is in the file twice")]
    [InlineData("-80004000 Name", "line 1: a removed address has no name")]
    [InlineData("4000 Name", "does not start with an address of eight hex digits")]
    [InlineData("81a00080 Level::Update", "not in a module with a fixed address")]
    [InlineData("80004000 caller\n80004008 caller", "the runtime needs one address for it")]
    public void RejectsFixesThatCannotBeRight(string fixes, string message)
    {
        using var workspace = StepProvenanceWorkspace.Create(prepare: false);
        var disc = PrepareDisc(workspace);
        AddVersion(workspace, "TEST01-0", fixes: fixes);

        var run = workspace.Run(["new-game", disc]);

        Assert.NotEqual(0, run.ExitCode);
        Assert.Contains(message, run.Error);
        Assert.False(Directory.Exists(Path.Combine(workspace.Root, "projects", "test01")));
    }

    [Fact]
    public void TwoVersionsForOneDolAreAnError()
    {
        using var workspace = StepProvenanceWorkspace.Create(prepare: false);
        var disc = PrepareDisc(workspace);
        AddVersion(workspace, "TEST01-0");
        AddVersion(workspace, "TEST01-1");

        var run = workspace.Run(["new-game", disc]);

        Assert.NotEqual(0, run.ExitCode);
        Assert.Contains("TEST01-0 and TEST01-1 have the same dol_sha256", run.Error);
    }

    [Fact]
    public void RefreshOnlyWritesWhatChanged()
    {
        using var workspace = StepProvenanceWorkspace.Create(prepare: false);
        var disc = PrepareDisc(workspace);
        var version = AddVersion(workspace, "TEST01-0", fixes: "80004000 Engine::Start\n");
        string[] refresh = ["new-game", disc, "--name", "local", "--refresh"];
        Assert.Contains("Created projects/local", workspace.RunChecked(refresh).Output);
        var project = Path.Combine(workspace.Root, "projects", "local");
        var before = RetranslationTests.Age(project);

        var existing = workspace.Run(["new-game", disc, "--name", "local"]);
        Assert.NotEqual(0, existing.ExitCode);
        Assert.Contains("--refresh", existing.Error);
        Assert.Contains("Refreshed projects/local", workspace.RunChecked(refresh).Output);
        Assert.Empty(RetranslationTests.Changed(project, before));

        File.WriteAllText(Path.Combine(version, MapFixes.FileName), "80004000 Engine::Run\n");
        workspace.RunChecked(refresh);
        Assert.Equal(["MAP.txt"], RetranslationTests.Changed(project, before));

        // the version is gone, one module was replaced and the other one removed
        before = RetranslationTests.Age(project);
        Directory.Delete(version, recursive: true);
        File.Delete(Path.Combine(disc, "files", "menu.rel"));
        File.WriteAllBytes(Path.Combine(disc, "files", "modules", "level.rel"),
            SyntheticRelFactory.CreateBytes(2, [0x60000000, 0x4E800020], [0]));
        workspace.RunChecked(refresh);
        Assert.Equal(["Assets/menu.rel", "Assets/modules/level.rel", "MAP.txt", "game-version.txt", "recomp.yml"],
            RetranslationTests.Changed(project, before));
        Assert.Equal(["Assets/main.dol", "Assets/modules/level.rel", "MAP.txt", "recomp.yml"], ReadFiles(project).Keys.ToArray());
        Assert.Single(TranslationProjectConfig.Load(Path.Combine(project, "recomp.yml")).Inputs.Rels);
    }

    private static string PrepareDisc(StepProvenanceWorkspace workspace)
    {
        var disc = NewGameRelTests.PrepareDisc(workspace, "");
        var modules = Directory.CreateDirectory(Path.Combine(disc, "files", "modules")).FullName;
        File.WriteAllBytes(Path.Combine(modules, "level.rel"), Level);
        File.WriteAllBytes(Path.Combine(disc, "files", "menu.rel"), SyntheticRelFactory.CreateBytes(3, [0x4E800020], [0]));
        return disc;
    }

    private static string AddVersion(StepProvenanceWorkspace workspace, string name, string gameId = "TEST01",
        string? dolHash = null, string modules = "", string? fixes = null)
    {
        var folder = Directory.CreateDirectory(Path.Combine(workspace.Root, "runtime", "src", "games", "TES", name)).FullName;
        File.WriteAllText(Path.Combine(folder, "recomp.yml"),
            $"game_id: {gameId}\ndol_sha256: {dolHash ?? ChecksumUtilities.Sha256Hex(NewGameRelTests.Dol(""))}\n{modules}");
        if (fixes is not null) File.WriteAllText(Path.Combine(folder, MapFixes.FileName), fixes);
        return folder;
    }

    private static SortedDictionary<string, string> ReadFiles(string directory) =>
        new(Directory.EnumerateFiles(directory, "*", SearchOption.AllDirectories).ToDictionary(
            path => Path.GetRelativePath(directory, path).Replace('\\', '/'),
            path => Convert.ToHexString(File.ReadAllBytes(path))), StringComparer.Ordinal);
}
