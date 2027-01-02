using System.Collections.Concurrent;
using System.Security.Cryptography;
using System.Text;
using System.Text.Json;
using Translator.Core.Analysis;
using Translator.Core.Build;
using Translator.Core.Ir;
using Translator.Core.Translation;

namespace Translator.Tests;

/// <summary>What keeps a large translation inside its memory may never change what it writes.</summary>
public sealed class BoundedTranslationMemoryTests : IDisposable
{
    private static readonly TimeSpan HangTimeout = TimeSpan.FromSeconds(60);
    private readonly string _root = Path.Combine(Path.GetTempPath(), $"translator-memory-{Guid.NewGuid():N}");

    public BoundedTranslationMemoryTests() => Directory.CreateDirectory(_root);

    public void Dispose() => Directory.Delete(_root, recursive: true);

    [Fact]
    public void EveryModeAndThreadCountWritesTheSameFiles()
    {
        var project = WriteGame();
        var generated = Path.Combine(_root, "generated");
        var shards = Path.Combine(generated, "build_shards");
        var nativeSources = Path.Combine(_root, "runtime", "src");
        string[] bundled = ["--production-source-bundle", Path.Combine(generated, "base_translation_sources.bin"), "--no-function-files"];
        string[] fused = ["--emit-build-shards", shards, "--native-source-dir", nativeSources];

        // the paths stay the same for every run, since shards.cmake holds the shard folder
        (SortedDictionary<string, byte[]> Files, string Output) Translate(bool bounded, int threads, params string[] extra)
        {
            if (Directory.Exists(generated)) Directory.Delete(generated, recursive: true);
            var output = Run(
            [
                "translate-recursive", "--project", project, "--outdir", Path.Combine(generated, "functions"),
                "--output-metadata", Path.Combine(generated, "base_translation_output.json"),
                "--threads", threads.ToString(), .. bounded ? new[] { "--bounded-ir" } : [], .. extra
            ]);
            Assert.Contains($"Canonical IR mode: {(bounded ? "bounded" : "buffered")}.", output, StringComparison.Ordinal);
            return (Snapshot(generated), output);
        }

        // the separate step finds the sources through the bundle on disk
        var (_, log) = Translate(bounded: false, threads: 1, bundled);
        Run(
        [
            "emit-build-shards", "--project", project, "--out", shards, "--native-source-dir", nativeSources,
            "--base-metadata", Path.Combine(generated, "base_translation_output.json"),
            "--base-functions-dir", Path.Combine(generated, "functions")
        ]);
        var expected = Snapshot(generated);
        Assert.DoesNotContain("Poll loops: 0 in", log, StringComparison.Ordinal);
        Assert.Contains("0xCD006814", Encoding.UTF8.GetString(expected["hardware_report.json"]), StringComparison.Ordinal);
        Assert.Contains("build_shards/fastgen.tsv", expected.Keys);
        Assert.True(expected.Keys.Count(static path => path.StartsWith("build_shards/base_common/", StringComparison.Ordinal)) > 2);

        foreach (var (bounded, threads) in new[] { (false, 1), (false, 4), (true, 1), (true, 4) })
            AssertSame(expected, Translate(bounded, threads, [.. bundled, .. fused]).Files, $"bounded={bounded} threads={threads}");

        // without a bundle the shards read the function files
        static SortedDictionary<string, byte[]> OnlyShards(SortedDictionary<string, byte[]> files) => new(
            files.Where(static pair => pair.Key.StartsWith("build_shards/", StringComparison.Ordinal))
                .ToDictionary(static pair => pair.Key, static pair => pair.Value), StringComparer.Ordinal);
        AssertSame(OnlyShards(expected), OnlyShards(Translate(bounded: true, threads: 4, fused).Files), "no bundle");
    }

    [Theory]
    [InlineData(1, 1)]
    [InlineData(2, 1)]
    [InlineData(4, 3)]
    [InlineData(8, 1000)]
    public async Task OrderedResultsArriveInOrderAndStayInsideTheWindow(int threads, int resultsPerWorker)
    {
        const int Count = 2000;
        var window = threads * resultsPerWorker;
        var consumed = new List<int>();
        var written = 0;
        var tooFarAhead = 0;

        await Ordered(Count, threads, resultsPerWorker,
            index =>
            {
                // written only grows, so this can't see less than what let the index start
                if (index >= Volatile.Read(ref written) + window) Interlocked.Increment(ref tooFarAhead);
                if (index % 97 == 0) Thread.Yield();
                return index * 3;
            },
            (index, result) =>
            {
                Assert.Equal(index * 3, result);
                consumed.Add(index);
                Volatile.Write(ref written, index + 1);
            });

        Assert.Equal(Enumerable.Range(0, Count), consumed);
        Assert.Equal(0, tooFarAhead);
    }

