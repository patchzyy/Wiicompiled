using WiiCompiled.Builder;
using WiiCompiled.Setup.Products;

namespace WiiCompiled.Setup.Linux;

/// <summary>Where everything of this user's installation is, and what is known about its products.</summary>
/// <param name="data">The WiiCompiled folder in the user's data directory.</param>
/// <param name="sdk">The SDK in the AppImage, which is never written to.</param>
internal sealed class Installation(string data, string sdk, SdkTools tools)
{
    public static string DefaultData => Path.Combine(
        Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData, Environment.SpecialFolderOption.Create), "WiiCompiled");

    public string Data => data;
    public string Sdk => sdk;
    public SdkTools Tools => tools;
    public string Workspace => Path.Combine(data, "workspace");
    public string Assets => Path.Combine(Workspace, "Assets");
    public string GameData => Path.Combine(Assets, "DATA");
    public string Scratch => Path.Combine(data, "setup-work");
    public string Icons => Path.Combine(data, "icons");
    public string Applications => Path.Combine(Path.GetDirectoryName(data)!, "applications");
    public string StatePath => Path.Combine(data, "install-state.json");
    public string ConfigPath => Path.Combine(data, RuntimeConfiguration.ConfigFileName);

    public static string Profile(ProductKind kind) => kind == ProductKind.Base ? "base" : "retro-rewind";

    public InstallTransaction Transaction => new(data);

    /// <summary>Whether nothing was ever installed here, also not by a setup that was interrupted.</summary>
    private bool IsEmpty => !Transaction.IsPending && ReadState().Products.Count == 0;

    public InstallState ReadState() => JsonState.TryRead<InstallState>(StatePath) ?? new InstallState();

    public static ProductInstallRecord? Record(InstallState state, ProductKind kind) =>
        state.Products.FirstOrDefault(record => record.Profile == Profile(kind));

    public string DefaultFolder(ProductKind kind) => Path.Combine(data, "Install", kind == ProductKind.Base ? "Base" : "RetroRewind");

    private string FolderOf(InstallState state, ProductKind kind) =>
        Record(state, kind) is { InstallDirectory: not "" } record
            ? FileSystemUtilities.NormalizePath(record.InstallDirectory)
            : DefaultFolder(kind);

    public ProductFolders Folders(InstallState state) =>
        new(sdk, GameData, FolderOf(state, ProductKind.Base), FolderOf(state, ProductKind.RetroRewind));

    /// <summary>Takes the installation for a check or a game. Fails when a game or another setup has it.</summary>
    /// <param name="state">What is installed, after an interrupted setup was undone.</param>
    public FileStream Open(out InstallState state)
    {
        RunningProductGuard.EnsureProductsNotRunning(Folders(ReadState()));
        FileStream lease;
        try { lease = DiscTool.OpenAssets(Assets); }
        catch (IOException ex)
        {
            throw new InvalidOperationException($"WiiCompiled is in use by another setup, or can't be opened. Try again in a moment. {ex.Message}", ex);
        }
        try
        {
            Recover();
            state = ReadState();
            return lease;
        }
        catch
        {
            lease.Dispose();
            throw;
        }
    }

    /// <summary>Cleans up after an operation that was killed. Call only with the lease of the assets.</summary>
    public void Recover()
    {
        Transaction.Recover();
        FileSystemUtilities.DeleteDirectoryIfExists(Scratch);
    }

    /// <summary>
    /// Compares both products with what this AppImage would build now. Nothing is built or downloaded, only
    /// the description of a current Retro Rewind follows its folder.
    /// </summary>
    /// <param name="retroDirectory">The Retro Rewind folder, or null for the recorded one.</param>
    public async Task<ProductsReport> InspectAsync(string? retroDirectory, CancellationToken cancellationToken)
    {
        if (IsEmpty) return ProductsReport.Absent(data);
        using var lease = Open(out var state);
        return new ProductsReport(data, await InspectAsync(state, ProductKind.Base, null, cancellationToken),
            await InspectAsync(state, ProductKind.RetroRewind, retroDirectory, cancellationToken));
    }

    public Task<ProductState> InspectAsync(InstallState state, ProductKind kind, string? retroDirectory, CancellationToken cancellationToken)
    {
        if (Record(state, kind) is null)
            return Task.FromResult(new ProductState(ProductStatus.Absent, $"The {Profile(kind)} product is not installed."));
        var inspector = new ProductInspector(tools, Folders(state));
        return kind == ProductKind.Base
            ? inspector.CheckBaseAsync(cancellationToken)
            : inspector.RefreshRetroRewindAsync(true, retroDirectory, ConfigPath, cancellationToken);
    }

    public void CreateShortcuts(InstallState state)
    {
        foreach (var record in state.Products)
        {
            var (name, title) = record.Profile == Profile(ProductKind.Base)
                ? ("WiiCompiled.png", "WiiCompiled (base game)")
                : ("RetroRewind.png", "WiiCompiled (Retro Rewind)");
            // the AppImage is only mounted while it runs
            var icon = Path.Combine(Icons, name);
            FileSystemUtilities.WriteAtomic(icon, File.ReadAllBytes(Path.Combine(sdk, "resources", name)));
            DesktopEntry.Create(Applications, record.Profile, title,
                Path.Combine(record.InstallDirectory, record.ExecutableName), icon, ProductInspector.RunsWithSavedCode(record.InstallDirectory));
        }
    }

    /// <summary>
    /// Goes back to the version before the last update. Doing it again goes forward. Everything is checked before
    /// anything is moved, and Retro Rewind's own folder is only read.
    /// </summary>
    /// <param name="retroDirectory">The Retro Rewind folder, or null for the recorded one.</param>
    public async Task RollBackAsync(string? retroDirectory, CancellationToken cancellationToken)
    {
        using var lease = Open(out var current);
        var installed = Folders(current);
        var (previous, state) = ReadPrevious();
        string Kept(string live) => previous.GetValueOrDefault(InstallTransaction.Target(live)) ?? live;
        var retroRoot = retroDirectory is null ? null : RetroRewindSource.ResolveRetroRewind6(retroDirectory);
        var live = Folders(state);
        var folders = new ProductFolders(sdk, Kept(GameData), Kept(live.Base), Kept(live.RetroRewind));
        var dol = Path.Combine(folders.GameData, "sys", "main.dol");
        if (previous.TryGetValue(InstallTransaction.Target(GameData), out var disc) && disc is null || !File.Exists(dol))
            throw Unusable("its game data is missing.");
        var release = DiscTool.Sha256Of(dol);
        var returning = new List<ProductKind>();
        foreach (var kind in new[] { ProductKind.RetroRewind, ProductKind.Base }.Where(kind => Record(state, kind) is not null))
        {
            // a game that was not replaced stays as it is, but it has to be where that version expects it
            var returns = previous.TryGetValue(InstallTransaction.Target(live.Of(kind)), out var kept);
            var record = Record(returns ? state : current, kind);
            if (record is null || (returns ? kept is null : installed.Of(kind) != live.Of(kind)))
                throw Unusable($"its {Profile(kind)} game is missing.");
            if (!string.IsNullOrEmpty(record.DolSha256) && !release.Equals(record.DolSha256, StringComparison.OrdinalIgnoreCase))
                throw Unusable($"the {Profile(kind)} game was made from another disc.");
            if (returns) returning.Add(kind);
        }
        foreach (var kind in returning) await CheckPreviousAsync(kind, folders, installed.Of(kind), retroRoot, cancellationToken);
        cancellationToken.ThrowIfCancellationRequested();

        // a game may have been started from the application menu during the check
        RunningProductGuard.EnsureProductsNotRunning(installed);
        Transaction.RollBack();
        state = ReadState();
        if (retroRoot is not null) RuntimeConfiguration.SetRetroRewindRoot(ConfigPath, retroRoot);
        CreateShortcuts(state);
        foreach (var kind in Enum.GetValues<ProductKind>())
            if (Record(state, kind) is null) DesktopEntry.Remove(Applications, Profile(kind));
    }

    /// <summary>The files and the state of the version <see cref="RollBackAsync"/> brings back. Fails when there is none.</summary>
    private (IReadOnlyDictionary<string, string?> Files, InstallState State) ReadPrevious()
    {
        var files = Transaction.FindPrevious();
        var path = files.GetValueOrDefault(InstallTransaction.Target(StatePath)) ?? StatePath;
        return (files, JsonState.TryRead<InstallState>(path) ?? throw Unusable("its installation state can't be read."));
    }

    /// <summary>Whether a version is kept, and none of its games is missing or damaged.</summary>
    public bool HasPrevious()
    {
        try
        {
            var (files, state) = ReadPrevious();
            var folders = Folders(state);
            return Enum.GetValues<ProductKind>().Where(kind => Record(state, kind) is not null).All(kind =>
                !files.TryGetValue(InstallTransaction.Target(folders.Of(kind)), out var kept) || kept is not null && IsWhole(kind, kept));
        }
        catch (InvalidOperationException)
        {
            return false;
        }
    }

    /// <summary>
    /// Whether a folder has a game that was not changed since it was built, with everything that going back to it
    /// needs. Releases from before the SDK have no record to compare with.
    /// </summary>
    public static bool IsWhole(ProductKind kind, string folder)
    {
        static bool Matches(string path, string? hash) => File.Exists(path) && DiscTool.Sha256Of(path) == hash;
        try
        {
            if (!ProductInspector.HasExecutable(kind, folder)) return false;
            if (BuildRecord.Read(folder) is not { } build) return true;
            if (!Matches(Path.Combine(folder, ProductInspector.ExecutableName(kind)), build.ExeSha256) || build.FindDamage(folder) is not null)
                return false;
            if (build.Mod is null) return true;
            var pack = RetroRewindPack.Read(ProductInspector.InstalledPack(folder));
            return pack.Code == build.Mod.Code &&
                   pack.Files.Where(file => file.Code).All(file => Matches(Path.Combine(folder, "inputs", "files", file.Path), file.Sha256)) &&
                   (ProductInspector.InstalledPayload(folder) is not { } payload || Matches(payload, build.Mod.Payload));
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException or PackUnusableException)
        {
            return false;
        }
    }

    private async Task CheckPreviousAsync(ProductKind kind, ProductFolders folders, string installed, string? retroRoot,
        CancellationToken cancellationToken)
    {
        if (!File.Exists(Path.Combine(folders.Of(kind), BuildRecord.FileName)))
        {
            CheckOldRelease(kind, folders, retroRoot);
            return;
        }
        var inspector = new ProductInspector(tools, folders) { Restored = RestoredBuilds.Accept, Replaces = installed };
        var product = kind == ProductKind.Base
            ? await inspector.CheckBaseAsync(cancellationToken)
            : await inspector.RefreshRetroRewindAsync(true, retroRoot, ConfigPath, cancellationToken);
        if (product.Status != ProductStatus.Current) throw Unusable(product.Detail);
    }

    /// <summary>A release from before the SDK kept no code files, so it only runs with the Code.pul it was made from.</summary>
    private void CheckOldRelease(ProductKind kind, ProductFolders folders, string? retroRoot)
    {
        if (!ProductInspector.HasExecutable(kind, folders.Of(kind))) throw Unusable($"its {Profile(kind)} game is missing.");
        if (kind == ProductKind.Base) return;
        retroRoot ??= RetroRewindSource.ResolveRetroRewind6(RuntimeConfiguration.GetRetroRewindRoot(ConfigPath)
            ?? throw Unusable("no Retro Rewind folder is recorded for this installation. Supply it with --retro-dir."));
        var built = JsonState.TryRead<LocalBuild>(Path.Combine(folders.RetroRewind, LocalBuild.FileName))?.CodePulSha256;
        if (!DiscTool.Sha256Of(Path.Combine(retroRoot, "Binaries", "Code.pul")).Equals(built, StringComparison.OrdinalIgnoreCase))
            throw Unusable("Retro Rewind changed since it was replaced.");
    }

    private static InvalidOperationException Unusable(string reason) => new($"The previous version can't be used: {reason}");

    public void Uninstall()
    {
        if (IsEmpty) return;
        using var lease = Open(out var state);
        Transaction.Discard();
        foreach (var record in state.Products.ToList())
        {
            FileSystemUtilities.DeleteDirectoryIfExists(record.InstallDirectory);
            DesktopEntry.Remove(Applications, record.Profile);
            state.Products.Remove(record);
            JsonState.Write(StatePath, state);
            Console.Error.WriteLine($"Removed {record.Profile} from {record.InstallDirectory}");
        }
        FileSystemUtilities.DeleteDirectoryIfExists(Icons);
    }
}
