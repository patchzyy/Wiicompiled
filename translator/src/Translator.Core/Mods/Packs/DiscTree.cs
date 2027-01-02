using System.Buffers.Binary;
using System.Text;
using Translator.Core.IO;

namespace Translator.Core.Mods.Packs;

public enum PieceSource
{
    /// <summary>The same file on the original disc.</summary>
    Disc,
    /// <summary>A file of the pack.</summary>
    Pack,
    Zero
}

/// <summary><paramref name="Size"/> bytes at <paramref name="Start"/> of a disc file.</summary>
/// <param name="File">The path in the pack folder, for a piece of the pack.</param>
/// <param name="Offset">Where the bytes start in their source.</param>
public sealed record DiscPiece(PieceSource Source, string? File, long Offset, long Start, long Size)
{
    public long End => Start + Size;

    public static DiscPiece Zeros(long start, long size) => new(PieceSource.Zero, null, 0, start, size);

    public DiscPiece Between(long start, long end) => this with
    {
        Offset = Source == PieceSource.Zero ? 0 : Offset + (start - Start),
        Start = start,
        Size = end - start
    };
}

public sealed class DiscFileNode
{
    private List<DiscPiece> _pieces;

    public string Path { get; }
    public long Size { get; private set; }
    public IReadOnlyList<DiscPiece> Pieces => _pieces;
    public bool IsChanged { get; private set; }

    internal DiscFileNode(string path, long size, bool isNew)
    {
        Path = path;
        Size = size;
        IsChanged = isNew;
        _pieces = size == 0 ? [] : [new DiscPiece(PieceSource.Disc, null, 0, 0, size)];
    }

    /// <summary>
    /// Puts <paramref name="size"/> bytes at <paramref name="start"/>: what <paramref name="available"/>
    /// has from <paramref name="offset"/>, then zeros. A resized file ends there, others only grow.
    /// </summary>
    internal void Replace(string external, long offset, long available, long start, long size, bool resize)
    {
        var end = start + size;
        if (end > uint.MaxValue) throw new PackException($"The mod makes the disc file {Path} larger than a disc can hold.");
        var pieces = _pieces.Where(piece => piece.Start < start)
            .Select(piece => piece.End > start ? piece.Between(piece.Start, start) : piece).ToList();
        if (start > Size) pieces.Add(DiscPiece.Zeros(Size, start - Size));
        var data = Math.Min(available, size);
        if (data > 0) pieces.Add(new DiscPiece(PieceSource.Pack, external, offset, start, data));
        if (size > data) pieces.Add(DiscPiece.Zeros(start + data, size - data));
        if (!resize)
            pieces.AddRange(_pieces.Where(piece => piece.End > end)
                .Select(piece => piece.Start < end ? piece.Between(end, piece.End) : piece));
        Size = resize ? end : Math.Max(Size, end);
        _pieces = pieces;
        IsChanged = true;
    }
}

/// <summary>
/// The files of a disc and what a pack makes of them. The patches work as in RiivolutionPatcher.cpp
/// of the Dolphin emulator (Copyright 2021 Dolphin Emulator Project, GPL-2.0-or-later).
/// </summary>
public sealed class DiscTree
{
    public const string MainProgram = "sys/main.dol";

    private sealed class Folder(string path)
    {
        public string Path { get; } = path;
        // in disc order, which decides between files of the same name
        public List<(string Name, Folder? Folder, DiscFileNode? File)> Entries { get; } = [];

        public int IndexOf(string name) =>
            Entries.FindIndex(entry => entry.Name.Equals(name, StringComparison.OrdinalIgnoreCase));
    }

    private readonly Folder _root = new("");

    public DiscFileNode Program { get; }

    /// <param name="fst">The disc's file table, sys/fst.bin.</param>
    public DiscTree(ReadOnlySpan<byte> fst, bool japanese, long programSize)
    {
        Program = new DiscFileNode(MainProgram, programSize, isNew: false);
        Encoding.RegisterProvider(CodePagesEncodingProvider.Instance);
        var encoding = Encoding.GetEncoding(japanese ? 932 : 1252);
        var folders = new Stack<(Folder Folder, uint End)>();
        var count = fst.Length < 12 ? 0 : BinaryPrimitives.ReadUInt32BigEndian(fst[8..]);
        if (count == 0 || count * 12UL > (ulong)fst.Length) throw new InvalidDataException("The disc's file table is damaged.");
        var names = fst[(int)(count * 12)..];
        folders.Push((_root, count));
        for (var i = 1u; i < count; i++)
        {
            while (folders.Peek().End == i) folders.Pop();
            var parent = folders.Peek();
            var entry = fst.Slice((int)i * 12, 12);
            var nameOffset = BinaryPrimitives.ReadUInt32BigEndian(entry) & 0xFFFFFF;
            var size = BinaryPrimitives.ReadUInt32BigEndian(entry[8..]);
            var length = nameOffset < names.Length ? names[(int)nameOffset..].IndexOf((byte)0) : -1;
            if (length <= 0) throw new InvalidDataException("The disc's file table has a damaged name.");
            var name = encoding.GetString(names.Slice((int)nameOffset, length));
            var path = PackFolder.Join(parent.Folder.Path, name);
            if (entry[0] == 0)
            {
                parent.Folder.Entries.Add((name, null, new DiscFileNode(path, size, isNew: false)));
                continue;
            }
            if (size <= i || size > parent.End) throw new InvalidDataException("The disc's file table has a damaged folder.");
            var folder = new Folder(path);
            parent.Folder.Entries.Add((name, folder, null));
            folders.Push((folder, size));
        }
    }

