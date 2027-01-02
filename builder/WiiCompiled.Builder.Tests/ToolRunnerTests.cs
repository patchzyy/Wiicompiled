using System.Diagnostics;
using Xunit;

namespace WiiCompiled.Builder.Tests;

public sealed class ToolRunnerTests : IDisposable
{
    private readonly StringWriter _log = new();
    private readonly ToolRunner _tools;

    public ToolRunnerTests() => _tools = new ToolRunner(TextWriter.Synchronized(_log));

    public void Dispose() => _tools.Dispose();

    private static ToolCall Shell(string command) => OperatingSystem.IsWindows()
        ? new ToolCall("shell", Path.Combine(Environment.SystemDirectory, "cmd.exe"), ["/d", "/c", command], Path.GetTempPath())
        : new ToolCall("shell", "/bin/sh", ["-c", command], Path.GetTempPath());

    [Fact]
    public async Task Output_goes_to_the_log_and_errors_come_back()
    {
        var result = await _tools.RunAsync(Shell("echo hello&& echo problem>&2&& exit 3"), default);
        Assert.Equal(3, result.ExitCode);
        Assert.Equal(["problem"], result.Errors);
        Assert.Contains("hello", _log.ToString());
        Assert.Contains("problem", _log.ToString());
    }

    [Fact]
    public async Task A_tool_the_system_stops_for_its_memory_is_told_apart()
    {
        var stopped = await _tools.RunAsync(Shell(OperatingSystem.IsWindows() ? "exit /b -1073741801" : "kill -9 $$"), default);
        Assert.True(stopped.OutOfMemory);
        Assert.True((await _tools.RunAsync(Shell("echo Out of memory.>&2&& exit 3"), default)).OutOfMemory);
        Assert.False((await _tools.RunAsync(Shell("echo problem>&2&& exit 3"), default)).OutOfMemory);
        Assert.False((await _tools.RunAsync(Shell("echo Out of memory.>&2"), default)).OutOfMemory);
    }

    [Fact]
    public async Task A_missing_tool_is_a_damaged_sdk()
    {
        var call = new ToolCall("fastgen", Path.Combine(Path.GetTempPath(), Guid.NewGuid().ToString("N")), [], Path.GetTempPath());
        Assert.Equal(BuildError.SdkDamaged, (await Assert.ThrowsAsync<BuildException>(() => _tools.RunAsync(call, default))).Error);
    }

    [Fact]
    public async Task Cancelling_stops_the_tool()
    {
        using var cancel = new CancellationTokenSource(TimeSpan.FromMilliseconds(500));
        var clock = Stopwatch.StartNew();
        var command = OperatingSystem.IsWindows() ? "ping -n 60 127.0.0.1" : "sleep 60";
        await Assert.ThrowsAnyAsync<OperationCanceledException>(() => _tools.RunAsync(Shell(command), cancel.Token));
        Assert.True(clock.Elapsed < TimeSpan.FromSeconds(30));
    }
}
