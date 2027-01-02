using System.Security.Cryptography;
using System.Text;
using Translator.Core.IO;
using Translator.Core.Loading;

namespace Translator.Core.Mods.Packs;

/// <param name="Disc">An extracted disc. Its files folder may still be a link to an image.</param>
/// <param name="Pack">An sd card with a riivolution folder, or the pack's own folder on it with an xml folder.</param>
/// <param name="Previous">
/// An older description of the same pack. Hashes of files that didn't change since are reused, and a
/// choice it already had may be gone from the pack by now.
/// </param>
public sealed record PackRequest(
    string Disc, string Pack, IReadOnlyList<PackChoice> Choices, string? Name, string? Product, PackDescription? Previous);

/// <param name="Reason">Why an invalid file can't be used with this disc.</param>
public sealed record PackXml(string Path, bool Valid, string? Reason, RiivolutionXml? Xml);

/// <summary>Turns a Riivolution pack into a <see cref="PackDescription"/> for one disc.</summary>
public sealed class PackResolver
{
    // the two codes the cheat formats start and end with
    private static readonly byte[] CheatList = [0x00, 0xD0, 0xC0, 0xDE, 0x00, 0xD0, 0xC0, 0xDE];

    private readonly string _discRoot;
    private readonly string _gameId;
    private readonly int _disc;
    private readonly int _revision;
    private readonly PackFolder _pack;
    private readonly string _name;
    private readonly string? _subfolder;
    private readonly List<string> _warnings = [];
    // sorted, so the description doesn't depend on the order of the patches
    private readonly SortedSet<string> _files = new(StringComparer.Ordinal);
    private readonly HashSet<string> _codeFiles = new(StringComparer.Ordinal);
    private string? _config;

    /// <summary>Every patch file of the pack, in order, with the choices a player made in Riivolution.</summary>
    public IReadOnlyList<PackXml> Xmls { get; }

    public string Name => _name;

    public PackResolver(string disc, string pack)
    {
        _discRoot = FindDisc(disc);
        (_gameId, _disc, _revision) = ReadHeader(Path.Combine(_discRoot, "sys", "boot.bin"));
        var folder = Path.TrimEndingDirectorySeparator(Path.GetFullPath(pack));
        _name = Path.GetFileName(folder);
        (_pack, var xmlFolder) = FindRoot(folder);
        _subfolder = _pack.Root == folder ? null : _name;
        Xmls = _pack.List(xmlFolder).Where(static entry => !entry.IsDirectory &&
                Path.GetExtension(entry.Name).Equals(".xml", StringComparison.OrdinalIgnoreCase))
            .Select(entry => ReadXml(PackFolder.Join(xmlFolder, entry.Name))).ToArray();
        if (Xmls.Count == 0) throw new PackException("There is no Riivolution patch file (xml) in this folder.");
        ApplySaved();
    }

    public static PackDescription Resolve(PackRequest request)
    {
        var resolver = new PackResolver(request.Disc, request.Pack);
        return resolver.Resolve(request.Choices, request.Name, request.Product, request.Previous);
    }

