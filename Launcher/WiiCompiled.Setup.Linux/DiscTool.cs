using System.Security.Cryptography;
using WiiCompiled.Setup.Common;

namespace WiiCompiled.Setup.Linux;

/// <summary>
/// Validates and extracts the user's own Mario Kart Wii disc via `nodtool` (see
/// WiiCompiled.Setup.Common/NodToolProvider.cs) - a prebuilt, MIT/Apache-2.0-licensed CLI from
/// encounter/nod, replacing the earlier dependency on a system-installed `dolphin-tool`
/// (GPL-2.0-or-later, and not reliably packaged standalone by every distro).
/// </summary>
internal static class DiscTool
{
    /// <summary>Validates and extracts the disc, returning the supported release it is.</summary>
    public static async Task<ProjectManifest> ValidateAndExtractAsync(
        string isoPath, IReadOnlyList<ProjectManifest> releases, string assetsDirectory, string workspace,
        string? nodToolBin, IInstallReporter reporter, CancellationToken cancellationToken)
    {
        cancellationToken.ThrowIfCancellationRequested();
        var nodTool = nodToolBin ?? await NodToolProvider.ResolveAsync(workspace, cancellationToken);

        // `nodtool info` only decodes the disc/partition headers (milliseconds); `nodtool extract`
        // copies the whole data partition to disk (tens of seconds for a custom-track-heavy MKWii
        // ISO). The game ID picks the release, so a wrong disc fails fast and an existing
        // extraction is only reused for the same release.
        reporter.Progress(InstallStages.ExtractDisc, "Reading the disc header", 2);
        var info = NodToolInfoParser.Parse(await RunInfoAsync(nodTool, isoPath, cancellationToken));
        var manifest = releases.FirstOrDefault(release =>
                           string.Equals(info.GameId, release.GameId, StringComparison.Ordinal))
                       ?? throw new InvalidOperationException(
                           $"This disc is '{info.GameId}', which is not a supported Mario Kart Wii release " +
                           $"({ProjectManifest.Describe(releases)}). " +
                           "Only your own legally-owned copy of a supported game/region can be used.");

        if (IsAlreadyExtracted(manifest, assetsDirectory))
        {
            cancellationToken.ThrowIfCancellationRequested();
            reporter.Progress(InstallStages.ExtractDisc, "Reusing the verified extracted disc", 6);
            return manifest;
        }

        reporter.Progress(InstallStages.ExtractDisc, "Extracting the disc image", 4);
        var staging = Path.Combine(assetsDirectory, ".disc-stage-" + Guid.NewGuid().ToString("N"));
        Directory.CreateDirectory(staging);
        try
        {
            JsonState.Write(Path.Combine(staging, "owner.json"), new StageOwner { Parent = ProcessIdentity.Current() });
            var dataDir = Path.Combine(staging, "DATA");
            await RunExtractAsync(nodTool, isoPath, dataDir, staging, cancellationToken);

            var dolPath = Path.Combine(dataDir, "sys", "main.dol");
            var relPath = Path.Combine(dataDir, "files", "rel", "StaticR.rel");
            if (!File.Exists(dolPath)) throw new FileNotFoundException("nodtool did not produce main.dol", dolPath);
            if (!File.Exists(relPath)) throw new FileNotFoundException("nodtool did not produce StaticR.rel", relPath);

            var dolSha = Sha256Of(dolPath);
            var relSha = Sha256Of(relPath);
            if (!string.Equals(dolSha, manifest.DolSha256, StringComparison.Ordinal))
            {
                throw new InvalidOperationException(
                    $"main.dol sha256 mismatch: expected {manifest.DolSha256}, got {dolSha}. " +
                    "This disc revision does not match what this project's manifest is pinned to.");
            }
            if (!string.Equals(relSha, manifest.RelSha256, StringComparison.Ordinal))
            {
                throw new InvalidOperationException(
                    $"StaticR.rel sha256 mismatch: expected {manifest.RelSha256}, got {relSha}. " +
                    "This disc revision does not match what this project's manifest is pinned to.");
            }

            File.Copy(dolPath, Path.Combine(staging, "main.dol"));
            File.Copy(relPath, Path.Combine(staging, "StaticR.rel"));
            File.WriteAllText(Path.Combine(staging, ExtractionMarker), ExtractionRecord(dolSha, dataDir));
            cancellationToken.ThrowIfCancellationRequested();
            Publish(staging, assetsDirectory);
            reporter.Progress(InstallStages.ExtractDisc, "Disc validated and extracted", 6);
            return manifest;
        }
        finally
        {
            TryDeleteDirectory(staging);
        }
    }