    [Fact]
    public async Task ASlowFirstFunctionHoldsTheOthersAtTheWindow()
    {
        const int Window = 4 * 4;
        var started = new ConcurrentQueue<int>();
        var consumed = new List<int>();

        await Ordered(200, 4, 4,
            index =>
            {
                started.Enqueue(index);
                if (index == 0)
                {
                    Assert.True(SpinWait.SpinUntil(() => started.Count == Window, HangTimeout / 2));
                    Thread.Sleep(50);
                    Assert.Equal(Enumerable.Range(0, Window), started.Order());
                }
                return index;
            },
            (index, _) => consumed.Add(index));

        Assert.Equal(Enumerable.Range(0, 200), consumed);
    }

    [Fact]
    public async Task AFailedWorkerReleasesTheWorkersAndTheWriterThatWait()
    {
        var started = 0;
        var consumed = 0;
        var error = await Assert.ThrowsAsync<InvalidOperationException>(() => Ordered(10_000, 4, 2,
            index =>
            {
                Interlocked.Increment(ref started);
                if (index != 0) return index;
                SpinWait.SpinUntil(() => Volatile.Read(ref started) == 8, HangTimeout / 2);
                throw new InvalidOperationException("worker");
            },
            (_, _) => consumed++));

        Assert.Equal("worker", error.Message);
        Assert.Equal(8, started);
        Assert.Equal(0, consumed);
    }

    [Theory]
    [InlineData(1)]
    [InlineData(4)]
    public async Task AFailedWriterStopsTheWorkersWithItsOwnError(int threads)
    {
        var started = 0;
        var error = await Assert.ThrowsAsync<IOException>(() => Ordered(10_000, threads, 2,
            index =>
            {
                Interlocked.Increment(ref started);
                return index;
            },
            (index, _) =>
            {
                if (index == 5) throw new IOException("disk full");
            }));

        Assert.Equal("disk full", error.Message);
        Assert.InRange(started, 6, 5 + threads * 2);
    }

    [Theory]
    [InlineData(true)]
    [InlineData(false)]
    public async Task CancellingStopsBothSides(bool beforeTheStart)
    {
        using var source = new CancellationTokenSource();
        if (beforeTheStart) source.Cancel();
        var consumed = 0;
        await Assert.ThrowsAnyAsync<OperationCanceledException>(() => Ordered(10_000, 4, 2, static index => index,
            (index, _) =>
            {
                consumed++;
                if (index == 5) source.Cancel();
            }, source.Token));
        Assert.True(consumed < 10_000);
    }

    [Fact]
    public void SingleSourcesReadBackLikeTheWholeBundle()
    {
        var path = Path.Combine(_root, "sources.bin");
        var texts = Enumerable.Range(0, 64).Select(static index => index switch
        {
            0 => "",
            1 => "// café → \U0001F3CE\nvoid b() {}\n",
            2 => "// unpaired \uD800 surrogate\n",
            _ => string.Concat(Enumerable.Repeat($"void f{index}() {{}}\n", index * 40))
        }).ToArray();
        var locations = WriteBundle(path, texts);
        // an unchanged bundle is kept, and the locations of the second write still fit it
        Assert.Equal(locations.Select(static source => source.Offset), WriteBundle(path, texts).Select(static source => source.Offset));

        using (var opened = TranslationSourceReader.Open(path))
            Assert.Equal(locations.Select(Describe), opened.Sources.Select(Describe));
        var whole = TranslationSourceBundle.Read(path);
        using var reader = new TranslationSourceReader(path, locations);
        Parallel.For(0, 2000, new ParallelOptions { MaxDegreeOfParallelism = 8 }, step =>
        {
            var entry = whole.Entries[step * 31 % texts.Length];
            Assert.True(reader.TryGet(entry.EntryPoint, out var source));
            Assert.Equal(entry.SourceByteLength, source.ByteLength);
            Assert.Equal(entry.Sha256, Convert.ToHexString(source.Sha256), ignoreCase: true);
            Assert.Equal(entry.Source, reader.Read(source));
        });
        Assert.False(reader.TryGet(0x90000000, out _));

        static (uint, string, long, int, string) Describe(TranslationSourceLocation source) =>
            (source.EntryPoint, source.VirtualPath, source.Offset, source.ByteLength, Convert.ToHexString(source.Sha256));
    }

