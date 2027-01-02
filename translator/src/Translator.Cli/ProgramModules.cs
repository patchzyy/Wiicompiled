using System.Buffers.Binary;
using System.Text;
using Translator.Cli.Configuration;
using Translator.Core.Loading;
using Translator.Core.NewGame;
using Translator.Core.Parsing.Dol;
using Translator.Core.Parsing.Rel;

/// <summary>A dol of the disc. The main program has no path, the others are relative to the files folder.</summary>
internal sealed record DiscProgram(string Path, byte[] Bytes, DolFile Dol)
{
    /// <summary>The game's own version of it. The program itself when no pack changed it.</summary>
    public DiscProgram Original { get; init; } = null!;
    public string Hash => ChecksumUtilities.Sha256Hex(Bytes);
    public string Stem => System.IO.Path.GetFileNameWithoutExtension(Path).ToLowerInvariant();
    public string Folder => Path.Contains('/') ? Path[..Path.LastIndexOf('/')] : "";
    public bool Holds(string path) => Folder.Length > 0 && path.StartsWith(Folder + "/", StringComparison.OrdinalIgnoreCase);

    public static DiscProgram Load(string path, byte[] bytes)
    {
        using var stream = new MemoryStream(bytes, writable: false);
        var program = new DiscProgram(path, bytes, DolFile.Load(stream));
        return program with { Original = program };
    }
}

/// <summary>The modules one program of a disc uses, by their path below the files folder.</summary>
internal sealed class ProgramModules
{
    private readonly DolFile _dol;
    private readonly KeyValuePair<string, byte[]>[] _allRsos;
    private Dictionary<string, byte[]> _rels = [], _rsos = [];

    public IReadOnlyDictionary<string, byte[]> Rels => _rels;
    public IReadOnlyDictionary<string, byte[]> Rsos => _rsos;
    public Dictionary<string, byte[]> Sels { get; } = [];
    public IEnumerable<KeyValuePair<string, byte[]>> All => Rels.Concat(Rsos).Concat(Sels);

