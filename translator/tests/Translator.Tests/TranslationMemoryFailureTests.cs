using System.Buffers.Binary;
using System.Collections;
using System.Security.Cryptography;
using System.Text;
using Translator.Core;
using Translator.Core.Analysis.Ssa;
using Translator.Core.Build;
using Translator.Core.CodeGen;
using Translator.Core.Ir;
using Translator.Core.Loading;
using Translator.Core.Mods;
using Translator.Core.Translation;

namespace Translator.Tests;

/// <summary>Shards read their sources one at a time, and running out of memory never passes for a bad function.</summary>
public sealed class TranslationMemoryFailureTests : IDisposable
{
    private const uint Shared = 0x80002000, Native = 0x80004000;
    private const uint Caller = MemoryLayout.RamBase, Callee = MemoryLayout.RamBase + 0x10;
    private readonly string _root = Path.Combine(Path.GetTempPath(), $"translator-memory-failure-{Guid.NewGuid():N}");

    public TranslationMemoryFailureTests() => Directory.CreateDirectory(_root);

    public void Dispose() => Directory.Delete(_root, recursive: true);

    [Fact]
    public void KamekShardsMatchWhetherSourcesComeFromBundlesOrFiles()
    {
        using var workspace = StepProvenanceWorkspace.Create();
        var generated = Path.Combine(workspace.Root, "generated");
        var shards = Path.Combine(generated, "build_shards");
        var metadataPath = Path.Combine(generated, "base_translation_output.json");
        var modBundle = Path.Combine(workspace.ModOutput, "translated_sources.bin");
        var expected = Snapshot(shards);
        Assert.Contains(expected.Keys, static path => path.StartsWith("retro_mod/shard_", StringComparison.Ordinal));
        Assert.Contains("fastgen.tsv", expected.Keys);

        // the same sources as plain files, which never go through a bundle reader
        var metadata = BaseTranslationOutputMetadataFile.Read(metadataPath);
        var baseBundlePath = Path.Combine(generated, metadata.SourceBundlePath!);
        var baseBundle = TranslationSourceBundle.Read(baseBundlePath);
        foreach (var function in metadata.Functions)
        {
            Assert.True(baseBundle.TryGet(function.EntryPoint, out var entry));
            WriteText(Path.Combine(generated, "functions", function.RelativePath), entry.Source);
        }
        foreach (var entry in TranslationSourceBundle.Read(modBundle).Entries)
            WriteText(Path.Combine(workspace.ModOutput, "cpp", entry.VirtualPath), entry.Source);
        BaseTranslationOutputMetadataFile.WriteIfChangedAtomic(metadataPath, metadata with { SourceBundlePath = null });
        File.Delete(baseBundlePath);
        File.Delete(modBundle);
        Directory.Delete(shards, recursive: true);
        workspace.RunChecked(workspace.StepArguments(StepProvenanceWorkspace.EmitBuildShards, gated: false));

        AssertSame(expected, Snapshot(shards));
    }

    [Fact]
    public void ShardsOnlyReadTheSourcesTheyHold()
    {
        var bundlePath = Path.Combine(_root, "sources.bin");
        var (options, sources) = WriteShardInputs(bundlePath);
        TranslatedBuildShardEmitter.Emit(options);
        var expected = Snapshot(options.OutputDirectory);

        // the native one replaces this function, so its source is never needed
        Damage(bundlePath, sources.Single(static source => source.EntryPoint == Native));
        Directory.Delete(options.OutputDirectory, recursive: true);
        TranslatedBuildShardEmitter.Emit(options);
        AssertSame(expected, Snapshot(options.OutputDirectory));

        Damage(bundlePath, sources.Single(static source => source.EntryPoint == Shared));
        var error = Assert.Throws<InvalidDataException>(() => TranslatedBuildShardEmitter.Emit(options));
        Assert.Contains($"0x{Shared:X8}", error.Message, StringComparison.Ordinal);
    }

    [Fact]
    public void OpeningABundleFindsEverySource()
    {
        var path = Path.Combine(_root, "sources.bin");
        TranslationSourceBundleEntry[] entries =
        [
            new(Shared, "a.cpp", "void a() {}\n"),
            new(Shared, "b/é.cpp", "// é\n"),
            new(Native, "c.cpp", "")
        ];
        TranslationSourceBundle.Write(path, entries);

        using var reader = TranslationSourceReader.Open(path);
        Assert.Equal(
            entries.Select(static entry => (entry.EntryPoint, entry.VirtualPath, entry.Source)),
            reader.Sources.Select(source => (source.EntryPoint, source.VirtualPath, reader.Read(source))));
        Assert.True(reader.TryGet(Native, out var single));
        Assert.Equal("c.cpp", single.VirtualPath);
        // two paths share this address, so neither is the one
        Assert.False(reader.TryGet(Shared, out _));
        Assert.False(reader.TryGet(0x80009000, out _));
    }

