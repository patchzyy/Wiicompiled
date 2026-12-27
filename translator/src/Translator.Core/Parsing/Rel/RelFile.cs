using System.Buffers.Binary;
using System.Numerics;
using Translator.Core.IO;

namespace Translator.Core.Parsing.Rel;

public readonly record struct RelRelocation(
    uint ModuleId, RelocationType Type, int Section, uint Offset, int SymbolSection, uint Addend);

public sealed class RelFile
{
    private readonly byte[] _raw;
    private readonly List<RelImportEntry> _imports = [];

    private RelFile(string path, byte[] raw, bool floating)
    {
        _raw = raw;
        Name = Path.GetFileNameWithoutExtension(path);

        const int headerSize = 0x48; // version 2; version 3 adds one more field
        if (raw.Length < headerSize)
            throw NotARel("it is too small");

        Id = Word(0x00);
        var sectionCount = Word(0x0C);
        var sectionTable = Word(0x10);
        var importTable = Word(0x28);
        var importSize = Word(0x2C);
        if (!InFile(sectionTable, sectionCount * 8ul) || !InFile(importTable, importSize))
            throw NotARel("its tables are outside the file");

        // sections the game fills itself have no file offset
        var bssSize = Word(0x20);
        var dataEnd = sectionTable + sectionCount * 8;
        var sections = new List<RelSection>();
        for (var i = 0; i < sectionCount; i++)
        {
            var entry = sectionTable + (uint)i * 8;
            var offset = Word(entry) & ~1u;
            var size = Word(entry + 4);
            if (offset != 0 && !InFile(offset, size))
                throw NotARel($"section {i} is outside the file");
            if (offset == 0 && size > bssSize)
                throw NotARel($"section {i} is larger than its bss");
            if (offset != 0)
                dataEnd = Math.Max(dataEnd, offset + size);
            sections.Add(new RelSection(i, offset, size, (Word(entry) & 1) != 0));
        }

        for (var entry = importTable; entry < importTable + importSize; entry += 8)
            _imports.Add(new RelImportEntry(Word(entry), Word(entry + 4)));

        // a game that loads a module at a known address keeps the whole file there and puts bss in
        // the next 32-byte heap block. a floating module needs neither the relocations nor the gap.
        var fileEnd = floating ? dataEnd : AlignUp(checked(FileSize + 0x20), 0x20);
        var bssAlign = Word(0x1C) >= 2 ? Word(0x44) : 0;
        BssOffset = AlignUp(fileEnd, bssAlign == 0 ? 0x20 : bssAlign);
        Size = checked(BssOffset + bssSize);
        Sections = sections
            .Select(s => s.FileOffset == 0 && s.Size != 0 ? new RelSection(s.Index, BssOffset, s.Size, s.Executable) : s)
            .ToArray();

        // prolog, epilog and unresolved
        EntryPoints = Enumerable.Range(0, 3)
            .Where(i => raw[0x30 + i] != 0)
            .Select(i => Sections[raw[0x30 + i]].FileOffset + Word(0x34 + (uint)i * 4))
            .ToArray();
    }

    internal RelFile(RsoFile rso, uint id)
    {
        Name = Path.GetFileNameWithoutExtension(rso.Path);
        _raw = rso.Raw;
        Id = id;
        IsRso = true;
        var end = rso.Sections.Max(s => s.FileOffset == 0 ? 0u : s.Range.End);
        BssOffset = AlignUp(Math.Max(end, checked(Word(0x0C) + Word(8) * 8)), 32);
        Size = checked(BssOffset + rso.BssSize);
        Sections = rso.Sections.Select(s => s.FileOffset == 0 && s.Size != 0
            ? new RelSection(s.Index, BssOffset, s.Size, false) : s).ToArray();
        EntryPoints = rso.EntryPoints.Concat(rso.Exports
            .Where(s => s.Section < Sections.Count && Sections[(int)s.Section].Executable &&
                        s.Value < Sections[(int)s.Section].Size && (s.Value & 3) == 0)
            .Select(s => Sections[(int)s.Section].FileOffset + s.Value)).Distinct().ToArray();
    }

    public bool IsRso { get; }
    public string Name { get; }
    public uint Id { get; }
    public uint FileSize => (uint)_raw.Length;

    /// <summary>Bytes the module takes in memory, bss included.</summary>
    public uint Size { get; }
    public uint BssOffset { get; }
    public IReadOnlyList<RelSection> Sections { get; }

    /// <summary>Functions only the module header points to, as offsets into the module.</summary>
    public IReadOnlyList<uint> EntryPoints { get; }

    /// <param name="path">The decompressed .rel file.</param>
    /// <param name="floating">The game may load the module anywhere, so the translator picks its place.</param>
    public static RelFile Parse(string path, byte[] raw, bool floating = false) => new(path, raw, floating);

    public static RelFile Load(string path, bool floating = false) =>
        new(path, TrackedFs.ReadAllBytes(path), floating);

    public RelImage BuildImage(uint baseAddress) => RelLinker.Link([(this, baseAddress)])[0];

    /// <summary>The module's memory before relocation, with bss zeroed.</summary>
    internal byte[] BuildMemory()
    {
        var memory = new byte[Size];
        _raw.AsSpan(0, (int)Math.Min(FileSize, BssOffset)).CopyTo(memory);
        return memory;
    }

    internal IEnumerable<RelRelocation> ReadRelocations()
    {
        foreach (var import in _imports)
        {
            var section = 0;
            var offset = 0u;
            for (var entry = import.RelocationOffset; ; entry += 8)
            {
                var delta = Word(entry) >> 16;
                var type = (RelocationType)_raw[entry + 2];
                var symbolSection = _raw[entry + 3];
                if (type == RelocationType.R_RVL_STOP)
                    break;
                if (type == RelocationType.R_RVL_SECT)
                {
                    section = symbolSection;
                    offset = 0;
                    continue;
                }

                offset += delta;
                if (type is not (RelocationType.R_PPC_NONE or RelocationType.R_RVL_NONE))
                    yield return new(import.ModuleId, type, section, offset, symbolSection, Word(entry + 4));
            }
        }
    }

    internal static uint AlignUp(uint value, uint alignment) => BitOperations.IsPow2(alignment)
        ? checked((value + alignment - 1) & ~(alignment - 1))
        : throw new InvalidDataException($"Alignment must be a power of two (got 0x{alignment:X})");

    private uint Word(uint offset) => BinaryPrimitives.ReadUInt32BigEndian(_raw.AsSpan(checked((int)offset)));

    private bool InFile(uint offset, ulong size) => offset + size <= FileSize;

    private InvalidDataException NotARel(string why) =>
        new($"{Name} is not a usable .rel file: {why}. Compressed modules have to be decompressed first.");
}