    public IEnumerable<DiscFileNode> Files
    {
        get
        {
            return Program.IsChanged ? Below(_root).Prepend(Program) : Below(_root);

            static IEnumerable<DiscFileNode> Below(Folder folder) => folder.Entries.SelectMany(entry =>
                entry.Folder is { } child ? Below(child) : [entry.File!]);
        }
    }

    /// <param name="patches">The patches that are on, in order, each with the folder of its xml.</param>
    public void Apply(IReadOnlyList<(RiivolutionPatch Patch, string XmlFolder)> patches, PackFolder pack)
    {
        // a root that can't exist leaves the folder of the xml
        string FolderOf(RiivolutionPatch patch, string xmlFolder) =>
            patch.Root.Length == 0 ? xmlFolder : pack.Resolve(patch.Root, xmlFolder) ?? xmlFolder;
        // dolphin gives these their own folder. only the main program matters here.
        DiscFileNode? SystemFile(string disc) =>
            disc.Equals("/main.dol", StringComparison.OrdinalIgnoreCase) ||
            disc.Equals("main.dol", StringComparison.OrdinalIgnoreCase) ? Program : null;

        // the system files of every patch come before the disc files of the first
        foreach (var (patch, xmlFolder) in patches)
        {
            var folder = FolderOf(patch, xmlFolder);
            foreach (var file in patch.SysFiles) ApplyFile(file, pack, folder, SystemFile);
            foreach (var entry in patch.SysFolders) ApplyFolder(entry, pack, folder, entry.Disc, entry.External, SystemFile);
        }
        foreach (var (patch, xmlFolder) in patches)
        {
            var folder = FolderOf(patch, xmlFolder);
            foreach (var file in patch.Files) ApplyFile(file, pack, folder, disc => FindTarget(disc, file.Create));
            foreach (var entry in patch.Folders)
                ApplyFolder(entry, pack, folder, entry.Disc, entry.External, disc => FindTarget(disc, entry.Create));
        }
    }

    private static void ApplyFile(RiivolutionFile patch, PackFolder pack, string folder, Func<string, DiscFileNode?> find)
    {
        // dolphin makes the empty file before it looks for the new bytes
        if (find(patch.Disc) is not { } target) return;
        if (pack.Resolve(patch.External, folder) is not { } external || !pack.IsFile(external)) return;
        var size = TrackedFs.FileStamp(pack.HostPath(external)).Size;
        var offset = Math.Min(patch.FileOffset, size);
        var available = size - offset;
        target.Replace(external, offset, available, patch.Offset & ~3u,
            patch.Length == 0 ? available : patch.Length, patch.Resize);
    }

    private static void ApplyFolder(RiivolutionFolder patch, PackFolder pack, string folder, string disc, string external,
        Func<string, DiscFileNode?> find)
    {
        if (pack.Resolve(external, folder) is not { } source) return;
        foreach (var (name, isDirectory) in pack.List(source))
        {
            var childDisc = Combine(disc, name);
            var childExternal = Combine(external, name);
            if (!isDirectory)
                ApplyFile(new RiivolutionFile(childDisc, childExternal, patch.Resize, patch.Create, 0, 0, patch.Length),
                    pack, folder, find);
            else if (patch.Recursive)
                ApplyFolder(patch, pack, folder, childDisc, childExternal, find);
        }

        static string Combine(string folder, string name) =>
            folder.Length == 0 ? name : (folder.EndsWith('/') ? folder[..^1] : folder) + "/" + name;
    }

    private DiscFileNode? FindTarget(string disc, bool create)
    {
        if (disc.StartsWith('/')) return FindPath(_root, disc[1..], create);
        return disc.Equals("main.dol", StringComparison.OrdinalIgnoreCase) ? Program : FindName(_root, disc);
    }

    private static DiscFileNode? FindPath(Folder folder, string path, bool create)
    {
        var elements = path.Split('/');
        if (elements.Any(static element => element is "" or "." or ".." || element.IndexOfAny(['\\', ':', '\0']) >= 0)) return null;
        foreach (var (element, isLast) in elements.Select((element, i) => (element, i == elements.Length - 1)))
        {
            var index = folder.IndexOf(element);
            if (index < 0)
            {
                if (!create) return null;
                var child = PackFolder.Join(folder.Path, element);
                folder.Entries.Add(isLast
                    ? (element, null, new DiscFileNode(child, 0, isNew: true))
                    : (element, new Folder(child), null));
                index = folder.Entries.Count - 1;
            }
            var entry = folder.Entries[index];
            if (isLast) return entry.File;
            if (entry.Folder is null) return null;
            folder = entry.Folder;
        }
        return null;
    }

    private static DiscFileNode? FindName(Folder folder, string name)
    {
        foreach (var entry in folder.Entries)
        {
            if (entry.Folder is { } child)
            {
                if (FindName(child, name) is { } found) return found;
            }
            else if (entry.Name.Equals(name, StringComparison.OrdinalIgnoreCase)) return entry.File;
        }
        return null;
    }
}