    [Fact]
    public void OpeningADamagedBundleFails()
    {
        var path = Path.Combine(_root, "sources.bin");
        TranslationSourceBundle.Write(path, [new(Shared, "a.cpp", "void a() {}\n"), new(Native, "b.cpp", "void b() {}\n")]);
        var bytes = File.ReadAllBytes(path);

        void Rejects(byte[] damaged)
        {
            File.WriteAllBytes(path, damaged);
            Assert.Throws<InvalidDataException>(() => TranslationSourceReader.Open(path));
            Assert.Throws<InvalidDataException>(() => TranslationSourceBundle.Read(path));
        }

        Rejects(bytes[..^1]);
        Rejects([.. bytes, 0]);
        // a broken count may not turn into a huge allocation, which would look like a lack of memory
        foreach (var count in new[] { -1, int.MaxValue })
        {
            var damaged = bytes.ToArray();
            BinaryPrimitives.WriteInt32LittleEndian(damaged.AsSpan(12), count);
            Rejects(damaged);
        }
    }

    [Theory]
    [InlineData(0)]
    [InlineData(1)]
    [InlineData(2)]
    public void TheAbiProviderNeverHidesAMemoryFailure(int prewarmWorkers)
    {
        var failures = 0;
        for (var at = 1; InferAbis(prewarmWorkers, at, static () => new OutOfMemoryException(), out var error); at++)
        {
            Assert.True(error is not null && MemoryFailure.IsCauseOf(error), $"The failure at read {at} was hidden.");
            failures++;
        }
        Assert.True(failures > 10);
    }

    [Theory]
    [InlineData(0)]
    [InlineData(1)]
    [InlineData(2)]
    public void TheAbiProviderStillFallsBackForABadFunction(int prewarmWorkers)
    {
        var failures = 0;
        for (var at = 1; InferAbis(prewarmWorkers, at, static () => new InvalidDataException(), out var error); at++)
        {
            Assert.Null(error);
            failures++;
        }
        Assert.True(failures > 10);
    }

    [Fact]
    public void OnlyAFailedSpeculativeStartIsSkipped()
    {
        var starts = new SpeculativeStarts();
        Assert.Equal("code", starts.Attempt(0x80001000, static () => "code"));
        Assert.Null(starts.Attempt<string>(0x80003000, static () => throw new InvalidOperationException("not code")));
        Assert.Null(starts.Attempt<string>(0x80002000, static () => throw new InvalidDataException("bad table")));

        Assert.Throws<OutOfMemoryException>(() => starts.Attempt<string>(0x80004000, static () => throw new OutOfMemoryException()));
        Assert.Throws<InvalidOperationException>(() => starts.Attempt<string>(0x80004000,
            static () => throw new InvalidOperationException("wrapped", new OutOfMemoryException())));
        Assert.Throws<AggregateException>(() => starts.Attempt<string>(0x80004000,
            static () => throw new AggregateException(new IOException(), new OutOfMemoryException())));

        Assert.Equal(new[] { (0x80002000u, "bad table"), (0x80003000u, "not code") }, starts.Skipped);
    }

    /// <summary>Infers two functions that call each other, and fails one read of their code. False when there was no such read.</summary>
    private static bool InferAbis(int prewarmWorkers, int failAt, Func<Exception> failure, out Exception? error)
    {
        var reads = 0;
        void Read()
        {
            if (Interlocked.Increment(ref reads) == failAt) throw failure();
        }

        var range = AddressRange.FromStartAndSize(MemoryLayout.RamBase, 0x20);
        var provider = new InferredGuestFunctionAbiProvider(
            new ProgramImage(new byte[0x20], range, range, default, "abi-memory-failure"),
            new WatchedIr(new Dictionary<uint, IrFunction>
            {
                [Caller] = Function(Caller, Read, Call(Callee), new IrBinary("f1", IrValue.Register("f1"), IrValue.Register("f2"), "add")),
                [Callee] = Function(Callee, Read, new IrAssign("f1", IrValue.Register("f3")), Call(Caller))
            }));
        error = Record.Exception(() =>
        {
            if (prewarmWorkers != 0) provider.Prewarm([Caller, Callee], prewarmWorkers);
            else provider.TryGetGuestFunctionAbi($"func_{Caller:X8}", out _);
        });
        return reads >= failAt;
    }

    private static IrInstruction Call(uint target) => new IrCall(string.Empty, $"func_{target:X8}", [IrValue.Register("f1")]);

