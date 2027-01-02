using WiiCompiled.Builder;
using WiiCompiled.Setup.Products;

namespace WiiCompiled.Setup.Linux;

/// <param name="Game">The disc image, or null for the game that is already extracted.</param>
/// <param name="InstallDirectory">A new place for the main product, or null to leave it where it is.</param>
/// <param name="RetroRewind">Wheel Wizard's Retro Rewind folder, or null for only the base game.</param>
/// <param name="Online">Whether Retro Rewind gets the Retro-WFC payload.</param>
internal sealed record InstallOptions(string? Game, string? InstallDirectory, string? RetroRewind, bool Online);

/// <summary>Installs the games, or brings them up to date with this AppImage and the Retro Rewind folder.</summary>
internal sealed class Installer(Installation installation, IReadOnlyList<ProjectManifest> releases, IInstallReporter reporter)
{
    public DownloadPayload DownloadPayload { get; init; } = RetroWfcPayload.DownloadRetroWfcPayloadAsync;

    public async Task InstallAsync(InstallOptions options, CancellationToken cancellationToken)
    {
        reporter.Progress(InstallStages.Validate, "Checking prerequisites", 1);
        var retroRoot = options.RetroRewind is null ? null : RetroRewindSource.ResolveRetroRewind6(options.RetroRewind);
        if (retroRoot is not null && RuntimeConfiguration.GetParseError(installation.ConfigPath) is { } configError)
            throw new InvalidDataException(configError);

        // a launched game keeps the assets until it ends, which nobody wants to wait for
        RunningProductGuard.EnsureProductsNotRunning(installation.Folders(installation.ReadState()));
        using var lease = await DiscTool.WaitForAssetsAsync(installation.Assets, reporter, cancellationToken);
        // another setup may have finished while this one waited
        installation.Recover();
        var state = installation.ReadState();
        var folders = ChooseFolders(options, state);

        await installation.Tools.CheckAsync(installation.Sdk, cancellationToken);
        using var disc = options.Game is null
            ? new ExtractedDisc(DiscTool.SelectExtracted(releases, installation.Assets), installation.Assets, IsNew: false)
            : await DiscTool.ValidateAndExtractAsync(options.Game, releases, installation.Assets, installation.Workspace,
                Sdk.Open(installation.Sdk).Tool("nodtool"), reporter, cancellationToken);

        Directory.CreateDirectory(installation.Scratch);
        try
        {
            // what is installed is compared with the new disc, and stays until everything is ready
            var installed = installation.Folders(state) with { GameData = disc.Data };
            var retro = retroRoot is null
                ? null
                : await new RetroRewindPreparation(installation.Tools, DownloadPayload, reporter).PrepareAsync(installed, disc.Release.GameId,
                    retroRoot, options.Online, installation.Scratch, cancellationToken);
            var products = await new ProductUpdater(installation.Tools, reporter).UpdateAsync(
                new UpdateRequest(installed, installation.Scratch)
                {
                    RetroRewind = retro,
                    RetroRewindRecorded = Installation.Record(state, ProductKind.RetroRewind) is not null
                }, cancellationToken);
            foreach (var product in products.Where(product => product.Kind == ProductKind.RetroRewind))
                JsonState.Write(Path.Combine(product.Folder, LocalBuild.FileName),
                    new LocalBuild(1, Installation.Profile(product.Kind), retro!.Pack.CodePulSha256));

            reporter.Progress(InstallStages.Publish, "Putting the finished games in place", 95);
            ProductKind[] kinds = retro is null ? [ProductKind.Base] : [ProductKind.Base, ProductKind.RetroRewind];
            var ready = products.ToDictionary(product => product.Kind, product => product.Folder);
            foreach (var kind in kinds.Where(kind => installed.Of(kind) != folders.Of(kind) && !ready.ContainsKey(kind)))
            {
                // a game that is up to date only has to move
                ready.Add(kind, Path.Combine(installation.Scratch, "moved"));
                FileSystemUtilities.CopyDirectory(installed.Of(kind), ready[kind], cancellationToken);
            }
            Publish(state, installed, folders, kinds, ready, disc, retroRoot, cancellationToken);
        }
        finally
        {
            FileSystemUtilities.DeleteDirectoryIfExists(installation.Scratch);
        }

        reporter.Progress(InstallStages.Shortcuts, "Creating shortcuts", 97);
        installation.CreateShortcuts(state);
        RemoveRetired();
        reporter.Progress(InstallStages.Shortcuts, "Install complete", 99);
    }

    private ProductFolders ChooseFolders(InstallOptions options, InstallState state)
    {
        var installed = installation.Folders(state);
        if (options.InstallDirectory is null) return installed;
        var main = options.RetroRewind is null ? ProductKind.Base : ProductKind.RetroRewind;
        var chosen = FileSystemUtilities.NormalizePath(options.InstallDirectory);
        if (chosen == installed.Of(main)) return installed;
        FileSystemUtilities.EnsureUsableLocation(chosen, "The installation folder");

        // the whole folder is replaced by every update, so nothing else can be in it
        var target = InstallTransaction.Target(chosen);
        string[] taken = [installation.Workspace, installation.Scratch, installation.Icons, installed.Base, installed.RetroRewind];
        if (taken.Any(folder => FileSystemUtilities.PathsOverlap(InstallTransaction.Target(folder), target)))
            throw new ArgumentException($"The installation folder {chosen} is already used for something else.");
        if (File.Exists(target) || Directory.Exists(target) && Directory.EnumerateFileSystemEntries(target).Any())
            throw new ArgumentException($"The installation folder {chosen} has other files in it. Choose an empty folder.");
        return main == ProductKind.Base ? installed with { Base = chosen } : installed with { RetroRewind = chosen };
    }

