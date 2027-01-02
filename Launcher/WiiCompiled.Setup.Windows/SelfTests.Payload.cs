using System.IO.Compression;
using System.Text.Json;
using WiiCompiled.Setup.Common;
using WiiCompiled.Setup.Products.Tests;

namespace WiiCompiled.Setup.Windows;

/// <summary>Self-tests of the appended payload and of the result protocol.</summary>
internal static partial class SelfTests
{
    private static void RegisterPayloadTests(List<string> failures)
    {
        Test("Parallel extraction of an appended payload", TestParallelAppendedExtraction, failures);
        Test("Release payload verification", TestReleasePayloadVerification, failures);
        Test("Progress JSON stays monotonic", TestProgressJsonMonotonic, failures);
        Test("Failure results carry their code", TestFailureResultCode, failures);
    }

    private static void WithTempDirectory(string name, Action<string> test)
    {
        var directory = Path.Combine(Path.GetTempPath(), $"mkwc-{name}-" + Guid.NewGuid().ToString("N"));
        Directory.CreateDirectory(directory);
        try { test(directory); }
        finally
        {
            if (Directory.Exists(directory)) Directory.Delete(directory, recursive: true);
        }
    }

    private static void TestParallelAppendedExtraction() => WithTempDirectory("parallel", directory =>
    {
        var root = Path.Combine(directory, "payload");
        var expected = new Dictionary<string, byte[]>(StringComparer.Ordinal);
        for (var i = 0; i < 1500; i++)
        {
            var relative = $"Sdk/d{i % 37}/sub{i % 5}/f{i}.bin";
            var content = new byte[i % 7 == 0 ? 0 : 1 + (i * 7919) % 20000];
            new Random(i).NextBytes(content);
            var path = Path.Combine(root, relative.Replace('/', Path.DirectorySeparatorChar));
            Directory.CreateDirectory(Path.GetDirectoryName(path)!);
            File.WriteAllBytes(path, content);
            expected[relative] = content;
        }
        var zip = Path.Combine(directory, "payload.zip");
        ZipFile.CreateFromDirectory(root, zip);

        var host = Path.Combine(directory, "setup.exe");
        using (var output = File.Create(host))
        {
            output.Write(new byte[4097]);
            var offset = output.Position;
            using (var input = File.OpenRead(zip)) input.CopyTo(output);
            var length = output.Position - offset;
            using var writer = new BinaryWriter(output);
            writer.Write("MKWCPAY1"u8);
            writer.Write(offset);
            writer.Write(length);
        }

        using var payload = PayloadArchive.OpenAppended(host);
        var extracted = new Dictionary<string, PayloadFileIdentity>(StringComparer.Ordinal);
        var destination = Path.Combine(directory, "out");
        // Two workers whatever the processor count, so a one-core machine tests the same path.
        payload.ExtractDirectory("Sdk", destination, extracted, workerCount: 2);
        if (payload.WorkerArchivesOpened == 0)
            throw new Exception("The extraction ran without opening a worker archive.");
        if (extracted.Count != expected.Count)
            throw new Exception($"Extracted {extracted.Count} identities instead of {expected.Count}.");
        foreach (var (relative, content) in expected)
        {
            var path = Path.Combine(destination, relative["Sdk/".Length..].Replace('/', Path.DirectorySeparatorChar));
            if (!File.ReadAllBytes(path).AsSpan().SequenceEqual(content))
                throw new Exception($"{relative} was extracted with the wrong bytes.");
            var identity = extracted[relative];
            var hash = Convert.ToHexString(System.Security.Cryptography.SHA256.HashData(content)).ToLowerInvariant();
            if (identity.Size != content.Length || identity.Sha256 != hash)
                throw new Exception($"{relative} was recorded with the wrong identity.");
            if (File.GetLastWriteTimeUtc(path) != new DateTime(2000, 1, 1, 0, 0, 0, DateTimeKind.Utc))
                throw new Exception($"{relative} kept the extraction time instead of the payload timestamp.");
        }

        // A worker's failure reaches the caller as itself, not wrapped by the parallel loop.
        var blocked = Path.Combine(directory, "blocked");
        Directory.CreateDirectory(Path.Combine(blocked, "d1", "sub0", "f1000.bin"));
        try
        {
            payload.ExtractDirectory("Sdk", blocked, workerCount: 2);
            throw new Exception("Extraction over a directory that blocks one file succeeded.");
        }
        catch (AggregateException)
        {
            throw new Exception("A parallel extraction failure was reported wrapped in an AggregateException.");
        }
        catch (UnauthorizedAccessException) { }
        catch (IOException) { }
    });