    /// <param name="programs">The programs next to the main one.</param>
    public ProgramModules(DiscContents disc, DiscProgram program, DolFile dol, IReadOnlyList<DiscProgram> programs)
    {
        _dol = dol;
        // a program in a folder of its own keeps its modules there
        DiscProgram? Owner(string path) => programs.Where(p => p.Holds(DiscContents.DiscPath(path))).MaxBy(p => p.Folder.Length);
        bool IsMine(string path) => (Owner(path)?.Folder ?? "") == program.Folder;
        var identities = new Dictionary<string, string>();
        if (disc.Paths.Count > 0)
        {
            void AddModule(string archive, string moduleName, byte[] data)
            {
                if (!IsMine(archive)) return;
                var target = moduleName.EndsWith(".rso", StringComparison.OrdinalIgnoreCase) ? _rsos : Sels;
                var asset = Path.Combine(archive, moduleName);
                if (!target.TryAdd(asset, data))
                    throw new InvalidDataException($"Duplicate module path: {asset}.");
            }
            foreach (var archive in disc.Paths.Where(path => path.EndsWith(".cpk", StringComparison.OrdinalIgnoreCase)))
                foreach (var (moduleName, data) in CpkModules.Read(() => disc.Open(archive)))
                    AddModule(archive, moduleName, data);
            var unnamed = new Dictionary<string, byte[]>();
            DiscArchives.Read(disc.Root, disc.IsChanged, AddModule, (path, data) =>
            {
                if (IsMine(path)) unnamed.Add(path, data);
            });
            var hasRsos = _rsos.Count > 0 || disc.Paths.Any(path =>
                ProjectInputs.UnwrappedPath(path).EndsWith(".rso", StringComparison.OrdinalIgnoreCase) && IsMine(path));
            var seen = new HashSet<string>(_rsos.Keys.Concat(Sels.Keys), StringComparer.OrdinalIgnoreCase);
            void AddRel(string asset, byte[] raw)
            {
                var (path, data) = ProjectInputs.Decode(asset, raw);
                if (IsReloResource(data))
                {
                    Console.WriteLine($"Skipping RELO resource: {asset}");
                    return;
                }
                var file = RelFile.Parse(path, data, floating: true);
                if (!identities.TryAdd(file.Identity, path))
                {
                    var first = identities[file.Identity];
                    if (!data.AsSpan().SequenceEqual(_rels[first]))
                        throw new InvalidDataException($"{first} and {path} both have module id {file.Id} and the same header but different contents.");
                    Console.WriteLine($"Skipping identical REL copy: {asset}");
                    return;
                }
                if (!seen.Add(path))
                    throw new InvalidDataException($"Duplicate module path: {path}.");
                _rels.Add(path, data);
            }

            // the motionplus movie player has a separate dol and its own module ids.
            var hasPlayer = program.Path.Length == 0 && dol.Sections.Any(s =>
            {
                var data = s.Data.Span;
                return data.StartsWith("sys/mpls_movie/player.dol\0"u8) || data.StartsWith("/sys/mpls_movie/player.dol\0"u8) ||
                    data.IndexOf("\0sys/mpls_movie/player.dol\0"u8) >= 0 || data.IndexOf("\0/sys/mpls_movie/player.dol\0"u8) >= 0;
            });
            foreach (var relative in disc.Paths)
            {
                var path = Path.Combine(disc.Files, relative);
                var unwrapped = ProjectInputs.UnwrappedPath(relative);
                var extension = Path.GetExtension(unwrapped).ToLowerInvariant();
                var archive = Path.GetFileName(unwrapped).Equals("rels.arc", StringComparison.OrdinalIgnoreCase);
                if (!IsMine(relative))
                {
                    if (extension is ".rel" or ".bin" or ".rso" or ".sel" || archive)
                        Console.WriteLine($"Skipping module for {Owner(relative)?.Path ?? "the main program"}: {relative}");
                    continue;
                }
                if ((extension is ".rel" or ".bin" || archive) && hasPlayer &&
                    DiscContents.DiscPath(relative).StartsWith("sys/mpls_movie/", StringComparison.OrdinalIgnoreCase))
                {
                    Console.WriteLine($"Skipping module for sys/mpls_movie/player.dol: {relative}");
                    continue;
                }
                if (archive)
                {
                    using var file = disc.Open(relative);
                    foreach (var (member, data) in RelArchive.Read(file, path))
                        AddRel(Path.Combine(relative, member.Replace('/', Path.DirectorySeparatorChar)), data);
                    continue;
                }
                if (extension == ".bin")
                {
                    using var file = disc.Open(relative);
                    if (DiscArchives.ReadRel(file) is { } rel) unnamed.Add(relative, rel);
                    continue;
                }
                if (extension is not (".rel" or ".rso" or ".sel"))
                {
                    var file = Path.GetFileName(unwrapped);
                    if (file.Contains(".rso.", StringComparison.OrdinalIgnoreCase) ||
                        hasRsos && file.Contains(".sel.", StringComparison.OrdinalIgnoreCase))
                        throw new InvalidDataException($"Unsupported RSO or SEL wrapper: {path}");
                    if (file.Contains(".rel.", StringComparison.OrdinalIgnoreCase))
                        Console.Error.WriteLine($"Skipping unsupported REL wrapper: {path}");
                    continue;
                }
                if (extension == ".sel" && !hasRsos)
                    continue;
                var bytes = disc.ReadAllBytes(relative);
                if (bytes.AsSpan().StartsWith("Yay0"u8) || bytes.AsSpan().StartsWith("BZh"u8) ||
                    bytes is [0x1F, 0x8B, ..])
                {
                    if (extension != ".rel")
                        throw new InvalidDataException($"Unsupported RSO or SEL wrapper: {path}");
                    Console.Error.WriteLine($"Skipping unsupported REL wrapper: {path}");
                    continue;
                }
                if (extension == ".rel")
                {
                    AddRel(relative, bytes);
                    continue;
                }
                if (!seen.Add(unwrapped))
                    throw new InvalidDataException($"Duplicate module path: {unwrapped}.");
                (extension == ".rso" ? _rsos : Sels).Add(relative, bytes);
            }
            // discs can ship debug builds of a renamed module, the dol names the one it loads
            foreach (var variants in unnamed.GroupBy(m => BinaryPrimitives.ReadUInt32BigEndian(RelCompression.Decode(m.Value))))
            {
                var kept = variants.ToDictionary();
                PreferReferenced(dol, kept);
                foreach (var (path, data) in kept.OrderBy(m => DiscContents.DiscPath(m.Key), StringComparer.Ordinal)) AddRel(path, data);
            }
        }

        if (programs.Count > 0 && _rsos.Count > 0) KeepOwnModules();
        _allRsos = _rsos.ToArray();
        RemoveCopies();
    }

    private void RemoveCopies()
    {
        var copies = new HashSet<string>();
        foreach (var (path, data) in _rsos.ToArray())
            if (!copies.Add(ChecksumUtilities.Sha256Hex(RelCompression.Decode(data)))) _rsos.Remove(path);
    }

    /// <summary>
    /// Puts the modules that are as large as in <paramref name="original"/> first, in both. The linker places
    /// them one after another, so those keep their addresses whatever a pack did to the others.
    /// </summary>
    public void AlignWith(ProgramModules original)
    {
        int Order(string path, Func<ProgramModules, IReadOnlyDictionary<string, byte[]>> kind, Func<KeyValuePair<string, byte[]>, (uint, uint)> size) =>
            !kind(this).TryGetValue(path, out var now) || !kind(original).TryGetValue(path, out var before) ? 2
                : size(new(path, now)) == size(new(path, before)) ? 0 : 1;
        Dictionary<string, byte[]> Sort(Dictionary<string, byte[]> modules, Func<string, int> order) =>
            modules.OrderBy(module => order(module.Key)).ToDictionary();
        int RelOrder(string path) => Order(path, static modules => modules.Rels,
            static module => ((uint)module.Value.Length, RelFile.Parse(module.Key, module.Value, floating: true).Size));
        int RsoOrder(string path) => Order(path, static modules => modules.Rsos, static module =>
        {
            var (name, data) = ProjectInputs.Decode(module.Key, module.Value);
            return ((uint)data.Length, RsoFile.Parse(name, data, sel: false).BssSize);
        });
        // both orders need the modules of both
        var (rels, rsos) = (Sort(_rels, RelOrder), Sort(_rsos, RsoOrder));
        (original._rels, original._rsos) = (Sort(original._rels, RelOrder), Sort(original._rsos, RsoOrder));
        (_rels, _rsos) = (rels, rsos);
    }

