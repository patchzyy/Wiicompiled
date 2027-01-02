using System.Diagnostics;
using System.Security.Cryptography;
using System.Text.RegularExpressions;
using WiiCompiled.Setup.Common;

namespace WiiCompiled.Setup.Linux;

/// <param name="Folder">Has DATA and copies of its main.dol and StaticR.rel.</param>
/// <param name="IsNew">It is still next to the installed one.</param>
internal sealed record ExtractedDisc(ProjectManifest Release, string Folder, bool IsNew) : IDisposable
{
    public string Data => Path.Combine(Folder, "DATA");

    public void Dispose()
    {
        if (IsNew) DiscTool.TryDeleteStage(Folder);
    }
}

/// <summary>
/// Validates and extracts the user's own Mario Kart Wii disc via `nodtool` (see
/// WiiCompiled.Setup.Common/NodToolProvider.cs) - a prebuilt, MIT/Apache-2.0-licensed CLI from
/// encounter/nod, replacing the earlier dependency on a system-installed `dolphin-tool`
/// (GPL-2.0-or-later, and not reliably packaged standalone by every distro).
/// </summary>
internal static class DiscTool
{
    /// <summary>
    /// Validates and extracts the disc next to the installed one, which stays until the games for the new
    /// one are ready. Dispose the result to remove what was not published.
    /// </summary>
    public static async Task<ExtractedDisc> ValidateAndExtractAsync(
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
            return new ExtractedDisc(manifest, assetsDirectory, IsNew: false);
        }
        // a link or a folder of somebody else can't be replaced, which is better known before the extraction
        for (var i = 0; i < PublishedNames.Length; i++) HasValidEntry(Path.Combine(assetsDirectory, PublishedNames[i]), i);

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
            // Worded like the Windows setup, which Wheel Wizard recognizes as an unsupported image.
            var mismatches = new List<string>();
            if (!string.Equals(dolSha, manifest.DolSha256, StringComparison.Ordinal))
                mismatches.Add($"main.dol has SHA-256 {dolSha} (expected {manifest.DolSha256})");
            if (!string.Equals(relSha, manifest.RelSha256, StringComparison.Ordinal))
                mismatches.Add($"StaticR.rel has SHA-256 {relSha} (expected {manifest.RelSha256})");
            if (mismatches.Count > 0)
            {
                throw new InvalidOperationException(
                    $"The disc is {manifest.GameId} but its game data does not match the supported clean revision: " +
                    string.Join("; ", mismatches) + ". " +
                    "Patched or otherwise modified game code cannot be installed safely.");
            }

