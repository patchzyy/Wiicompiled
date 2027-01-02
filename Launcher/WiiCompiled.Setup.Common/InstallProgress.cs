using System.Text.Json;

namespace WiiCompiled.Setup.Common;

/// <summary>
/// Where an installation reports what it is doing. Progress is coarse and monotonic; raw tool
/// output is a diagnostic, never progress, because it is unbounded and machine-hostile.
/// </summary>
public interface IInstallReporter
{
    void Progress(string stage, string message, int percent);
    void Diagnostic(string line);
}

/// <summary>Reports to a caller-supplied sink; used by console and maintenance commands.</summary>
public sealed class DelegatingInstallReporter : IInstallReporter
{
    private readonly Action<string> _sink;

    public DelegatingInstallReporter(Action<string> sink) => _sink = sink;

    public void Progress(string stage, string message, int percent) => _sink(message);
    public void Diagnostic(string line) => _sink(line);
}

/// <summary>
/// The <c>--progress-json</c> protocol: one JSON object per line on stdout, nothing else on stdout,
/// diagnostics on stderr. The terminal <c>result</c> line is written exactly once.
/// </summary>
public sealed class NdjsonInstallReporter : IInstallReporter
{
    private static readonly JsonSerializerOptions Options = new() { WriteIndented = false };
    private readonly string _version;
    private readonly Action<string>? _log;
    private readonly object _gate = new();
    private int _lastPercent;
    private bool _finished;

    public NdjsonInstallReporter(string version, Action<string>? log = null)
    {
        _version = version;
        _log = log;
    }

    public void Progress(string stage, string message, int percent)
    {
        lock (_gate)
        {
            if (_finished) return;
            // Percentages are clamped monotonic: a caller's progress bar must never walk backwards
            // because a later stage happened to estimate a lower number.
            _lastPercent = Math.Clamp(Math.Max(percent, _lastPercent), 0, 99);
            WriteLine(new { type = "progress", stage, message, percent = _lastPercent });
        }
        Log(message);
    }

    public void Diagnostic(string line)
    {
        Console.Error.WriteLine(line);
        Log(line);
    }

    public void Success(string installDirectory)
    {
        lock (_gate)
        {
            if (_finished) return;
            _finished = true;
            WriteLine(new { type = "result", success = true, version = _version, installDir = installDirectory });
        }
    }

    /// <param name="code">A stable reason a caller may act on; see <see cref="InstallFailureCodes"/>.</param>
    public void Failure(string error, string? code = null)
    {
        lock (_gate)
        {
            if (_finished) return;
            _finished = true;
            if (code is null) WriteLine(new { type = "result", success = false, error });
            else WriteLine(new { type = "result", success = false, error, code });
        }
        Log("FAILED: " + error);
    }

    private void Log(string message)
    {
        // A log write must not interrupt process output callbacks or the result protocol.
        try { _log?.Invoke(message); }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException) { }
    }

    /// <summary>
    /// The terminal result line is the caller's only completion signal, so no exit path may skip it.
    /// Callers invoke this from a finally block; it is a no-op once a result was already written.
    /// </summary>
    public void EnsureFinished(string errorIfUnfinished) => Failure(errorIfUnfinished);

    private static void WriteLine(object value)
    {
        Console.Out.WriteLine(JsonSerializer.Serialize(value, Options));
        Console.Out.Flush();
    }
}

/// <summary>Stable <c>code</c> values of a failed <c>result</c> line.</summary>
public static class InstallFailureCodes
{
    /// <summary>
    /// The installed toolkit is missing, unidentifiable or modified. Only applying the release's
    /// setup again (<c>--silent</c>) repairs it; product repair alone fails the same way every time.
    /// </summary>
    public const string ToolkitIntegrity = "toolkit-integrity";

    /// <summary>
    /// The selected disc image could not be read or decompressed. Verifying or redumping it fixes this;
    /// retrying with the same file fails the same way.
    /// </summary>
    public const string DamagedDiscImage = "damaged-disc-image";

    public const string DiskFull = "disk-full";
    public const string AppControlBlocked = "app-control-blocked";

    /// <summary>The code a failure carries, if it has one.</summary>
    public static string? For(Exception exception) => exception switch
    {
        AppControlBlockedException => AppControlBlocked,
        ToolkitIntegrityException => ToolkitIntegrity,
        _ when AppControlBlockedException.IsPolicyBlock(exception) => AppControlBlocked,
        InsufficientDiskSpaceException => DiskFull,
        IOException { HResult: unchecked((int)0x80070070) or unchecked((int)0x80070027) } => DiskFull,
        IOException { HResult: 28 } when !OperatingSystem.IsWindows() => DiskFull,
        _ when NodToolFailure.IsDiskFull(exception) => DiskFull,
        _ => NodToolFailure.IsDamagedImage(exception) ? DamagedDiscImage : null
    };
}

public sealed class InsufficientDiskSpaceException(string message, Exception? inner = null) : IOException(message, inner);

/// <summary>
/// The installed SDK is missing, damaged or changed, for example because antivirus software quarantined
/// one of its files. Only the release's setup can restore it.
/// </summary>
public sealed class ToolkitIntegrityException(string message, Exception? inner = null) : InvalidOperationException(message, inner);

public sealed class AppControlBlockedException(string message, Exception? inner = null)
    : InvalidOperationException(message, inner)
{
    public static bool IsPolicyBlock(Exception ex) =>
        ex is System.ComponentModel.Win32Exception { NativeErrorCode: 4551 or 1260 };

    public static string Describe(string tool) =>
        $"Windows App Control blocked {Path.GetFileName(tool)}. Check Smart App Control in Windows Security " +
        "or ask your administrator to allow the tool. You can also choose Dolphin in Wheel Wizard.";
}

/// <summary>Plain-text console reporting for a run without <c>--progress-json</c>.</summary>
public sealed class ConsoleInstallReporter : IInstallReporter
{
    private readonly Action<string>? _log;

    public ConsoleInstallReporter(Action<string>? log = null) => _log = log;

    public void Progress(string stage, string message, int percent)
    {
        Console.Out.WriteLine($"[{percent,3}%] {message}");
        _log?.Invoke(message);
    }

    public void Diagnostic(string line)
    {
        Console.Out.WriteLine(line);
        _log?.Invoke(line);
    }
}
