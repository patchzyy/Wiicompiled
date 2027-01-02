using System.Security.Cryptography;
using System.Text;

namespace WiiCompiled.Builder;

/// <summary>file work that has to survive virus scanners, full disks and wrong paths.</summary>
internal static class Disk
{
    private const int Attempts = 20;
    private static readonly TimeSpan Pause = TimeSpan.FromMilliseconds(250);

    public static string FullPath(string path) => Path.TrimEndingDirectorySeparator(Path.GetFullPath(path));

    public static string Portable(string root, string path) => Path.GetRelativePath(root, path).Replace(Path.DirectorySeparatorChar, '/');

    public static bool IsInside(string root, string path)
    {
        var relative = Path.GetRelativePath(root, path);
        return !Path.IsPathRooted(relative) && relative != ".." &&
            !relative.StartsWith($"..{Path.DirectorySeparatorChar}", StringComparison.Ordinal);
    }

    public static bool IsEmptyOrMissing(string folder) =>
        !File.Exists(folder) && (!Directory.Exists(folder) || !Directory.EnumerateFileSystemEntries(folder).Any());

    public static string Hash(string path)
    {
        using var file = File.OpenRead(path);
        return Hex(SHA256.HashData(file));
    }

    public static string Hash(byte[] bytes) => Hex(SHA256.HashData(bytes));

    public static string HashText(string text) => Hex(SHA256.HashData(Encoding.UTF8.GetBytes(text)));

    private static string Hex(byte[] hash) => Convert.ToHexString(hash).ToLowerInvariant();

    public static bool IsHash(string? text) => text is { Length: 64 } && text.All(char.IsAsciiHexDigitLower);

    public static void Copy(string source, string target)
    {
        Directory.CreateDirectory(Path.GetDirectoryName(target)!);
        File.Copy(source, target);
        // files of a read-only sdk have to stay removable
        if (OperatingSystem.IsWindows()) File.SetAttributes(target, FileAttributes.Normal);
        else File.SetUnixFileMode(target, File.GetUnixFileMode(target) | UnixFileMode.UserWrite);
    }

    /// <summary>copies a file that is still being written to.</summary>
    public static void CopyShared(string source, string target)
    {
        using var input = new FileStream(source, FileMode.Open, FileAccess.Read, FileShare.ReadWrite);
        using var output = new FileStream(target, FileMode.CreateNew);
        input.CopyTo(output);
    }

    /// <param name="wanted">gets the path below the folder with forward slashes.</param>
    public static void CopyFolder(string source, string target, CancellationToken ct, Func<string, bool>? wanted = null)
    {
        foreach (var path in Directory.EnumerateFiles(source, "*", SearchOption.AllDirectories))
        {
            ct.ThrowIfCancellationRequested();
            var name = Portable(source, path);
            if (wanted?.Invoke(name) != false) Copy(path, Path.Combine(target, name));
        }
    }

    public static async Task DeleteFolderAsync(string folder, CancellationToken ct = default)
    {
        if (Directory.Exists(folder)) await RetryAsync(() => Directory.Delete(folder, recursive: true), ct).ConfigureAwait(false);
    }

    public static Task MoveFolderAsync(string source, string target, CancellationToken ct) =>
        RetryAsync(() => Directory.Move(source, target), ct);

    // scanners keep new programs open for a moment
    private static async Task RetryAsync(Action action, CancellationToken ct)
    {
        for (var attempt = 1; ; attempt++)
        {
            try
            {
                action();
                return;
            }
            catch (Exception ex) when (attempt < Attempts && IsBlocked(ex))
            {
                await Task.Delay(Pause, ct).ConfigureAwait(false);
            }
        }
    }

    public static bool IsFull(Exception error) => error is IOException && (error.HResult & 0xFFFF) is var code &&
        (OperatingSystem.IsWindows() ? code is 39 or 112 : code is 28 or 122);

    /// <summary>rust tools only tell it in their error text.</summary>
    public static bool IsFull(ToolResult result) =>
        result.Errors.Any(line => line.Contains(OperatingSystem.IsWindows() ? "(os error 112)" : "(os error 28)", StringComparison.Ordinal));

    public static bool IsBlocked(Exception error) => error is UnauthorizedAccessException ||
        error is IOException && OperatingSystem.IsWindows() && (error.HResult & 0xFFFF) is 5 or 32 or 33 or 145;

    /// <summary>free bytes for a folder that may not exist yet, or null when the system doesn't tell.</summary>
    public static long? FreeSpace(string folder)
    {
        try
        {
            while (!Directory.Exists(folder))
                if (Path.GetDirectoryName(folder) is { } parent) folder = parent;
                else return null;
            return new DriveInfo(folder).AvailableFreeSpace;
        }
        // network folders have no drive
        catch (Exception ex) when (ex is IOException or ArgumentException or UnauthorizedAccessException) { return null; }
    }
}