    /// <summary>The release already extracted into Assets, chosen by its main.dol like local-build.sh.</summary>
    public static ProjectManifest SelectExtracted(IReadOnlyList<ProjectManifest> releases, string assetsDirectory)
    {
        if (!File.Exists(Path.Combine(assetsDirectory, "main.dol")) || !File.Exists(Path.Combine(assetsDirectory, "StaticR.rel")))
            throw new FileNotFoundException("No --game image was given and extracted game files are missing. Pass --game <path-to-iso> to extract them.");
        var dolSha = Sha256Of(Path.Combine(assetsDirectory, "main.dol"));
        var manifest = releases.FirstOrDefault(release => string.Equals(dolSha, release.DolSha256, StringComparison.Ordinal))
                       ?? throw new InvalidOperationException(
                           $"Assets/main.dol (sha256 {dolSha}) is not a supported clean Mario Kart Wii release " +
                           $"({ProjectManifest.Describe(releases)}).");
        var relSha = Sha256Of(Path.Combine(assetsDirectory, "StaticR.rel"));
        if (!string.Equals(relSha, manifest.RelSha256, StringComparison.Ordinal))
            throw new InvalidOperationException(
                $"Assets/StaticR.rel does not match the clean {manifest.GameId} release of Assets/main.dol.");
        return manifest;
    }

    private static async Task<string> RunInfoAsync(string nodTool, string isoPath, CancellationToken cancellationToken)
    {
        var startInfo = new System.Diagnostics.ProcessStartInfo(nodTool)
        {
            ArgumentList = { "info", isoPath },
            RedirectStandardOutput = true,
            RedirectStandardError = true,
            UseShellExecute = false,
        };
        var (exitCode, stdout, stderr) = await RunAsync(startInfo, cancellationToken);
        if (exitCode != 0)
            throw new InvalidOperationException(
                $"nodtool could not read this disc image (exit {exitCode}): {stderr}{stdout}".Trim());
        return stdout;
    }

    private const string ExtractionMarker = ".disc-extracted";

    // Each release has one accepted revision, so a completed, verified extraction is identical to a fresh one.
    private static bool IsAlreadyExtracted(ProjectManifest manifest, string assetsDirectory)
    {
        var marker = Path.Combine(assetsDirectory, ExtractionMarker);
        var dol = Path.Combine(assetsDirectory, "main.dol");
        var rel = Path.Combine(assetsDirectory, "StaticR.rel");
        var dataDir = Path.Combine(assetsDirectory, "DATA");
        var dataDol = Path.Combine(dataDir, "sys", "main.dol");
        var dataRel = Path.Combine(dataDir, "files", "rel", "StaticR.rel");
        if (!File.Exists(dataDol) || !File.Exists(dataRel) || !File.Exists(marker) || !File.Exists(dol) || !File.Exists(rel) ||
            !Directory.Exists(Path.Combine(dataDir, "files")))
            return false;
        return string.Equals(File.ReadAllText(marker), ExtractionRecord(manifest.DolSha256, dataDir),
                   StringComparison.Ordinal) &&
               string.Equals(Sha256Of(dol), manifest.DolSha256, StringComparison.Ordinal) &&
               string.Equals(Sha256Of(rel), manifest.RelSha256, StringComparison.Ordinal) &&
               string.Equals(Sha256Of(dataDol), manifest.DolSha256, StringComparison.Ordinal) &&
               string.Equals(Sha256Of(dataRel), manifest.RelSha256, StringComparison.Ordinal);
    }

