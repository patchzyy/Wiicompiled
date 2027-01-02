using WiiCompiled.Builder;
using WiiCompiled.Setup.Common;
using WiiCompiled.Setup.Products;

namespace WiiCompiled.Setup.Windows;

/// <summary>
/// Goes back to the <see cref="PreviousBuild"/>, and keeps the replaced one in its place. Everything is copied and
/// checked before anything changes, and the player's Retro Rewind folder is only read. When its code is newer, the
/// previous game runs with the code files it was built from. The caller must hold <see cref="InstallOperationLock"/>.
/// </summary>
internal sealed class PreviousBuildRestorer(Installation installation, IInstallReporter reporter, SetupHost? setupHost = null)
{
    private const long SpareSpace = 256L << 20;
    private readonly SetupHost _host = setupHost ?? new SetupHost();

    /// <param name="retroDirectory">The Retro Rewind folder, or null for the one the runtime uses.</param>
    public async Task RestoreAsync(string? retroDirectory, string scratch, CancellationToken cancellationToken = default)
    {
        var previous = PreviousBuild.Find(installation.Root)
                       ?? throw new InvalidOperationException("There is no previous build to go back to.");
        RunningProductGuard.EnsureProductsNotRunning(installation.Folders);
        if (RuntimeConfiguration.GetParseError(installation.ConfigPath) is { } configError)
            throw new InvalidDataException(configError);

        reporter.Progress(InstallStages.Validate, "Preparing the previous build...", 5);
        FileSystemUtilities.EnsureFreeSpace(installation.Root, FileSystemUtilities.DirectorySize(previous.Folder) + SpareSpace,
            "Going back to the previous build");
        // copies, so a failed attempt can't damage what is kept
        var staging = Path.Combine(scratch, "previous");
        var entries = CopyKept(previous, staging, cancellationToken);

        reporter.Progress(InstallStages.Validate, "Checking the previous build...", 60);
        string Restored(string live)
        {
            var name = Path.GetRelativePath(installation.Root, live);
            return previous.Items.Any(item => item.Name.Equals(name, StringComparison.OrdinalIgnoreCase)) ? Path.Combine(staging, name) : live;
        }
        var state = JsonState.TryRead<InstallState>(Restored(installation.InstallStatePath))
                    ?? throw new InvalidDataException("The previous build can't be used: its installation state is missing.");
        var folders = new ProductFolders(Restored(installation.SdkDirectory),
            Path.Combine(Restored(Path.GetDirectoryName(installation.GameDataDirectory)!), Path.GetFileName(installation.GameDataDirectory)),
            Restored(installation.BaseDirectory), Restored(installation.RetroDirectory));
        var retroRoot = state.RetroRewindInstalled ? FindRetroRewind(retroDirectory) : null;
        if (!Directory.Exists(folders.Sdk) && !File.Exists(Path.Combine(folders.Base, BuildRecord.FileName)))
            CheckOldRelease(folders, state, retroRoot);
        else await CheckAsync(folders, retroRoot, cancellationToken);

        foreach (var kind in Enum.GetValues<ProductKind>()) KeepSettings(installation.Folders.Of(kind), folders.Of(kind), cancellationToken);
        state.InstallDir = installation.Root;
        state.LeftVersion = FindLeftVersion(folders);
        if (retroRoot is not null) state.RetroRewindRoot = retroRoot;

        reporter.Progress(InstallStages.Publish, "Putting the previous build in place...", 95);
        ProductPublisher.Publish(installation, [], state, scratch, entries, retroRoot, recordGame: true, reporter, cancellationToken);
        InstallerEngine.Integrate(_host, reporter, installation.Root, state, firstInstall: false);
        reporter.Progress(InstallStages.Publish, "The previous build is in place again.", 99);
    }

    private List<InstallTransactionEntry> CopyKept(PreviousBuild previous, string staging, CancellationToken cancellationToken)
    {
        var entries = new List<InstallTransactionEntry>();
        Directory.CreateDirectory(staging);
        foreach (var (name, kept, kind) in previous.Items)
        {
            cancellationToken.ThrowIfCancellationRequested();
            var (copy, live) = (Path.Combine(staging, name), Path.Combine(installation.Root, name));
            if (kept is null)
            {
                if (Path.Exists(live)) entries.Add(InstallTransactionEntry.Removal(live));
                continue;
            }
            if (!Path.Exists(kept)) throw new InvalidDataException($"The previous build can't be used: its {name} is missing.");
            if (kind == InstallTransactionEntryKind.Directory) FileSystemUtilities.CopyDirectory(kept, copy, cancellationToken);
            else File.Copy(kept, copy);
            // the state is published in its adapted form
            if (!FileSystemUtilities.PathsEqual(live, installation.InstallStatePath))
                entries.Add(new InstallTransactionEntry(copy, live, kind));
        }
        return entries;
    }