    private PackDescription Resolve(
        IReadOnlyList<PackChoice> choices, string? name, string? product, PackDescription? previous)
    {
        var xmls = Xmls.Where(static file => file.Valid).ToArray();
        if (xmls.Length == 0)
            throw new PackException(Xmls.Count == 1 ? $"The mod can't be used with this game: {Xmls[0].Reason}."
                : $"The mod has nothing for this game ({_gameId}).");
        foreach (var file in Xmls.Where(static file => !file.Valid)) _warnings.Add($"{file.Path} is not used: {file.Reason}.");
        ApplyChoices(choices, product, previous);

        var patches = xmls.SelectMany(file => file.Xml!.ActivePatches(_gameId).Select(patch => (Patch: patch, XmlFolder: FolderOf(file.Path)))).ToArray();
        if (patches.Length == 0) throw new PackException("Nothing in this mod is turned on.");

        var tree = new DiscTree(TrackedFs.ReadAllBytes(SystemFile("fst.bin")), _gameId[3] == 'J', TrackedFs.FileStamp(SystemFile("main.dol")).Size);
        tree.Apply(patches, _pack);
        var memory = patches.SelectMany(entry => ReadMemory(entry.Patch, entry.XmlFolder)).ToList();
        foreach (var file in xmls) AddCodeFile(file.Path);
        if (_config is not null) AddCodeFile(_config);
        foreach (var piece in tree.Files.SelectMany(static file => file.Pieces))
            if (piece.File is { } used) _files.Add(used);

        var paths = _files.ToArray();
        var discFiles = ReadDiscFiles(tree, paths);
        // only the paths are needed to open them
        var unhashed = paths.Select(static path => new PackFile(path, 0, 0, "", false, [])).ToArray();
        var byPath = discFiles.ToDictionary(static file => file.Path, StringComparer.Ordinal);
        Stream Open(string path) => new PackStream(_discRoot, _pack.Root, unhashed, byPath[path]);
        var kamek = PackCode.TakeKamekLoader(memory, byPath.Keys, Open);
        if (product == PackDescription.RetroRewind && kamek is null)
            throw new PackException("The mod's code is not turned on, or a file of it is missing.");

        for (var i = 0; i < discFiles.Count; i++)
        {
            var file = discFiles[i];
            if (file.Path != kamek && !PackCode.IsCode(file.Path, () => Open(file.Path))) continue;
            discFiles[i] = byPath[file.Path] = file with { Code = true };
            foreach (var part in file.Parts) if (part.File is { } index) _codeFiles.Add(paths[index]);
        }

        var description = new PackDescription(
            PackDescription.CurrentSchema, name ?? _name, product, _gameId, _disc, _revision, _discRoot, _pack.Root,
            "", "", kamek,
            xmls.Select(static file => file.Path).ToArray(),
            xmls.SelectMany(static (file, i) => file.Xml!.Options.Select(option => new PackOption(
                i, option.Section, option.Id, option.Name, option.IsOn ? option.Selected : 0,
                option.IsOn ? option.Choices[(int)option.Selected - 1].Name : ""))).ToArray(),
            HashFiles(paths, previous), discFiles, memory, ReadSave(patches), _warnings) { Subfolder = _subfolder };
        return description.WithHashes(file =>
        {
            using var stream = description.Open(file);
            return ChecksumUtilities.ToHex(SHA256.HashData(stream));
        });
    }

    private string SystemFile(string name)
    {
        var path = Path.Combine(_discRoot, "sys", name);
        return TrackedFs.FileExists(path) ? path
            : throw new FileNotFoundException($"The extracted game has no sys/{name}. Extract it again.", path);
    }

    private static string FindDisc(string disc)
    {
        var folder = Path.TrimEndingDirectorySeparator(Path.GetFullPath(disc));
        return new[] { folder, Path.Combine(folder, "DATA") }
                .FirstOrDefault(static path => TrackedFs.FileExists(Path.Combine(path, "sys", "boot.bin")))
            ?? throw new DirectoryNotFoundException($"{folder} is not an extracted game, it has no sys/boot.bin.");
    }

    private static (string GameId, int Disc, int Revision) ReadHeader(string path)
    {
        using var stream = TrackedFs.OpenRead(path);
        Span<byte> header = stackalloc byte[8];
        stream.ReadExactly(header);
        var id = Encoding.ASCII.GetString(header[..6]);
        if (!id.All(char.IsAsciiLetterOrDigit)) throw new InvalidDataException($"Invalid game ID in {path}.");
        return (id, header[6], header[7]);
    }

