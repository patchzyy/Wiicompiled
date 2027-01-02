using System.Text;
using System.Text.Encodings.Web;
using System.Text.Json;

namespace WiiCompiled.Builder.Cli;

/// <summary>tells a person or a launcher what happens. a launcher gets one json object per line.</summary>
internal sealed class Reporter(Stream output, bool json) : IProgress<BuildProgress>
{
    private static readonly JsonSerializerOptions Json = new()
    {
        PropertyNamingPolicy = JsonNamingPolicy.CamelCase, Encoder = JavaScriptEncoder.UnsafeRelaxedJsonEscaping
    };

    private readonly StreamWriter _output = new(output, new UTF8Encoding(false)) { AutoFlush = true, NewLine = "\n" };
    private readonly object _lock = new();

    public void Report(BuildProgress value) => Write($"[{value.Fraction * 100,3:0}%] {value.Message}",
        new { Type = "progress", Step = Name(value.Step), Fraction = Math.Round(value.Fraction, 4), value.Message });

    public void Result(BuildResult result)
    {
        if (result.Record.UnprovenKinds.Count > 0)
            Warn("unproven-code", $"This game uses {result.Record.UnprovenKinds.Count} kinds of machine code that were never tested. It may have errors, and online play is off.");
        foreach (var program in result.Record.SkippedPrograms)
            Warn("missing-program", $"A part of this game can't be played. The game skips it: {program}");
        var seconds = result.Seconds.ToDictionary(entry => Name(entry.Key), entry => Math.Round(entry.Value, 2));
        seconds["total"] = Math.Round(result.Seconds.Values.Sum(), 2);
        Write($"{Path.Combine(result.Folder, result.Executable)} is ready after {seconds["total"]} seconds.", new
        {
            Type = "result", result.Executable, Out = result.Folder, Build = Path.Combine(result.Folder, BuildRecord.FileName),
            result.Record.Fingerprint, Seconds = seconds
        });
    }

    public void Result(BuildFingerprint fingerprint) => Write(fingerprint.Value,
        new { Type = "fingerprint", Fingerprint = fingerprint.Value, fingerprint.GameId, Cpu = Sdk.LongName(fingerprint.Cpu) });

    public void Result(Sdk sdk, string cpu) => Write($"WiiCompiled {sdk.Info.Version} in {sdk.Root} is complete.",
        new { Type = "result", Sdk = sdk.Root, sdk.Info.Version, Cpu = cpu });

    public int Fail(BuildError error, string message, BuildStep? step = null, string? log = null)
    {
        Write($"error: {message}{(log == null ? "" : $"\nThe log is in {log}")}", new
        {
            Type = "error", Code = error.Code(), Step = step is { } value ? Name(value) : null, Message = message, Log = log, ExitCode = error.ExitCode()
        });
        return error.ExitCode();
    }

    private void Warn(string code, string message) => Write("warning: " + message, new { Type = "warning", Code = code, Message = message });

    private static string Name(BuildStep step) => step.ToString().ToLowerInvariant();

    private void Write(string text, object line)
    {
        lock (_lock)
        {
            // a launcher that went away must not end a build halfway with a strange error
            try { _output.WriteLine(json ? JsonSerializer.Serialize(line, Json) : text); }
            catch (IOException) { }
        }
    }
}
