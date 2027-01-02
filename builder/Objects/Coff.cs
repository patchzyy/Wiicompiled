using System.Numerics;
using System.Text;

namespace WiiCompiled.Builder.Objects;

internal static class Coff
{
    private const ushort MachineAmd64 = 0x8664;
    private const ushort RelocationAddress32Nb = 3;
    private const uint InitializedData = 0x40;
    private const uint Readable = 0x40000000;
    private const int FileHeaderSize = 20;
    private const int SectionHeaderSize = 40;
    private const int RelocationSize = 10;
    private const int ShortName = 8;

    public static byte[] Build(IReadOnlyList<ObjectSection> sections)
    {
        using var file = new MemoryStream();
        using var writer = new BinaryWriter(file);
        var symbols = sections.SelectMany((section, index) => section.Symbols.Select(symbol => (symbol, Section: index + 1))).ToArray();
        var indexes = new Dictionary<ObjectSymbol, int>(ReferenceEqualityComparer.Instance);
        foreach (var (symbol, _) in symbols) indexes.Add(symbol, indexes.Count);

        var contents = FileHeaderSize + sections.Count * SectionHeaderSize;
        var symbolTable = contents + sections.Sum(section => section.Size + section.Relocations.Count * RelocationSize);

        writer.Write(MachineAmd64);
        writer.Write(checked((ushort)sections.Count));
        writer.Write(0); // no timestamp
        writer.Write(symbolTable);
        writer.Write(symbols.Length);
        writer.Write((ushort)0);
        writer.Write((ushort)0);

        foreach (var section in sections)
        {
            if (Encoding.ASCII.GetByteCount(section.Name) > ShortName)
                throw new ArgumentException($"{section.Name} is too long for a section.");
            WriteShortName(writer, section.Name);
            writer.Write(0);
            writer.Write(0);
            writer.Write(section.Size);
            writer.Write(contents);
            contents += section.Size;
            writer.Write(section.Relocations.Count == 0 ? 0 : contents);
            contents += section.Relocations.Count * RelocationSize;
            writer.Write(0);
            writer.Write(checked((ushort)section.Relocations.Count));
            writer.Write((ushort)0);
            writer.Write(InitializedData | Readable | (uint)(BitOperations.Log2((uint)section.Alignment) + 1) << 20);
        }
        foreach (var section in sections)
        {
            writer.Write(section.Data);
            foreach (var (offset, target) in section.Relocations)
            {
                writer.Write(offset);
                writer.Write(indexes[target]);
                writer.Write(RelocationAddress32Nb);
            }
        }

        using var strings = new MemoryStream();
        foreach (var (symbol, section) in symbols)
        {
            var name = Encoding.ASCII.GetBytes(symbol.Name);
            if (name.Length <= ShortName)
            {
                WriteShortName(writer, symbol.Name);
            }
            else
            {
                writer.Write(0);
                writer.Write(sizeof(int) + (int)strings.Length);
                strings.Write(name);
                strings.WriteByte(0);
            }
            writer.Write(symbol.Offset);
            writer.Write(checked((short)section));
            writer.Write((ushort)0);
            writer.Write((byte)(symbol.Global ? 2 : 3)); // external or static
            writer.Write((byte)0);
        }
        // the size counts itself
        writer.Write(sizeof(int) + (int)strings.Length);
        writer.Write(strings.ToArray());
        writer.Flush();
        return file.ToArray();
    }

    private static void WriteShortName(BinaryWriter writer, string name)
    {
        Span<byte> field = stackalloc byte[ShortName];
        field.Clear();
        Encoding.ASCII.GetBytes(name, field);
        writer.Write(field);
    }
}