    private string FindRetroRewind(string? retroDirectory) => RetroRewindSource.ResolveRetroRewind6(
        retroDirectory ?? RuntimeConfiguration.GetRetroRewindRoot(installation.ConfigPath)
        ?? throw new InvalidOperationException("No Retro Rewind folder is recorded for this installation. Supply it with --retro-dir."));

    private async Task CheckAsync(ProductFolders folders, string? retroRoot, CancellationToken cancellationToken)
    {
        // running setup again would not repair a kept SDK, so this is no toolkit failure for the caller
        try { await _host.Tools.CheckAsync(folders.Sdk, cancellationToken); }
        catch (ToolkitIntegrityException ex) { throw Unusable(ex.Message); }

        Require(await Inspector(ProductKind.Base).CheckBaseAsync(cancellationToken));
        if (retroRoot is not null)
            Require(await Inspector(ProductKind.RetroRewind).RefreshRetroRewindAsync(true, retroRoot, installation.ConfigPath, cancellationToken));

        // a copy remembers that the player went back to it. a game that isn't replaced is only checked.
        ProductInspector Inspector(ProductKind kind) => new(_host.Tools, folders)
        {
            Restored = IsReplaced(folders, kind) ? RestoredBuilds.Accept : RestoredBuilds.Honor,
            Replaces = installation.Folders.Of(kind)
        };

        static void Require(ProductState product)
        {
            if (product.Status != ProductStatus.Current) throw Unusable(product.Detail);
        }
    }

    private bool IsReplaced(ProductFolders folders, ProductKind kind) =>
        !FileSystemUtilities.PathsEqual(folders.Of(kind), installation.Folders.Of(kind));

    /// <summary>The version the player leaves, or null when they return to the one they left before.</summary>
    private string? FindLeftVersion(ProductFolders folders)
    {
        var replaced = installation.ReadInstallState();
        // the newer build is marked too when it needs its saved code, but its state never has a left version
        var forward = replaced?.LeftVersion is not null && Enum.GetValues<ProductKind>().Where(kind => IsReplaced(folders, kind))
            .All(kind => ProductInspector.GoesForwardFrom(installation.Folders.Of(kind)));
        return forward ? null : replaced?.SetupVersion;
    }

    /// <summary>
    /// A release from before the SDK checks its own games before every start, with the toolchain that comes back with it.
    /// It kept no code files, so it needs the same Code.pul.
    /// </summary>
    private static void CheckOldRelease(ProductFolders folders, InstallState state, string? retroRoot)
    {
        if (!ProductInspector.HasExecutable(ProductKind.Base, folders.Base)) throw Unusable("Mario Kart Wii is missing.");
        if (retroRoot is null) return;
        if (!ProductInspector.HasExecutable(ProductKind.RetroRewind, folders.RetroRewind)) throw Unusable("Retro Rewind is missing.");
        if (!InputValidation.Sha256File(Path.Combine(retroRoot, "Binaries", "Code.pul"))
                .Equals(state.RetroRewindCodePulSha256, StringComparison.OrdinalIgnoreCase))
            throw Unusable("Retro Rewind changed since it was replaced.");
    }

    private static InvalidOperationException Unusable(string reason) => new($"The previous build can't be used: {reason}");

    /// <summary>What the player changed since the update stays.</summary>
    private static void KeepSettings(string installed, string restored, CancellationToken cancellationToken)
    {
        var (current, config) = (Path.Combine(installed, "config"), Path.Combine(restored, "config"));
        if (!Directory.Exists(restored) || !Directory.Exists(current) || FileSystemUtilities.PathsEqual(current, config)) return;
        FileSystemUtilities.DeleteDirectoryIfExists(config);
        FileSystemUtilities.CopyDirectory(current, config, cancellationToken);
    }
}
