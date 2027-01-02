using Translator.Core.IO;

namespace Translator.Core.Mods.Packs;

/// <summary>
/// The sd card a pack sees. Paths inside it use forward slashes and have no leading one. Names are
/// found without regard to case, as on the card, and come back the way the host spells them.
/// </summary>
public sealed class PackFolder(string root)
{
    private readonly Dictionary<string, (string Name, bool IsDirectory)[]> _listings = new(StringComparer.Ordinal);

    public string Root { get; } = Path.GetFullPath(root);

    /// <summary>
    /// Follows a path of a patch file. One that starts with a slash counts from the top, others from
    /// <paramref name="folder"/>. The result need not exist. Null when no such path can exist.
    /// </summary>
    public string? Resolve(string path, string folder)
    {
        var result = path.StartsWith('/') ? "" : folder;
        var depth = 0;
        foreach (var element in path.Split('/', StringSplitOptions.RemoveEmptyEntries))
        {
            if (element == ".") continue;
            if (element == "..")
            {
                // a pack can't leave the folder the path started in
                if (depth-- == 0) return null;
                result = result[..Math.Max(result.LastIndexOf('/'), 0)];
                continue;
            }
            if (!IsFileName(element)) return null;
            depth++;
            result = Join(result, Find(result, element)?.Name ?? element);
        }
        return result;
    }

    public bool IsFile(string path) => Entry(path) is { IsDirectory: false };

    /// <summary>In a fixed order, so every computer resolves a pack the same way.</summary>
    public IReadOnlyList<(string Name, bool IsDirectory)> List(string folder)
    {
        if (_listings.TryGetValue(folder, out var known)) return known;
        return _listings[folder] = TrackedFs.ListDirectory(HostPath(folder))
            .Where(static entry => IsFileName(entry.Name))
            .OrderBy(static entry => entry.Name, StringComparer.OrdinalIgnoreCase)
            .ThenBy(static entry => entry.Name, StringComparer.Ordinal).ToArray();
    }

    public string HostPath(string path) => Path.Combine(Root, path.Replace('/', Path.DirectorySeparatorChar));

    public static string Join(string folder, string name) => folder.Length == 0 ? name : $"{folder}/{name}";

    // a backslash or colon means something else on windows, which would make a pack depend on the host
    private static bool IsFileName(string name) =>
        name.Any(static c => c != '.') && !name.Any(static c => c is '\\' or ':' || char.IsControl(c));

    private (string Name, bool IsDirectory)? Entry(string path)
    {
        var slash = path.LastIndexOf('/');
        return Find(path[..Math.Max(slash, 0)], path[(slash + 1)..]);
    }

    private (string Name, bool IsDirectory)? Find(string folder, string name)
    {
        (string Name, bool IsDirectory)? match = null;
        foreach (var entry in List(folder))
        {
            if (entry.Name == name) return entry;
            if (match is null && entry.Name.Equals(name, StringComparison.OrdinalIgnoreCase)) match = entry;
        }
        return match;
    }
}