    // The DOL hash plus every extracted file's path and size, so a later deletion or truncation inside
    // DATA forces a fresh extraction.
    private static string ExtractionRecord(string dolSha, string dataDir)
    {
        var record = new System.Text.StringBuilder(dolSha).Append('\n');
        foreach (var path in Directory.EnumerateFiles(dataDir, "*", SearchOption.AllDirectories)
                     .Select(path => Path.GetRelativePath(dataDir, path).Replace('\\', '/'))
                     .Order(StringComparer.Ordinal))
            record.Append(new FileInfo(Path.Combine(dataDir, path)).Length).Append(' ').Append(path).Append('\n');
        return record.ToString();
    }

    private static string Sha256Of(string path)
    {
        using var stream = File.OpenRead(path);
        return Convert.ToHexString(SHA256.HashData(stream)).ToLowerInvariant();
    }

    private static async Task RunExtractAsync(string nodTool, string isoPath, string outDir, string staging, CancellationToken cancellationToken)
    {
        var startInfo = new System.Diagnostics.ProcessStartInfo("/bin/sh")
        {
            ArgumentList = { "-c", "read -r ready || exit 1; exec \"$@\"", "disc-extract", nodTool, "extract", isoPath, outDir, "-q" },
            RedirectStandardInput = true,
            RedirectStandardOutput = true,
            RedirectStandardError = true,
            UseShellExecute = false,
        };

        var (exitCode, stdout, stderr) = await RunAsync(startInfo, cancellationToken, process =>
        {
            JsonState.Write(Path.Combine(staging, "owner.json"), new StageOwner
            {
                Parent = ProcessIdentity.Current(), Child = ProcessIdentity.From(process)
            });
            process.StandardInput.WriteLine("ready");
            process.StandardInput.Close();
        });
        if (exitCode != 0)
            throw new InvalidOperationException(
                $"nodtool extract {isoPath} failed (exit {exitCode}): {stderr}{stdout}");
    }

    private static async Task<(int ExitCode, string Stdout, string Stderr)> RunAsync(
        System.Diagnostics.ProcessStartInfo startInfo, CancellationToken cancellationToken,
        Action<System.Diagnostics.Process>? started = null)
    {
        cancellationToken.ThrowIfCancellationRequested();
        using var process = System.Diagnostics.Process.Start(startInfo)
            ?? throw new InvalidOperationException($"Failed to start {startInfo.FileName}.");
        var stdout = process.StandardOutput.ReadToEndAsync();
        var stderr = process.StandardError.ReadToEndAsync();
        try
        {
            started?.Invoke(process);
            await process.WaitForExitAsync(cancellationToken);
            await Task.WhenAll(stdout, stderr).WaitAsync(cancellationToken);
            cancellationToken.ThrowIfCancellationRequested();
            return (process.ExitCode, await stdout, await stderr);
        }
        catch
        {
            try { process.Kill(entireProcessTree: true); }
            catch (InvalidOperationException) { } // Already exited.
            await process.WaitForExitAsync(CancellationToken.None);
            await Task.WhenAll(stdout, stderr);
            throw;
        }
    }

    private const string PublicationDirectory = ".disc-publication";
    private static readonly string[] PublishedNames = ["DATA", "main.dol", "StaticR.rel", ExtractionMarker];

    // FileShare.None uses the same Unix flock as extract-disc.command.
    public static FileStream OpenAssets(string assetsDirectory)
    {
        Directory.CreateDirectory(assetsDirectory);
        var file = new FileStream(Path.Combine(assetsDirectory, ".disc-extraction.lock"), FileMode.OpenOrCreate,
            FileAccess.ReadWrite, FileShare.None);
        try
        {
            if (Directory.Exists(Path.Combine(assetsDirectory, ".disc-shell-publication")) ||
                Directory.EnumerateDirectories(assetsDirectory, ".previous-extraction-*").Any() ||
                Directory.EnumerateDirectories(assetsDirectory, ".extract-stage-*").Any())
                throw new IOException("An interrupted Mac disc extraction exists. Run the standalone setup to recover it first.");
            RecoverPublication(assetsDirectory);
            ReclaimStages(assetsDirectory);
            return file;
        }
        catch
        {
            file.Dispose();
            throw;
        }
    }

