using WiiCompiled.Setup.Common;
using WiiCompiled.Setup.Products;

namespace WiiCompiled.Setup.Windows;

/// <summary>
/// Brings installed products up to date with the canonical Retro Rewind folder Wheel Wizard owns, using
/// the installed SDK and game. The caller must hold <see cref="InstallOperationLock"/>.
/// </summary>
internal sealed class ProductRepairService(Installation installation, IInstallReporter reporter, SetupHost? setupHost = null)
{
    private readonly SetupHost _host = setupHost ?? new SetupHost();

    public async Task RepairAsync(string retroDirectory, RetroWfcPayloadMode payloadMode, string scratch,
        CancellationToken cancellationToken = default)
    {
        if (!installation.IsPresent)
            throw new InvalidOperationException($"WiiCompiled is not installed at {installation.Root}.");
        RunningProductGuard.EnsureProductsNotRunning(installation.Folders);
        if (RuntimeConfiguration.GetParseError(installation.ConfigPath) is { } configError)
            throw new InvalidDataException(configError);

        // Only applying the release's setup again brings back what is missing here.
        var state = installation.ReadCurrentInstallState()
                    ?? throw new ToolkitIntegrityException(
                        "The installation state is missing or unsupported. Apply the current setup release before repairing products.");
        reporter.Progress(InstallStages.Validate, "Verifying the installed recompilation toolkit...", 2);
        await _host.Tools.CheckAsync(installation.SdkDirectory, cancellationToken);
        var gameId = CheckInstalledGame(state);

        var retroRoot = RetroRewindSource.ResolveRetroRewind6(retroDirectory);
        var retro = await new RetroRewindPreparation(_host.Tools, _host.DownloadPayload, reporter).PrepareAsync(installation.Folders,
            gameId, retroRoot, payloadMode == RetroWfcPayloadMode.Online, scratch, cancellationToken);
        var products = await new ProductUpdater(_host.Tools, reporter).UpdateAsync(new UpdateRequest(installation.Folders, scratch)
        {
            RetroRewind = retro,
            RetroRewindRecorded = state.RetroRewindInstalled
        }, cancellationToken);

        if (products.Count == 0 && IsRecorded(state, retroRoot, retro))
        {
            reporter.Progress(InstallStages.Publish, "The installed products are already current.", 99);
            return;
        }
        state.RecordRetroRewind(retroRoot, retro);
        state.LeftVersion = null;
        reporter.Progress(InstallStages.Publish, "Publishing the repaired products...", 95);
        ProductPublisher.Publish(installation, products, state, scratch, [], retroRoot, recordGame: false, reporter,
            cancellationToken);
        reporter.Progress(InstallStages.Publish, "Product repair complete.", 99);
    }

    private string CheckInstalledGame(InstallState state)
    {
        try
        {
            var gameId = Installation.ReadDiscGameId(installation.GameDataDirectory);
            InstallerEngine.ValidateExtractedGame(installation.GameDataDirectory,
                new GameRelease { GameId = gameId, DolSha256 = state.DolSha256, RelSha256 = state.RelSha256 });
            return gameId;
        }
        catch (Exception ex) when (ex is IOException or InvalidDataException)
        {
            throw new InvalidDataException(
                "The installed game data is incomplete or changed. Apply setup again with the disc image. " + ex.Message, ex);
        }
    }

    private bool IsRecorded(InstallState state, string retroRoot, RetroRewindInputs retro) =>
        state is { RetroRewindInstalled: true, LeftVersion: null } && SamePath(state.RetroRewindRoot, retroRoot) &&
        SamePath(RuntimeConfiguration.GetRetroRewindRoot(installation.ConfigPath), retroRoot) &&
        state.RetroWfcPayloadSha256 == (retro.Payload is null ? "" : InputValidation.Sha256File(retro.Payload));

    private static bool SamePath(string? left, string right)
    {
        if (string.IsNullOrWhiteSpace(left)) return false;
        try { return FileSystemUtilities.PathsEqual(left, right); }
        catch (Exception ex) when (ex is ArgumentException or NotSupportedException or PathTooLongException) { return false; }
    }
}
