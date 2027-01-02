using WiiCompiled.Builder;
using WiiCompiled.Setup.Common;
using WiiCompiled.Setup.Products;

namespace WiiCompiled.Setup.Windows;

/// <summary>
/// Puts finished work in place as one step that is either complete or undone. What a new build replaces is kept
/// as the <see cref="PreviousBuild"/>.
/// </summary>
internal static class ProductPublisher
{
    /// <param name="entries">What else belongs to this step.</param>
    /// <param name="retroRewindRoot">The folder the runtime reads its assets from, or null to keep the recorded one.</param>
    /// <param name="recordGame">Also point the runtime at this installation's game data.</param>
    public static void Publish(Installation installation, IEnumerable<UpdatedProduct> products, InstallState state,
        string scratch, IEnumerable<InstallTransactionEntry> entries, string? retroRewindRoot, bool recordGame,
        IInstallReporter reporter, CancellationToken cancellationToken)
    {
        var statePath = Path.Combine(scratch, InstalledLayout.InstallStateFileName);
        JsonState.Write(statePath, state);
        InstallTransactionEntry[] all =
        [
            .. entries,
            .. products.Select(product => InstallTransactionEntry.Directory(product.Folder, installation.Folders.Of(product.Kind))),
            InstallTransactionEntry.File(statePath, installation.InstallStatePath)
        ];
        var replacesBuild = false;
        var replacedState = installation.ReadInstallState();
        foreach (var kind in Enum.GetValues<ProductKind>())
        {
            var folder = installation.Folders.Of(kind);
            var index = Array.FindIndex(all, entry => FileSystemUtilities.PathsEqual(entry.DestinationPath, folder));
            if (index < 0) continue;
            var installed = kind == ProductKind.Base ? replacedState is not null : replacedState?.RetroRewindInstalled == true;
            // a broken game must not push out the working one that is kept
            if (IsWhole(kind, folder)) replacesBuild = true;
            else if (installed || Directory.Exists(folder)) all[index] = all[index] with { Damaged = true };
        }

        cancellationToken.ThrowIfCancellationRequested();
        // The game may have been started during the build; publishing renames its directory.
        RunningProductGuard.EnsureProductsNotRunning(installation.Folders);
        var configPath = installation.ConfigPath;
        var configSnapshot = RuntimeConfiguration.Capture(configPath);
        using var transaction = InstallTransaction.Begin(installation.Root, reporter, all);
        transaction.Publish();
        if (recordGame || retroRewindRoot is not null)
        {
            transaction.RecordRuntimeConfigurationMutation(configSnapshot);
            if (recordGame) RuntimeConfiguration.SetDvdRoot(configPath, installation.GameDataDirectory);
            // The runtime scans this directory live for its asset overlay.
            if (retroRewindRoot is not null) RuntimeConfiguration.SetRetroRewindRoot(configPath, retroRewindRoot);
        }
        transaction.Commit(replacesBuild ? ReplacedFiles.KeepAsPrevious : ReplacedFiles.AddToPrevious);
    }

    /// <summary>Whether a folder has a game that was not changed since it was built. Older releases have no record to compare with.</summary>
    private static bool IsWhole(ProductKind kind, string folder)
    {
        try
        {
            return ProductInspector.HasExecutable(kind, folder) && (BuildRecord.Read(folder) is not { } record ||
                InputValidation.Sha256File(Path.Combine(folder, ProductInspector.ExecutableName(kind))) == record.ExeSha256 &&
                record.FindDamage(folder) is null);
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        {
            return false;
        }
    }
}