    private static (PackFolder Pack, string XmlFolder) FindRoot(string folder)
    {
        static bool HasXml(PackFolder pack, string path) => pack.List(path).Any(static entry => !entry.IsDirectory &&
            entry.Name.EndsWith(".xml", StringComparison.OrdinalIgnoreCase));

        if (!TrackedFs.DirectoryExists(folder)) throw new DirectoryNotFoundException($"The mod's folder {folder} does not exist.");
        var card = new PackFolder(folder);
        if (card.Resolve("riivolution", "") is { } riivolution && HasXml(card, riivolution)) return (card, riivolution);
        if (card.Resolve("xml", "") is { } xml && HasXml(card, xml) && Path.GetDirectoryName(folder) is { } parent)
        {
            // the paths in the file start at the sd card, which this folder is on
            var pack = new PackFolder(parent);
            return (pack, PackFolder.Join(Path.GetFileName(folder), xml));
        }
        throw new PackException("This is not a Riivolution mod. Choose the folder that has \"riivolution\" in it.");
    }

    private PackXml ReadXml(string path)
    {
        try
        {
            var xml = RiivolutionXml.Parse(TrackedFs.ReadAllText(_pack.HostPath(path)));
            return xml.IsFor(_gameId, _disc, _revision)
                ? new PackXml(path, true, null, xml)
                : new PackXml(path, false, $"it is for another game or version than {_gameId}", xml);
        }
        catch (InvalidDataException ex)
        {
            return new PackXml(path, false, ex.Message, null);
        }
    }

    private void ApplySaved()
    {
        if (_pack.Resolve($"riivolution/config/{_gameId[..4]}.xml", "") is not { } path || !_pack.IsFile(path)) return;
        _config = path;
        var text = TrackedFs.ReadAllText(_pack.HostPath(path));
        try
        {
            foreach (var file in Xmls.Where(static file => file.Valid)) RiivolutionChoices.ApplySaved(file.Xml!, text);
        }
        catch (InvalidDataException ex)
        {
            // riivolution starts with the defaults too
            _warnings.Add($"The saved choices in {path} are not used: {ex.Message}.");
        }
    }

    /// <returns>Whether the pack has the option with this choice.</returns>
    public bool Apply(PackChoice choice) =>
        // every file that has it, so a section can be split over files
        Xmls.Where(file => file.Valid && choice.IsFor(file.Path)).Count(file => RiivolutionChoices.Apply(file.Xml!, choice)) != 0;

    private void ApplyChoices(IReadOnlyList<PackChoice> choices, string? product, PackDescription? previous)
    {
        // retro rewind has one switch for all of it, which is off in the file
        if (product == PackDescription.RetroRewind && choices.All(static choice => choice.Option != "Pack"))
            choices = [new PackChoice("", "Pack", 1), .. choices];
        foreach (var choice in choices)
        {
            if (Apply(choice)) continue;
            // an update of the mod can take away what a player once picked, but a new choice has to be right
            if (previous?.Options.FirstOrDefault(option => option.Choice == choice.Choice &&
                    choice.Names(option.Section, option.Id, option.Option) &&
                    choice.IsFor(previous.Xml.ElementAtOrDefault(option.Xml) ?? "")) is not { } old)
                throw new PackException($"The mod has no choice {choice.Choice} for \"{choice.Option}\".");
            _warnings.Add($"The mod no longer has \"{(old.Choice == 0 ? "off" : old.ChoiceName)}\" for \"{old.Option}\".");
        }
    }

    private static string FolderOf(string path) => path[..Math.Max(path.LastIndexOf('/'), 0)];

    private void AddCodeFile(string path)
    {
        _files.Add(path);
        _codeFiles.Add(path);
    }

    private IEnumerable<PackMemory> ReadMemory(RiivolutionPatch patch, string xmlFolder)
    {
        var root = patch.Root.Length == 0 ? xmlFolder : _pack.Resolve(patch.Root, xmlFolder) ?? xmlFolder;
        foreach (var memory in patch.Memory)
        {
            var value = memory.Value;
            if (memory.ValueFile.Length != 0)
            {
                if (_pack.Resolve(memory.ValueFile, root) is not { } path || !_pack.IsFile(path))
                {
                    // has no effect on a console either
                    _warnings.Add($"The mod's file {memory.ValueFile} is missing.");
                    continue;
                }
                value = TrackedFs.ReadAllBytes(_pack.HostPath(path));
                AddCodeFile(path);
            }
            if (value.AsSpan().IndexOf(CheatList) >= 0)
                throw new PackException("The mod uses a list of cheat codes, which WiiCompiled can't run.");
            // riivolution leaves these out as well
            if (value.Length == 0 || memory is { Offset: 0, Search: false } ||
                memory.Search && !memory.Ocarina && (memory.Original.Length == 0 || memory.Align == 0) ||
                memory.Ocarina && memory.Offset == 0) continue;
            yield return PackMemory.Create(
                memory.Ocarina ? PackMemory.Ocarina : memory.Search ? PackMemory.Search : PackMemory.Write,
                memory.Offset, value, memory.Original, memory.Align);
        }
    }

