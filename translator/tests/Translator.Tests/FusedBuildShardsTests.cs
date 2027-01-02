using System.Security.Cryptography;
using System.Text;
using Translator.Core.Build;

namespace Translator.Tests;

/// <summary>
/// translate-recursive --emit-build-shards must leave exactly the files the separate
/// emit-build-shards step leaves, since the local build scripts pick either path.
/// </summary>
public sealed class FusedBuildShardsTests
{
    [Fact]
    public void FusedTranslationWritesTheSameFilesAsTheSeparateShardStep()
    {
        using var workspace = StepProvenanceWorkspace.Create(prepare: false);
        var generated = Path.Combine(workspace.Root, "generated");
        var shards = Path.Combine(generated, "build_shards");
        var nativeSources = Path.Combine(workspace.Root, "runtime", "src");

        // Both runs write to the same paths: shards.cmake records the absolute shard root.
        workspace.RunChecked(workspace.TranslateBaseArguments());
        workspace.RunChecked(
        [
            "emit-build-shards", "--project", workspace.Project,
            "--base-metadata", Path.Combine(generated, "base_translation_output.json"),
            "--base-functions-dir", Path.Combine(generated, "functions"),
            "--native-source-dir", nativeSources, "--out", shards
        ]);
        var twoStep = Snapshot(generated);

        Directory.Delete(generated, recursive: true);
        var fusedRun = workspace.RunChecked(
            [.. workspace.TranslateBaseArguments(), "--emit-build-shards", shards, "--native-source-dir", nativeSources]);
        var fused = Snapshot(generated);

        Assert.Contains(twoStep.Keys, static path => path.StartsWith("build_shards/", StringComparison.Ordinal));
        Assert.Contains("build_shards/shards.cmake", twoStep.Keys);
        Assert.Contains("build_shards/fastgen.tsv", twoStep.Keys);
        Assert.Equal(twoStep.Keys, fused.Keys);
        foreach (var (path, bytes) in twoStep)
            Assert.True(bytes.AsSpan().SequenceEqual(fused[path]), $"{path} differs between the fused and the separate shard step.");
        Assert.Contains("phase 'build shards'", fusedRun.Output + fusedRun.Error, StringComparison.Ordinal);
    }

    [Fact]
    public void FusedShardsRequireTheOutputMetadata()
    {
        using var workspace = StepProvenanceWorkspace.Create(prepare: false);
        var shards = Path.Combine(workspace.Root, "generated", "build_shards");
        var arguments = workspace.TranslateBaseArguments().ToList();
        arguments.RemoveRange(arguments.IndexOf("--output-metadata"), 2);
        arguments.AddRange(["--emit-build-shards", shards]);

        var run = workspace.Run(arguments.ToArray());

        Assert.NotEqual(0, run.ExitCode);
        Assert.Contains("--emit-build-shards requires --output-metadata", run.Output + run.Error, StringComparison.Ordinal);
        Assert.False(Directory.Exists(shards));
    }

    [Fact]
    public void EncodedWritesAndEntriesMatchTheBundleFormat()
    {
        var root = Path.Combine(Path.GetTempPath(), $"translator-bundle-{Guid.NewGuid():N}");
        Directory.CreateDirectory(root);
        try
        {
            var sources = new (uint Address, string Path, string Source)[]
            {
                (0x80004000, "functions/a.cpp", "void a() {}\n"),
                (0x80004000, "functions/b.cpp", "// café → \U0001F3CE\nvoid b() {}\n"),
                (0x80005000, "functions\\c.cpp", "// unpaired \uD800 surrogate\nvoid c() {}\n"),
                (0x80006000, "functions/d.cpp", "")
            };

            var viaEntries = Path.Combine(root, "entries.bin");
            using (var writer = TranslationSourceBundle.CreateWriter(viaEntries, sources.Length))
            {
                foreach (var (address, path, source) in sources)
                    writer.Write(new TranslationSourceBundleEntry(address, path, source));
                writer.Complete();
            }

            var viaEncoded = Path.Combine(root, "encoded.bin");
            var encodedEntries = new List<TranslationSourceBundleEntry>();
            using (var writer = TranslationSourceBundle.CreateWriter(viaEncoded, sources.Length))
            {
                foreach (var (address, path, source) in sources)
                {
                    var bytes = Encoding.UTF8.GetBytes(source);
                    var hash = SHA256.HashData(bytes);
                    writer.WriteEncoded(address, path, bytes, hash);
                    encodedEntries.Add(new TranslationSourceBundleEntry(
                        address,
                        path.Replace('\\', '/'),
                        TranslationSourceBundle.Utf8RoundTrip(source, bytes),
                        Convert.ToHexString(hash).ToLowerInvariant(),
                        bytes.LongLength));
                }
                writer.Complete();
            }

            Assert.Equal(File.ReadAllBytes(viaEntries), File.ReadAllBytes(viaEncoded));
            var read = TranslationSourceBundle.Read(viaEncoded);
            var inMemory = TranslationSourceBundle.FromEncodedEntries(encodedEntries);
            Assert.Equal(read.Entries, inMemory.Entries);
            foreach (var (address, _, _) in sources)
                Assert.Equal(read.TryGet(address, out var expected), inMemory.TryGet(address, out var actual) && actual == expected);
        }
        finally
        {
            Directory.Delete(root, recursive: true);
        }
    }

    [Fact]
    public void InMemoryBundlesRejectEntriesWithoutADigestOrWithDuplicateIdentities()
    {
        Assert.Throws<ArgumentException>(() => TranslationSourceBundle.FromEncodedEntries(
            [new TranslationSourceBundleEntry(0x80004000, "functions/a.cpp", "void a() {}\n")]));
        var entry = new TranslationSourceBundleEntry(0x80004000, "functions/a.cpp", "", new string('0', 64), 0);
        Assert.Throws<InvalidDataException>(() => TranslationSourceBundle.FromEncodedEntries(
            [entry, entry with { VirtualPath = "functions\\a.cpp" }]));
    }

    private static SortedDictionary<string, byte[]> Snapshot(string root) =>
        new(Directory.EnumerateFiles(root, "*", SearchOption.AllDirectories).ToDictionary(
                path => Path.GetRelativePath(root, path).Replace('\\', '/'),
                File.ReadAllBytes),
            StringComparer.Ordinal);
}
