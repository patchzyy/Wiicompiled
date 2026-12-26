using System.Text.Json;
using Translator.Cli.Configuration;
using Translator.Core.Loading;
using Translator.Core.Parsing.Dol;
using Translator.Core.Translation;
using Xunit;

namespace Translator.Tests;

public sealed class GenericProjectTests
{
    [Fact]
    public void ThreeFieldsResolveProjectPathsAndValidateTheDol()
    {
        var root = CreateTempDirectory();
        try
        {
            var directory = Directory.CreateDirectory(Path.Combine(root, "projects", "test-game")).FullName;
            Directory.CreateDirectory(Path.Combine(root, "translator"));
            Directory.CreateDirectory(Path.Combine(root, "Assets"));
            var dol = Path.Combine(root, "Assets", "main.dol");
            File.WriteAllBytes(dol, new byte[0x100]);
            var map = Path.Combine(directory, "MAP.txt");
            File.WriteAllText(map, "80001000 entry\n");
            var path = Path.Combine(directory, "recomp.yml");
            File.WriteAllText(path, $"""
                name: Test Game
                game_id: TEST01
                dol_sha256: {ChecksumUtilities.Sha256HexOfFile(dol)}
                """);

            var project = TranslationProjectConfig.Load(path);
            Assert.Equal(root, project.WorkspaceRoot);
            Assert.Equal("test-game", project.Identity.Id);
            Assert.Equal("Test Game", project.Identity.DisplayName);
            Assert.Equal("T", project.Identity.Region);
            Assert.Equal(dol, project.Inputs.Dol.Path);
            Assert.Empty(project.Inputs.Rels);
            Assert.Empty(project.Profiles);
            Assert.Equal(map, project.FunctionMapPath);
            Assert.Equal(Path.Combine(root, "generated", "functions"), project.Output.Functions);

            File.WriteAllBytes(dol, [1]);
            var error = Assert.Throws<InvalidDataException>(() => TranslationProjectConfig.Load(path));
            Assert.Contains("Configured DOL SHA-256 does not match", error.Message);
        }
        finally
        {
            Directory.Delete(root, recursive: true);
        }
    }

    [Theory]
    [InlineData("workspace_root: .", "workspace_root")]
    [InlineData("translation: {}", "translation")]
    [InlineData("allow_unsupported_instructions: true", "allow_unsupported_instructions")]
    [InlineData("rels: [{path: game.rel, load_address: 0x80008000}]", "load_address")]
    [InlineData("profiles: {mod: {enabled: true}}", "enabled")]
    [InlineData("name: Duplicate", "name")]
    public void UnknownAndDuplicateKeysNameTheOffendingField(string extra, string key)
    {
        var root = CreateTempDirectory();
        try
        {
            var path = Path.Combine(root, "recomp.yml");
            File.WriteAllText(path, $"name: Example\ngame_id: GAME01\ndol_sha256: {new string('a', 64)}\n{extra}\n");
            var error = Assert.Throws<InvalidDataException>(() => TranslationProjectConfig.Parse(path));
            Assert.Contains(key, error.Message, StringComparison.OrdinalIgnoreCase);
        }
        finally
        {
            Directory.Delete(root, recursive: true);
        }
    }

