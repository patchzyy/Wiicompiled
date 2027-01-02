using WiiCompiled.Builder;
using WiiCompiled.Setup.Common;
using WiiCompiled.Setup.Products;

namespace WiiCompiled.Setup.Windows;

/// <summary>
/// Installs this release, or updates an installation to it. Everything is prepared in scratch space and
/// published as one step at the end, so until then the installed games stay as they were.
/// </summary>
internal sealed class InstallerEngine(IInstallReporter reporter, SetupHost? setupHost = null)
{
    private const long GiB = 1L << 30;
    private readonly SetupHost _host = setupHost ?? new SetupHost();

    public async Task InstallAsync(InstallOptions options, CancellationToken cancellationToken = default)
    {
        var installDirectory = Path.GetFullPath(options.InstallDirectory);
        FileSystemUtilities.EnsureUsableLocation(installDirectory, "The installation folder");

        InputValidation.ValidateExtension(options.GamePath);
        var parent = Directory.GetParent(installDirectory)?.FullName
                     ?? throw new InvalidOperationException("The installation directory has no parent.");
        Directory.CreateDirectory(parent);

        using var operationLock = InstallOperationLock.Acquire(installDirectory, reporter);
        var installation = new Installation(installDirectory);
        installation.EnsureOwnFolder();
        PortableInstallHealing.HealMovedInstall(installation, reporter);
        RunningProductGuard.EnsureProductsNotRunning(installation.Folders);
        // An update must not bring back shortcuts the user removed.
        var firstInstall = !installation.IsPresent;
        var previousState = installation.ReadInstallState();
        using var scratch = Directory.Exists(installDirectory)
            ? InstallScratchSpace.CreateInsideInstall(installDirectory, reporter)
            : InstallScratchSpace.CreateSibling(installDirectory, reporter);
        var staging = scratch.Root;
        FileSystemUtilities.EnsureFreeSpace(installDirectory, 2 * GiB, "Setup");

        // The disc decides which release's inputs everything below expects, so it comes first.
        reporter.Progress(InstallStages.Validate, "Checking the Wii disc image...", 1);
        using var payload = _host.OpenPayload();
        var manifest = payload.ReadManifest();
        var nodTool = payload.ExtractDiscTool(Path.Combine(staging, "disc-tool"));
        var header = await _host.ReadDisc(nodTool, options.GamePath, cancellationToken);
        var release = InputValidation.EnsureCompatibleDisc(header, manifest);
        var retroRoot = options.RetroDirectoryPath is null
            ? null
            : RetroRewindSource.ResolveRetroRewind6(options.RetroDirectoryPath);
        ValidateRetroOptions(retroRoot, options.RetroWfcPayloadMode);

        if (options.Portable)
            reporter.Diagnostic($"Installing as a portable installation under {PortableRoot.Create(parent)}.");
        if (retroRoot is not null && RuntimeConfiguration.GetParseError(installation.ConfigPath) is { } configError)
            throw new InvalidDataException(configError);

        var (sdk, gameData) = await PrepareFilesAsync(installation, payload, nodTool, options.GamePath, release, staging,
            cancellationToken);
        var folders = installation.Folders with { Sdk = sdk, GameData = gameData };
        var retro = retroRoot is null
            ? null
            : await new RetroRewindPreparation(_host.Tools, _host.DownloadPayload, reporter).PrepareAsync(folders, release.GameId,
                retroRoot, options.RetroWfcPayloadMode == RetroWfcPayloadMode.Online, staging, cancellationToken);
        var products = await new ProductUpdater(_host.Tools, reporter).UpdateAsync(new UpdateRequest(folders, staging)
            {
                RetroRewind = retro,
                RetroRewindRecorded = previousState?.RetroRewindInstalled == true
            }, cancellationToken);

        reporter.Progress(InstallStages.Publish, "Publishing the completed installation...", 95);
        var sameGame = previousState?.DolSha256 == release.DolSha256 && previousState.RelSha256 == release.RelSha256;
        var state = DescribeInstall(previousState, installDirectory, manifest, release);
        if (retro is not null) state.RecordRetroRewind(retroRoot!, retro);
        var entries = PrepareReleaseFiles(payload, staging, installDirectory);
        if (!FileSystemUtilities.PathsEqual(sdk, installation.SdkDirectory))
            entries.Add(InstallTransactionEntry.Directory(sdk, installation.SdkDirectory) with
            {
                // an SDK that is replaced by the same one was damaged, and only older releases have none
                Damaged = payload.IsSameSdk(installation.SdkDirectory) ||
                          !File.Exists(Path.Combine(installation.SdkDirectory, Sdk.FileName)) &&
                          !InstalledLayout.HasRetiredToolchain(installDirectory)
            });
        if (!FileSystemUtilities.PathsEqual(gameData, installation.GameDataDirectory))
            entries.Add(InstallTransactionEntry.Directory(Path.GetDirectoryName(gameData)!,
                Path.GetDirectoryName(installation.GameDataDirectory)!) with { Damaged = sameGame });
        // in the same step, so the old games and the toolchain they need never get separated
        if (InstalledLayout.HasRetiredToolchain(installDirectory))
            entries.AddRange(InstalledLayout.Retired.Select(name => Path.Combine(installDirectory, name)).Where(Path.Exists)
                .Select(InstallTransactionEntry.Removal));
        // building takes minutes, and somebody may have used the new folder in the meantime
        installation.EnsureOwnFolder();
        ProductPublisher.Publish(installation, products, state, staging, entries, retroRoot, recordGame: true, reporter,
            cancellationToken);

        Integrate(_host, reporter, installDirectory, state, firstInstall);
        reporter.Progress(InstallStages.Publish, "Installation complete.", 99);
    }

