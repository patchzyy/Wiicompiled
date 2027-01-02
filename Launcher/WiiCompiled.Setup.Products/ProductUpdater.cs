using WiiCompiled.Builder;
using WiiCompiled.Setup.Common;

namespace WiiCompiled.Setup.Products;

/// <summary>what Retro Rewind has to be built from.</summary>
/// <param name="Payload">null builds it without Retro WFC.</param>
public sealed record RetroRewindInputs(RetroRewindPack Pack, string? Payload);

public sealed record UpdateRequest(ProductFolders Folders, string Scratch)
{
    /// <summary>null leaves Retro Rewind alone.</summary>
    public RetroRewindInputs? RetroRewind { get; init; }

    /// <summary>the installation says that it has Retro Rewind.</summary>
    public bool RetroRewindRecorded { get; init; }

    /// <summary>the part of the whole setup these builds are, in percent.</summary>
    public int From { get; init; } = 10;
    public int To { get; init; } = 92;
}

/// <param name="Folder">the finished build in the scratch folder, with the settings of the installed one.</param>
public sealed record UpdatedProduct(ProductKind Kind, string Folder, BuildRecord Record);

/// <summary>builds every product that is out of date in new folders. installed games stay as they are.</summary>
public sealed class ProductUpdater(SdkTools tools, IInstallReporter reporter)
{
    public const string BaseStage = "build-base", RetroRewindStage = "build-retro";

    // the builder checks this too, but this way a full disk is noticed before the first build
    private const long WorkSpace = 2L << 30, ProductSpace = 1L << 30;
    private const int ReportedLogLines = 200;

    public async Task<IReadOnlyList<UpdatedProduct>> UpdateAsync(UpdateRequest request, CancellationToken ct)
    {
        var wanted = await FindOutdatedAsync(request, ct);
        if (wanted.Count == 0) return [];
        FileSystemUtilities.EnsureFreeSpace(request.Scratch, WorkSpace + ProductSpace * wanted.Count, "Building the game");

        var updated = new List<UpdatedProduct>();
        var share = (request.To - request.From) / (double)wanted.Count;
        foreach (var kind in wanted)
        {
            var from = request.From + share * updated.Count;
            updated.Add(await BuildAsync(kind, request, from, from + share, ct));
        }
        return updated;
    }

    private async Task<IReadOnlyList<ProductKind>> FindOutdatedAsync(UpdateRequest request, CancellationToken ct)
    {
        // an update is always made for the Retro Rewind folder, also when the player went back to an older build
        var inspector = new ProductInspector(tools, request.Folders) { Restored = RestoredBuilds.Ignore };
        var wanted = new List<ProductKind>();
        if (Report(ProductKind.Base, await inspector.CheckBaseAsync(ct)).Status != ProductStatus.Current)
            wanted.Add(ProductKind.Base);
        else RestoredBuild.Forget(request.Folders.Base);

        // without a folder only the sdk and the game can have changed
        var pack = request.RetroRewind?.Pack;
        var state = Report(ProductKind.RetroRewind, await inspector.CheckRetroRewindAsync(request.RetroRewindRecorded,
            _ => Task.FromResult(pack ?? RetroRewindPack.Read(ProductInspector.InstalledPack(request.Folders.RetroRewind))),
            request.RetroRewind is { } inputs ? new WantedPayload(inputs.Payload) : null, ct));
        if (pack != null && state.Status == ProductStatus.Current)
        {
            RestoredBuild.Forget(request.Folders.RetroRewind);
            pack.SaveTo(request.Folders.RetroRewind);
        }
        else if (pack != null) wanted.Add(ProductKind.RetroRewind);
        if (pack == null && state.ActionRequired)
            throw new InvalidOperationException(
                "The installed Retro Rewind product must be produced again. Supply Wheel Wizard's current Retro Rewind folder " +
                "explicitly so it can be rebuilt safely. " + state.Detail);
        return wanted;
    }

    private ProductState Report(ProductKind kind, ProductState state)
    {
        reporter.Diagnostic($"{kind}: {state.Reason} {state.Detail}".TrimEnd());
        return state;
    }

    private async Task<UpdatedProduct> BuildAsync(ProductKind kind, UpdateRequest request, double from, double to, CancellationToken ct)
    {
        var retro = kind == ProductKind.RetroRewind ? request.RetroRewind : null;
        // every attempt needs a new folder, and the work folder next to it has to stay short
        var output = Path.Combine(request.Scratch, kind == ProductKind.Base ? "base" : "retro");
        var (stage, title) = kind == ProductKind.Base ? (BaseStage, "Mario Kart Wii") : (RetroRewindStage, "Retro Rewind");
        try
        {
            var result = await tools.Build(new BuildRequest(request.Folders.GameData, output)
            {
                Sdk = request.Folders.Sdk, Mod = retro?.Pack.Description, Payload = retro?.Payload
            }, new BuildReporter(reporter, stage, title, from, to), ct);

            // security software often acts a moment later. it has to be noticed before the old build is replaced.
            var check = await new ProductInspector(tools, request.Folders) { Restored = RestoredBuilds.Ignore }.CheckAsync(kind, output,
                retro == null ? null : _ => Task.FromResult(retro.Pack), new WantedPayload(retro?.Payload), ct);
            if (check.Status != ProductStatus.Current)
                throw new InvalidOperationException($"{title} was built, but the result can't be used: {check.Detail}");

            var config = Path.Combine(request.Folders.Of(kind), "config");
            if (Directory.Exists(config)) FileSystemUtilities.CopyDirectory(config, Path.Combine(output, "config"), ct);
            return new UpdatedProduct(kind, output, result.Record);
        }
        catch (BuildException ex)
        {
            ReportLog(ex.LogPath);
            throw SdkTools.ToSetupError(ex);
        }
    }

    // the scratch folder is gone when somebody wants to read it
    private void ReportLog(string? path)
    {
        if (path == null) return;
        try
        {
            foreach (var line in File.ReadLines(path).TakeLast(ReportedLogLines)) reporter.Diagnostic(line);
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        {
            reporter.Diagnostic($"The build log could not be read: {ex.Message}");
        }
    }

    private sealed class BuildReporter(IInstallReporter reporter, string stage, string title, double from, double to) : IProgress<BuildProgress>
    {
        private (int Percent, string Message) _last = (-1, "");

        public void Report(BuildProgress progress)
        {
            var next = ((int)Math.Round(from + (to - from) * Math.Clamp(progress.Fraction, 0, 1)), $"{title}: {progress.Message}");
            if (next == _last) return;
            _last = next;
            reporter.Progress(stage, next.Item2, next.Item1);
        }
    }
}
