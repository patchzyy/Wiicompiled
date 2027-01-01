using System.Text.RegularExpressions;
using Translator.Core.IO;
using Translator.Core.Loading;
using Translator.Core.NewGame;

namespace Translator.Cli.Configuration;

/// <summary>
/// What a maintainer keeps for one version of a game in runtime/src/games/[first three letters of the id]/[id]-[revision]:
/// a recomp.yml and an optional map-fixes.txt. They only apply to the exact files they were made for.
/// </summary>
internal sealed partial record GameVersionFiles(
    string Name,
    IReadOnlyDictionary<string, uint> Addresses,
    Dictionary<string, TranslationProjectConfig.ProfileDto>? Profiles,
    IReadOnlyList<MapFix> Fixes)
{
    /// <summary>In the project folder, holds the name of the applied version. There is no file when none applied.</summary>
    public const string AppliedFileName = "game-version.txt";

    /// <summary>The version made for these files, or null. The modules are by path below the disc's files folder.</summary>
    public static GameVersionFiles? Find(string root, string gameId, string dolHash,
        IReadOnlyDictionary<string, byte[]> rels, IReadOnlyDictionary<string, byte[]> rsos, IReadOnlyDictionary<string, byte[]> sels)
    {
        var folder = Path.Combine(root, "runtime", "src", "games", gameId[..3]);
        if (!TrackedFs.DirectoryExists(folder)) return null;
        var versions = TrackedFs.EnumerateDirectories(folder)
            .Where(entry => FolderName().IsMatch(Path.GetFileName(entry)) &&
                Path.GetFileName(entry).StartsWith(gameId[..3], StringComparison.Ordinal) &&
                TrackedFs.FileExists(Path.Combine(entry, "recomp.yml")))
            .Order(StringComparer.Ordinal)
            .Select(entry => (Path: entry, Name: Path.GetFileName(entry),
                Manifest: TranslationProjectConfig.ReadManifest(Path.Combine(entry, "recomp.yml")))).ToArray();
        if (versions.Length == 0) return null;

        // a revised disc can still have the old revision in its header, so the name of the folder doesn't count
        var matches = versions.Where(version =>
            TranslationProjectConfig.Hash(version.Manifest.DolSha256, $"{version.Name} dol_sha256") == dolHash).ToArray();
        if (matches.Length == 0)
        {
            Console.WriteLine($"No version in games/{gameId[..3]} has this main.dol ({dolHash}). Using the automatic project.");
            return null;
        }
        if (matches.Length > 1)
            throw new InvalidDataException($"{string.Join(" and ", matches.Select(static match => match.Name))} have the same dol_sha256.");

        var (path, name, manifest) = matches[0];
        var manifestId = TranslationProjectConfig.Require(manifest.GameId, $"{name} game_id");
        var problem = manifestId == gameId ? null : $"it is for {manifestId} and this disc is {gameId}";
        problem ??= FindDifference(manifest.Rels, $"{name} rels", rels) ??
            FindDifference(manifest.Rsos, $"{name} rsos", rsos) ?? FindDifference(manifest.Sels, $"{name} sels", sels);
        if (problem is not null)
        {
            Console.WriteLine($"Not using {name}: {problem}. Using the automatic project.");
            return null;
        }

        var addresses = new Dictionary<string, uint>();
        foreach (var rel in manifest.Rels ?? [])
            if (TranslationProjectConfig.ParseOptionalUInt32(rel.Address, $"{name} {rel.Path} address") is { } address)
                addresses.Add(Module(rels, rel.Path!).Key, address);
        var fixes = Path.Combine(path, MapFixes.FileName);
        return new GameVersionFiles(name, addresses, manifest.Profiles, TrackedFs.FileExists(fixes) ? MapFixes.Read(fixes) : []);
    }

    private static string? FindDifference(IEnumerable<TranslationProjectConfig.BinaryInputDto?>? entries, string field,
        IReadOnlyDictionary<string, byte[]> files)
    {
        foreach (var (entry, index) in (entries ?? []).Select(static (entry, index) => (entry, index)))
        {
            var path = TranslationProjectConfig.Require(entry?.Path, $"{field}[{index}].path");
            var hash = TranslationProjectConfig.Hash(entry?.Sha256, $"{field}[{index}].sha256");
            var module = Module(files, path);
            if (module.Key is null) return $"{path} is not on this disc";
            if (ChecksumUtilities.Sha256Hex(module.Value) != hash) return $"{path} is different on this disc";
        }
        return null;
    }

    private static KeyValuePair<string, byte[]> Module(IReadOnlyDictionary<string, byte[]> files, string path) =>
        files.FirstOrDefault(file => file.Key.Replace('\\', '/').Equals(path.Replace('\\', '/'), StringComparison.OrdinalIgnoreCase));

    [GeneratedRegex("^[A-Z0-9]{6}-(0|[1-9][0-9]*)$", RegexOptions.CultureInvariant)]
    private static partial Regex FolderName();
}
