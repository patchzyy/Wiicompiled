using Translator.Core.IO;
using Translator.Core.Mods.Packs;

/// <summary>The files of an extracted disc, the way the game sees them with a pack.</summary>
internal sealed class DiscContents
{
    private readonly PackDescription? _pack;
    private readonly Dictionary<string, PackDiscFile> _changed = new(StringComparer.OrdinalIgnoreCase);
    private DiscContents? _original;

    public string Root { get; }
    public string Files { get; }

    /// <inheritdoc cref="PackDescription.ProjectCode"/>
    public string? ProjectCode => _pack?.ProjectCode();

    /// <summary>Every file below the files folder with the separators of this computer, by its path on the disc.</summary>
    public IReadOnlyList<string> Paths { get; }

    public DiscContents(string root, PackDescription? pack)
    {
        Root = root;
        Files = Path.Combine(root, "files");
        _pack = pack;
        foreach (var file in pack?.DiscFiles.Where(static file => file.Code) ?? []) _changed.Add(file.Path, file);
        var paths = TrackedFs.DirectoryExists(Files)
            ? TrackedFs.EnumerateFiles(Files, "*", SearchOption.AllDirectories).Select(path => Path.GetRelativePath(Files, path)) : [];
        var known = paths.ToHashSet(StringComparer.OrdinalIgnoreCase);
        foreach (var path in _changed.Keys.Where(static path => path != DiscTree.MainProgram))
            known.Add(path.Replace('/', Path.DirectorySeparatorChar));
        // discovery order decides which copies survive and where the linker places them
        Paths = known.OrderBy(DiscPath, StringComparer.Ordinal).ToArray();
    }

    /// <summary>The disc without the pack.</summary>
    /// <exception cref="PackException">It misses the game's own version of a changed file.</exception>
    public DiscContents Original => _original ??= ReadOriginal();

    private DiscContents ReadOriginal()
    {
        // a linked disc only has some of its files, and the reader gives the modules in its archives
        var missing = _changed.Keys.Where(path => path != DiscTree.MainProgram && path != _pack!.Kamek && !Exists(path))
            .Except(DiscArchives.Names(Root), StringComparer.OrdinalIgnoreCase).ToArray();
        if (missing.Length != 0)
        {
            var table = TrackedFs.ReadAllBytes(Path.Combine(Root, "sys", "fst.bin"));
            var files = new DiscTree(table, _pack!.GameId[3] == 'J', 0).Files.Select(static file => file.Path);
            if (files.Intersect(missing, StringComparer.OrdinalIgnoreCase).FirstOrDefault() is { } path)
                throw new PackException($"The mod changes {path}, and the game's own version of it is missing. Add the game again from its disc image.");
        }
        return new DiscContents(Root, null);
    }

    /// <summary>Whether the disc itself has a file.</summary>
    public bool Exists(string path) => TrackedFs.FileExists(Path.Combine(Files, path));

    public static string DiscPath(string path) => path.Replace('\\', '/');

    public bool IsChanged(string path) => _changed.ContainsKey(DiscPath(path));

    /// <summary>Whether a pack changed a module of the program at <paramref name="program"/>, when that has a folder of its own.</summary>
    public bool HasChangedModules(string program)
    {
        var folder = DiscPath(program)[..(DiscPath(program).LastIndexOf('/') + 1)];
        return folder.Length > 0 && _changed.Keys.Any(changed => changed.StartsWith(folder, StringComparison.OrdinalIgnoreCase) &&
            !changed.EndsWith(".dol", StringComparison.OrdinalIgnoreCase));
    }

    public Stream Open(string path) => _changed.TryGetValue(DiscPath(path), out var file)
        ? _pack!.Open(file) : TrackedFs.OpenRead(Path.Combine(Files, path));

    public byte[] ReadAllBytes(string path) => _changed.TryGetValue(DiscPath(path), out var file)
        ? _pack!.ReadAllBytes(file) : TrackedFs.ReadAllBytes(Path.Combine(Files, path));

    public byte[] ReadProgram() => _changed.TryGetValue(DiscTree.MainProgram, out var file)
        ? _pack!.ReadAllBytes(file) : TrackedFs.ReadAllBytes(PackStream.HostPath(Root, DiscTree.MainProgram));
}