    private sealed class ProcessIdentity
    {
        public ProcessIdentity() { }
        public int Pid { get; set; }
        public long Started { get; set; }
        public static ProcessIdentity Current()
        {
            using var process = System.Diagnostics.Process.GetCurrentProcess();
            return From(process);
        }
        public static ProcessIdentity From(System.Diagnostics.Process process) =>
            new() { Pid = process.Id, Started = process.StartTime.ToUniversalTime().Ticks };
        public bool IsGone()
        {
            if (Pid <= 0 || Started <= 0) return false;
            try
            {
                using var process = System.Diagnostics.Process.GetProcessById(Pid);
                return process.HasExited || process.StartTime.ToUniversalTime().Ticks != Started;
            }
            catch (ArgumentException) { return true; }
            catch (System.ComponentModel.Win32Exception) { return false; }
            catch (InvalidOperationException) { return false; }
        }
    }

    private sealed class StageOwner
    {
        public StageOwner() { }
        public ProcessIdentity? Parent { get; set; }
        public ProcessIdentity? Child { get; set; }
    }

    private static void ReclaimStages(string assetsDirectory)
    {
        foreach (var stage in Directory.EnumerateDirectories(assetsDirectory, ".disc-stage-*"))
        {
            if (!Guid.TryParseExact(Path.GetFileName(stage)[12..], "N", out _) ||
                (File.GetAttributes(stage) & FileAttributes.ReparsePoint) != 0) continue;
            var ownerPath = Path.Combine(stage, "owner.json");
            if (!File.Exists(ownerPath) || (File.GetAttributes(ownerPath) & FileAttributes.ReparsePoint) != 0) continue;
            var owner = JsonState.TryRead<StageOwner>(ownerPath);
            if (owner?.Parent?.IsGone() == true && (owner.Child is null || owner.Child.IsGone()))
                TryDeleteDirectory(stage);
        }
    }

    private sealed class Publication
    {
        public Publication() { }
        public bool? Committed { get; set; }
        public bool[] Originals { get; set; } = [];
    }

    private static void Publish(string staging, string assetsDirectory)
    {
        var root = Path.Combine(assetsDirectory, PublicationDirectory);
        var journal = Path.Combine(root, "journal.json");
        var state = new Publication
        {
            Committed = false,
            Originals = PublishedNames.Select((name, i) =>
            {
                var path = Path.Combine(assetsDirectory, name);
                if (i == 0 ? File.Exists(path) : Directory.Exists(path))
                    throw new IOException($"The extraction destination has the wrong type: {path}");
                return i == 0 ? Directory.Exists(path) : File.Exists(path);
            }).ToArray()
        };
        var prepared = Path.Combine(staging, "publication");
        JsonState.Write(Path.Combine(prepared, "journal.json"), state);
        Directory.Move(prepared, root);
        try
        {
            for (var i = 0; i < PublishedNames.Length; i++)
            {
                var live = Path.Combine(assetsDirectory, PublishedNames[i]);
                if (state.Originals[i]) MoveEntry(live, Path.Combine(root, PublishedNames[i]), i);
                MoveEntry(Path.Combine(staging, PublishedNames[i]), live, i);
            }
            state.Committed = true;
            JsonState.Write(journal, state);
        }
        catch (Exception failure)
        {
            try { RecoverPublication(assetsDirectory); }
            catch (Exception recoveryFailure)
            {
                throw new AggregateException("Disc publication failed; recovery was retained for retry.",
                    failure, recoveryFailure);
            }
            throw;
        }
        // A committed journal is authoritative even when backup cleanup must wait for a retry.
        try { RecoverPublication(assetsDirectory); }
        catch (IOException) { }
        catch (UnauthorizedAccessException) { }
    }

