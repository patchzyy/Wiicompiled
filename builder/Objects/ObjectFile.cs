namespace WiiCompiled.Builder.Objects;

/// <summary>A piece of initialized, read-only data in an object file.</summary>
internal sealed class ObjectSection(string name, int alignment)
{
    private readonly MemoryStream _data = new();

    public string Name { get; } = name;

    /// <summary>A power of two.</summary>
    public int Alignment { get; } = alignment;

    public List<ObjectSymbol> Symbols { get; } = [];

    /// <summary>Places that hold the image-relative address of a symbol in this file. COFF only.</summary>
    public List<(int Offset, ObjectSymbol Target)> Relocations { get; } = [];

    public int Size => checked((int)_data.Length);

    public ReadOnlySpan<byte> Data => _data.GetBuffer().AsSpan(0, Size);

    /// <summary>Appends data that every given name points at.</summary>
    public void Add(ReadOnlySpan<byte> data, int alignment, params string[] names)
    {
        if (alignment > Alignment) throw new ArgumentOutOfRangeException(nameof(alignment));
        while (_data.Length % alignment != 0) _data.WriteByte(0);
        foreach (var name in names) Symbols.Add(new ObjectSymbol(name, Size, data.Length));
        _data.Write(data);
    }
}

/// <param name="Global">Whether other object files can use it.</param>
internal sealed record ObjectSymbol(string Name, int Offset, int Size, bool Global = true);

/// <summary>An object file with nothing but data in it. The same input always gives the same bytes.</summary>
internal static class ObjectFile
{
    public static byte[] Build(ObjectTarget target, IReadOnlyList<ObjectSection> sections) => target switch
    {
        ObjectTarget.Windows => Coff.Build(sections),
        ObjectTarget.Linux => Elf.Build(sections, Elf.X64),
        ObjectTarget.LinuxArm64 => Elf.Build(sections, Elf.Arm64),
        ObjectTarget.MacOSArm64 => MachO.Build(sections),
        _ => throw new ArgumentOutOfRangeException(nameof(target))
    };

    internal static void Align(this BinaryWriter writer, int alignment)
    {
        while (writer.BaseStream.Position % alignment != 0) writer.Write((byte)0);
    }
}