    [Fact]
    public void DamagedSourcesAreRejected()
    {
        var path = Path.Combine(_root, "sources.bin");
        var locations = WriteBundle(path, "void a() {}\n", "void b() {}\n", "void c() {}\n");
        var bytes = File.ReadAllBytes(path);
        bytes[locations[1].Offset] ^= 1;
        File.WriteAllBytes(path, bytes[..^1]);

        using (var reader = new TranslationSourceReader(path, locations))
        {
            Assert.Equal("void a() {}\n", reader.Read(locations[0]));
            Assert.Contains("0x80004004", Assert.Throws<InvalidDataException>(() => reader.Read(locations[1])).Message);
            Assert.Contains("0x80004008", Assert.Throws<InvalidDataException>(() => reader.Read(locations[2])).Message);
        }
    }

    [Fact]
    public void CoverageOwnersMatchAScanOfEveryFunction()
    {
        var random = new Random(20270102);
        for (var round = 0; round < 50; round++)
        {
            var coverages = Enumerable.Range(0, random.Next(0, 40)).Select(_ => RandomCoverage(random)).ToArray();
            var addresses = Enumerable.Range(0, 30).Select(_ => (uint)random.Next(0, 130) * 4).ToArray();
            var owners = new CoverageOwners(coverages, addresses);
            foreach (var first in addresses)
                foreach (var second in addresses)
                    Assert.Equal(coverages.Any(ranges => Covers(ranges, first) && Covers(ranges, second)), owners.Share(first, second));
        }

        // sorted, with a gap between the ranges
        static uint[] RandomCoverage(Random random)
        {
            var bounds = new List<uint>();
            for (var at = (uint)random.Next(0, 60); bounds.Count < 8 && at < 120; at += (uint)random.Next(1, 20))
                bounds.Add(at * 4);
            if (bounds.Count % 2 != 0) bounds.RemoveAt(bounds.Count - 1);
            return bounds.ToArray();
        }

        static bool Covers(uint[] ranges, uint address) =>
            ranges.Chunk(2).Any(range => address >= range[0] && address < range[1]);
    }

    [Fact]
    public void HardwareReportReadsEveryFunctionOnce()
    {
        const uint entry = 0x80004000, native = 0x80005000, driver = 0x80006000, hidden = 0x80007000;
        IrInstruction[] access = [new IrAssign("r3", IrValue.Imm(0xCD006800)), new IrLoad("r9", new IrAddress("r3", 0x14), 4)];
        var functions = new Dictionary<uint, IrFunction>
        {
            [entry] = Function(Call(native), Call(driver)),
            [native] = Function(new IrJumpTable("r3", [new IrJumpTableCase(hidden, "case")])),
            [driver] = Function(access),
            [hidden] = Function(access)
        };
        var contracts = functions.ToDictionary(static pair => pair.Key, static pair => GuestAbiContractAnalyzer.Analyze(pair.Value));
        string Report(IReadOnlyDictionary<uint, IrFunction> bodies, int? threads) => JsonSerializer.Serialize(
            HardwareReach.Find(bodies, contracts, entry, [hidden], static address => address == native, static _ => true, threads));

        var expected = Report(functions, null);
        Assert.Equal(driver, Assert.Single(HardwareReach.Find(
            functions, contracts, entry, [hidden], static address => address == native, static _ => true)).Function);
        foreach (var threads in new[] { 1, 4, 10_000 })
        {
            var provider = new CountingProvider(functions);
            Assert.Equal(expected, Report(new CanonicalIrDictionary(provider, functions.Keys), threads));
            Assert.Equal(functions.Count, provider.Reads);
        }
    }

