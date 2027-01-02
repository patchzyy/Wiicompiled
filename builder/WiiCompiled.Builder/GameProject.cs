namespace WiiCompiled.Builder;

/// <summary>a recomp.yml a developer chose instead of the automatic project.</summary>
/// <param name="Replaced">what a mod replaced in the code of the game files, if the project was made with one that does.</param>
/// <param name="Hash">recomp.yml pins every game file by its hash, so with the other two files this covers the whole project.</param>
internal sealed record GameProject(string Manifest, string Map, string? Replaced, string Assets, IReadOnlyList<string> Modules, string Hash)
{
    private const string ManifestName = "recomp.yml", MapName = "MAP.txt", ReplacedName = "replaced-code.txt";

    /// <summary>the projects of the other programs on the disc by name, which new-game puts next to this one.</summary>
    public IReadOnlyDictionary<string, GameProject> Programs { get; private init; } = new Dictionary<string, GameProject>();

    public static GameProject Read(string path, GameDisc disc, ModPack? mod)
    {
        // the translator makes sure that a program of the mod is really the one from this mod
        var main = Read(path, mod?.ChangesMain == true ? null : new[] { disc.Dol }, mod);
        var folder = Path.GetDirectoryName(main.Manifest)!;
        var programs = new SortedDictionary<string, GameProject>(StringComparer.Ordinal);
        foreach (var copies in disc.Programs.GroupBy(program => program.Name))
            if (Path.Combine($"{folder}-{copies.Key}", ManifestName) is var manifest && File.Exists(manifest))
                programs.Add(copies.Key, Read(manifest, copies.Any(program => mod?.Changes(program.Path) == true) ? null
                    : copies.Select(program => program.Hash).ToArray(), mod));

        var files = Path.Combine(disc.Root, "files");
        if (!programs.Values.Append(main).SelectMany(project => project.Modules).Any(IsRso) && Directory.Exists(files) &&
            Directory.EnumerateFiles(files, "*", SearchOption.AllDirectories).Any(IsRso))
            throw Unusable("it misses the RSO modules of your game");
        return main with { Programs = programs };
    }

    /// <param name="dols">hashes of the programs it can be for. null when the mod has its own.</param>
    private static GameProject Read(string path, string[]? dols, ModPack? mod)
    {
        if (!Path.GetFileName(path).Equals(ManifestName, StringComparison.OrdinalIgnoreCase))
            throw Unusable("choose the project's recomp.yml file");
        var manifest = Path.GetFullPath(path);
        var folder = Path.GetDirectoryName(manifest)!;
        var map = Path.Combine(folder, MapName);
        var replaced = Path.Combine(folder, ReplacedName);
        var assets = Path.Combine(folder, "Assets");
        var dol = Path.Combine(assets, "main.dol");
        foreach (var file in new[] { manifest, map, dol })
            if (!File.Exists(file)) throw Unusable($"{file} is missing");
        foreach (var entry in new[] { folder, manifest, map, replaced, assets }) RejectLink(entry);
        var hasReplaced = File.Exists(replaced);
        if (hasReplaced && mod == null)
            throw Unusable($"{folder} was made with a mod. Choose that mod too, or make the project again without it");
        if (dols?.Contains(Disk.Hash(dol)) == false)
            throw Unusable($"{dol} is not the one of your game. Choose a project for the same region and revision");

        var modules = FindModules(assets);
        return new GameProject(manifest, map, hasReplaced ? replaced : null, assets, modules, HashFiles(folder, hasReplaced));
    }

    private static string HashFiles(string folder, bool hasReplaced)
    {
        string[] names = hasReplaced ? [ManifestName, MapName, ReplacedName] : [ManifestName, MapName];
        return Disk.HashText(string.Join('\0', names.Select(name => File.ReadAllText(Path.Combine(folder, name)).ReplaceLineEndings("\n"))));
    }

    /// <summary>puts the project where the translator expects it.</summary>
    public void CopyTo(string folder)
    {
        Disk.Copy(Manifest, Path.Combine(folder, ManifestName));
        Disk.Copy(Map, Path.Combine(folder, MapName));
        if (Replaced != null) Disk.Copy(Replaced, Path.Combine(folder, ReplacedName));
        if (HashFiles(folder, Replaced != null) != Hash)
            throw new BuildException(BuildError.GameChanged, "The project's files changed while the game was being built. Try again.");
        var assets = Path.Combine(folder, "Assets");
        Disk.Copy(Path.Combine(Assets, "main.dol"), Path.Combine(assets, "main.dol"));
        foreach (var module in Modules) Disk.Copy(module, Path.Combine(assets, Path.GetRelativePath(Assets, module)));
    }

    private static List<string> FindModules(string assets)
    {
        var modules = new List<string>();
        var folders = new Stack<DirectoryInfo>([new DirectoryInfo(assets)]);
        while (folders.TryPop(out var folder))
            foreach (var entry in folder.EnumerateFileSystemInfos())
            {
                RejectLink(entry.FullName);
                if (entry is DirectoryInfo child) folders.Push(child);
                // some games call their modules .bin
                else if (GameDisc.IsModule(entry.Name) || GameDisc.ModuleExtension(entry.Name) == ".bin") modules.Add(entry.FullName);
            }
        return modules;
    }

    private static bool IsRso(string path) => GameDisc.ModuleExtension(path) == ".rso";

    private static void RejectLink(string path)
    {
        if (new FileInfo(path).LinkTarget != null) throw Unusable($"{path} is a link");
    }

    private static BuildException Unusable(string problem) => new(BuildError.GameUnusable, $"This project can't be used: {problem}.");
}
