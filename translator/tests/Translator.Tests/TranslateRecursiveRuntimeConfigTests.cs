using System.Reflection;
using System.Diagnostics;
using System.Threading.Tasks;
using Translator.Cli.Configuration;
using Translator.Core.Loading;
using Translator.Core.Mods;
using Xunit;

namespace Translator.Tests;

public sealed class TranslateRecursiveRuntimeConfigTests
{
    [Fact]
    public void DetectsMemoryFailuresAcrossTranslationWorkers()
    {
        var nested = new AggregateException(new OutOfMemoryException(), new OutOfMemoryException());
        Assert.True(IndexedParallel.IsOutOfMemory(new OutOfMemoryException()));
        Assert.True(IndexedParallel.IsOutOfMemory(nested));
        Assert.True(IndexedParallel.IsOutOfMemory(new AggregateException(new IOException(), nested)));
        Assert.False(IndexedParallel.IsOutOfMemory(new AggregateException(new IOException(), new InvalidDataException())));
    }

    [Fact]
    public void BoundedIrMatchesBufferedFilesMetadataAndBundleAcrossThreadCounts()
    {
        var root = Path.Combine(Path.GetTempPath(), $"translator-bounded-ir-{Guid.NewGuid():N}");
        Directory.CreateDirectory(Path.Combine(root, "Assets"));
        try
        {
            const uint entry = 0x80001000u;
            File.WriteAllBytes(Path.Combine(root, "Assets", "main.dol"), SyntheticDolFactory.CreateBytes(entry,
                sections:
                [
                    SyntheticDolFactory.Text(0, entry,
                        0x38A30001u, // addi r5,r3,1
                        0x4800001Du, // bl 0x80001020
                        0x38650001u, // addi r3,r5,1
                        0x3C208001u, 0x3C408000u, 0x3DA08000u, // lis r1, r2 and r13
                        0x4E800020u),
                    SyntheticDolFactory.Text(1, entry + 0x20,
                        0x38C40001u, // addi r6,r4,1
                        0x4BFFFFDDu, // bl 0x80001000
                        0x38660001u, // addi r3,r6,1
                        0x4E800020u)
                ]));
            var projectPath = WriteProject(root, entry);

            (Dictionary<string, string> Sources, byte[] Metadata, byte[] Bundle) Translate(
                string name, int threads, bool bounded, bool emitFiles = true)
            {
                var output = Path.Combine(root, name);
                var functions = Path.Combine(output, "functions");
                var metadata = Path.Combine(output, "metadata.json");
                var bundle = Path.Combine(output, "sources.bundle");
                var args = new List<string>
                {
                    "translate-recursive", $"0x{entry:X8}", "--project", projectPath,
                    "--outdir", functions, "--output-metadata", metadata,
                    "--production-source-bundle", bundle, "--threads", threads.ToString()
                };
                if (bounded) args.Add("--bounded-ir");
                if (!emitFiles) args.Add("--no-function-files");
                var run = InvokeCliProcess(root, args.ToArray());
                Assert.Equal(0, run.ExitCode);
                Assert.Contains(
                    $"[translator] Canonical IR mode: {(bounded ? "bounded" : "buffered")}.",
                    run.Output, StringComparison.Ordinal);
                var sources = Directory.Exists(functions)
                    ? Directory.GetFiles(functions, "*.cpp").ToDictionary(
                        static path => Path.GetFileName(path), static path => File.ReadAllText(path))
                    : new Dictionary<string, string>();
                return (sources, File.ReadAllBytes(metadata), File.ReadAllBytes(bundle));
            }

            var buffered = Translate("buffered", 1, bounded: false);
            Assert.Equal(2, buffered.Sources.Count);

            var metadataCollision = InvokeCliProcess(root, "translate-recursive", "--project", projectPath,
                $"0x{entry:X8}", "--outdir", "--output-metadata", "--bounded-ir",
                "--output-metadata", "result.json", "--output-metadata", "ignored.json", "--threads", "0x1");
            Assert.Equal(0, metadataCollision.ExitCode);
            Assert.Contains("[translator] Canonical IR mode: bounded.", metadataCollision.Output, StringComparison.Ordinal);
            Assert.Contains("[translator] Using up to 1 worker thread(s).", metadataCollision.Output, StringComparison.Ordinal);
            Assert.Equal(2, BaseTranslationOutputMetadataFile.Read(Path.Combine(root, "result.json")).Functions.Count);
            Assert.Equal(2, Directory.GetFiles(Path.Combine(root, "--output-metadata"), "*.cpp").Length);
            Assert.False(File.Exists(Path.Combine(root, "ignored.json")));
            Assert.False(File.Exists(Path.Combine(root, "--bounded-ir")));

            var flagOperands = InvokeCliProcess(root, "translate-recursive", $"0x{entry:X8}",
                "--outdir", "--bounded-ir", "--output-metadata", "--project",
                "--production-source-bundle", "--no-function-files", "--threads", "-1", "--project", projectPath);
            Assert.Equal(0, flagOperands.ExitCode);
            Assert.Contains("[translator] Canonical IR mode: buffered.", flagOperands.Output, StringComparison.Ordinal);
            Assert.Contains("[translator] Using up to 1 worker thread(s).", flagOperands.Output, StringComparison.Ordinal);
            Assert.Equal(2, Directory.GetFiles(Path.Combine(root, "--bounded-ir"), "*.cpp").Length);
            Assert.Equal(2, BaseTranslationOutputMetadataFile.Read(Path.Combine(root, "--project")).Functions.Count);
            Assert.True(File.Exists(Path.Combine(root, "--no-function-files")));

            foreach (var threads in new[] { 1, 3 })
            {
                var lazy = Translate($"lazy-{threads}", threads, bounded: true);
                Assert.Equal(buffered.Sources.Keys.OrderBy(static name => name),
                    lazy.Sources.Keys.OrderBy(static name => name));
                foreach (var pair in buffered.Sources) Assert.Equal(pair.Value, lazy.Sources[pair.Key]);
                Assert.Equal(buffered.Metadata, lazy.Metadata);
                Assert.Equal(buffered.Bundle, lazy.Bundle);
            }
            var bundleOnly = Translate("bundle-only", 3, bounded: true, emitFiles: false);
            Assert.Empty(bundleOnly.Sources);
            Assert.Equal(buffered.Metadata, bundleOnly.Metadata);
            Assert.Equal(buffered.Bundle, bundleOnly.Bundle);
        }
        finally
        {
            if (Directory.Exists(root)) Directory.Delete(root, recursive: true);
        }
    }

