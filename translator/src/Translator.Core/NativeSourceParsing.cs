using Translator.Core.IO;
using System;
using System.Collections.Generic;
using System.Text;
using System.Text.RegularExpressions;

namespace Translator.Core;

internal sealed record NativeSourceFile(string FullPath, string RelativePath, string Content)
{
    // games/<first three letters of the game id>/ is only used for that game
    public string? GameFolder => RelativePath.Split('/') is ["games", var folder, _, ..] ? folder : null;
}

internal static class NativeSourceParsing
{
    /// <summary>The shared sources and every game folder, whatever is in it. Only maintainer tools want this.</summary>
    public static IReadOnlyList<NativeSourceFile> ReadDirectory(string directory) =>
        Read(directory, IsCpp);

    /// <summary>What one game is built from: the shared sources and its own folder, if it has one.</summary>
    public static IReadOnlyList<NativeSourceFile> ReadDirectory(string directory, string? gameFolder) =>
        Read(directory, relative => IsSource(relative, gameFolder));

    private static IReadOnlyList<NativeSourceFile> Read(string directory, Func<string, bool> include)
    {
        var root = Path.GetFullPath(directory);
        return Enumerate(root, include)
            .Order(StringComparer.OrdinalIgnoreCase)
            .Select(path => new NativeSourceFile(
                path,
                RelativePath(root, path),
                StripCommentsAndLiterals(TrackedFs.ReadAllText(path))))
            .ToArray();
    }

    /// <summary>Every file the scanner reads for one game; the native index digest covers exactly this set.</summary>
    public static IEnumerable<string> EnumerateSourcePaths(string root, string? gameFolder) =>
        Enumerate(root, relative => IsSource(relative, gameFolder));

    private static IEnumerable<string> Enumerate(string root, Func<string, bool> include) =>
        TrackedFs.DirectoryExists(root)
            ? TrackedFs.EnumerateFiles(root, "*.*", SearchOption.AllDirectories).Where(path => include(RelativePath(root, path)))
            : [];

    // a game folder can be someone's whole repository, so only its top level and src/ count.
    // runtime/cmake/GameFolders.cmake compiles the same files.
    private static bool IsSource(string relative, string? gameFolder)
    {
        var parts = relative.Split('/');
        if (parts[0] != "games") return IsCpp(relative);
        return gameFolder is not null && parts.Length > 2 && parts[1] == gameFolder &&
               (parts.Length == 3 || parts[2] == "src") && !parts.Skip(2).Any(static part => part.StartsWith('.')) &&
               Path.GetExtension(relative) is ".cpp" or ".h" or ".hpp" or ".inc";
    }

    private static bool IsCpp(string path) => Path.GetExtension(path).ToLowerInvariant() is ".cpp" or ".h" or ".hpp";

    public static string RelativePath(string root, string path) =>
        Path.GetRelativePath(root, path).Replace('\\', '/');

    public static IEnumerable<string> SplitArguments(string arguments)
    {
        var start = 0;
        var depth = 0;
        for (var index = 0; index < arguments.Length; index++)
        {
            var character = arguments[index];
            if (character is '(' or '[' or '<') depth++;
            else if (character is ')' or ']' or '>') depth = Math.Max(0, depth - 1);
            else if (character == ',' && depth == 0)
            {
                yield return arguments[start..index];
                start = index + 1;
            }
        }
        yield return arguments[start..];
    }

    public static bool IsFloatingPointValueArgument(string argument) =>
        !argument.Contains('*', StringComparison.Ordinal) &&
        !argument.Contains('&', StringComparison.Ordinal) &&
        Regex.IsMatch(argument, @"\b(float|double)\b", RegexOptions.CultureInvariant);

    public static string StripCommentsAndLiterals(string content)
    {
        var output = new StringBuilder(content.Length);
        var inLineComment = false;
        var inBlockComment = false;
        var inLiteral = false;
        var quote = '\0';
        for (var index = 0; index < content.Length; index++)
        {
            var character = content[index];
            var next = index + 1 < content.Length ? content[index + 1] : '\0';
            if (inLineComment)
            {
                if (character == '\n') { inLineComment = false; output.Append(character); }
                continue;
            }
            if (inBlockComment)
            {
                if (character == '*' && next == '/') { inBlockComment = false; index++; }
                continue;
            }
            if (inLiteral)
            {
                output.Append(' ');
                if (character == '\\' && index + 1 < content.Length) { output.Append(' '); index++; }
                else if (character == quote) inLiteral = false;
                continue;
            }
            if (character == '/' && next == '/') { inLineComment = true; index++; continue; }
            if (character == '/' && next == '*') { inBlockComment = true; index++; continue; }
            if (character == '\'' && IsDigitSeparator(content, index)) continue;
            if (character is '\'' or '"') { inLiteral = true; quote = character; output.Append(' '); continue; }
            output.Append(character);
        }
        return output.ToString();
    }

    // 60'000, but not the prefix of u8'a'
    private static bool IsDigitSeparator(string content, int index)
    {
        var start = index;
        while (start > 0 && (char.IsAsciiLetterOrDigit(content[start - 1]) || content[start - 1] == '\'')) start--;
        return start < index && char.IsAsciiDigit(content[start]);
    }
}