    private static void RecoverPublication(string assetsDirectory)
    {
        var root = Path.Combine(assetsDirectory, PublicationDirectory);
        var journal = Path.Combine(root, "journal.json");
        var completed = Path.Combine(assetsDirectory, ".disc-publication-complete");
        if (Directory.Exists(completed))
            Directory.Delete(completed, recursive: true);
        if (!Directory.Exists(root) && !File.Exists(root)) return;
        if (!Directory.Exists(root) || (File.GetAttributes(root) & FileAttributes.ReparsePoint) != 0)
            throw new IOException($"Invalid disc publication directory: {root}");
        Publication? state = null;
        try
        {
            using var document = System.Text.Json.JsonDocument.Parse(File.ReadAllText(journal));
            var fields = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
            if (document.RootElement.ValueKind == System.Text.Json.JsonValueKind.Object &&
                document.RootElement.EnumerateObject().All(property => fields.Add(property.Name)))
                state = System.Text.Json.JsonSerializer.Deserialize<Publication>(document.RootElement);
        }
        catch (System.Text.Json.JsonException) { state = null; }
        catch (FileNotFoundException) { state = null; }
        if (state?.Committed is null || state.Originals is not { Length: 4 })
            throw new InvalidDataException($"The disc extraction journal is unreadable: {journal}");
        // Validate the entire recovery plan before changing any live entry.
        for (var i = 0; i < PublishedNames.Length; i++)
        {
            var live = Path.Combine(assetsDirectory, PublishedNames[i]);
            var backup = Path.Combine(root, PublishedNames[i]);
            foreach (var path in new[] { live, backup })
                if ((File.Exists(path) || Directory.Exists(path)) &&
                    ((File.GetAttributes(path) & FileAttributes.ReparsePoint) != 0 ||
                     (i == 0 ? File.Exists(path) : Directory.Exists(path))))
                    throw new IOException($"Invalid disc publication entry: {path}");
            if (!state.Originals[i] && (Directory.Exists(backup) || File.Exists(backup)))
                throw new InvalidDataException($"Unexpected disc extraction backup: {backup}");
            if (state.Committed == true ? !(i == 0 ? Directory.Exists(live) : File.Exists(live)) :
                state.Originals[i] && !(i == 0 ? Directory.Exists(backup) || Directory.Exists(live) : File.Exists(backup) || File.Exists(live)))
                throw new IOException($"The disc publication is incomplete: {live}");
        }
        if (state.Committed == false)
        {
            for (var i = PublishedNames.Length - 1; i >= 0; i--)
            {
                var live = Path.Combine(assetsDirectory, PublishedNames[i]);
                var backup = Path.Combine(root, PublishedNames[i]);
                if (i == 0 ? Directory.Exists(backup) : File.Exists(backup))
                {
                    DeleteEntry(live, i);
                    MoveEntry(backup, live, i);
                }
                else if (!state.Originals[i]) DeleteEntry(live, i);
                else if (!(i == 0 ? Directory.Exists(live) : File.Exists(live)))
                    throw new IOException($"The previous disc extraction is missing: {live}");
            }
        }
        // Keep the journal until all backups are removed so cleanup itself is restartable.
        for (var i = 0; i < PublishedNames.Length; i++)
            DeleteEntry(Path.Combine(root, PublishedNames[i]), i);
        // Retire the directory atomically so a kill during deletion cannot leave a journal-less transaction.
        var retired = Path.Combine(assetsDirectory, ".disc-publication-complete");
        Directory.Move(root, retired);
        TryDeleteDirectory(retired);
    }

    private static void MoveEntry(string source, string destination, int index)
    {
        if (index == 0) Directory.Move(source, destination);
        else File.Move(source, destination);
    }

    private static void DeleteEntry(string path, int index)
    {
        if (index == 0) { if (Directory.Exists(path)) Directory.Delete(path, recursive: true); }
        else File.Delete(path);
    }

    private static void TryDeleteDirectory(string path)
    {
        try { Directory.Delete(path, recursive: true); }
        catch (IOException) { }
        catch (UnauthorizedAccessException) { }
    }
}