            File.Copy(dolPath, Path.Combine(staging, "main.dol"));
            File.Copy(relPath, Path.Combine(staging, "StaticR.rel"));
            File.WriteAllText(Path.Combine(staging, ExtractionMarker), ExtractionRecord(dolSha, dataDir));
            cancellationToken.ThrowIfCancellationRequested();
            reporter.Progress(InstallStages.ExtractDisc, "Disc validated and extracted", 6);
            return new ExtractedDisc(manifest, staging, IsNew: true);
        }
        catch
        {
            TryDeleteStage(staging);
            throw;
        }
    }

    /// <summary>What puts a new extraction in the place of the installed one.</summary>
    /// <param name="keep">Whether the installed games are kept too. They need their own release of the disc.</param>
    public static IEnumerable<Replacement> Replace(string assetsDirectory, ExtractedDisc disc, bool keep)
    {
        if (!disc.IsNew) return [];
        // a second copy of the same release would only cost space, and a disc with missing files is no way back
        var (dol, dataDol) = (Path.Combine(assetsDirectory, "main.dol"), Path.Combine(assetsDirectory, "DATA", "sys", "main.dol"));
        var keepDisc = keep && File.Exists(dol) && File.Exists(dataDol) && File.Exists(Path.Combine(assetsDirectory, "StaticR.rel")) &&
                       Sha256Of(dol) is var installed && installed != disc.Release.DolSha256 && Sha256Of(dataDol) == installed;
        return PublishedNames.Select(name =>
            new Replacement(Path.Combine(assetsDirectory, name), Path.Combine(disc.Folder, name), keepDisc));
    }

    /// <summary>The release already extracted into Assets, chosen by its main.dol.</summary>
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
        var (exitCode, stdout, stderr) = await RunAsync(nodTool, ["info", isoPath], cancellationToken);
        if (exitCode != 0)
            throw NodToolFailure.Create($"nodtool could not read this disc image (exit {exitCode}):",
                stderr + "\n" + stdout, isoPath, (message, inner) => new InvalidOperationException(message, inner));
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

    internal static string Sha256Of(string path)
    {
        using var stream = File.OpenRead(path);
        return Convert.ToHexString(SHA256.HashData(stream)).ToLowerInvariant();
    }

    private static async Task RunExtractAsync(string nodTool, string isoPath, string outDir, string staging, CancellationToken cancellationToken)
    {
        var (exitCode, stdout, stderr) = await RunAsync(nodTool, ["extract", isoPath, outDir, "-q"], cancellationToken, identity =>
        {
            JsonState.Write(Path.Combine(staging, "owner.json"), new StageOwner
            {
                Parent = ProcessIdentity.Current(), Child = identity, Group = identity.Pid
            });
        });
        if (exitCode != 0)
            throw NodToolFailure.Create($"nodtool extract failed (exit {exitCode}):", stderr + "\n" + stdout, isoPath,
                (message, inner) => new InvalidOperationException(message, inner));
    }

    private static async Task<(int ExitCode, string Stdout, string Stderr)> RunAsync(
        string executable, string[] arguments, CancellationToken cancellationToken,
        Action<ProcessIdentity>? started = null)
    {
        cancellationToken.ThrowIfCancellationRequested();
        executable = ResolveExecutable(executable, Environment.GetEnvironmentVariable("PATH"));

        // Job control gives the gated supervisor its own group on Linux and macOS.
        var supervisor = new System.Diagnostics.ProcessStartInfo("/bin/bash")
        {
            ArgumentList = { "-c", """
                set -m
                /bin/sh -c '
                    read -r ready || exit 1
                    "$@" </dev/null &
                    tool=$!
                    wait "$tool"
                    code=$?
                    exec 1>&- 2>&-
                    read -r release
                    exit "$code"
                ' disc-supervisor "$@" <&0 &
                group=$!
                set +m
                printf '%s\n' "$group"
                exec 1>&- 2>&-
                wait "$group"
                exit $?
                """, "disc-launch", executable },
            RedirectStandardInput = true,
            RedirectStandardOutput = true,
            RedirectStandardError = true,
            UseShellExecute = false,
        };
        foreach (var argument in arguments) supervisor.ArgumentList.Add(argument);
        using var process = System.Diagnostics.Process.Start(supervisor)
            ?? throw new InvalidOperationException($"Failed to start {executable}.");
        var launcher = ProcessIdentity.From(process);
        ProcessIdentity? identity = null;
        using var reads = new CancellationTokenSource();
        var stderr = process.StandardError.ReadToEndAsync(reads.Token);
        Task<string>? stdout = null;
        try
        {
            var group = await process.StandardOutput.ReadLineAsync(cancellationToken);
            if (!int.TryParse(group, out var pid) || pid <= 0)
                throw new IOException("Could not start the disc process supervisor.");
            if (GetProcessGroup(pid) != pid)
                throw new IOException("Could not isolate the disc process group.");
            using (var leader = System.Diagnostics.Process.GetProcessById(pid))
                identity = ProcessIdentity.From(leader);
            started?.Invoke(identity);
            stdout = process.StandardOutput.ReadToEndAsync(reads.Token);
            await process.StandardInput.WriteLineAsync("ready");
            await Task.WhenAll(stdout, stderr).WaitAsync(cancellationToken);
            await process.StandardInput.WriteLineAsync("release");
            process.StandardInput.Close();
            await process.WaitForExitAsync(cancellationToken);
            cancellationToken.ThrowIfCancellationRequested();
            return (process.ExitCode, await stdout, await stderr);
        }
        catch
        {
            // The live supervisor pins the group ID, so it cannot have been reused.
            try
            {
                if (identity is not null && !identity.IsGone()) Kill(-identity.Pid, 9);
                if (!launcher.IsGone()) process.Kill(entireProcessTree: true);
            }
            catch (InvalidOperationException) { }
            catch (System.ComponentModel.Win32Exception) { }
            reads.Cancel();
            try
            {
                await Task.WhenAll(process.WaitForExitAsync(CancellationToken.None), stdout ?? Task.FromResult(""), stderr)
                    .WaitAsync(TimeSpan.FromSeconds(2));
            }
            catch (Exception) { } // A surviving group keeps its stage for recovery.
            if (identity is not null)
                for (var attempt = 0; attempt < 20 && Kill(-identity.Pid, 0) == 0; attempt++)
                    await Task.Delay(25);
            throw;
        }
    }

    [System.Runtime.InteropServices.DllImport("libc", EntryPoint = "kill", SetLastError = true)]
    private static extern int Kill(int pid, int signal);

    internal static string ResolveExecutable(string executable, string? searchPath)
    {
        if (executable.Contains(Path.DirectorySeparatorChar))
        {
            if (Access(executable, 1) != 0)
                throw new System.ComponentModel.Win32Exception(System.Runtime.InteropServices.Marshal.GetLastPInvokeError());
            return executable;
        }
        foreach (var directory in (searchPath ?? "").Split(Path.PathSeparator))
        {
            var candidate = Path.Combine(directory, executable);
            if (File.Exists(candidate) && Access(candidate, 1) == 0) return Path.GetFullPath(candidate);
        }
        throw new FileNotFoundException($"Could not find an executable named '{executable}' on PATH.", executable);
    }

    [System.Runtime.InteropServices.DllImport("libc", EntryPoint = "access", SetLastError = true)]
    private static extern int Access(string path, int mode);

    [System.Runtime.InteropServices.DllImport("libc", EntryPoint = "getpgid", SetLastError = true)]
    private static extern int GetProcessGroup(int pid);

    // earlier setups published the disc on their own, and may have been interrupted
    private const string PublicationDirectory = ".disc-publication";
    private const string RetiredDirectory = ".disc-publication-complete";
    private static readonly string[] PublishedNames = ["DATA", "main.dol", "StaticR.rel", ExtractionMarker];
    private static readonly string[] MacNames = ["DATA", ".data-manifest", "main.dol", "StaticR.rel"];

    // FileShare.None uses the same Unix flock as extract-disc.command.
    private static FileStream LockAssets(string assetsDirectory) =>
        new(Path.Combine(assetsDirectory, ".disc-extraction.lock"), FileMode.OpenOrCreate,
            FileAccess.ReadWrite, FileShare.None);

    public static async Task<FileStream> WaitForAssetsAsync(string assetsDirectory, IInstallReporter reporter,
        CancellationToken token)
    {
        Directory.CreateDirectory(assetsDirectory);
        var waited = Stopwatch.StartNew();
        var reported = false;
        while (true)
        {
            token.ThrowIfCancellationRequested();
            FileStream file;
            try
            {
                file = LockAssets(assetsDirectory);
            }
            catch (IOException ex) when (IsLockContention(ex))
            {
                if (waited.Elapsed >= TimeSpan.FromMinutes(10))
                    throw new IOException("Disc assets are still in use. Close the game or wait for setup to finish, then retry.", ex);
                if (!reported)
                {
                    reporter.Progress(InstallStages.Validate, "Waiting for setup or the game to release the disc assets", 1);
                    reported = true;
                }
                await Task.Delay(500, token);
                continue;
            }
            return RecoverAssets(assetsDirectory, file);
        }
    }

    // Unix flock reports EWOULDBLOCK. Windows reports ERROR_SHARING_VIOLATION.
    private static bool IsLockContention(IOException error) =>
        (error.HResult & 0xffff) == (OperatingSystem.IsWindows() ? 32 : OperatingSystem.IsMacOS() ? 35 : 11);

    public static FileStream OpenAssets(string assetsDirectory)
    {
        Directory.CreateDirectory(assetsDirectory);
        return RecoverAssets(assetsDirectory, LockAssets(assetsDirectory));
    }

    private static FileStream RecoverAssets(string assetsDirectory, FileStream file)
    {
        try
        {
            var retired = Path.Combine(assetsDirectory, RetiredDirectory);
            if (HasValidEntry(retired, 0)) Directory.Delete(retired, recursive: true);
            RecoverMacExtraction(assetsDirectory);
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

    private static void RecoverMacExtraction(string assetsDirectory)
    {
        var stages = new List<string>();
        string? backup = null;
        // These installers predate the shared lock.
        foreach (var entry in Directory.EnumerateFileSystemEntries(assetsDirectory, ".previous-extraction-*")
                     .Concat(Directory.EnumerateFileSystemEntries(assetsDirectory, ".extract-stage-*")))
        {
            var match = Regex.Match(Path.GetFileName(entry),
                @"^\.(?:previous-extraction-(?<pid>[0-9]+)-[0-9]{8}-[0-9]{6}|extract-stage-(?<pid>[0-9]+))\z");
            if (!int.TryParse(match.Groups["pid"].Value, out var pid) || pid <= 0 || !HasValidEntry(entry, 0))
                throw new IOException($"Unrecognized disc extraction backup at {entry}. Move it outside the Assets directory and keep it for manual recovery.");
            if (!LegacyOwnerExited(pid))
                throw new IOException("Another disc extraction may still be running. Wait for it to finish, then retry.");
            CheckMacContents(entry, journal: false);
            if (match.Value.StartsWith(".extract-stage-", StringComparison.Ordinal)) stages.Add(entry);
            else if (backup is null) backup = entry;
            else throw new IOException($"Multiple interrupted disc backups found in {assetsDirectory}. No files were changed.");
        }

        var journal = Path.Combine(assetsDirectory, ".disc-shell-publication");
        var hasJournal = HasValidEntry(journal, 0);
        if ((hasJournal && backup is not null) ||
            ((hasJournal || backup is not null) && HasValidEntry(Path.Combine(assetsDirectory, PublicationDirectory), 0)))
            throw new IOException($"Conflicting disc backups found in {assetsDirectory}. No files were changed.");

        if (hasJournal)
        {
            CheckMacContents(journal, journal: true);
            var originals = Path.Combine(journal, "originals");
            var marker = Path.Combine(journal, "committed");
            var committed = HasValidEntry(marker, 1);
            if (!HasValidEntry(originals, 1) || new FileInfo(originals).Length > MacNames.Length + 1 ||
                (committed && new FileInfo(marker).Length != 0))
                throw new InvalidDataException($"Invalid disc extraction journal: {journal}");
            var bits = File.ReadAllText(originals).TrimEnd('\n');
            if (bits.Length != MacNames.Length || bits.Any(bit => bit is not ('0' or '1')))
                throw new InvalidDataException($"Invalid disc extraction journal: {journal}");
            FinishPublication(assetsDirectory, journal, MacNames, committed, bits.Select(bit => bit == '1').ToArray());
        }
        else if (backup is not null)
        {
            var live = MacNames.Select((name, i) => HasValidEntry(Path.Combine(assetsDirectory, name), i)).ToArray();
            var saved = MacNames.Select((name, i) => HasValidEntry(Path.Combine(backup, name), i)).ToArray();
            var complete = live.All(present => present);
            // Only overlapping entries prove a replacement started. Shell rollback also moves DATA first.
            if (!complete && live.Zip(saved).Any(pair => pair.First && pair.Second))
            {
                // Keep the overlap until all new-only entries are gone, even if cleanup is interrupted.
                foreach (var i in Enumerable.Range(0, MacNames.Length).Where(i => live[i]).OrderBy(i => saved[i]))
                    DeleteEntry(Path.Combine(assetsDirectory, MacNames[i]), i);
                Array.Clear(live);
            }
            else if (!complete && live[0])
            {
                var data = Path.Combine(assetsDirectory, "DATA");
                bool Differs(string path)
                {
                    var original = Path.Combine(backup, Path.GetFileName(path));
                    return File.Exists(original) && File.Exists(path) && Sha256Of(path) != Sha256Of(original);
                }
                if (Differs(Path.Combine(data, "sys", "main.dol")) || Differs(Path.Combine(data, "files", "rel", "StaticR.rel")))
                    throw new IOException($"The extracted game files don't match the backup at {backup}. " +
                        "Setup couldn't determine which files to restore. Both copies were kept.");
            }
            FinishPublication(assetsDirectory, backup, MacNames, complete, live.Zip(saved, (a, b) => a || b).ToArray());
        }
        // Legacy nodtool can outlive its parent. Those stages record no child PID.
        if (stages.Count > 0)
        {
            var writers = Process.GetProcessesByName("nodtool");
            foreach (var writer in writers) writer.Dispose();
            if (writers.Length == 0)
                foreach (var stage in stages) TryDeleteDirectory(stage);
        }
        // Current shell stages and their extracting children hold the same lock as this lease.
        foreach (var stage in Directory.EnumerateDirectories(assetsDirectory, ".shell-extract.*"))
        {
            if (!Regex.IsMatch(Path.GetFileName(stage), @"^\.shell-extract\.[a-zA-Z0-9]{8}\z") ||
                (File.GetAttributes(stage) & FileAttributes.ReparsePoint) != 0) continue;
            if (Directory.EnumerateFileSystemEntries(stage).All(IsMacStageEntry)) TryDeleteDirectory(stage);
        }
    }

    private static bool LegacyOwnerExited(int pid)
    {
        try
        {
            using var process = Process.GetProcessById(pid);
            return process.HasExited;
        }
        catch (ArgumentException) { return true; }
    }

    private static bool IsMacStageEntry(string path)
    {
        if (Path.GetFileName(path) is not ("publication" or "previous")) return IsMacEntry(path, journal: false);
        return MatchesEntryType(File.GetAttributes(path), directory: true) &&
               Directory.EnumerateFileSystemEntries(path).All(entry => IsMacEntry(entry, journal: true));
    }

    private static bool IsMacEntry(string path, bool journal)
    {
        var name = Path.GetFileName(path);
        if (!MacNames.Contains(name) && !(journal && name is "originals" or "committed")) return false;
        return MatchesEntryType(File.GetAttributes(path), directory: name == "DATA");
    }

    private static void CheckMacContents(string directory, bool journal)
    {
        foreach (var path in Directory.EnumerateFileSystemEntries(directory))
        {
            if (!IsMacEntry(path, journal))
                throw new IOException($"Unrecognized file in interrupted disc extraction: {path}. The folder was preserved.");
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
        public int Group { get; set; }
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
                TryDeleteStage(stage);
        }
    }

    internal static void TryDeleteStage(string stage)
    {
        var owner = JsonState.TryRead<StageOwner>(Path.Combine(stage, "owner.json"));
        if (owner?.Child is not null && !owner.Child.IsGone()) return;
        if (owner?.Group > 0 &&
            (Kill(-owner.Group, 0) == 0 || System.Runtime.InteropServices.Marshal.GetLastPInvokeError() != 3)) return;
        TryDeleteDirectory(stage);
    }

    private sealed class Publication
    {
        public Publication() { }
        public bool? Committed { get; set; }
        public bool[] Originals { get; set; } = [];
    }

    private static void RecoverPublication(string assetsDirectory)
    {
        var root = Path.Combine(assetsDirectory, PublicationDirectory);
        var journal = Path.Combine(root, "journal.json");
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
        FinishPublication(assetsDirectory, root, PublishedNames, state.Committed.Value, state.Originals);
    }

    private static void FinishPublication(string assetsDirectory, string root, string[] names, bool committed, bool[] originals)
    {
        // Validate the entire recovery plan before changing any live entry.
        for (var i = 0; i < names.Length; i++)
        {
            var live = Path.Combine(assetsDirectory, names[i]);
            var backup = Path.Combine(root, names[i]);
            var hasLive = HasValidEntry(live, i);
            var hasBackup = HasValidEntry(backup, i);
            if (!originals[i] && hasBackup)
                throw new InvalidDataException($"Unexpected disc extraction backup: {backup}");
            if (committed ? !hasLive : originals[i] && !hasBackup && !hasLive)
                throw new IOException($"The disc publication is incomplete: {live}");
        }
        if (!committed)
        {
            for (var i = names.Length - 1; i >= 0; i--)
            {
                var live = Path.Combine(assetsDirectory, names[i]);
                var backup = Path.Combine(root, names[i]);
                if (i == 0 ? Directory.Exists(backup) : File.Exists(backup))
                {
                    DeleteEntry(live, i);
                    MoveEntry(backup, live, i);
                }
                else if (!originals[i]) DeleteEntry(live, i);
                else if (!(i == 0 ? Directory.Exists(live) : File.Exists(live)))
                    throw new IOException($"The previous disc extraction is missing: {live}");
            }
        }
        // Keep the journal until all backups are removed so cleanup itself is restartable.
        for (var i = 0; i < names.Length; i++)
            DeleteEntry(Path.Combine(root, names[i]), i);
        // Retire the directory atomically so a kill during deletion cannot leave a journal-less transaction.
        var retired = Path.Combine(assetsDirectory, RetiredDirectory);
        Directory.Move(root, retired);
        TryDeleteDirectory(retired);
    }

    private static bool MatchesEntryType(FileAttributes attributes, bool directory) =>
        !attributes.HasFlag(FileAttributes.ReparsePoint) && attributes.HasFlag(FileAttributes.Directory) == directory;

    private static bool HasValidEntry(string path, int index)
    {
        FileAttributes attributes;
        try { attributes = File.GetAttributes(path); }
        catch (FileNotFoundException) { return false; }
        catch (DirectoryNotFoundException) { return false; }
        if (!MatchesEntryType(attributes, directory: index == 0))
            throw new IOException($"Invalid disc publication entry: {path}");
        return true;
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
