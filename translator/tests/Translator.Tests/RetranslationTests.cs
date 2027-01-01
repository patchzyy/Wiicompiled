using System.Text;
using System.Text.Json;
using Translator.Core.Loading;
using Xunit;

namespace Translator.Tests;

/// <summary>A build folder is kept between updates, so a second run may only touch files that really changed.</summary>
public sealed class RetranslationTests
{
    [Fact]
    public void TranslatingAgainOnlyWritesWhatChanged()
    {
        using var workspace = StepProvenanceWorkspace.Create(prepare: false);
        var headers = Path.Combine(workspace.Root, "runtime", "include", "guest_abi");
        File.WriteAllText(Path.Combine(headers, "native_cpu_calls.inc"), "// no direct calls\n");
        File.WriteAllText(Path.Combine(headers, "dispatch.h"), "auto missing = GUEST_ADDRESS(Engine::Missing);\n");
        string[] translate = ["translate", "--project", CreateProject(workspace), "--threads", "1"];
        workspace.RunChecked(translate);
        var generated = Path.Combine(workspace.Root, "generated");
        var before = Age(generated);
        Assert.Contains("build_shards/base_common_shard_map.json", before.Keys);
        Assert.Contains("base_translation_sources.bin", before.Keys);

        workspace.RunChecked(translate);
        Assert.Empty(Changed(generated, before));

        // a new name in the runtime is no reason to compile the game again
        File.AppendAllText(Path.Combine(workspace.Root, "runtime", "src", "hle", "stub.cpp"),
            "auto more() { return GUEST_ADDRESS(AA::New); }\n");
        workspace.RunChecked(translate);
        var changed = Changed(generated, before);
        Assert.Contains("guest_symbols.inc", changed);
        Assert.DoesNotContain("guest_symbols_translated.inc", changed);
        Assert.DoesNotContain(changed, path => path.StartsWith("build_shards/", StringComparison.Ordinal));
    }

    [Fact]
    public void ShardsSetsTheNumberOfSharedShards()
    {
        using var workspace = StepProvenanceWorkspace.Create(prepare: false);
        var project = CreateProject(workspace);
        int Shards(params string[] options)
        {
            workspace.RunChecked(["translate", "--project", project, "--threads", "1", .. options]);
            using var map = JsonDocument.Parse(File.ReadAllText(
                Path.Combine(workspace.Root, "generated", "build_shards", "base_common_shard_map.json")));
            return map.RootElement.GetProperty("shardStartAddresses").GetArrayLength();
        }

        Assert.Equal(3, Shards());
        Assert.Equal(2, Shards("--shards", "2"));
        foreach (var invalid in new[] { "0", "-1", "many" })
        {
            var run = workspace.Run(["translate", "--project", project, "--shards", invalid]);
            Assert.Equal(2, run.ExitCode);
            Assert.Contains("--shards requires a positive number", run.Error);
        }
    }

    [Fact]
    public void NativeIndexHashOnlyChangesWhenTheGameNeedsANewTranslation()
    {
        using var workspace = StepProvenanceWorkspace.Create(prepare: false);
        var index = Path.Combine(workspace.Root, "native-index.json");
        string Hash()
        {
            var run = workspace.RunChecked(["native-index-hash", "--project", workspace.Project]);
            Assert.Equal(string.Empty, run.Error);
            var hash = run.Output.TrimEnd();
            // what Launcher/build-cache.sh does with the file
            workspace.RunChecked(["emit-native-index", "--project", workspace.Project, "--out", index]);
            var lines = File.ReadAllText(index).Split('\n').Where(line => !line.Contains("\"sourceDigest\"", StringComparison.Ordinal));
            Assert.Equal(ChecksumUtilities.Sha256Hex(Encoding.UTF8.GetBytes(string.Join('\n', lines))), hash);
            return hash;
        }
        void Append(string file, string text)
        {
            var path = Path.Combine(workspace.Root, "runtime", "src", file);
            Directory.CreateDirectory(Path.GetDirectoryName(path)!);
            File.AppendAllText(path, text);
        }

        File.Delete(workspace.Dol);
        File.Delete(workspace.Rel);
        var first = Hash();
        Append("hle/stub.cpp", "int unrelated() { return 1; }\n");
        Append("games/ABC/hook.cpp", "REGISTER_NATIVE_FUNCTION(Other::Hook, Hook);\n");
        Assert.Equal(first, Hash());
        Append("games/TES/hook.cpp", "REGISTER_NATIVE_FUNCTION(Own::Hook, Hook);\n");
        Assert.NotEqual(first, Hash());

        var missing = workspace.Run(["native-index-hash", "--project", workspace.Project, "--native-source-dir", "absent"]);
        Assert.Equal(1, missing.ExitCode);
        Assert.Equal(string.Empty, missing.Output);
    }

    /// <summary>Makes every file in a folder look old and returns their contents by relative path.</summary>
    internal static Dictionary<string, byte[]> Age(string directory)
    {
        foreach (var path in Directory.EnumerateFiles(directory, "*", SearchOption.AllDirectories))
            File.SetLastWriteTimeUtc(path, DateTime.UnixEpoch);
        return Directory.EnumerateFiles(directory, "*", SearchOption.AllDirectories)
            .ToDictionary(path => Path.GetRelativePath(directory, path).Replace('\\', '/'), File.ReadAllBytes);
    }

    /// <summary>The files that were written, added or removed since <see cref="Age"/>.</summary>
    internal static string[] Changed(string directory, Dictionary<string, byte[]> before)
    {
        var untouched = Directory.EnumerateFiles(directory, "*", SearchOption.AllDirectories)
            .Where(path => File.GetLastWriteTimeUtc(path) == DateTime.UnixEpoch)
            .Select(path => Path.GetRelativePath(directory, path).Replace('\\', '/')).ToHashSet();
        foreach (var path in untouched) Assert.Equal(before[path], File.ReadAllBytes(Path.Combine(directory, path)));
        return before.Keys.Union(Directory.EnumerateFiles(directory, "*", SearchOption.AllDirectories)
                .Select(path => Path.GetRelativePath(directory, path).Replace('\\', '/')))
            .Except(untouched).Order(StringComparer.Ordinal).ToArray();
    }

    // three small functions, two of which only the map knows
    private static string CreateProject(StepProvenanceWorkspace workspace)
    {
        var disc = NewGameRelTests.PrepareDisc(workspace, "");
        File.WriteAllBytes(Path.Combine(disc, "sys", "main.dol"), SyntheticDolFactory.CreateBytes(0x80004000, sections:
        [
            SyntheticDolFactory.Text(0, 0x80004000, 0x3C208001, 0x3C408000, 0x3DA08000, 0x4E800020,
                0x38600001, 0x4E800020, 0x38600002, 0x4E800020),
            SyntheticDolFactory.Data(1, 0x80006000, 1, 2, 3, 4)
        ]));
        workspace.RunChecked(["new-game", disc]);
        var project = Path.Combine(workspace.Root, "projects", "test01");
        File.AppendAllText(Path.Combine(project, "MAP.txt"), "80004010 Second\n80004018 Third\n");
        return Path.Combine(project, "recomp.yml");
    }
}
