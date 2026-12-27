using System.Buffers.Binary;
using System.Text;

namespace Translator.Core.Parsing.Rel;

public readonly record struct RsoSymbol(string Name, uint Value, uint Section);
public readonly record struct RsoRelocation(uint Offset, uint Index, RelocationType Type, uint Addend, bool External);

public sealed class RsoFile
{
    private readonly uint _metadataStart;

    public string Path { get; }
    public byte[] Raw { get; }
    public IReadOnlyList<RelSection> Sections { get; }
    public uint BssSize { get; }
    public IReadOnlyList<uint> EntryPoints { get; }
    public IReadOnlyList<RsoSymbol> Exports { get; }
    public IReadOnlyList<RsoSymbol> Imports { get; }
    public IReadOnlyList<RsoRelocation> Relocations { get; }

    public static RsoFile Parse(string path, byte[] raw, bool sel) => new(path, raw, sel);

    private RsoFile(string path, byte[] raw, bool sel)
    {
        Path = path;
        Raw = raw;
        if (raw.Length < 0x58)
            throw Invalid("truncated header");
        var version = Word(0x18);
        if (version > 1)
            throw Invalid($"unsupported version {version}");

        var count = Word(8);
        var table = Word(0x0c);
        CheckRange(table, count * 8ul, "section table");
        _metadataStart = sel ? 0x58u : table + count * 8;
        CheckRange(Word(0x10), Word(0x14), "module name", _metadataStart);
        BssSize = Word(0x1c);
        if (BssSize > 128 * 1024 * 1024)
            throw Invalid("bss exceeds the runtime's mem2 size");
        var sections = new RelSection[count];
        var entrySections = raw.AsSpan(0x20, 3);
        var inferText = entrySections.IndexOfAnyExcept((byte)0) < 0;
        var hasBss = false;
        for (var i = 0; i < sections.Length; i++)
        {
            var entry = table + (uint)i * 8;
            var offset = Word(entry);
            var size = Word(entry + 4);
            if (i == 0 && (offset != 0 || size != 0))
                throw Invalid("section zero must be empty");
            if (offset == 0 && size != 0)
            {
                if (hasBss || size > BssSize)
                    throw Invalid("expected a single section within the declared bss");
                hasBss = true;
            }
            else if (offset != 0)
            {
                CheckRange(offset, size, "section");
                if (size != 0 && offset < table + count * 8ul && table < offset + size)
                    throw Invalid("section overlaps the section table");
            }

            // rso sections have no executable bit. data symbols can be exported too.
            var executable = !sel && offset != 0 && size != 0 &&
                (inferText || (i is > 0 and <= 255 && entrySections.Contains((byte)i)));
            if (executable) inferText = false;
            sections[i] = new RelSection(i, offset, size, executable);
        }
        Sections = sections;
        if (!sel && !sections.Any(s => s.Executable))
            throw Invalid("missing text section");

        var entries = new List<uint>(3);
        for (var i = 0; i < 3; i++)
        {
            var index = raw[0x20 + i];
            if (index == 0)
                continue;
            var offset = Word(0x24 + (uint)i * 4);
            if (index >= count || sections[index].FileOffset == 0 || offset + 4ul > sections[index].Size || offset % 4 != 0)
                throw Invalid("entry point outside its section");
            entries.Add(sections[index].FileOffset + offset);
        }
        EntryPoints = entries;

        Exports = ReadSymbols(0x40, exports: true, sel);
        Imports = ReadSymbols(0x4c, exports: false, sel);
        var relocations = new List<RsoRelocation>();
        ReadRelocations(0x30, external: false, relocations);
        ReadRelocations(0x38, external: true, relocations);
        Relocations = relocations;
    }