    [Fact]
    public void KnownCalleesSaveAReadWithoutChangingTheContracts()
    {
        // calls to inline thunks are missing from the contracts, so the callees have to come from the code
        var thunk = GuestSaveRestoreThunks.Current.SaveGpr!.BaseAddress;
        var functions = new Dictionary<uint, IrFunction>
        {
            [0x80001000] = Function(Call(thunk), Call(thunk), Call(0x80009000)),
            [thunk] = Function(Call(0x80002000)),
            [0x80002000] = Function(Call(0x80003000)),
            [0x80003000] = Function(new IrAssign("r8", IrValue.Register("r9")), Call(0x80002000))
        };
        var local = functions.ToDictionary(static pair => pair.Key, static pair => GuestAbiContractAnalyzer.Analyze(pair.Value));
        var callees = functions.ToDictionary(static pair => pair.Key, static pair => GuestAbiInterproceduralAnalyzer.DirectCallees(pair.Value));
        Assert.Equal(new[] { thunk, 0x80009000u }, callees[0x80001000]);

        (string Result, int Reads) Analyze(IReadOnlyDictionary<uint, uint[]>? known)
        {
            var provider = new CountingProvider(functions);
            var result = GuestAbiInterproceduralAnalyzer.Analyze(new CanonicalIrDictionary(provider, functions.Keys),
                retainBodies: false, maxDegreeOfParallelism: 2, localContracts: local, directCallees: known);
            return (JsonSerializer.Serialize(result), provider.Reads);
        }

        var without = Analyze(null);
        var with = Analyze(callees);
        Assert.Equal(JsonSerializer.Serialize(GuestAbiInterproceduralAnalyzer.Analyze(functions)), without.Result);
        Assert.Equal(without.Result, with.Result);
        Assert.Equal(without.Reads - functions.Count, with.Reads);

        callees.Remove(thunk);
        Assert.Throws<ArgumentException>("directCallees", () => Analyze(callees));
        callees[0x80009000] = [];
        Assert.Throws<ArgumentException>("directCallees", () => Analyze(callees));
    }

    // a deadlock has to fail the test instead of hanging the suite
    private static Task Ordered(int count, int threads, int resultsPerWorker, Func<int, int> produce, Action<int, int> consume,
        CancellationToken cancellation = default) =>
        Task.Factory.StartNew(
            () => IndexedParallel.ForOrdered(count,
                new ParallelOptions { MaxDegreeOfParallelism = threads, CancellationToken = cancellation },
                resultsPerWorker, produce, consume),
            CancellationToken.None, TaskCreationOptions.LongRunning, TaskScheduler.Default).WaitAsync(HangTimeout);

    private static IrFunction Function(params IrInstruction[] instructions) =>
        new("test", "entry", [new IrBasicBlock("entry", [.. instructions, new IrReturn(null)])]);

    private static IrInstruction Call(uint address) => new IrCall("lr", $"0x{address:X8}", []);

    private static IReadOnlyList<TranslationSourceLocation> WriteBundle(string path, params string[] sources)
    {
        using var writer = TranslationSourceBundle.CreateWriter(path, sources.Length);
        for (var index = 0; index < sources.Length; index++)
        {
            var bytes = Encoding.UTF8.GetBytes(sources[index]);
            writer.WriteEncoded(0x80004000 + (uint)index * 4, $"functions\\f{index}é.cpp", bytes, SHA256.HashData(bytes));
        }
        writer.Complete();
        return writer.Sources;
    }

    private string Run(string[] arguments)
    {
        var run = CliRun.Invoke(_root, arguments);
        Assert.True(run.ExitCode == 0, $"{string.Join(' ', arguments)} failed ({run.ExitCode}):\n{run.Output}\n{run.Error}");
        return run.Output;
    }

    private static SortedDictionary<string, byte[]> Snapshot(string root) =>
        new(Directory.EnumerateFiles(root, "*", SearchOption.AllDirectories).ToDictionary(
            path => Path.GetRelativePath(root, path).Replace('\\', '/'), File.ReadAllBytes), StringComparer.Ordinal);

    private static void AssertSame(SortedDictionary<string, byte[]> expected, SortedDictionary<string, byte[]> actual, string run)
    {
        Assert.Equal(expected.Keys, actual.Keys);
        foreach (var (path, bytes) in expected)
            Assert.True(bytes.AsSpan().SequenceEqual(actual[path]), $"{path} differs ({run}).");
    }