    /// <summary>Installs the finished games together with the disc, the state and the settings that belong to them.</summary>
    /// <param name="ready">The new folders. A product that isn't in here stays as it is.</param>
    private void Publish(InstallState state, ProductFolders installed, ProductFolders folders, ProductKind[] kinds,
        IReadOnlyDictionary<ProductKind, string> ready, ExtractedDisc disc, string? retroRoot, CancellationToken cancellationToken)
    {
        // A game may have been started from the application menu during the build.
        if (ready.Count > 0 || disc.IsNew) RunningProductGuard.EnsureProductsNotRunning(installed);

        bool Moves(ProductKind kind) => installed.Of(kind) != folders.Of(kind);
        var recorded = ready.Keys.Where(kind => Installation.Record(state, kind) is not null).ToHashSet();
        var whole = recorded.Where(kind => Installation.IsWhole(kind, installed.Of(kind))).ToHashSet();
        // a repaired game is not another version, and a broken one is nothing to go back to
        var changed = ready.Keys.Where(kind => !recorded.Contains(kind) || whole.Contains(kind) &&
            (Moves(kind) || BuildRecord.Read(installed.Of(kind))?.Fingerprint != BuildRecord.Read(ready[kind])?.Fingerprint)).ToHashSet();
        // a version with a broken game must not push out a whole one
        var isVersion = state.Products.Count > 0 && changed.Count > 0 && (whole.Count == recorded.Count || !installation.HasPrevious());

        var replacements = ready.Select(product =>
            new Replacement(folders.Of(product.Key), product.Value, changed.Contains(product.Key) || Moves(product.Key))).ToList();
        replacements.AddRange(recorded.Where(Moves).Select(kind => new Replacement(installed.Of(kind), null, whole.Contains(kind))));
        replacements.AddRange(DiscTool.Replace(installation.Assets, disc, keep: true));

        foreach (var kind in kinds)
            RecordProduct(state, kind, folders.Of(kind), ready.GetValueOrDefault(kind) ?? folders.Of(kind), disc.Release);
        (state.SchemaVersion, state.Workspace) = (1, installation.Workspace);
        var newState = Path.Combine(installation.Scratch, "install-state.json");
        JsonState.Write(newState, state);
        replacements.Add(new Replacement(installation.ConfigPath, WriteConfig(retroRoot), Keep: false));
        replacements.Add(new Replacement(installation.StatePath, newState, Keep: true));
        installation.Transaction.Replace(replacements, cancellationToken, isVersion);
    }

    private static void RecordProduct(InstallState state, ProductKind kind, string folder, string files, ProjectManifest release)
    {
        var build = BuildRecord.Read(files)
                    ?? throw new InvalidOperationException($"The {Installation.Profile(kind)} product was removed right after it was built.");
        state.Products.RemoveAll(record => record.Profile == Installation.Profile(kind));
        state.Products.Add(new ProductInstallRecord
        {
            Profile = Installation.Profile(kind),
            InstallDirectory = folder,
            ExecutableName = build.Executable,
            DolSha256 = release.DolSha256,
            RelSha256 = release.RelSha256,
            BuiltUtc = build.BuiltUtc.ToString("O")
        });
    }

    /// <summary>The user's settings with the folders of this installation, in the scratch folder.</summary>
    private string WriteConfig(string? retroRoot)
    {
        var config = Path.Combine(installation.Scratch, RuntimeConfiguration.ConfigFileName);
        if (File.Exists(installation.ConfigPath)) File.Copy(installation.ConfigPath, config);
        RuntimeConfiguration.SetDvdRoot(config, installation.GameData);
        // The runtime scans this directory live for its asset overlay.
        if (retroRoot is not null) RuntimeConfiguration.SetRetroRewindRoot(config, retroRoot);
        // settings that can't be read are kept for the user
        if (File.Exists(config + ".corrupt")) File.Copy(config + ".corrupt", installation.ConfigPath + ".corrupt", overwrite: true);
        return config;
    }

    private const string OldWorkspaceMarker = ".bundle-version";

    private static readonly string[] OldWorkspaceNames =
    [
        "toolchain", "native-prebuilt", "generated", "native-build", "runtime", "aurora-main", "projects", "Launcher",
        ".mkw-sync-manifest", ".mkw-sync-state", OldWorkspaceMarker
    ];

    /// <summary>Removes the compiler workspace of earlier releases. Best effort: it is only disk space.</summary>
    private void RemoveRetired()
    {
        // without the marker this may be somebody's source checkout
        var old = File.Exists(Path.Combine(installation.Workspace, OldWorkspaceMarker))
            ? OldWorkspaceNames.Select(name => Path.Combine(installation.Workspace, name))
            : [];
        foreach (var path in old.Append(Path.Combine(installation.Data, "retro-wfc-payload"))
                     .Append(Path.Combine(installation.Data, "product-provenance.json")))
        {
            try
            {
                if (Directory.Exists(path) && new DirectoryInfo(path).LinkTarget is null) FileSystemUtilities.DeleteDirectoryIfExists(path);
                else File.Delete(path);
            }
            catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
            {
                reporter.Diagnostic($"Files of the previous version could not be removed yet: {ex.Message}");
                return;
            }
        }
    }
}