    private RsoSymbol[] ReadSymbols(uint header, bool exports, bool sel)
    {
        var stride = exports ? 16u : 12u;
        var (start, size) = Table(header, stride);
        var names = Word(header + 8);
        CheckRange(names, 0, "symbol names");
        var limit = (uint)Raw.Length;
        foreach (var other in new uint[] { 0x30, 0x38, 0x40, 0x48, 0x4c, 0x54 })
        {
            var next = Word(other);
            if (next > names && next < limit)
                limit = next;
        }

        var symbols = new List<RsoSymbol>((int)(size / stride));
        for (var i = 0; i < size / stride; i++)
        {
            var entry = start + (uint)i * stride;
            var name = names + (ulong)Word(entry);
            if (names < 0x58 || name >= limit)
                throw Invalid("symbol name outside its table");
            var bytes = Raw.AsSpan((int)name, (int)(limit - name));
            var length = bytes.IndexOf((byte)0);
            if (length <= 0)
                throw Invalid("empty or unterminated symbol name");

            // for imports the third word is a relocation list offset, not a section index
            var value = Word(entry + 4);
            var section = Word(entry + 8);
            if (!exports && !sel && (section > Word(0x3c) || section % 12 != 0))
                throw Invalid("import list offset outside the external relocation table");
            // debug builds retain names for stripped dwarf sections.
            if (exports && !sel && section < Sections.Count && Sections[(int)section].Size == 0 &&
                bytes[..length].StartsWith(".dwarf"u8)) continue;
            if (exports && section != 0xfff1 && !(sel && section == SelSections.ExtabIndex) &&
                (section >= Sections.Count || (!sel && value > Sections[(int)section].Size)))
                throw Invalid("export outside its section");
            symbols.Add(new RsoSymbol(Encoding.Latin1.GetString(bytes[..length]), value, section));
        }
        return symbols.ToArray();
    }

    private void ReadRelocations(uint header, bool external, List<RsoRelocation> result)
    {
        var (start, size) = Table(header, 12);
        uint previous = uint.MaxValue, groupStart = 0;
        for (var entry = start; entry < start + size; entry += 12)
        {
            var offset = Word(entry);
            var key = Word(entry + 4);
            var index = key >> 8;
            var type = (RelocationType)(byte)key;
            if (index != previous) groupStart = entry - start;
            previous = index;
            if (type == RelocationType.R_PPC_NONE)
                continue;
            if (external ? index >= Imports.Count : index != 0xfff1 && index >= Sections.Count)
                throw Invalid("invalid relocation index");
            if (external)
            {
                // the sdk walks from the import's offset until the index changes.
                var first = Imports[(int)index].Section;
                if (first < groupStart || first > entry - start)
                    throw Invalid("relocation outside its import list");
            }
            // sda21 can name any byte of the instruction.
            if (type == RelocationType.R_PPC_EMB_SDA21) offset &= ~3u;
            if (!ContainsPatch(offset, RelLinker.PatchWidth(type)))
                throw Invalid("relocation outside a file-backed section");
            if (!external && type == RelocationType.R_PPC_EMB_SDA21) continue;
            result.Add(new RsoRelocation(offset, index, type, Word(entry + 8), external));
        }
    }

    private bool ContainsPatch(uint offset, ulong width)
    {
        for (var i = 0; i < Sections.Count; i++)
        {
            var section = Sections[i];
            if (section.FileOffset != 0 && offset >= section.FileOffset && offset + width <= section.Range.End)
                return true;
        }
        return false;
    }

    private (uint Start, uint Size) Table(uint header, uint stride)
    {
        var start = Word(header);
        var size = Word(header + 4);
        CheckRange(start, size, "table", _metadataStart);
        if (size % stride != 0)
            throw Invalid("partial table entry");
        return (start, size);
    }

    private void CheckRange(uint offset, ulong size, string field, uint minimum = 0x58)
    {
        if (size > 0 && offset < minimum)
            throw Invalid($"{field} overlaps module metadata");
        if (offset + size > (ulong)Raw.Length)
            throw Invalid($"{field} outside the file");
    }

    private uint Word(uint offset) => BinaryPrimitives.ReadUInt32BigEndian(Raw.AsSpan((int)offset));
    private InvalidDataException Invalid(string why) => new($"{Path}: {why}.");
}
