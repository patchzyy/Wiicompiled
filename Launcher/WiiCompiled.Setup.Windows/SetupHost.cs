using WiiCompiled.Setup.Common;
using WiiCompiled.Setup.Products;

namespace WiiCompiled.Setup.Windows;

/// <summary>Everything an operation uses outside its own folders. Self-tests replace parts of it.</summary>
internal sealed record SetupHost
{
    public SdkTools Tools { get; init; } = new();
    public DownloadPayload DownloadPayload { get; init; } = RetroWfcPayload.DownloadRetroWfcPayloadAsync;
    public Func<PayloadArchive> OpenPayload { get; init; } = PayloadArchive.OpenCurrent;

    /// <summary>Reads an image's header with the given nodtool.</summary>
    public Func<string, string, CancellationToken, Task<DiscHeader>> ReadDisc { get; init; } = InputValidation.ReadDiscHeaderAsync;

    /// <summary>Extracts an image with the given nodtool into a folder.</summary>
    public Func<string, string, string, IInstallReporter, CancellationToken, Task> ExtractDisc { get; init; } = ExtractDiscAsync;

    /// <summary>Tells Windows about a finished installation: its folder, state, whether it is portable, and whether it is new.</summary>
    public Action<string, InstallState, bool, bool> Integrate { get; init; } = (directory, state, portable, firstInstall) =>
    {
        if (!portable) ShellIntegration.RegisterUninstaller(directory, state);
        if (firstInstall) ShellIntegration.CreateShortcuts(directory);
    };

    private static async Task ExtractDiscAsync(string nodTool, string image, string destination, IInstallReporter reporter,
        CancellationToken cancellationToken)
    {
        var extraction = await ProcessRunner.RunAsync(nodTool, ["extract", Path.GetFullPath(image), destination, "-q"],
            line => { if (!string.IsNullOrWhiteSpace(line)) reporter.Diagnostic(line); }, cancellationToken);
        if (extraction.ExitCode != 0)
            throw NodToolFailure.Create("Game extraction failed.", extraction.CombinedOutput, image);
    }
}
