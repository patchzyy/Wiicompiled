using System;
using System.Collections.Generic;
using System.Collections.ObjectModel;
using System.IO;
using System.Linq;
using Translator.Core.IO;
using Translator.Core.Loading;

namespace Translator.Core.Parsing.Dol;

public sealed class DolFile
{
    private const int TextCount = 7;
    private const int DataCount = 11;
    private static readonly string[] TextNames = {".init", ".text", "text2", "text3", "text4", "text5", "text6"};
    private static readonly string[] DataNames = {"extab", "extabindex", ".ctors", ".dtors", ".rodata", ".data", ".sdata", ".sdata2", "data8", "data9", "data10"};

    private DolFile(IReadOnlyList<DolSection> sections, uint entryPoint, uint bssAddress, uint bssSize)
    {
        Sections = sections;
        EntryPoint = entryPoint;
        BssAddress = bssAddress;
        BssSize = bssSize;
        MemoryRange = sections.Select(section => section.Range).DefaultIfEmpty().Aggregate(AddressRange.Union);
    }

    public IReadOnlyList<DolSection> Sections { get; }
    public uint EntryPoint { get; }
    public uint BssAddress { get; }
    public uint BssSize { get; }
    public AddressRange MemoryRange { get; }

    public IEnumerable<DolSection> ExecutableSections => Sections.Where(s => s.IsExecutable);

    internal bool TryReadWord(uint address, out uint word)
    {
        word = 0;
        if ((address & 3) != 0)
            return false;

        // later sections overwrite earlier bytes, even for a partial overlap
        for (var i = 0; i < sizeof(uint); i++, address++)
        {
            var index = Sections.Count - 1;
            while (index >= 0 && (!Sections[index].HasData || !Sections[index].Range.Contains(address)))
                index--;
            if (index < 0)
                return false;

            var section = Sections[index];
            word = (word << 8) | section.Data.Span[(int)(address - section.VirtualAddress)];
        }
        return true;
    }

    /// <summary>This program with other contents. The entry point and the cleared memory stay the same.</summary>
    public DolFile WithSections(IReadOnlyList<DolSection> sections) => new(sections, EntryPoint, BssAddress, BssSize);

    public static DolFile Load(string path)
    {
        using var stream = TrackedFs.OpenRead(path);
        return Load(stream);
    }

    public static DolFile Load(Stream stream)
    {
        if (!stream.CanSeek)
        {
            throw new ArgumentException("DOL parsing requires a seekable stream", nameof(stream));
        }

        if (stream.Length is < 0xE4 or > uint.MaxValue)
            throw new InvalidDataException($"Invalid DOL file size 0x{stream.Length:X}.");

        using var reader = new BigEndianBinaryReader(stream, leaveOpen: true);

        var textOffsets = ReadArray(reader, offset: 0x00, count: TextCount);
        var dataOffsets = ReadArray(reader, offset: 0x1C, count: DataCount);
        var textAddresses = ReadArray(reader, offset: 0x48, count: TextCount);
        var dataAddresses = ReadArray(reader, offset: 0x64, count: DataCount);
        var textSizes = ReadArray(reader, offset: 0x90, count: TextCount);
        var dataSizes = ReadArray(reader, offset: 0xAC, count: DataCount);

        reader.Seek(0xD8, SeekOrigin.Begin);
        var bssAddress = reader.ReadUInt32();
        var bssSize = reader.ReadUInt32();
        var entryPoint = reader.ReadUInt32();

        var sections = new List<DolSection>();

        for (var i = 0; i < TextCount; i++)
            AddSection(i, TextNames[i], SectionKind.Text, textOffsets[i], textAddresses[i], textSizes[i]);

        for (var i = 0; i < DataCount; i++)
            AddSection(i, DataNames[i], SectionKind.Data, dataOffsets[i], dataAddresses[i], dataSizes[i]);

        AddSection(sections.Count, ".bss", SectionKind.Bss, 0, bssAddress, bssSize);
        return new DolFile(new ReadOnlyCollection<DolSection>(sections), entryPoint, bssAddress, bssSize);

        void AddSection(int index, string name, SectionKind kind, uint offset, uint address, uint size)
        {
            if (size == 0)
                return;
            if (size > uint.MaxValue - address)
            {
                throw new InvalidDataException(
                    $"DOL section {name} at 0x{address:X8} with size 0x{size:X} exceeds the address space.");
            }

            var data = kind == SectionKind.Bss ? ReadOnlyMemory<byte>.Empty : ReadSectionData(stream, offset, size);
            sections.Add(new DolSection(index, name, kind, offset, address, size, data));
        }
    }

    private static uint[] ReadArray(BigEndianBinaryReader reader, int offset, int count)
    {
        reader.Seek(offset, SeekOrigin.Begin);
        var values = new uint[count];
        for (var i = 0; i < count; i++)
        {
            values[i] = reader.ReadUInt32();
        }
        return values;
    }

    private static ReadOnlyMemory<byte> ReadSectionData(Stream stream, uint offset, uint size)
    {
        // check before allocating, a broken header can ask for gigabytes
        if ((long)offset + size > stream.Length)
        {
            throw new InvalidDataException(
                $"Section at file offset 0x{offset:X} is truncated; expected {size} bytes.");
        }
        if (size > Array.MaxLength)
            throw new InvalidDataException($"DOL section at file offset 0x{offset:X} is too large ({size} bytes).");

        var data = new byte[checked((int)size)];
        stream.Seek(offset, SeekOrigin.Begin);
        stream.ReadExactly(data);
        return data;
    }
}