    private static List<PackDiscFile> ReadDiscFiles(DiscTree tree, string[] paths)
    {
        var files = new List<PackDiscFile>();
        foreach (var file in tree.Files.Where(static file => file.IsChanged).OrderBy(static file => file.Path, StringComparer.Ordinal))
            files.Add(new PackDiscFile(file.Path, file.Size, false, file.Pieces.Where(static piece => piece.Size != 0).Select(piece => piece.Source switch
            {
                PieceSource.Pack => new PackPart(PackPart.Pack, Array.BinarySearch(paths, piece.File!, StringComparer.Ordinal), piece.Offset, piece.Size),
                PieceSource.Disc => new PackPart(PackPart.Disc, null, piece.Offset, piece.Size),
                _ => new PackPart(PackPart.Zero, null, null, piece.Size)
            }).ToArray()));
        // the disc can have a file twice, and the game only sees the first
        return files.DistinctBy(static file => file.Path, StringComparer.OrdinalIgnoreCase).ToList();
    }

    private PackSave? ReadSave((RiivolutionPatch Patch, string XmlFolder)[] patches)
    {
        if (patches.FirstOrDefault(static entry => entry.Patch.Saves.Count != 0) is not { Patch: { } patch } entry) return null;
        var root = patch.Root.Length == 0 ? entry.XmlFolder : _pack.Resolve(patch.Root, entry.XmlFolder) ?? entry.XmlFolder;
        return _pack.Resolve(patch.Saves[0].External, root) is { } path ? new PackSave(path, patch.Saves[0].CopiesOriginal) : null;
    }

    private PackFile[] HashFiles(string[] paths, PackDescription? previous)
    {
        // code is always read again, so a changed file can't hide behind an old time
        var known = previous is null || previous.Root != _pack.Root ? new Dictionary<string, PackFile>()
            : previous.Files.ToDictionary(static file => file.Path, StringComparer.Ordinal);
        var files = new PackFile[paths.Length];
        Parallel.For(0, paths.Length, new ParallelOptions { MaxDegreeOfParallelism = Math.Clamp(Environment.ProcessorCount / 2, 1, 4) }, i =>
        {
            var path = paths[i];
            var isCode = _codeFiles.Contains(path);
            var (size, time) = TrackedFs.FileStamp(_pack.HostPath(path));
            var modified = new DateTimeOffset(time).ToUnixTimeMilliseconds();
            files[i] = !isCode && known.TryGetValue(path, out var old) && !old.Code && old.Size == size && old.Modified == modified
                ? old : Hash(path, modified, isCode);
        });
        return files;
    }

    private PackFile Hash(string path, long modified, bool isCode)
    {
        using var stream = TrackedFs.OpenRead(_pack.HostPath(path));
        using var whole = IncrementalHash.CreateHash(HashAlgorithmName.SHA256);
        var blocks = new List<string>();
        var buffer = new byte[PackDescription.BlockSize];
        long size = 0;
        while (stream.ReadAtLeast(buffer, buffer.Length, throwOnEndOfStream: false) is > 0 and var read)
        {
            var block = buffer.AsSpan(0, read);
            whole.AppendData(block);
            blocks.Add(ChecksumUtilities.Sha256Hex((ReadOnlySpan<byte>)block));
            size += read;
        }
        return new PackFile(path, size, modified, ChecksumUtilities.ToHex(whole.GetHashAndReset()), isCode, blocks);
    }
}
