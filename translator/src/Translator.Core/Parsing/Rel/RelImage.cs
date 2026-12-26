using Translator.Core.Loading;

namespace Translator.Core.Parsing.Rel;

/// <summary>A module linked at the address its translated code runs from.</summary>
public sealed class RelImage(RelFile file, uint baseAddress)
{
    public RelFile Module { get; } = file;
    public byte[] Data { get; } = file.BuildMemory();
    public uint BaseAddress { get; } = baseAddress;
    public AddressRange Range { get; } = AddressRange.FromStartAndSize(baseAddress, file.Size);

    public IEnumerable<uint> EntryPoints => Module.EntryPoints.Select(offset => BaseAddress + offset);

    public IEnumerable<AddressRange> ExecutableRanges => Module.Sections
        .Where(section => section is { Executable: true, FileOffset: not 0, Size: > 0 })
        .Select(section => AddressRange.FromStartAndSize(BaseAddress + section.FileOffset, section.Size));
}