    [Theory]
    [InlineData("--unknown", "--help")]
    [InlineData("--unknown", "-h")]
    [InlineData("--outdir", "-?")]
    public void CommandHelpTakesPrecedenceOverOtherArguments(string option, string help)
    {
        var run = InvokeCliProcess(Path.GetTempPath(), "translate-recursive", option, help);
        Assert.Equal(0, run.ExitCode);
        Assert.Contains("translator translate-recursive [<start_addr>]", run.Output, StringComparison.Ordinal);
        Assert.Contains("[--bounded-ir]", run.Output, StringComparison.Ordinal);
        Assert.Empty(run.Error);
    }

    [Fact]
    public void CallbackDiscoveryFollowsBuiltAddresses()
    {
        var root = Path.Combine(Path.GetTempPath(), $"translator-callback-branch-{Guid.NewGuid():N}");
        Directory.CreateDirectory(Path.Combine(root, "Assets"));
        try
        {
            const uint entry = 0x80001000u;
            File.WriteAllBytes(Path.Combine(root, "Assets", "main.dol"), SyntheticDolFactory.CreateBytes(entry,
                sections:
                [
                    SyntheticDolFactory.Text(0, entry,
                        0x3C208001u, 0x3C408000u, 0x3DA08000u, // lis r1, r2 and r13
                        0x3D808001u, // lis r12,0x8001
                        0x3BEC0128u, // addi r31,r12,0x128 leaves in another register
                        0x3BCC0124u, // addi r30,r12,0x124 points inside a function
                        0x42800004u, // bc 20,0,+4
                        0x386C0120u, // addi r3,r12,0x120
                        0x48000021u, // bl 0x80001040
                        0x386C0140u, // r12 is volatile across the call
                        0x4E800020u),
                    SyntheticDolFactory.Text(1, entry + 0x40, 0x39800000u, 0x4E800020u),
                    SyntheticDolFactory.Text(2, 0x80010120u, 0x38600001u, 0x4E800020u, 0x80630004u, 0x4E800020u),
                    SyntheticDolFactory.Text(3, 0x80010140u, 0x38600002u, 0x4E800020u)
                ]));
            var run = InvokeCliProcess(root, "translate-recursive", $"0x{entry:X8}", "--project",
                WriteProject(root, entry), "--outdir", "out", "--output-metadata", "metadata.json");
            Assert.True(run.ExitCode == 0, run.Output + run.Error);
            Assert.True(File.Exists(Path.Combine(root, "out", "func_80010120.cpp")));
            Assert.True(File.Exists(Path.Combine(root, "out", "func_80010128.cpp")));
            Assert.False(File.Exists(Path.Combine(root, "out", "func_80010124.cpp")));
            Assert.False(File.Exists(Path.Combine(root, "out", "func_80010140.cpp")));
        }
        finally
        {
            Directory.Delete(root, recursive: true);
        }
    }

