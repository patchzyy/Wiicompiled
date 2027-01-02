using System.ComponentModel;
using System.Diagnostics;
using System.Runtime.InteropServices;
using System.Text;

namespace WiiCompiled.Builder;

internal sealed record ToolCall(string Name, string Program, IReadOnlyList<string> Arguments, string Folder);

/// <param name="Errors">the last lines the tool wrote to its error output.</param>
/// <param name="OutOfMemory">the tool or the system gave up because there was no memory left.</param>
internal sealed record ToolResult(int ExitCode, IReadOnlyList<string> Errors, bool OutOfMemory = false);

/// <summary>runs a tool to its end. only throws when it could not do its work at all, see <see cref="ToolRunner"/>.</summary>
internal delegate Task<ToolResult> RunTool(ToolCall call, CancellationToken ct);

/// <summary>starts the tools of the sdk, writes what they say to the log and never leaves one behind.</summary>
/// <param name="log">has to be safe to write to from several threads.</param>
internal sealed class ToolRunner(TextWriter log) : IDisposable
{
    private const int KeptErrors = 20, StartAttempts = 5;
    private static readonly TimeSpan StartPause = TimeSpan.FromSeconds(1);

    // lld and .net read these, so a developer's shell could change what gets built
    private static readonly string[] Ignored =
        ["LINK", "_LINK_", "LIB", "LLD_REPRODUCE", "LLD_VERSION", "DOTNET_STARTUP_HOOKS", "DOTNET_ROOT"];

    private readonly ProcessJob? _job = OperatingSystem.IsWindows() ? new ProcessJob() : null;

    public async Task<ToolResult> RunAsync(ToolCall call, CancellationToken ct)
    {
        ct.ThrowIfCancellationRequested();
        Log($"> {call.Name} {string.Join(' ', call.Arguments)}");
        var clock = Stopwatch.StartNew();
        using var process = await StartAsync(call, ct).ConfigureAwait(false);
        // no tool reads anything, and a waiting one would hang the build
        process.StandardInput.Close();
        var errors = new Queue<string>();
        var output = Read(process.StandardOutput, null);
        var problems = Read(process.StandardError, errors);
        try
        {
            await process.WaitForExitAsync(ct).ConfigureAwait(false);
            await Task.WhenAll(output, problems).WaitAsync(ct).ConfigureAwait(false);
        }
        catch (OperationCanceledException)
        {
            await StopAsync(process).ConfigureAwait(false);
            throw;
        }
        Log($"{call.Name} ended with {process.ExitCode} after {clock.Elapsed.TotalSeconds:0.0} s");
        CheckStarted(call, process.ExitCode);
        return new ToolResult(process.ExitCode, [.. errors], RanOutOfMemory(process.ExitCode, errors));
    }

    private async Task<Process> StartAsync(ToolCall call, CancellationToken ct)
    {
        var start = new ProcessStartInfo(call.Program, call.Arguments)
        {
            WorkingDirectory = call.Folder,
            UseShellExecute = false,
            CreateNoWindow = true,
            RedirectStandardInput = true,
            RedirectStandardOutput = true,
            RedirectStandardError = true,
            StandardOutputEncoding = Encoding.UTF8,
            StandardErrorEncoding = Encoding.UTF8
        };
        foreach (var name in Ignored) start.Environment.Remove(name);
        for (var attempt = 1; ; attempt++)
        {
            try
            {
                var process = Process.Start(start)!;
                try { _job?.Add(process); }
                catch
                {
                    process.Kill();
                    process.Dispose();
                    throw;
                }
                return process;
            }
            catch (Win32Exception ex)
            {
                Log($"{call.Name} did not start: {ex.Message} ({ex.NativeErrorCode})");
                // security software can hold a new program for a moment
                if (!IsHeld(ex.NativeErrorCode) || attempt == StartAttempts) throw StartError(call, ex);
            }
            await Task.Delay(StartPause, ct).ConfigureAwait(false);
        }
    }

