using Translator.Core.IO;

namespace Translator.Tests;

public sealed class ListTranslationInputsTests
{
    [Fact]
    public void ListCoversEveryFileTheBaseTranslationOpensExceptTheDiscPins()
    {
        using var workspace = StepProvenanceWorkspace.Create(prepare: false);
        var catalog = Path.Combine(workspace.Root, "runtime", "include", "guest_abi", "native_cpu_calls.inc");
        File.WriteAllText(catalog, "// no pure entries");
        // A serialized native index makes translation open it as well as the sources it digests.
        workspace.RunChecked(["emit-native-index", "--project", workspace.Project,
            "--native-source-dir", Path.Combine(workspace.Root, "runtime", "src"),
            "--out", Path.Combine(workspace.Root, "runtime", "native-index.json")]);
        var accessLog = Path.Combine(workspace.Root, "access-log.json");
        var translate = workspace.Run(workspace.TranslateBaseArguments(),
            new Dictionary<string, string> { [StepProvenance.AccessLogEnvironmentVariable] = accessLog });
        Assert.True(translate.ExitCode == 0, translate.Output + translate.Error);
        var opened = StepProvenanceScenarios.ReadRecord(accessLog).Inputs.Select(static input => input.Path).ToArray();

        var listed = ListInputs(workspace);

        string[] discPins = [workspace.Dol, workspace.Rel];
        Assert.All(discPins, pin => Assert.Contains(pin, opened));
        var uncovered = opened.Where(path => !discPins.Contains(path) && !listed.Contains(path)).ToArray();
        Assert.True(uncovered.Length == 0,
            "translate-recursive opened files list-translation-inputs does not report:" +
            Environment.NewLine + string.Join(Environment.NewLine, uncovered));
        Assert.DoesNotContain(workspace.Dol, listed);
        Assert.DoesNotContain(workspace.Rel, listed);
        // The project graph itself: manifest, function map, the profile's Code.pul, the runtime
        // index, the native sources and the native call catalog.
        foreach (var expected in new[]
                 {
                     workspace.Project,
                     Path.Combine(workspace.Root, "MAP.txt"),
                     workspace.CodePul,
                     Path.Combine(workspace.Root, "runtime", "native-index.json"),
                     Path.Combine(workspace.Root, "runtime", "src", "hle", "stub.cpp"),
                     catalog
                 })
        {
            Assert.Contains(expected, listed);
            Assert.Contains(expected, opened);
        }
    }

    [Fact]
    public void ListLeavesOutTheFoldersOfOtherGames()
    {
        using var workspace = StepProvenanceWorkspace.Create(prepare: false);
        string Source(string file)
        {
            var path = Path.Combine(workspace.Root, "runtime", "src", "games", Path.Combine(file.Split('/')));
            Directory.CreateDirectory(Path.GetDirectoryName(path)!);
            File.WriteAllText(path, "// a source\n");
            return path;
        }
        var own = new[] { Source("TES/hook.cpp"), Source("TES/src/deep/table.inc") };
        var others = new[] { Source("TES/tests/hook.cpp"), Source("ABC/hook.cpp") };

        var listed = ListInputs(workspace);

        Assert.All(own, path => Assert.Contains(path, listed));
        Assert.All(others, path => Assert.DoesNotContain(path, listed));
    }

    private static string[] ListInputs(StepProvenanceWorkspace workspace)
    {
        var run = workspace.Run(["list-translation-inputs", "--project", workspace.Project]);
        Assert.True(run.ExitCode == 0, run.Error);
        return run.Output.Split('\n', StringSplitOptions.RemoveEmptyEntries).Select(static line => line.TrimEnd('\r')).ToArray();
    }
}