    private static IrFunction Function(uint address, Action read, params IrInstruction[] instructions)
    {
        var ssa = new SsaTransformer().Convert(new IrFunction(
            $"func_{address:X8}", "entry", [new IrBasicBlock("entry", [.. instructions, new IrReturn(null)])])).Function;
        return ssa with
        {
            Blocks = new WatchedList<IrBasicBlock>(
                ssa.Blocks.Select(block => block with { Instructions = new WatchedList<IrInstruction>(block.Instructions, read) }).ToArray(), read)
        };
    }

    private (TranslatedBuildShardOptions Options, IReadOnlyList<TranslationSourceLocation> Sources) WriteShardInputs(string bundlePath)
    {
        var functions = Directory.CreateDirectory(Path.Combine(_root, "functions")).FullName;
        var native = Path.Combine(_root, "runtime", "src");
        WriteText(Path.Combine(native, "override.cpp"), "REGISTER_NATIVE_FUNCTION(Test::Native, NativeOverride_80004000);\n");

        var metadata = new List<BaseTranslationFunctionMetadata>();
        IReadOnlyList<TranslationSourceLocation> sources;
        using (var writer = TranslationSourceBundle.CreateWriter(bundlePath, 2))
        {
            foreach (var address in new[] { Shared, Native })
            {
                var symbol = $"func_{address:X8}";
                var bytes = Encoding.UTF8.GetBytes($$"""
                    #include "abi_bridge.h"
                    extern "C" void {{symbol}}(CpuContext*) {}
                    // RECOMP_REGISTRATION base 0x{{address:X8}} {{symbol}} preserves=true fpr_mask=0x00000000
                    """);
                var digest = SHA256.HashData(bytes);
                writer.WriteEncoded(address, $"{symbol}.cpp", bytes, digest);
                metadata.Add(new BaseTranslationFunctionMetadata(
                    $"{symbol}.cpp", bytes.Length, Convert.ToHexString(digest).ToLowerInvariant(), address, [],
                    new BaseTranslationFunctionBuildMetadata(symbol, true, 0, [], null, 1)));
            }
            writer.Complete();
            sources = writer.Sources;
        }
        var metadataPath = Path.Combine(_root, "base_output.json");
        BaseTranslationOutputMetadataFile.WriteIfChangedAtomic(metadataPath, BaseTranslationOutputMetadata.Create(
            metadata, TranslationQualityMetadata.Clean, "identity", Path.GetFileName(bundlePath)));
        var map = FunctionMap.Parse(["80004000 Test::Native"], "test-map");
        return (new TranslatedBuildShardOptions(
            metadataPath, functions, Path.Combine(_root, "out"), native,
            BaseShardCount: 1, ModShardCount: 1, RegistrationShardCount: 1,
            NativeIndex: RuntimeNativeIndexBuilder.Build(native).Bind(map)), sources);
    }

    private static void Damage(string bundlePath, TranslationSourceLocation source)
    {
        var bytes = File.ReadAllBytes(bundlePath);
        bytes[source.Offset] ^= 1;
        File.WriteAllBytes(bundlePath, bytes);
    }

    private static void WriteText(string path, string text)
    {
        Directory.CreateDirectory(Path.GetDirectoryName(path)!);
        File.WriteAllText(path, text, new UTF8Encoding(false));
    }

    private static SortedDictionary<string, byte[]> Snapshot(string root) =>
        new(Directory.EnumerateFiles(root, "*", SearchOption.AllDirectories).ToDictionary(
            path => Path.GetRelativePath(root, path).Replace('\\', '/'), File.ReadAllBytes), StringComparer.Ordinal);

    private static void AssertSame(SortedDictionary<string, byte[]> expected, SortedDictionary<string, byte[]> actual)
    {
        Assert.Equal(expected.Keys, actual.Keys);
        foreach (var (path, bytes) in expected)
            Assert.True(bytes.AsSpan().SequenceEqual(actual[path]), $"{path} differs.");
    }

    private sealed class WatchedIr(IReadOnlyDictionary<uint, IrFunction> functions) : ICanonicalIrProvider
    {
        public bool TryGet(uint entryPoint, out IrFunction function) => functions.TryGetValue(entryPoint, out function!);
    }

    /// <summary>A list that reports every read.</summary>
    private sealed class WatchedList<T>(IReadOnlyList<T> items, Action read) : IReadOnlyList<T>
    {
        public int Count
        {
            get
            {
                read();
                return items.Count;
            }
        }

        public T this[int index]
        {
            get
            {
                read();
                return items[index];
            }
        }

        public IEnumerator<T> GetEnumerator()
        {
            foreach (var item in items)
            {
                read();
                yield return item;
            }
        }

        IEnumerator IEnumerable.GetEnumerator() => GetEnumerator();
    }
}
