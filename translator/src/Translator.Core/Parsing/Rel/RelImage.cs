using Translator.Core.Loading;

namespace Translator.Core.Parsing.Rel;

/// <summary>A module linked at the address its translated code runs from.</summary>
public sealed class RelImage(RelFile file, uint baseAddress)
{
    public RelFile Module { get; } = file;
    public byte[] Data { get; } = file.BuildMemory();
    public uint BaseAddress { get; } = baseAddress;
    public AddressRange Range { get; } = AddressRange.FromStartAndSize(baseAddress, file.Size);

    internal uint IslandStart { get; set; }
    internal uint LayoutStart => BranchIsland.Length == 0 ? BaseAddress : IslandStart;
    internal byte[] BranchIsland { get; set; } = [];
    internal uint[] BranchTargets { get; set; } = [];
    internal List<uint> FarAddressHighHalves { get; } = [];
    internal AddressRange IslandRange => AddressRange.FromStartAndSize(IslandStart, (uint)BranchIsland.Length);

    public IEnumerable<uint> EntryPoints => Module.EntryPoints.Select(offset => BaseAddress + offset)
        .Concat(BranchTargets)
        .Concat(Enumerable.Range(0, BranchIsland.Length / 4).Select(i => IslandStart + (uint)i * 4));

    internal IEnumerable<AddressRange> ModuleCode => Module.Sections
        .Where(section => section is { Executable: true, FileOffset: not 0, Size: > 0 })
        .Select(section => AddressRange.FromStartAndSize(BaseAddress + section.FileOffset, section.Size));

    public IEnumerable<AddressRange> ExecutableRanges => BranchIsland.Length == 0 ? ModuleCode : ModuleCode.Prepend(IslandRange);
}