    [Fact]
    public void SwitchCasesStayInsideTheLoopThatOwnsThem()
    {
        var root = Path.Combine(Path.GetTempPath(), $"translator-switch-loop-{Guid.NewGuid():N}");
        Directory.CreateDirectory(Path.Combine(root, "Assets"));
        try
        {
            const uint entry = 0x80001000u;
            File.WriteAllBytes(Path.Combine(root, "Assets", "main.dol"), SyntheticDolFactory.CreateBytes(entry,
                sections:
                [
                    SyntheticDolFactory.Text(0, entry,
                        0x3C208001u, 0x3C408000u, 0x3DA08000u, // lis r1, r2 and r13
                        0x48000035u, 0x4E800020u), // bl 0x80001040; blr
                    SyntheticDolFactory.Text(1, entry + 0x40,
                        0x9421FFF0u, 0x3FE08000u, // stwu r1,-16(r1); lis r31,0x8000
                        0x80030000u, 0x28000001u, 0x41810020u, // lwz r0,0(r3); cmplwi r0,1; bgt 0x80001070
                        0x389F2000u, 0x5400103Au, 0x7C84002Eu, // addi r4,r31,0x2000; slwi r0,r0,2; lwzx r4,r4,r0
                        0x7C8903A6u, 0x4E800420u, // mtctr r4; bctr
                        0x90050000u, 0x4BFFFFDCu, // stw r0,0(r5); b 0x80001048
                        0x38210010u, 0x4E800020u), // addi r1,r1,16; blr
                    SyntheticDolFactory.Data(0, 0x80002000u, 0x80, 0x00, 0x10, 0x68, 0x80, 0x00, 0x10, 0x70)
                ]));
            var run = InvokeCliProcess(root, "translate-recursive", $"0x{entry:X8}", "--project",
                WriteProject(root, entry), "--outdir", "out", "--output-metadata", "metadata.json");
            Assert.True(run.ExitCode == 0, run.Output + run.Error);
            Assert.False(File.Exists(Path.Combine(root, "out", "func_80001068.cpp")));
            Assert.False(File.Exists(Path.Combine(root, "out", "func_80001048.cpp")));
            Assert.Contains("goto loc_80001068;",
                File.ReadAllText(Path.Combine(root, "out", "func_80001040.cpp")), StringComparison.Ordinal);
        }
        finally
        {
            Directory.Delete(root, recursive: true);
        }
    }

    [Fact]
    public void FunctionsThatNeedTheContextKeepTheOrdinaryCall()
    {
        var root = Path.Combine(Path.GetTempPath(), $"translator-context-call-{Guid.NewGuid():N}");
        Directory.CreateDirectory(Path.Combine(root, "Assets"));
        try
        {
            const uint entry = 0x80001000u;
            File.WriteAllBytes(Path.Combine(root, "Assets", "main.dol"), SyntheticDolFactory.CreateBytes(entry,
                sections:
                [
                    SyntheticDolFactory.Text(0, entry,
                        0x9421FFF0u, 0x7C0802A6u, 0x90010014u, // stwu r1,-16(r1); mflr r0; stw r0,20(r1)
                        0x4800003Du, // bl 0x80001048
                        0x48000019u, // bl 0x80001028
                        0x2C030000u, // cmpwi r3,0
                        0x80010014u, 0x7C0803A6u, 0x38210010u, 0x4E800020u,
                        0x48000009u, 0x4E800020u, // bl 0x80001030; blr
                        0x4800000Du, 0x2C000000u, 0x4E800020u, // bl 0x8000103c; cmpwi r0,0; blr
                        0x9421FFF0u, 0x806D0000u, 0x4E800020u, // stwu r1,-16(r1); lwz r3,0(r13); blr
                        0x3C208001u, 0x3C408000u, 0x3DA08000u, 0x4E800020u) // lis r1, r2 and r13
                ]));
            var run = InvokeCliProcess(root, "translate-recursive", $"0x{entry:X8}", "--project",
                WriteProject(root, entry), "--outdir", "out", "--output-metadata", "metadata.json");
            Assert.True(run.ExitCode == 0, run.Output + run.Error);
            Assert.Contains("InvokeDirectCpu<0x80001030u>(ctx);",
                File.ReadAllText(Path.Combine(root, "out", "func_80001028.cpp")), StringComparison.Ordinal);
        }
        finally
        {
            Directory.Delete(root, recursive: true);
        }
    }