    /// <summary>Gets the SDK and the game side by side: one waits for the processor, the other for the disc image.</summary>
    private async Task<(string Sdk, string GameData)> PrepareFilesAsync(Installation installation, PayloadArchive payload,
        string nodTool, string image, GameRelease release, string staging, CancellationToken cancellationToken)
    {
        var reusesGame = CanReuseGame(installation.GameDataDirectory, release);
        // The disc needs 5, the unpacked SDK 1, and both builds together 4.
        FileSystemUtilities.EnsureFreeSpace(installation.Root, ((reusesGame ? 0 : 5) + 1 + 4 + 1) * GiB, "Setup");

        using var stop = CancellationTokenSource.CreateLinkedTokenSource(cancellationToken);
        var game = reusesGame
            ? Task.FromResult(installation.GameDataDirectory)
            : ExtractGameAsync(nodTool, image, Path.Combine(staging, InstalledLayout.GameAssetsDirectoryName, "DATA"), release, stop.Token);
        try
        {
            var sdk = await PrepareSdkAsync(installation, payload, staging, cancellationToken);
            if (!reusesGame)
                reporter.Progress(InstallStages.ExtractDisc, "Extracting the game disc. This is the longest preparation step...", 6);
            return (sdk, await game);
        }
        catch
        {
            // nodtool must not still be writing when the scratch space is deleted.
            await stop.CancelAsync();
            try { await game; }
            catch (Exception) { /* the failure that got here is the one reported */ }
            throw;
        }
    }

    private async Task<string> PrepareSdkAsync(Installation installation, PayloadArchive payload, string staging,
        CancellationToken cancellationToken)
    {
        reporter.Progress(InstallStages.ExtractToolkit, "Preparing the release's local recompilation toolkit...", 4);
        if (payload.IsSameSdk(installation.SdkDirectory))
        {
            try
            {
                await _host.Tools.CheckAsync(installation.SdkDirectory, cancellationToken);
                reporter.Diagnostic("The installed SDK is this release's and is reused.");
                return installation.SdkDirectory;
            }
            catch (Exception ex) when (ex is not (OperationCanceledException or AppControlBlockedException))
            {
                reporter.Diagnostic($"The installed SDK cannot be reused and is restored: {ex.Message}");
            }
        }

        var sdk = Path.Combine(staging, InstalledLayout.SdkDirectoryName);
        payload.ExtractDirectory(InstalledLayout.SdkDirectoryName, sdk);
        try
        {
            await _host.Tools.CheckAsync(sdk, cancellationToken);
        }
        catch (ToolkitIntegrityException ex)
        {
            // Not an integrity failure for the caller: running this same setup again is no repair.
            throw new InvalidOperationException(
                $"Setup's own files were changed or removed right after they were unpacked. {ex.Message} Security software " +
                "may be doing this; allow the installation folder and run setup again.", ex);
        }
        return sdk;
    }

    private bool CanReuseGame(string dataRoot, GameRelease release)
    {
        // No fst.bin simply means nothing was extracted here before; anything past that gate is an
        // existing extraction that fails reuse, which the log must say before the expensive
        // re-extraction quietly repairs it.
        if (!File.Exists(Path.Combine(dataRoot, "sys", "fst.bin"))) return false;
        try
        {
            ValidateExtractedGame(dataRoot, release);
            return true;
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException or InvalidDataException)
        {
            reporter.Diagnostic(
                "The installed game assets cannot be reused; the disc will be extracted again: " + ex.Message);
            return false;
        }
    }

    private async Task<string> ExtractGameAsync(string nodTool, string image, string dataRoot, GameRelease release,
        CancellationToken cancellationToken)
    {
        await _host.ExtractDisc(nodTool, image, dataRoot, reporter, cancellationToken);
        ValidateExtractedGame(dataRoot, release);
        return dataRoot;
    }

