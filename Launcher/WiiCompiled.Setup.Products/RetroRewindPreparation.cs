using WiiCompiled.Setup.Common;

namespace WiiCompiled.Setup.Products;

/// <summary>collects what a Retro Rewind build is made from.</summary>
public sealed class RetroRewindPreparation(SdkTools tools, DownloadPayload download, IInstallReporter reporter)
{
    public const string Stage = "prepare-retro";

    /// <param name="folders">the sdk and game to build with, and the installed Retro Rewind.</param>
    /// <param name="source">the RetroRewind6 folder.</param>
    /// <param name="online">false builds it without Retro WFC.</param>
    public async Task<RetroRewindInputs> PrepareAsync(ProductFolders folders, string gameId, string source, bool online, string scratch,
        CancellationToken ct)
    {
        reporter.Progress(Stage, "Reading the Retro Rewind folder...", 8);
        var pack = await RetroRewindPack.ResolveAsync(tools, folders.Sdk, folders.GameData, source, Path.Combine(scratch, "pack.json"),
            ProductInspector.InstalledPack(folders.RetroRewind), ct);
        if (!online) return new RetroRewindInputs(pack, null);

        reporter.Progress(Stage, "Downloading the current shared Retro-WFC payload snapshot...", 9);
        return new RetroRewindInputs(pack, await new RetroWfc(reporter) { Download = download }
            .PrepareAsync(gameId, folders.RetroRewind, scratch, ct));
    }
}