    [Fact]
    public void UnsupportedOpcodeBecomesAnAddressedTrap()
    {
        var root = Path.Combine(Path.GetTempPath(), $"translator-unsupported-opcode-{Guid.NewGuid():N}");
        Directory.CreateDirectory(Path.Combine(root, "Assets"));
        try
        {
            const uint entry = 0x80001000u;
            File.WriteAllBytes(
                Path.Combine(root, "Assets", "main.dol"),
                SyntheticDolFactory.CreateBytes(
                    entry,
                    sections: [SyntheticDolFactory.Text(
                        0,
                        entry,
                        0x3C208001u, 0x3C408000u, 0x3DA08000u,
                        0x04000000u, // unassigned primary opcode; deliberately unsupported by the lifter
                        0x4E800020u)])); // blr
            var projectPath = WriteProject(root, entry);

            var functions = Path.Combine(root, "functions");
            InvokeCli(
                "translate-recursive",
                $"0x{entry:X8}",
                "--project", projectPath,
                "--outdir", functions,
                "--output-metadata", Path.Combine(root, "metadata.json"),
                "--threads", "1");
            Assert.Contains(
                Directory.EnumerateFiles(functions, "*.cpp", SearchOption.AllDirectories),
                path => File.ReadAllText(path).Contains("UNIMPLEMENTED 0x8000100C", StringComparison.Ordinal));
        }
        finally
        {
            if (Directory.Exists(root)) Directory.Delete(root, recursive: true);
        }
    }