    internal static void ValidateExtractedGame(string dataRoot, GameRelease release)
    {
        var dol = Path.Combine(dataRoot, "sys", "main.dol");
        var rel = Path.Combine(dataRoot, "files", "rel", "StaticR.rel");
        var fst = Path.Combine(dataRoot, "sys", "fst.bin");
        var boot = Path.Combine(dataRoot, "sys", "boot.bin");
        var missing = new[] { dol, rel, fst, boot }.Where(path => !File.Exists(path))
            .Select(path => Path.GetRelativePath(dataRoot, path)).ToList();
        if (missing.Count > 0)
            throw new InvalidDataException(
                "The disc extraction is missing required Mario Kart Wii files: " +
                string.Join(", ", missing) + ".");

        var mismatches = new List<string>();
        var discGameId = Installation.ReadDiscGameId(dataRoot);
        if (!discGameId.Equals(release.GameId, StringComparison.Ordinal))
            mismatches.Add($"sys/boot.bin names {discGameId}");
        foreach (var (name, path, expected) in new[]
                 {
                     ("main.dol", dol, release.DolSha256),
                     ("StaticR.rel", rel, release.RelSha256)
                 })
        {
            var actual = InputValidation.Sha256File(path);
            if (!actual.Equals(expected, StringComparison.OrdinalIgnoreCase))
                mismatches.Add($"{name} is {new FileInfo(path).Length:N0} bytes with SHA-256 {actual} " +
                               $"(expected {expected})");
        }

        if (mismatches.Count > 0)
            throw new InvalidDataException(
                $"The disc is {release.GameId} but its game data does not match the supported clean revision: " +
                string.Join("; ", mismatches) + ". " +
                "Patched or otherwise modified game code cannot be installed safely.");
    }

    private static void ValidateRetroOptions(string? retroRoot, RetroWfcPayloadMode mode)
    {
        if (retroRoot is null && mode != RetroWfcPayloadMode.NotApplicable)
            throw new InvalidOperationException(
                "A Retro-WFC payload option requires the canonical Retro Rewind folder.");
        if (retroRoot is not null && mode == RetroWfcPayloadMode.NotApplicable)
            throw new InvalidOperationException(
                "Download the Retro-WFC payload, or explicitly skip the optional payload.");
    }

    private static InstallState DescribeInstall(InstallState? previous, string installDirectory, PayloadManifest manifest,
        GameRelease release)
    {
        // what is known about Retro Rewind stays when this operation did not touch it
        var state = previous ?? new InstallState();
        state.SchemaVersion = 1;
        state.SetupVersion = ProductInfo.Version;
        state.LeftVersion = null;
        state.ProductVersion = manifest.ProductVersion;
        state.InstallDir = installDirectory;
        state.ToolkitReleaseTag = manifest.ToolkitReleaseTag;
        state.DolSha256 = release.DolSha256;
        state.RelSha256 = release.RelSha256;
        return state;
    }

    private static List<InstallTransactionEntry> PrepareReleaseFiles(PayloadArchive payload, string staging,
        string installDirectory)
    {
        var licenses = Path.Combine(staging, InstalledLayout.LicensesDirectoryName);
        var setup = Path.Combine(staging, ProductInfo.SetupCopyName);
        var manifest = Path.Combine(staging, InstalledLayout.PayloadManifestFileName);
        payload.ExtractDirectory(InstalledLayout.LicensesDirectoryName, licenses);
        payload.ExtractEntry("host/WiiCompiled-Setup.exe", setup);
        payload.ExtractEntry(InstalledLayout.PayloadManifestFileName, manifest);
        return
        [
            InstallTransactionEntry.Directory(licenses, Path.Combine(installDirectory, InstalledLayout.LicensesDirectoryName)),
            InstallTransactionEntry.File(setup, Path.Combine(installDirectory, ProductInfo.SetupCopyName)),
            InstallTransactionEntry.File(manifest, Path.Combine(installDirectory, InstalledLayout.PayloadManifestFileName))
        ];
    }

    internal static void Integrate(SetupHost host, IInstallReporter reporter, string installDirectory, InstallState state,
        bool firstInstall)
    {
        // A portable installation is owned by the folder it lives in, not by this machine. Adding
        // a machine-wide uninstall entry for it would outlive the folder and, worse, would
        // overwrite the entry of a normal installation on the same account.
        var portable = PortableRoot.TryFind(installDirectory) is not null;
        if (portable)
            reporter.Diagnostic(
                "Portable installation: no Windows uninstall entry was registered. Remove the folder, " +
                "or run the copied setup with --uninstall, to uninstall it.");
        try
        {
            host.Integrate(installDirectory, state, portable, firstInstall);
        }
        catch (Exception ex)
        {
            reporter.Diagnostic("The installation succeeded, but Windows shell integration failed: " + ex.Message);
        }
    }
}
