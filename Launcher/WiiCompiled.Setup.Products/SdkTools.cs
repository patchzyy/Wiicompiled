using System.ComponentModel;
using System.Diagnostics;
using System.Text;
using WiiCompiled.Builder;
using WiiCompiled.Setup.Common;

namespace WiiCompiled.Setup.Products;

/// <param name="Errors">everything the tool wrote to its error output.</param>
public sealed record ToolOutput(int ExitCode, string Errors);

/// <summary>what a setup does with an sdk. tests replace parts of it.</summary>
public sealed record SdkTools
{
    public Func<BuildRequest, IProgress<BuildProgress>, CancellationToken, Task<BuildResult>> Build { get; init; } =
        (request, progress, ct) => GameBuilder.BuildAsync(request, progress, ct);

    public Func<BuildInputs, CancellationToken, Task<BuildFingerprint>> Fingerprint { get; init; } =
        (inputs, ct) => GameBuilder.FingerprintAsync(inputs, ct);

    /// <summary>makes sure that every file of an sdk is there, unchanged and allowed to run.</summary>
    public Func<string, CancellationToken, Task> Check { get; init; } = (folder, ct) => GameBuilder.CheckSdkAsync(folder, ct);

    /// <summary>runs the translator of an sdk, given by its path.</summary>
    public Func<string, IReadOnlyList<string>, CancellationToken, Task<ToolOutput>> Translate { get; init; } = RunAsync;

    public async Task CheckAsync(string sdk, CancellationToken ct)
    {
        try { await Check(sdk, ct); }
        catch (BuildException ex) { throw ToSetupError(ex); }
    }

    /// <summary>the same failure in the words and types both setups report.</summary>
    internal static Exception ToSetupError(BuildException error) => error.Error switch
    {
        BuildError.Cancelled => new OperationCanceledException(error.Message, error),
        BuildError.SdkDamaged => new ToolkitIntegrityException(error.Message, error),
        BuildError.NoSpace => new InsufficientDiskSpaceException(error.Message, error),
        BuildError.FilesBlocked when error.InnerException is { } inner && AppControlBlockedException.IsPolicyBlock(inner) =>
            new AppControlBlockedException(error.Message, error),
        BuildError.ModUnusable or BuildError.GameUnusable or BuildError.GameChanged => new InvalidDataException(error.Message, error),
        _ => new InvalidOperationException(error.Message, error)
    };

    private static async Task<ToolOutput> RunAsync(string program, IReadOnlyList<string> arguments, CancellationToken ct)
    {
        ct.ThrowIfCancellationRequested();
        var start = new ProcessStartInfo(program, arguments)
        {
            UseShellExecute = false,
            CreateNoWindow = true,
            RedirectStandardOutput = true,
            RedirectStandardError = true,
            StandardErrorEncoding = Encoding.UTF8
        };
        using var process = Start(start);
        var output = process.StandardOutput.ReadToEndAsync(ct);
        var errors = process.StandardError.ReadToEndAsync(ct);
        try
        {
            await process.WaitForExitAsync(ct);
            await output;
            return new ToolOutput(process.ExitCode, await errors);
        }
        catch (OperationCanceledException)
        {
            try { process.Kill(entireProcessTree: true); }
            catch (Exception ex) when (ex is InvalidOperationException or Win32Exception or AggregateException) { }
            await process.WaitForExitAsync(CancellationToken.None);
            throw;
        }
    }

    private static Process Start(ProcessStartInfo start)
    {
        try { return Process.Start(start)!; }
        catch (Win32Exception ex) when (AppControlBlockedException.IsPolicyBlock(ex))
        {
            throw new AppControlBlockedException(AppControlBlockedException.Describe(start.FileName), ex);
        }
        catch (Win32Exception ex)
        {
            throw new ToolkitIntegrityException($"{Path.GetFileName(start.FileName)} can't be started: {ex.Message}", ex);
        }
    }
}