    /// <summary>
    /// The release-build check accepts a payload whose SDK matches its description, and rejects one
    /// that gained, lost or changed a file afterwards.
    /// </summary>
    private static void TestReleasePayloadVerification() => WithTempDirectory("verify", directory =>
    {
        var root = Path.Combine(directory, "payload");
        void Verify(string name, bool valid)
        {
            var zip = Path.Combine(directory, name + ".zip");
            ZipFile.CreateFromDirectory(root, zip);
            using var payload = PayloadArchive.OpenZip(zip);
            try
            {
                payload.VerifySdk();
                if (!valid) throw new Exception($"A payload with a {name} file was accepted.");
            }
            catch (InvalidDataException) when (!valid) { }
        }

        FakeSdk.WriteSdk(Path.Combine(root, "Sdk"));
        Verify("valid", valid: true);
        var extra = FakeSdk.Write(Path.Combine(root, "Sdk", "lib", "extra.a"), "extra");
        Verify("foreign", valid: false);
        File.Delete(extra);
        var tool = Path.Combine(root, "Sdk", "tools", "fastgen.exe");
        File.AppendAllText(tool, "changed");
        Verify("changed", valid: false);
        File.Delete(tool);
        Verify("missing", valid: false);
    });

    /// <summary>
    /// Wheel Wizard renders the NDJSON stream as a progress bar: steps a release skips must never make
    /// it walk backwards, and stage identifiers are passed through unchanged.
    /// </summary>
    private static void TestProgressJsonMonotonic()
    {
        var original = Console.Out;
        var captured = new StringWriter();
        Console.SetOut(captured);
        try
        {
            var reporter = new NdjsonInstallReporter("1.0.0");
            reporter.Progress(InstallStages.Validate, "a", 1);
            reporter.Progress(InstallStages.ExtractToolkit, "b", 4);
            reporter.Progress(InstallStages.PrepareRetro, "c", 3);
            reporter.Progress(InstallStages.Publish, "d", 10);
            reporter.Progress(InstallStages.BuildBase, "e", 5);
            reporter.Progress(InstallStages.Publish, "f", 99);
            reporter.Success("C:\\install");
        }
        finally
        {
            Console.SetOut(original);
        }

        var lines = captured.ToString().Split('\n', StringSplitOptions.RemoveEmptyEntries);
        var progress = lines.Select(line => JsonDocument.Parse(line).RootElement)
            .Where(element => element.GetProperty("type").GetString() == "progress").ToList();
        var percents = progress.Select(element => element.GetProperty("percent").GetInt32()).ToList();
        var stages = progress.Select(element => element.GetProperty("stage").GetString()).ToList();
        if (!percents.SequenceEqual([1, 4, 4, 10, 10, 99]))
            throw new Exception("Progress percentages were not clamped monotonic: " + string.Join(",", percents));
        if (!stages.SequenceEqual([
                InstallStages.Validate, InstallStages.ExtractToolkit, InstallStages.PrepareRetro,
                InstallStages.Publish, InstallStages.BuildBase, InstallStages.Publish
            ]))
            throw new Exception("Progress stage identifiers were not passed through unchanged.");
        if (JsonDocument.Parse(lines[^1]).RootElement.GetProperty("type").GetString() != "result")
            throw new Exception("The result line is not the last line.");
    }

    /// <summary>
    /// Wheel Wizard re-applies the release setup only on the toolkit-integrity code, so a repair that
    /// fails that way must say so, and every other failure keeps the plain shape older frontends read.
    /// </summary>
    private static void TestFailureResultCode()
    {
        static JsonElement Result(Action<NdjsonInstallReporter> fail, Action<string>? log = null)
        {
            var original = Console.Out;
            var captured = new StringWriter();
            Console.SetOut(captured);
            try
            {
                fail(new NdjsonInstallReporter("1.0.0", log));
            }
            finally
            {
                Console.SetOut(original);
            }
            return JsonDocument.Parse(captured.ToString().Trim()).RootElement;
        }

        var coded = Result(reporter => reporter.Failure("modified", InstallFailureCodes.For(new ToolkitIntegrityException("modified"))));
        if (coded.GetProperty("success").GetBoolean() ||
            !coded.TryGetProperty("code", out var code) || code.GetString() != "toolkit-integrity")
            throw new Exception("A toolkit-integrity failure did not report its code.");

        var full = Result(reporter =>
        {
            reporter.Diagnostic("extracting");
            reporter.Failure("full", InstallFailureCodes.DiskFull);
        }, _ => throw new IOException("log volume full"));
        if (full.GetProperty("code").GetString() != InstallFailureCodes.DiskFull)
            throw new Exception("A failed log write lost the disk-full result.");
        var plain = Result(reporter => reporter.Failure("other"));
        if (plain.TryGetProperty("code", out _) || plain.GetProperty("error").GetString() != "other")
            throw new Exception("A failure without a code changed the result shape.");
        if (InstallFailureCodes.For(new InvalidDataException("other")) is not null)
            throw new Exception("Another exception was classified as a toolkit-integrity failure.");
    }
}