    /// <summary>A game with a switch in a loop, a poll loop, a register access and functions that call each other.</summary>
    private string WriteGame()
    {
        const uint entry = 0x80001000, switchLoop = 0x80001100, pollLoop = 0x80001180, device = 0x800011C0, leaves = 0x80003000;
        const int LeafCount = 39, LeafWords = 16;
        uint[] called = [switchLoop, pollLoop, device, .. Enumerable.Range(0, LeafCount).Select(Leaf)];
        uint[] start =
        [
            0x3C208001u, 0x3C408000u, 0x3DA08000u, // lis r1, r2 and r13
            .. called.Select((target, index) => Bl(entry + 12 + (uint)index * 4, target)),
            0x4E800020u
        ];
        var leafCode = Enumerable.Range(0, LeafCount).SelectMany(index =>
        {
            uint[] code = (index % 3) switch
            {
                0 => [0x38630001u + (uint)index, 0x4E800020u], // addi r3,r3,n; blr
                1 => [0x2C030000u, 0x41820008u, 0x38630000u + (uint)index, 0x4E800020u], // cmpwi r3,0; beq +8; addi; blr
                _ =>
                [
                    0x9421FFF0u, 0x7C0802A6u, 0x90010014u, // stwu r1,-16(r1); mflr r0; stw r0,20(r1)
                    Bl(Leaf(index) + 12, Leaf(index - 2)),
                    0x80010014u, 0x7C0803A6u, 0x38210010u, 0x4E800020u // lwz r0,20(r1); mtlr r0; addi r1,r1,16; blr
                ]
            };
            return code.Concat(new uint[LeafWords - code.Length]);
        }).ToArray();

        Directory.CreateDirectory(Path.Combine(_root, "Assets"));
        var dol = Path.Combine(_root, "Assets", "main.dol");
        File.WriteAllBytes(dol, SyntheticDolFactory.CreateBytes(entry,
            sections:
            [
                SyntheticDolFactory.Text(0, entry, start),
                SyntheticDolFactory.Text(1, switchLoop,
                    0x9421FFF0u, 0x3FE08000u, // stwu r1,-16(r1); lis r31,0x8000
                    0x80030000u, 0x28000001u, 0x41810020u, // lwz r0,0(r3); cmplwi r0,1; bgt the end
                    0x389F2000u, 0x5400103Au, 0x7C84002Eu, // addi r4,r31,0x2000; slwi r0,r0,2; lwzx r4,r4,r0
                    0x7C8903A6u, 0x4E800420u, // mtctr r4; bctr
                    0x90050000u, 0x4BFFFFDCu, // stw r0,0(r5); b the load
                    0x38210010u, 0x4E800020u), // addi r1,r1,16; blr
                SyntheticDolFactory.Text(2, pollLoop,
                    0x3C808040u, 0x80040000u, 0x2C000000u, 0x4182FFF8u, 0x4E800020u), // while (flag == 0);
                SyntheticDolFactory.Text(3, device, 0x3C80CD00u, 0x80646814u, 0x4E800020u), // lwz r3,0x6814(0xCD000000)
                SyntheticDolFactory.Text(4, leaves, leafCode),
                SyntheticDolFactory.Data(0, 0x80002000u, 0x80, 0x00, 0x11, 0x28, 0x80, 0x00, 0x11, 0x30)
            ]));
        File.WriteAllLines(Path.Combine(_root, "MAP.txt"), [$"{entry:X8} entry", .. GuestSaveRestoreThunkTestDefaults.MapLines]);
        var native = Path.Combine(_root, "runtime", "src", "hle");
        Directory.CreateDirectory(native);
        File.WriteAllText(Path.Combine(native, "stub.cpp"), "auto stub() { return GUEST_ADDRESS(entry); }\n");
        var project = Path.Combine(_root, "recomp.yml");
        File.WriteAllText(project, $"""
            game_id: TESP01
            dol_sha256: {Convert.ToHexString(SHA256.HashData(File.ReadAllBytes(dol))).ToLowerInvariant()}
            """);
        return project;

        static uint Leaf(int index) => leaves + (uint)(index * LeafWords * 4);
        static uint Bl(uint from, uint to) => 0x48000001u | (unchecked(to - from) & 0x03FFFFFCu);
    }

    private sealed class CountingProvider : ICanonicalIrProvider
    {
        private readonly CanonicalIrStore _store = new();
        private int _reads;

        public CountingProvider(IReadOnlyDictionary<uint, IrFunction> functions)
        {
            foreach (var (address, function) in functions) _store.Put(address, function);
        }

        public int Reads => Volatile.Read(ref _reads);

        public bool TryGet(uint entryPoint, out IrFunction function)
        {
            Interlocked.Increment(ref _reads);
            return _store.TryGet(entryPoint, out function);
        }
    }
}
