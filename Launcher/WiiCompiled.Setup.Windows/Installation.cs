using WiiCompiled.Setup.Common;
using WiiCompiled.Setup.Products;

namespace WiiCompiled.Setup.Windows;

/// <summary>The on-disk shape of an installation and what is known about its products.</summary>
internal sealed class Installation
{
    public Installation(string root) => Root = FileSystemUtilities.NormalizePath(root);

    public string Root { get; }
    public string SdkDirectory => Path.Combine(Root, InstalledLayout.SdkDirectoryName);
    public string BaseDirectory => Path.Combine(Root, "Base");
    public string BaseExecutable => Path.Combine(BaseDirectory, ProductInspector.ExecutableName(ProductKind.Base));
    public string RetroDirectory => Path.Combine(Root, "RetroRewind");
    public string RetroExecutable => Path.Combine(RetroDirectory, ProductInspector.ExecutableName(ProductKind.RetroRewind));
    public string GameDataDirectory => Path.Combine(Root, InstalledLayout.GameAssetsDirectoryName, "DATA");
    public string InstallStatePath => Path.Combine(Root, InstalledLayout.InstallStateFileName);
    public ProductFolders Folders => new(SdkDirectory, GameDataDirectory, BaseDirectory, RetroDirectory);

    /// <summary>
    /// The runtime configuration this installation reads: <c>&lt;portable root&gt;\UserData\Config.toml</c>
    /// when portable, otherwise the shared per-user file.
    /// </summary>
    public string ConfigPath => RuntimeConfiguration.ResolveConfigPath(Root);

    /// <summary>
    /// Whether this directory holds an installation at all. A missing or empty directory is not a
    /// broken installation, it is simply nothing - a frontend probing a path it has not installed to
    /// yet must get "absent", not an error.
    /// </summary>
    public bool IsPresent => Directory.Exists(Root) &&
                             (File.Exists(InstallStatePath) || File.Exists(BaseExecutable) || File.Exists(RetroExecutable));

    /// <summary>
    /// Refuses a folder with files that did not come from any setup. Publishing would replace those with the same
    /// name, and uninstalling removes the whole folder.
    /// </summary>
    public void EnsureOwnFolder()
    {
        if (!Directory.Exists(Root) || WasInstalled) return;
        var foreign = Directory.EnumerateFileSystemEntries(Root)
            .FirstOrDefault(path => !InstallScratchSpace.IsScratch(Root, path) && !PreviousBuild.IsFolder(path));
        if (foreign is not null)
            throw new InvalidOperationException(
                $"{Root} already has other files in it, such as {Path.GetFileName(foreign)}. " +
                "Choose an empty folder, or move those files away and run setup again.");
    }

    /// <summary>Refuses to uninstall a folder that no setup made. One that is already gone or empty is fine.</summary>
    public void EnsureCanUninstall()
    {
        if (!Directory.Exists(Root) || WasInstalled || !Directory.EnumerateFileSystemEntries(Root).Any()) return;
        throw new InvalidOperationException($"{Root} is not a WiiCompiled installation, so nothing was removed.");
    }

    // damaged installations count too, setup is what repairs them
    private bool WasInstalled =>
        ReadInstallState() is { SchemaVersion: > 0 } ||
        JsonState.TryRead<PayloadManifest>(Path.Combine(Root, InstalledLayout.PayloadManifestFileName)) is { SchemaVersion: > 0 } ||
        InstalledLayout.HasRetiredToolchain(Root) ||
        HasRecordedProduct(BaseExecutable) || HasRecordedProduct(RetroExecutable);

    private static bool HasRecordedProduct(string executable) => File.Exists(executable) &&
        InstalledLayout.ProductRecords.Any(name => File.Exists(Path.Combine(Path.GetDirectoryName(executable)!, name)));

    public InstallState? ReadInstallState() => JsonState.TryRead<InstallState>(InstallStatePath);

    /// <summary>The state, or null when it is missing or describes another directory.</summary>
    public InstallState? ReadCurrentInstallState()
    {
        var state = ReadInstallState();
        if (state is not { SchemaVersion: 1 } || string.IsNullOrWhiteSpace(state.InstallDir)) return null;
        try
        {
            return FileSystemUtilities.PathsEqual(state.InstallDir, Root) ? state : null;
        }
        catch (Exception ex) when (ex is ArgumentException or NotSupportedException or PathTooLongException)
        {
            return null;
        }
    }

    /// <summary>The six-character game id in an extracted disc's <c>sys/boot.bin</c>.</summary>
    internal static string ReadDiscGameId(string dataRoot)
    {
        using var stream = File.OpenRead(Path.Combine(dataRoot, "sys", "boot.bin"));
        var id = new byte[6];
        stream.ReadExactly(id);
        return System.Text.Encoding.ASCII.GetString(id);
    }

    /// <summary>
    /// Compares both products with what the installed SDK would build now. Nothing is built or
    /// downloaded, only the description of a current Retro Rewind follows its folder.
    /// </summary>
    /// <param name="retroDirectory">The Retro Rewind folder, or null for the recorded one.</param>
    public async Task<ProductsReport> InspectAsync(SdkTools tools, string? retroDirectory, CancellationToken cancellationToken)
    {
        if (!IsPresent) return ProductsReport.Absent(Root);
        return new ProductsReport(Root, await InspectBaseAsync(tools, cancellationToken),
            await InspectRetroRewindAsync(tools, retroDirectory, cancellationToken));
    }

    public async Task<ProductState> InspectBaseAsync(SdkTools tools, CancellationToken cancellationToken) =>
        File.Exists(BaseExecutable) && ReadCurrentInstallState() is null
            ? UnknownState
            : await new ProductInspector(tools, Folders).CheckBaseAsync(cancellationToken);

    public async Task<ProductState> InspectRetroRewindAsync(SdkTools tools, string? retroDirectory,
        CancellationToken cancellationToken)
    {
        var state = ReadCurrentInstallState();
        if (state is null && File.Exists(RetroExecutable)) return UnknownState;
        return await new ProductInspector(tools, Folders).RefreshRetroRewindAsync(state?.RetroRewindInstalled == true,
            retroDirectory, ConfigPath, cancellationToken);
    }

    private static ProductState UnknownState => new(ProductStatus.Blocked,
        "The installation state is missing, unsupported, or belongs to another directory.");
}