    /// <param name="addresses">Where the game always loads some of them.</param>
    public IReadOnlyDictionary<string, RelImage> Link(IReadOnlyDictionary<string, uint> addresses)
    {
        IReadOnlyList<RelImage> LinkAll() => RsoLinker.Link(_dol, _rels.Select(module => addresses.TryGetValue(module.Key, out var address)
                ? (RelFile.Parse(module.Key, module.Value), address)
                : (RelFile.Parse(module.Key, module.Value, floating: true), (uint?)null)),
            _rsos.Select(module => ProjectInputs.Decode(module.Key, module.Value)),
            Sels.Select(module => ProjectInputs.Decode(module.Key, module.Value)));

        // some discs contain competing debug and retail symbol tables. prefer a set named by the dol.
        IReadOnlyList<RelImage> images;
        try { images = LinkAll(); }
        catch (InvalidDataException) when (_rsos.Count > 0 && Sels.Count > 1)
        {
            if (PreferReferenced(_dol, Sels)) PreferReferenced(_dol, _rsos);
            else
            {
                // or the other programs weren't extracted with the rest of the disc
                foreach (var (path, data) in _allRsos) _rsos.TryAdd(path, data);
                if (!KeepOwnModules()) throw;
                RemoveCopies();
            }
            images = LinkAll();
        }
        if (_rsos.Count == 0) Sels.Clear();
        return _rels.Keys.Concat(_rsos.Keys).Zip(images).ToDictionary();
    }

    // a sel states the small data base of the one program its modules were linked for
    private bool KeepOwnModules()
    {
        static RsoFile Parse(KeyValuePair<string, byte[]> module, bool sel)
        {
            var (path, data) = ProjectInputs.Decode(module.Key, module.Value);
            return RsoFile.Parse(path, data, sel);
        }
        static string? Folder(string path) => Path.GetDirectoryName(path);

        var sda = BootRegisters.Read(_dol).SdaBase;
        var own = Sels.Select(sel => (sel.Key, File: Parse(sel, sel: true)))
            .Where(sel => sel.File.Exports.All(s => s.Name != "_SDA_BASE_" || s.Value == sda)).ToDictionary(sel => sel.Key, sel => sel.File);
        if (own.Count == Sels.Count) return false;

        var folders = Sels.Keys.ToLookup(Folder, own.ContainsKey);
        foreach (var path in _rsos.Keys.ToArray())
        {
            var folder = Folder(path);
            while (folder != null && !folders.Contains(folder)) folder = Folder(folder);
            if (folder != null && !folders[folder].Contains(true)) _rsos.Remove(path);
        }
        foreach (var path in Sels.Keys.Except(own.Keys).ToArray()) Sels.Remove(path);

        // a leftover of an older build can need functions the final program lost. the console can't link it either.
        var modules = _rsos.ToDictionary(rso => rso.Key, rso => Parse(rso, sel: false));
        while (true)
        {
            var names = own.Values.Concat(modules.Values).SelectMany(file => file.Exports).Select(s => s.Name).ToHashSet();
            var broken = modules.Where(m => m.Value.Imports.Any(s => !names.Contains(s.Name))).Select(m => m.Key).ToArray();
            if (broken.Length == 0) return true;
            foreach (var path in broken)
            {
                Console.WriteLine($"Skipping module that can't link: {path}");
                modules.Remove(path);
                _rsos.Remove(path);
            }
        }
    }

    private static bool PreferReferenced(DolFile dol, Dictionary<string, byte[]> files)
    {
        if (files.Count < 2) return false;
        var unused = files.Keys.Where(path =>
        {
            var name = Encoding.UTF8.GetBytes(Path.GetFileName(ProjectInputs.UnwrappedPath(path)) + "\0");
            return !dol.Sections.Any(s => s.HasData && s.Data.Span.IndexOf(name) >= 0);
        }).ToArray();
        if (unused.Length == 0 || unused.Length == files.Count) return false;
        foreach (var path in unused)
        {
            Console.WriteLine($"Skipping unreferenced module variant: {path}");
            files.Remove(path);
        }
        return true;
    }

    // some resource files also use .rel. their endian marker occupies the module's section count.
    private static bool IsReloResource(ReadOnlySpan<byte> data)
    {
        while (data.Length >= 20 && data.StartsWith("RELO"u8) && BinaryPrimitives.ReadUInt32BigEndian(data[12..]) == 0x44332211)
        {
            var size = BinaryPrimitives.ReadInt32BigEndian(data[4..]);
            if (size < 20 || size > data.Length) return false;
            if (size == data.Length) return true;
            data = data[size..];
        }
        return false;
    }
}