    [Fact]
    public void ProjectInfoWorksWithoutDiscFilesAndReportsOptionalRelAddresses()
    {
        using var workspace = StepProvenanceWorkspace.Create(prepare: false);
        var hash = ChecksumUtilities.Sha256HexOfFile(workspace.Rel);
        File.WriteAllText(workspace.Project, $"""
            name: Test Game
            game_id: TESP01
            dol_sha256: {ChecksumUtilities.Sha256HexOfFile(workspace.Dol)}
            rels:
              - path: empty.rel
                sha256: {hash}
                address: 0x8000abcd
              - path: second.rel
                sha256: {hash}
            profiles:
              test-mod:
                mod_root: pack
            """);
        var second = Path.Combine(workspace.Root, "second.rel");
        File.Copy(workspace.Rel, second);
        var project = TranslationProjectConfig.Load(workspace.Project);
        Assert.Null(project.Inputs.Rels[1].LoadAddress);
        File.WriteAllBytes(second, [1]);
        var error = Assert.Throws<InvalidDataException>(() => TranslationProjectConfig.Load(workspace.Project));
        Assert.Contains("Configured REL SHA-256 does not match", error.Message);

        string[] args = ["project-info", "--project", workspace.Project];
        using var present = JsonDocument.Parse(workspace.RunChecked(args).Output);
        Assert.Equal($"0x{DolFile.Load(workspace.Dol).EntryPoint:X8}", present.RootElement.GetProperty("entryPoint").GetString());
        File.Delete(workspace.Dol);
        File.Delete(workspace.Rel);
        File.Delete(project.FunctionMapPath);
        using var missing = JsonDocument.Parse(workspace.RunChecked(args).Output);
        var info = missing.RootElement;
        Assert.Equal(Path.GetFileName(workspace.Root), info.GetProperty("id").GetString());
        Assert.Equal("Test Game", info.GetProperty("name").GetString());
        Assert.Equal("TESP01", info.GetProperty("gameId").GetString());
        Assert.Equal("P", info.GetProperty("region").GetString());
        Assert.Equal(workspace.Dol, info.GetProperty("dol").GetProperty("path").GetString());
        Assert.Equal(project.Inputs.Dol.Sha256, info.GetProperty("dol").GetProperty("sha256").GetString());
        Assert.Equal(JsonValueKind.Null, info.GetProperty("entryPoint").ValueKind);
        Assert.Equal(project.FunctionMapPath, info.GetProperty("functionMap").GetString());
        var rels = info.GetProperty("rels");
        Assert.Equal("0x8000ABCD", rels[0].GetProperty("address").GetString());
        Assert.Equal(second, rels[1].GetProperty("path").GetString());
        Assert.Equal(hash, rels[1].GetProperty("sha256").GetString());
        Assert.Equal(JsonValueKind.Null, rels[1].GetProperty("address").ValueKind);
        var profile = info.GetProperty("profiles").GetProperty("test-mod");
        var pack = Path.Combine(workspace.Root, "pack");
        Assert.Equal(pack, profile.GetProperty("modRoot").GetString());
        Assert.Equal(Path.Combine(pack, "Binaries", "Code.pul"), profile.GetProperty("codePul").GetString());
        Assert.Equal(JsonValueKind.Null, profile.GetProperty("wfcPayload").ValueKind);
        Assert.Equal(Path.Combine(workspace.Root, "build", "mods", "test_mod_full_cpp"), profile.GetProperty("output").GetString());
        var output = info.GetProperty("output");
        Assert.Equal(project.Output.Root, output.GetProperty("root").GetString());
        Assert.Equal(project.Output.Functions, output.GetProperty("functions").GetString());
        Assert.Equal(project.Output.RuntimeConfig, output.GetProperty("runtimeConfig").GetString());
        Assert.Equal(project.Output.DataInitializer, output.GetProperty("dataInitializer").GetString());
        Assert.Equal(project.Output.BaseManifest, output.GetProperty("baseManifest").GetString());
    }

    [Fact]
    public void ExternalGenericDolParsesAndTranslatesWhenConfigured()
    {
        var path = Environment.GetEnvironmentVariable("RECOMP_GENERIC_DOL");
        if (string.IsNullOrWhiteSpace(path) || !File.Exists(path))
        {
            return;
        }

        var dol = DolFile.Load(path);
        var image = new ProgramImageBuilder().Build(dol);
        var result = new FunctionTranslator(image).Translate(
            dol.EntryPoint,
            new TranslationOptions(
                MaxInstructions: 2048,
                MaxBytes: 0x10000));

        Assert.NotEmpty(dol.ExecutableSections);
        Assert.NotEmpty(result.CxxCode);
        Assert.True(result.Metrics.PpcInstructionCount > 0);
    }

    private static string CreateTempDirectory()
    {
        var path = Path.Combine(Path.GetTempPath(), "generic_recomp_project", Guid.NewGuid().ToString("N"));
        Directory.CreateDirectory(path);
        return path;
    }
}
