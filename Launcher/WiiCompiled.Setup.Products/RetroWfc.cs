using System.Security.Cryptography;
using WiiCompiled.Setup.Common;

namespace WiiCompiled.Setup.Products;

public delegate Task<RetroWfcPayloadSnapshot> DownloadPayload(string uri, string folder, CancellationToken ct);

/// <summary>gets the signed online payload a Retro Rewind build contains.</summary>
public sealed class RetroWfc(IInstallReporter reporter)
{
    public DownloadPayload Download { get; init; } = RetroWfcPayload.DownloadRetroWfcPayloadAsync;

    /// <summary>null is the real key.</summary>
    public RSAParameters? SigningKey { get; init; }

    /// <summary>downloads the payload, or takes the one of the installed build when the service can't be reached.</summary>
    /// <param name="installed">the folder of the installed Retro Rewind.</param>
    /// <returns>the payload's file, in the scratch folder.</returns>
    public async Task<string> PrepareAsync(string gameId, string installed, string scratch, CancellationToken ct)
    {
        var folder = Path.Combine(scratch, "retro-wfc-payload");
        var file = Path.Combine(folder, RetroWfcPayload.PayloadRelativePath(gameId));
        try
        {
            await Download(RetroWfcPayload.PayloadUri(gameId), folder, ct);
            return file;
        }
        catch (Exception ex) when (!ct.IsCancellationRequested && ex is HttpRequestException or TimeoutException or IOException)
        {
            return Reuse(ProductInspector.InstalledPayload(installed), gameId, folder, file, ex);
        }
    }

    private string Reuse(string? installed, string gameId, string folder, string file, Exception failure)
    {
        InvalidOperationException Unavailable(string reason) => new(
            $"The Retro-WFC payload service is unavailable ({failure.Message.TrimEnd('.')}), and {reason} " +
            "Try again once the service is reachable.", failure);

        if (installed == null || !File.Exists(installed))
            throw Unavailable("this installation has no verified payload snapshot to fall back to.");
        try
        {
            Directory.CreateDirectory(Path.GetDirectoryName(file)!);
            File.Copy(installed, file, overwrite: true);
            RetroWfcPayload.ValidateStagedRetroWfcPayloadDirectory(folder, gameId, SigningKey);
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException or InvalidDataException)
        {
            throw Unavailable($"the installed payload snapshot could not be reused ({ex.Message.TrimEnd('.')}).");
        }
        reporter.Diagnostic("The Retro-WFC payload service is unavailable; reusing the installation's verified payload snapshot.");
        return file;
    }
}
