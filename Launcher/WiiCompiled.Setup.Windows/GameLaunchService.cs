using System.Diagnostics;
using WiiCompiled.Setup.Common;
using WiiCompiled.Setup.Products;

namespace WiiCompiled.Setup.Windows;

internal static class GameLaunchService
{
    private const int CancelledExitCode = 130;

    /// <summary>Starts an installed game with this process' environment and waits for it. Cancelling ends the game.</summary>
    public static async Task<int> LaunchAsync(ProductKind product, CancellationToken cancellationToken)
    {
        var installation = new Installation(AppContext.BaseDirectory);
        using var operation = InstallOperationLock.Acquire(installation.Root);
        // A portable installation the user moved is reconciled before anything is read from its
        // recorded location.
        PortableInstallHealing.HealMovedInstall(installation, new DelegatingInstallReporter(Console.Error.WriteLine));
        try
        {
            var state = await InspectForLaunchAsync(installation, product, new SdkTools(), cancellationToken);
            state.EnsureLaunchable();
            return await RunAsync(installation, product, state, cancellationToken);
        }
        catch (OperationCanceledException)
        {
            return CancelledExitCode;
        }
    }

    /// <summary>The same check WheelWizard gets, so a missing Retro Rewind folder fails here instead of
    /// starting a vanilla-looking game.</summary>
    internal static Task<ProductState> InspectForLaunchAsync(Installation installation, ProductKind product, SdkTools tools,
        CancellationToken cancellationToken) =>
        product == ProductKind.Base
            ? installation.InspectBaseAsync(tools, cancellationToken)
            : installation.InspectRetroRewindAsync(tools, null, cancellationToken);

    internal static void PrepareGameData(Installation installation)
    {
        if (!File.Exists(Path.Combine(installation.GameDataDirectory, "sys", "fst.bin")))
            throw new InvalidDataException("The installed Mario Kart Wii game data is missing. Run the installer again.");
        RuntimeConfiguration.EnsureDvdRoot(installation.ConfigPath, installation.GameDataDirectory);
    }

    internal static ProcessStartInfo CreateStartInfo(Installation installation, ProductKind product, ProductState state)
    {
        var info = new ProcessStartInfo
        {
            FileName = product == ProductKind.Base ? installation.BaseExecutable : installation.RetroExecutable,
            WorkingDirectory = installation.Folders.Of(product),
            UseShellExecute = false
        };
        // a game the player went back to may need the code files it was built from
        state.ApplyTo(info);
        return info;
    }

    private static async Task<int> RunAsync(Installation installation, ProductKind product, ProductState state,
        CancellationToken cancellationToken)
    {
        PrepareGameData(installation);
        using var process = Process.Start(CreateStartInfo(installation, product, state))
                            ?? throw new InvalidOperationException("Could not start the recomp.");
        await ProcessRunner.WaitForExitAsync(process, cancellationToken);
        return process.ExitCode;
    }
}
