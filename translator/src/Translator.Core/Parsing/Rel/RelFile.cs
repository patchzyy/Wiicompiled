using System.Buffers.Binary;
using System.Numerics;
using Translator.Core.IO;

namespace Translator.Core.Parsing.Rel;

public readonly record struct RelRelocation(
    uint ModuleId, RelocationType Type, int Section, uint Offset, int SymbolSection, uint Addend)
{
    internal uint? SdaBase { get; init; }
    internal bool IsRsoTarget { get; init; }
    internal bool IsDol => ModuleId == 0 && !IsRsoTarget;

    // rso patch offsets are file-relative, rel offsets are section-relative.
    internal uint ImageOffset(RelFile file) => file.IsRso ? Offset : file.Sections[Section].FileOffset + Offset;
}

public sealed class RelFile
{
    private readonly byte[] _raw;
    private readonly bool _floating;
    private readonly List<RelImportEntry> _imports = [];

    private RelFile(string name, byte[] raw, bool floating, uint address = 0)
    {
        _raw = raw;
        _floating = floating;
        Name = name;

        if (raw.Length < 0x40)
            throw NotARel("it is too small");

        var version = Word(0x1C);
        var headerSize = version switch
        {
            < 2 => 0x40u,
            2 => 0x48u,
            3 => 0x4Cu,
            _ => throw NotARel($"unsupported version {version}")
        };
        if (raw.Length < headerSize)
            throw NotARel("its header is truncated");

        Id = Word(0x00);
        var sectionCount = Word(0x0C);
        var sectionTable = Word(0x10);
        var importTable = Word(0x28);
        var importSize = Word(0x2C);
        if (!InFile(sectionTable, sectionCount * 8ul) || sectionCount != 0 && sectionTable < headerSize)
            throw NotARel("invalid section table");
        var tableEnd = Math.Max(headerSize, sectionTable + sectionCount * 8);
        if (!InFile(importTable, importSize) || importSize != 0 && importTable < tableEnd)
            throw NotARel("invalid import table");
        if (importSize % 8 != 0)
            throw NotARel("partial import entry");

        // the sdk records a single bss section in the header.
        var bssSize = Word(0x20);
        var hasBss = false;
        var dataEnd = tableEnd;
        var sections = new List<RelSection>();
        for (var i = 0; i < sectionCount; i++)
        {
            var entry = sectionTable + (uint)i * 8;
            var offsetAndFlags = Word(entry);
            var offset = offsetAndFlags & ~1u;
            var size = Word(entry + 4);
            if (i == 0 && (offsetAndFlags != 0 || size != 0))
                throw NotARel("section zero must be empty");
            if (offset != 0)
            {
                if (!InFile(offset, size) || size != 0 && offset < tableEnd)
                    throw NotARel($"invalid file range for section {i}");
                dataEnd = Math.Max(dataEnd, offset + size);
            }
            else if (size != 0)
            {
                if (hasBss || size > bssSize)
                    throw NotARel("expected a single section within the declared bss");
                hasBss = true;
            }
            sections.Add(new RelSection(i, offset, size, (offsetAndFlags & 1) != 0));
        }

        for (var entry = importTable; entry < importTable + importSize; entry += 8)
        {
            var start = Word(entry + 4);
            if (start < tableEnd || !InFile(start, 8) || start < importTable + importSize && start + 8 > importTable)
                throw NotARel("invalid relocation stream offset");
            _imports.Add(new RelImportEntry(Word(entry), start));
        }

        // a game that loads a module at a known address keeps the whole file there and puts bss in
        // the next 32-byte heap block. a floating module needs neither the relocations nor the gap.
        var fileEnd = floating ? dataEnd : AlignUp(checked(FileSize + 0x20), 0x20);
        var align = version >= 2 ? Word(0x40) : 0;
        var bssAlign = version >= 2 ? Word(0x44) : 0;
        if (align != 0 && !BitOperations.IsPow2(align))
            throw NotARel($"invalid module alignment 0x{align:X}");
        Alignment = Math.Max(align, bssSize == 0 ? 0 : bssAlign);
        BssOffset = AlignUp(checked(address + fileEnd), bssAlign == 0 ? 0x20 : bssAlign) - address;
        Size = checked(BssOffset + bssSize);
        Sections = sections
            .Select(s => s.FileOffset == 0 && s.Size != 0 ? new RelSection(s.Index, BssOffset, s.Size, s.Executable) : s)
            .ToArray();

        // prolog, epilog and unresolved
        var entries = new List<uint>(3);
        for (var i = 0; i < 3; i++)
        {
            var index = raw[0x30 + i];
            if (index == 0) continue;
            var offset = Word(0x34 + (uint)i * 4);
            if (index >= sections.Count || sections[index].FileOffset == 0 ||
                offset + 4ul > sections[index].Size || offset % 4 != 0)
                throw NotARel("entry point outside its section");
            entries.Add(sections[index].FileOffset + offset);
        }
        EntryPoints = entries;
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

    // an unlinked module: null list links and a section table right after the header
    public static bool HasHeader(ReadOnlySpan<byte> data)
    {
        if (data.Length < 0x4C || data[..4].IndexOfAnyExcept((byte)0) < 0 || data[4..12].IndexOfAnyExcept((byte)0) >= 0)
            return false;
        var table = BinaryPrimitives.ReadUInt32BigEndian(data[0x10..]);
        return BinaryPrimitives.ReadUInt32BigEndian(data[0x0C..]) is > 1 and < 256 &&
            table == BinaryPrimitives.ReadUInt32BigEndian(data[0x1C..]) switch { 1 => 0x40u, 2 => 0x48u, 3 => 0x4Cu, _ => uint.MaxValue };
    }

    public bool IsRso { get; }
    public string Name { get; }
    public uint Id { get; }

    // without a mapped section, unlink has no address to distinguish reused ids.
    public string Identity => IsRso || !Sections.Skip(1).Any(s => s.Size != 0)
        ? Id.ToString("X8")
        : Id.ToString("X8") + Convert.ToHexString(_raw.AsSpan(0x0C, (int)(Word(0x10) + Word(0x0C) * 8) - 0x0C));

    internal byte[] OriginalBytes => _raw;
    public uint FileSize => (uint)_raw.Length;

    /// <summary>Bytes the module takes in memory, bss included.</summary>
    public uint Size { get; }
    internal uint Alignment { get; }
    public uint BssOffset { get; }
    public IReadOnlyList<RelSection> Sections { get; }

    /// <summary>Functions only the module header points to, as offsets into the module.</summary>
    public IReadOnlyList<uint> EntryPoints { get; }

    /// <param name="path">The decompressed .rel file.</param>
    /// <param name="floating">The game may load the module anywhere, so the translator picks its place.</param>
    public static RelFile Parse(string path, byte[] raw, bool floating = false) =>
        new(Path.GetFileNameWithoutExtension(path), raw, floating);

    public static RelFile Load(string path, bool floating = false) =>
        Parse(path, TrackedFs.ReadAllBytes(path), floating);

    internal RelFile AtAddress(uint address)
    {
        if (IsRso || Word(0x1C) < 2) return this;
        var align = Word(0x40);
        if (align != 0 && address % align != 0)
            throw new InvalidDataException($"{Name} requires a load address aligned to 0x{align:X}.");
        var bssAlign = Word(0x44);
        return bssAlign != 0 && Size != BssOffset && (address + BssOffset) % bssAlign != 0
            ? new RelFile(Name, _raw, _floating, address) : this;
    }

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
        if (_imports.Count == 0) yield break;
        // older modules can put the import table after the relocation streams.
        var boundaries = _imports.Select(i => i.RelocationOffset)
            .Append(Word(0x28)).Append(FileSize).Distinct().Order().ToArray();
        // oslink uses the first stream per id, starting with the dol and ending with itself.
        var imports = _imports.DistinctBy(i => i.ModuleId)
            .OrderBy(i => i.ModuleId == 0 ? 0 : i.ModuleId == Id ? 2 : 1);
        foreach (var import in imports)
        {
            var end = boundaries[Array.BinarySearch(boundaries, import.RelocationOffset) + 1];
            var section = 0;
            var offset = 0ul;
            for (var entry = import.RelocationOffset; ; entry += 8)
            {
                if (entry + 8 > end)
                    throw NotARel($"unterminated relocation stream for module {import.ModuleId}");
                var delta = Word(entry) >> 16;
                var type = (RelocationType)_raw[entry + 2];
                var symbolSection = _raw[entry + 3];
                if (type == RelocationType.R_RVL_STOP)
                    break;
                if (type == RelocationType.R_RVL_SECT)
                {
                    if (symbolSection >= Sections.Count)
                        throw NotARel($"invalid relocation section {symbolSection}");
                    section = symbolSection;
                    offset = 0;
                    continue;
                }

                offset += delta;
                if (type is RelocationType.R_PPC_NONE or RelocationType.R_RVL_NONE or RelocationType.R_DOLPHIN_MRKREF)
                    continue;
                if (section == 0 || offset + RelLinker.PatchWidth(type) > Sections[section].Size)
                    throw NotARel($"relocation outside section {section} at 0x{offset:X}");
                yield return new(import.ModuleId, type, section, (uint)offset, symbolSection, Word(entry + 4));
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
