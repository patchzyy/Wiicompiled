using System.Text.RegularExpressions;

namespace WiiCompiled.Setup.Common;

/// <summary>
/// Turns the output of a failed `nodtool` run into the error both installers report. nodtool prints
/// coloured log lines, then <c>Failed: ...</c> and one <c>Caused by: ...</c> line per error source.
/// </summary>
public static partial class NodToolFailure
{
    private const string FullMarker = "WiiCompiled.DiskFull";
    private const string DamagedMarker = "WiiCompiled.DamagedDiscImage";

    public const string DamagedImageMessage =
        "The disc image is damaged or incomplete. Verify it in Dolphin (right-click the game > Properties > " +
        "Verify), or dump or convert it again, then retry.";

    /// <summary>
    /// A damaged image gets <see cref="DamagedImageMessage"/>, with nodtool's own explanation kept as the
    /// inner exception for the log; anything else is <paramref name="summary"/> followed by that explanation.
    /// </summary>
    public static InvalidDataException Create(string summary, string output, string imagePath) =>
        Create(summary, output, imagePath, (message, inner) => new InvalidDataException(message, inner));

    /// <summary>The same, as the exception type the caller already throws for a failed nodtool run.</summary>
    public static T Create<T>(string summary, string output, string imagePath, Func<string, Exception?, T> make)
        where T : Exception
    {
        var detail = Detail(output, imagePath);
        // The path ("compressed/... (compressed).rvz") says nothing about damage.
        var symptoms = string.IsNullOrEmpty(imagePath)
            ? detail
            : detail.Replace(imagePath, "", StringComparison.OrdinalIgnoreCase)
                .Replace(Path.GetFileName(imagePath), "", StringComparison.OrdinalIgnoreCase);
        var diskError = OperatingSystem.IsWindows() ? "(os error 112)" : "(os error 28)";
        if (symptoms.Contains(diskError, StringComparison.Ordinal))
        {
            var full = make("Not enough disk space to extract the game. Free up space and retry in Wheel Wizard.",
                new IOException("nodtool: " + detail));
            full.Data[FullMarker] = true;
            return full;
        }
        if (!LooksDamaged(symptoms))
            return make($"{summary} {detail}".Trim(), null);
        var exception = make(DamagedImageMessage, new IOException("nodtool: " + detail));
        exception.Data[DamagedMarker] = true;
        return exception;
    }

    internal static bool IsDiskFull(Exception exception) => exception.Data[FullMarker] is true;

    public static bool IsDamagedImage(Exception exception) => exception.Data[DamagedMarker] is true;

    /// <summary>nodtool's error lines without colour codes, log lines, or the image's directory.</summary>
    public static string Detail(string output, string imagePath)
    {
        var lines = AnsiEscape().Replace(output, "")
            .Split('\n', StringSplitOptions.TrimEntries | StringSplitOptions.RemoveEmptyEntries);
        var errors = lines.Where(line => line.StartsWith("Failed:", StringComparison.Ordinal) ||
                                         line.StartsWith("Caused by:", StringComparison.Ordinal)).ToList();
        var detail = string.Join(Environment.NewLine,
            errors.Count > 0 ? errors : lines.Where(line => !LogLine().IsMatch(line)));
        if (string.IsNullOrEmpty(imagePath)) return detail;
        var fullPath = Path.GetFullPath(imagePath);
        return detail.Replace(fullPath, Path.GetFileName(fullPath), StringComparison.OrdinalIgnoreCase);
    }

    // Disc format errors (an unknown or unsupported container) are not damage; read, decompression
    // and hash failures inside a recognised image are.
    private static bool LooksDamaged(string detail) =>
        (!detail.Contains("disc format error", StringComparison.OrdinalIgnoreCase) ||
         detail.Contains("WIA/RVZ hash mismatch", StringComparison.OrdinalIgnoreCase)) &&
        !detail.Contains("unsupported", StringComparison.OrdinalIgnoreCase) &&
        DamageSymptom().IsMatch(detail);

    [GeneratedRegex(@"\x1B\[[0-?]*[ -/]*[@-~]")]
    private static partial Regex AnsiEscape();

    [GeneratedRegex(@"^(TRACE|DEBUG|INFO|WARN)\b")]
    private static partial Regex LogLine();

    [GeneratedRegex(@"zstandard|zstd|lzma|bzip2|zlib|deflate|decompress|compressed|checksum|hash|crc|corrupt|" +
                    @"frame|fill whole buffer|unexpected end|end of file|\beof\b|size mismatch|packed junk",
        RegexOptions.IgnoreCase)]
    private static partial Regex DamageSymptom();
}
