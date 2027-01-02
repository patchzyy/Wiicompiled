using System.Diagnostics;
using System.Runtime.InteropServices;
using WiiCompiled.Setup.Products;

namespace WiiCompiled.Setup.Linux;

internal static class GameLauncher
{
    private const int Terminate = 15;
    private static readonly TimeSpan ClosingTime = TimeSpan.FromSeconds(5);

    /// <summary>Starts an installed game with this process' environment and waits for it. Cancelling ends the game.</summary>
    public static async Task<int> LaunchAsync(Installation installation, ProductKind kind, CancellationToken cancellationToken)
    {
        // held until the game ends, so no setup can change its files
        using var lease = installation.Open(out var state);
        var record = Installation.Record(state, kind)
                     ?? throw new InvalidOperationException($"{Installation.Profile(kind)} is not installed. Install it through Wheel Wizard first.");
        var product = await installation.InspectAsync(state, kind, null, cancellationToken);
        product.EnsureLaunchable();
        RuntimeConfiguration.EnsureDvdRoot(installation.ConfigPath, installation.GameData);
        var start = new ProcessStartInfo(Path.Combine(record.InstallDirectory, record.ExecutableName))
        {
            WorkingDirectory = record.InstallDirectory,
            UseShellExecute = false
        };
        product.ApplyTo(start);
        return await RunAsync(start, cancellationToken);
    }

    internal static async Task<int> RunAsync(ProcessStartInfo start, CancellationToken cancellationToken)
    {
        cancellationToken.ThrowIfCancellationRequested();
        using var process = Process.Start(start) ?? throw new InvalidOperationException("Could not start the game.");
        try
        {
            await process.WaitForExitAsync(cancellationToken);
            return process.ExitCode;
        }
        catch (OperationCanceledException)
        {
            // the game gets a moment to close itself
            _ = Kill(process.Id, Terminate);
            using var patience = new CancellationTokenSource(ClosingTime);
            try { await process.WaitForExitAsync(patience.Token); }
            catch (OperationCanceledException)
            {
                process.Kill(entireProcessTree: true);
                await process.WaitForExitAsync(CancellationToken.None);
            }
            throw;
        }
    }

    [DllImport("libc", EntryPoint = "kill", SetLastError = true)]
    private static extern int Kill(int pid, int signal);
}
