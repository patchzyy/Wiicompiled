using System.Text;

namespace WiiCompiled.Builder.Objects;

internal static class Elf
{
    public const ushort X64 = 62, Arm64 = 183;
    private const int FileHeaderSize = 64;
    private const int SectionHeaderSize = 64;
    private const int SymbolSize = 24;
    private const uint ProgramBits = 1;
    private const uint SymbolTable = 2;
    private const uint StringTable = 3;
    private const ulong Allocated = 2;

    private sealed record Header(string Name, uint Type, ulong Flags, long Offset, long Size, int Link, int Info, int Alignment, int EntrySize);

    public static byte[] Build(IReadOnlyList<ObjectSection> sections, ushort machine)
    {
        if (sections.Any(section => section.Relocations.Count != 0))
            throw new NotSupportedException("Only COFF objects can have relocations here.");

        using var file = new MemoryStream();
        using var writer = new BinaryWriter(file);
        writer.Write(new byte[FileHeaderSize]); // filled in at the end
        var headers = new List<Header> { new("", 0, 0, 0, 0, 0, 0, 0, 0) };

        foreach (var section in sections)
        {
            writer.Align(section.Alignment);
            headers.Add(new Header(section.Name, ProgramBits, Allocated, file.Position, section.Size, 0, 0, section.Alignment, 0));
            writer.Write(section.Data);
        }
        // without this section the linker makes the stack of the game executable
        headers.Add(new Header(".note.GNU-stack", ProgramBits, 0, file.Position, 0, 0, 0, 1, 0));

        var names = new Strings();
        var symbols = sections
            .SelectMany((section, index) => section.Symbols.Select(symbol => (Symbol: symbol, Section: index + 1)))
            .OrderBy(entry => entry.Symbol.Global) // locals have to be first
            .ToArray();
        writer.Align(8);
        var start = file.Position;
        writer.Write(new byte[SymbolSize]);
        foreach (var (symbol, section) in symbols)
        {
            writer.Write(names.Add(symbol.Name));
            writer.Write((byte)((symbol.Global ? 1 : 0) << 4 | 1)); // an object
            writer.Write((byte)0);
            writer.Write(checked((ushort)section));
            writer.Write((ulong)symbol.Offset);
            writer.Write((ulong)symbol.Size);
        }
        headers.Add(new Header(".symtab", SymbolTable, 0, start, file.Position - start, headers.Count + 1,
            1 + symbols.Count(entry => !entry.Symbol.Global), 8, SymbolSize));
        AddStrings(".strtab", names);

        var sectionNames = new Strings();
        foreach (var header in headers) sectionNames.Add(header.Name);
        sectionNames.Add(".shstrtab");
        AddStrings(".shstrtab", sectionNames);

        writer.Align(8);
        var headerTable = file.Position;
        foreach (var header in headers)
        {
            writer.Write(sectionNames.Add(header.Name));
            writer.Write(header.Type);
            writer.Write(header.Flags);
            writer.Write(0ul);
            writer.Write(header.Offset);
            writer.Write(header.Size);
            writer.Write(header.Link);
            writer.Write(header.Info);
            writer.Write((long)header.Alignment);
            writer.Write((long)header.EntrySize);
        }

        file.Position = 0;
        writer.Write(new byte[] { 0x7F, (byte)'E', (byte)'L', (byte)'F', 2, 1, 1, 0 }); // 64 bit, little-endian, version 1
        writer.Write(0ul);
        writer.Write((ushort)1); // relocatable
        writer.Write(machine);
        writer.Write(1);
        writer.Write(0ul);
        writer.Write(0ul);
        writer.Write(headerTable);
        writer.Write(0);
        writer.Write((ushort)FileHeaderSize);
        writer.Write((ushort)0);
        writer.Write((ushort)0);
        writer.Write((ushort)SectionHeaderSize);
        writer.Write(checked((ushort)headers.Count));
        writer.Write(checked((ushort)(headers.Count - 1)));
        writer.Flush();
        return file.ToArray();

        void AddStrings(string name, Strings strings)
        {
            var bytes = strings.ToArray();
            headers.Add(new Header(name, StringTable, 0, file.Position, bytes.Length, 0, 0, 1, 0));
            writer.Write(bytes);
        }
    }

    private sealed class Strings
    {
        private readonly MemoryStream _bytes = new();
        private readonly Dictionary<string, int> _offsets = new(StringComparer.Ordinal);

        public Strings() => Add("");

        public int Add(string value)
        {
            if (_offsets.TryGetValue(value, out var offset)) return offset;
            offset = (int)_bytes.Length;
            _bytes.Write(Encoding.ASCII.GetBytes(value));
            _bytes.WriteByte(0);
            return _offsets[value] = offset;
        }

        public byte[] ToArray() => _bytes.ToArray();
    }
}