    [Fact]
    public void RepeatedRunsReuseUnchangedOutputsAndPruneStaleFiles()
    {
        var root = Path.Combine(Path.GetTempPath(), $"translator-recursive-prune-{Guid.NewGuid():N}");
        Directory.CreateDirectory(Path.Combine(root, "Assets"));
        try
        {
            const uint entry = 0x80001000u;
            File.WriteAllBytes(
                Path.Combine(root, "Assets", "main.dol"),
                SyntheticDolFactory.CreateBytes(
                    entry,
                    sections: [SyntheticDolFactory.Text(
                        0,
                        entry,
                        0x3C208001u, 0x3C408000u, 0x3DA08000u,
                        0x60000000u, // nop
                        0x4E800020u)])); // blr
            var projectPath = WriteProject(root, entry);

            var stagedFunctions = Path.Combine(root, "staging", "functions");
            var stagedOutputMetadata = Path.Combine(root, "staging", "functions_metadata.json");
            var exitCode = InvokeCli(
                "translate-recursive",
                "--project",
                projectPath,
                "--outdir",
                stagedFunctions,
                "--output-metadata",
                stagedOutputMetadata,
                "--threads",
                "1");

            Assert.Equal(0, exitCode);
            var firstMetadata = BaseTranslationOutputMetadataFile.Read(stagedOutputMetadata);
            Assert.Null(firstMetadata.TranslationIdentityHash);
            Assert.Equal(0, firstMetadata.Quality.UnsupportedInstructionCount);
            Assert.Equal(0, firstMetadata.Quality.InvalidSsaFunctionCount);
            Assert.Single(firstMetadata.Functions);
            Assert.Single(Directory.GetFiles(stagedFunctions, "*.cpp"));
            var generatedPath = Directory.GetFiles(stagedFunctions, "*.cpp").Single();
            var unchangedTimestamp = new DateTime(2004, 5, 6, 7, 8, 10, DateTimeKind.Utc);
            File.SetLastWriteTimeUtc(generatedPath, unchangedTimestamp);
            // A populated output tree is not an input to recursive discovery.
            // This stale filename used to become a synthetic function boundary
            // and truncate the second translation at entry + 4.
            File.WriteAllText(Path.Combine(stagedFunctions, $"func_{entry + 4:X8}.cpp"), "stale output hint");
            var metadataTimestamp = new DateTime(2004, 5, 6, 7, 8, 12, DateTimeKind.Utc);
            File.SetLastWriteTimeUtc(stagedOutputMetadata, metadataTimestamp);

            var secondExitCode = InvokeCli(
                "translate-recursive",
                $"0x{entry:X8}",
                "--project",
                projectPath,
                "--outdir",
                stagedFunctions,
                "--output-metadata",
                stagedOutputMetadata,
                "--threads",
                "1");

            Assert.Equal(0, secondExitCode);
            Assert.Equal(unchangedTimestamp, File.GetLastWriteTimeUtc(generatedPath));
            Assert.Equal(metadataTimestamp, File.GetLastWriteTimeUtc(stagedOutputMetadata));

            var stalePath = Path.Combine(stagedFunctions, "func_80001004.cpp");
            var unlistedPath = Path.Combine(stagedFunctions, "unlisted.cpp");
            File.WriteAllText(stalePath, "// stale");
            File.WriteAllText(unlistedPath, "// not translator-owned");
            BaseTranslationOutputMetadataFile.WriteIfChangedAtomic(
                stagedOutputMetadata,
                BaseTranslationOutputMetadata.Create(
                    firstMetadata.Functions.Concat([
                        new BaseTranslationFunctionMetadata(
                            "func_80001004.cpp",
                            8,
                            new string('e', 64),
                            0x80001004u,
                            [])
                    ]),
                    TranslationQualityMetadata.Clean));

            var pruneExitCode = InvokeCli(
                "translate-recursive",
                $"0x{entry:X8}",
                "--project",
                projectPath,
                "--outdir",
                stagedFunctions,
                "--output-metadata",
                stagedOutputMetadata,
                "--prune-stale",
                "--threads",
                "1");
            Assert.Equal(0, pruneExitCode);
            Assert.False(File.Exists(stalePath));
            Assert.True(File.Exists(unlistedPath));
        }
        finally
        {
            if (Directory.Exists(root))
            {
                Directory.Delete(root, recursive: true);
            }
        }
    }

    private static string WriteProject(string root, uint entry)
    {
        var path = Path.Combine(root, "recomp.yml");
        var dol = Path.Combine(root, "Assets", "main.dol");
        File.WriteAllLines(Path.Combine(root, "MAP.txt"), [$"{entry:X8} entry", .. GuestSaveRestoreThunkTestDefaults.MapLines]);
        File.WriteAllText(path, $"""
            game_id: TESP01
            dol_sha256: {ChecksumUtilities.Sha256HexOfFile(dol)}
            """);
        return path;
    }

    private static (int ExitCode, string Output, string Error) InvokeCliProcess(string workingDirectory, params string[] args)
    {
        var startInfo = new ProcessStartInfo("dotnet")
        {
            WorkingDirectory = workingDirectory,
            RedirectStandardOutput = true,
            RedirectStandardError = true,
            ArgumentList = { typeof(TranslationProjectConfig).Assembly.Location }
        };
        foreach (var arg in args) startInfo.ArgumentList.Add(arg);

        using var process = Process.Start(startInfo)!;
        var output = process.StandardOutput.ReadToEndAsync();
        var error = process.StandardError.ReadToEndAsync();
        if (!process.WaitForExit(30_000))
        {
            process.Kill(entireProcessTree: true);
            process.WaitForExit();
            throw new TimeoutException("Translator subprocess timed out.");
        }
        return (process.ExitCode, output.GetAwaiter().GetResult(), error.GetAwaiter().GetResult());
    }

    private static int InvokeCli(params string[] args)
    {
        var entryPoint = typeof(TranslationProjectConfig).Assembly.EntryPoint;
        Assert.NotNull(entryPoint);
        var result = entryPoint!.Invoke(null, new object?[] { args });
        return result switch
        {
            int exitCode => exitCode,
            Task<int> intTask => intTask.GetAwaiter().GetResult(),
            Task task => CompleteTask(task),
            null => 0,
            _ => throw new InvalidOperationException($"Unexpected CLI entry point result type: {result.GetType().FullName}")
        };
    }

    private static int CompleteTask(Task task)
    {
        task.GetAwaiter().GetResult();
        return 0;
    }
}