    private static bool IsHeld(int error) => OperatingSystem.IsWindows() ? error is 5 or 32 or 33 : error == 26;

    private static BuildException StartError(ToolCall call, Win32Exception error)
    {
        var missing = OperatingSystem.IsWindows() ? error.NativeErrorCode is 2 or 3 : error.NativeErrorCode == 2;
        var foreign = OperatingSystem.IsWindows() ? error.NativeErrorCode is 193 or 216
            : error.NativeErrorCode == 8 || OperatingSystem.IsMacOS() && error.NativeErrorCode == 86;
        if (missing) return Sdk.Damaged($"{call.Name} is missing", error);
        if (foreign) return Sdk.Damaged($"{call.Name} can't run on this system", error);
        return new BuildException(BuildError.FilesBlocked, OperatingSystem.IsWindows()
            ? $"Windows or your security software blocked {call.Name}. Allow it and try again."
            : $"{call.Name} can't be started from this folder. Move WiiCompiled to a drive that can run programs.", error);
    }

    // what the system says about a program that broke down before or while it worked
    private static void CheckStarted(ToolCall call, int exitCode)
    {
        var (damaged, cpu) = OperatingSystem.IsWindows()
            ? (unchecked((uint)exitCode) is 0xC0000135 or 0xC0000139 or 0xC000007B or 0xC0000142, unchecked((uint)exitCode) == 0xC000001D)
            // macos aborts a program when a library of it is missing
            : (exitCode == 127 || OperatingSystem.IsMacOS() && call.Arguments is ["--help"] && exitCode == 128 + 6, exitCode == 128 + 4);
        if (damaged) throw Sdk.Damaged($"{call.Name} can't start");
        if (cpu) throw new BuildException(BuildError.Unsupported, $"This processor can't run {call.Name}." +
            (RuntimeInformation.ProcessArchitecture == Architecture.X64 ? " WiiCompiled needs x86-64-v2." : ""));
    }

    private static bool RanOutOfMemory(int exitCode, IEnumerable<string> errors)
    {
        if (exitCode == 0) return false;
        // linux kills the biggest program. windows refuses memory, which ends a program with one of these.
        var stopped = OperatingSystem.IsWindows()
            ? unchecked((uint)exitCode) is 0xC0000017 or 0xC000009A or 0xC000012D or 0x8007000E : exitCode == 128 + 9;
        return stopped || errors.Any(line => line.Contains("out of memory", StringComparison.OrdinalIgnoreCase) ||
            line.Contains("OutOfMemoryException", StringComparison.Ordinal) ||
            line.Contains("bad_alloc", StringComparison.Ordinal) || line.Contains("bad allocation", StringComparison.Ordinal));
    }

    public static BuildException OutOfMemory() =>
        new(BuildError.OutOfMemory, "There was not enough memory to build this game. Close other programs and try again.");

    private async Task Read(StreamReader reader, Queue<string>? kept)
    {
        while (await reader.ReadLineAsync().ConfigureAwait(false) is { } line)
        {
            Log(line);
            if (kept == null || string.IsNullOrWhiteSpace(line)) continue;
            kept.Enqueue(line.Trim());
            if (kept.Count > KeptErrors) kept.Dequeue();
        }
    }

    private static async Task StopAsync(Process process)
    {
        try { process.Kill(entireProcessTree: true); }
        catch (Exception ex) when (ex is InvalidOperationException or Win32Exception or AggregateException) { }
        // its files stay in use until it is really gone
        using var limit = new CancellationTokenSource(TimeSpan.FromSeconds(10));
        try { await process.WaitForExitAsync(limit.Token).ConfigureAwait(false); }
        catch (OperationCanceledException) { }
    }

    private void Log(string line) => log.WriteLine(line);

    public void Dispose() => _job?.Dispose();
}
