using System.Text.Json;

namespace WiiCompiled.Builder;

/// <param name="Path">below the pack's root, with forward slashes.</param>
/// <param name="Code">the game was translated with it, so a change needs a new build.</param>
internal sealed record ModFile(string Path, long Size, string Sha256, bool Code);

/// <summary>a file of the disc the mod changes or adds.</summary>
/// <param name="Path">as the game sees it, below the files folder. the main program is sys/main.dol.</param>
/// <param name="Code">a program or module.</param>
internal sealed record ModDiscFile(string Path, bool Code);

/// <summary>the parts of the translator's pack.json that matter for a build.</summary>
/// <param name="Code">hash of everything in the pack that decides the translation.</param>
/// <param name="Content">hash of the whole pack.</param>
/// <param name="Kamek">the kamek module, if the pack has one.</param>
internal sealed record ModPack(int Schema, string Name, string? Product, string GameId, int Disc, int Revision, string Root,
    string Code, string Content, string? Kamek, IReadOnlyList<ModFile> Files, IReadOnlyList<ModDiscFile> DiscFiles)
{
    private const int KnownSchema = 1;
    private const string RetroRewind = "retro-rewind", MainProgram = "sys/main.dol";

    private static readonly JsonSerializerOptions Json = new() { PropertyNamingPolicy = JsonNamingPolicy.CamelCase };

    /// <summary>the pack's own folder when that was chosen instead of its sd card. the root is still the card.</summary>
    public string? Subfolder { get; init; }

    /// <summary>paths of the patch files.</summary>
    public IReadOnlyList<string>? Xml { get; init; }

    public bool IsRetroRewind => Product == RetroRewind;

    /// <summary>the mod has a main program of its own.</summary>
    public bool ChangesMain => DiscFiles.Any(file => file.Code && file.Path.Equals(MainProgram, StringComparison.OrdinalIgnoreCase));

    public bool Changes(string path) => ChangedCode.Contains(path, StringComparer.OrdinalIgnoreCase);

    /// <summary>paths of the changed programs and modules, without the main program and the mod's own module.</summary>
    public IEnumerable<string> ChangedCode => DiscFiles.Where(file => file.Code && file.Path != Kamek &&
        !file.Path.Equals(MainProgram, StringComparison.OrdinalIgnoreCase)).Select(file => file.Path);

    public static ModPack Read(string path)
    {
        ModPack? pack;
        try
        {
            using var file = File.OpenRead(path);
            pack = JsonSerializer.Deserialize<ModPack>(file, Json);
        }
        catch (Exception ex) when (ex is JsonException or FileNotFoundException or DirectoryNotFoundException)
        {
            throw new BuildException(BuildError.ModUnusable, $"The mod's description {path} can't be read.", ex);
        }
        if (pack is not { Schema: KnownSchema, Name.Length: > 0, GameId.Length: 6, Files: not null, DiscFiles: not null, Product: null or RetroRewind } ||
            !Disk.IsHash(pack.Code) || !Disk.IsHash(pack.Content) || !Path.IsPathFullyQualified(pack.Root ?? "") ||
            !pack.Files.All(IsUsable) || !pack.HasUsableSubfolder() || !pack.DiscFiles.All(file => file is { Path.Length: > 0 }))
            throw new BuildException(BuildError.ModUnusable, "The mod's description is not complete. Add the mod again.");
        return pack;
    }

    // the paths are used to write files, so they have to stay below the root
    private static bool IsUsable(ModFile? file) => file is { Path: not null, Size: >= 0 } && Disk.IsHash(file.Sha256) && IsBelowRoot(file.Path);

    private static bool IsBelowRoot(string path) =>
        !path.Contains('\\') && !path.Contains(':') && path.Split('/').All(part => part is not ("" or "." or ".."));

    // it makes the protected part of the root smaller, so it has to be the folder that was really chosen
    private bool HasUsableSubfolder() => Subfolder == null || IsBelowRoot(Subfolder) && !Subfolder.Contains('/') &&
        Xml is { Count: > 0 } && Xml.All(path => path?.StartsWith($"{Subfolder}/", StringComparison.Ordinal) == true);

    /// <summary>where the mod's files are. nothing may be built in there.</summary>
    public IReadOnlyList<string> FindLocations()
    {
        if (Subfolder == null) return [Disk.FullPath(Root)];
        // the rest of the card can hold anything, even the games. a patch can use files from there too.
        return this.Files.Select(file => file.Path).Where(path => !path.StartsWith($"{Subfolder}/", StringComparison.Ordinal))
            .Select(path => path.LastIndexOf('/') is > 0 and var end ? path[..end] : path)
            .Prepend(Subfolder).Distinct(StringComparer.Ordinal).Select(path => Disk.FullPath(Path.Combine(Root, path))).ToArray();
    }

    public void CheckGame(GameDisc disc)
    {
        if ((GameId, Disc, Revision) != (disc.Id, disc.Number, disc.Revision))
            throw new BuildException(BuildError.ModUnusable, $"{Name} was set up for another version of this game. Add the mod again.");
    }

    /// <summary>keeps what this build was made from, so a launcher can go back to it after the mod was updated.</summary>
    public void Save(string description, string? payload, string folder, CancellationToken ct)
    {
        Disk.Copy(description, Path.Combine(folder, "pack.json"));
        if (payload != null) Disk.Copy(payload, Path.Combine(folder, "payload.bin"));
        foreach (var file in this.Files.Where(file => file.Code))
        {
            ct.ThrowIfCancellationRequested();
            var copy = Path.Combine(folder, "files", file.Path);
            try { Disk.Copy(Path.Combine(Root, file.Path), copy); }
            catch (Exception ex) when (ex is FileNotFoundException or DirectoryNotFoundException) { throw Changed(file, ex); }
            if (Disk.Hash(copy) != file.Sha256) throw Changed(file);
        }
        File.WriteAllText(Path.Combine(folder, "index.json"), JsonSerializer.Serialize(new { Schema = 1, Root, this.Files }, BuildRecord.Json));
    }

    private BuildException Changed(ModFile file, Exception? inner = null) =>
        new(BuildError.ModUnusable, $"{file.Path} of {Name} changed while the game was being built. Try again.", inner);
}
