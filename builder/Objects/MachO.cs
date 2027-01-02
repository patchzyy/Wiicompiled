using System.Text;

namespace WiiCompiled.Builder.Objects;

internal static class MachO
{
    private const int FileHeaderSize = 32;
    private const int SegmentSize = 72;
    private const int SectionSize = 80;
    private const int VersionSize = 24;
    private const int SymbolTableSize = 24;
    private const int DynamicSymbolsSize = 80;
    private const int SymbolSize = 16;
    private const int NameSize = 16;
    private const int ReadOnly = 1;
    private const uint Oldest = 12 << 16; // macos 12.0

    public static byte[] Build(IReadOnlyList<ObjectSection> sections)
    {
        if (sections.Any(section => section.Relocations.Count != 0))
            throw new NotSupportedException("Only COFF objects can have relocations here.");

        // the addresses of an object count through all of its sections
        var addresses = new long[sections.Count];
        long size = 0;
        for (var i = 0; i < sections.Count; i++)
        {
            size = Align(size, sections[i].Alignment);
            addresses[i] = size;
            size += sections[i].Size;
        }
        var symbols = sections
            .SelectMany((section, index) => section.Symbols.Select(symbol => (Symbol: symbol, Section: index)))
            .OrderBy(entry => entry.Symbol.Global) // locals have to be first
            .ToArray();
        var locals = symbols.Count(entry => !entry.Symbol.Global);

        var segment = SegmentSize + SectionSize * sections.Count;
        var commands = segment + VersionSize + SymbolTableSize + DynamicSymbolsSize;
        var data = Align(FileHeaderSize + commands, sections.Max(section => section.Alignment));
        var symbolTable = Align(data + size, 8);
        var strings = new MemoryStream();
        strings.WriteByte(0);

        using var file = new MemoryStream();
        using var writer = new BinaryWriter(file);
        writer.Write(0xFEEDFACF); // 64 bit, little-endian
        writer.Write(0x0100000C); // arm64
        writer.Write(0);
        writer.Write(1); // relocatable
        writer.Write(4);
        writer.Write(commands);
        writer.Write(0);
        writer.Write(0);

        writer.Write(0x19); // the only segment of an object has no name
        writer.Write(segment);
        writer.Write(new byte[NameSize]);
        writer.Write(0L);
        writer.Write(size);
        writer.Write(data);
        writer.Write(size);
        writer.Write(ReadOnly);
        writer.Write(ReadOnly);
        writer.Write(sections.Count);
        writer.Write(0);
        for (var i = 0; i < sections.Count; i++)
        {
            WriteName("__const");
            WriteName("__TEXT");
            writer.Write(addresses[i]);
            writer.Write((long)sections[i].Size);
            writer.Write(checked((int)(data + addresses[i])));
            writer.Write(int.Log2(sections[i].Alignment));
            writer.Write(new byte[24]);
        }

        writer.Write(0x32); // the system it is for
        writer.Write(VersionSize);
        writer.Write(1);
        writer.Write(Oldest);
        writer.Write(Oldest);
        writer.Write(0);

        var names = symbols.Select(entry => AddName(entry.Symbol.Name)).ToArray();
        writer.Write(2);
        writer.Write(SymbolTableSize);
        writer.Write(checked((int)symbolTable));
        writer.Write(symbols.Length);
        writer.Write(checked((int)symbolTable + symbols.Length * SymbolSize));
        writer.Write(checked((int)Align(strings.Length, 8)));

        writer.Write(0xB); // where the locals, globals and imports are
        writer.Write(DynamicSymbolsSize);
        writer.Write(0);
        writer.Write(locals);
        writer.Write(locals);
        writer.Write(symbols.Length - locals);
        writer.Write(symbols.Length);
        writer.Write(new byte[DynamicSymbolsSize - 7 * sizeof(int)]);

        for (var i = 0; i < sections.Count; i++)
        {
            writer.Align(sections[i].Alignment);
            writer.Write(sections[i].Data);
        }
        writer.Align(8);
        for (var i = 0; i < symbols.Length; i++)
        {
            var (symbol, section) = symbols[i];
            writer.Write(names[i]);
            writer.Write((byte)(0xE | (symbol.Global ? 1 : 0))); // defined in a section
            writer.Write(checked((byte)(section + 1)));
            writer.Write((ushort)0);
            writer.Write(addresses[section] + symbol.Offset);
        }
        writer.Write(strings.ToArray());
        writer.Align(8);
        writer.Flush();
        return file.ToArray();

        void WriteName(string name) => writer.Write(Encoding.ASCII.GetBytes(name.PadRight(NameSize, '\0')));

        // c names have an underscore in front on macos
        int AddName(string name)
        {
            var offset = checked((int)strings.Length);
            strings.Write(Encoding.ASCII.GetBytes($"_{name}\0"));
            return offset;
        }
    }

    private static long Align(long value, int alignment) => (value + alignment - 1) / alignment * alignment;
}
