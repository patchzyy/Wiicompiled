using System;
using System.Linq;
using Translator.Core.Parsing.Dol;
using Translator.Core.Parsing.Rel;

namespace Translator.Core.Loading;

public sealed class ProgramImageBuilder
{
    public ProgramImage Build(string dolPath, string relPath, uint relBaseAddress)
    {
        var dol = DolFile.Load(dolPath);
        var rel = RelFile.Load(relPath).BuildImage(relBaseAddress);
        return Build(dol, [rel]);
    }

    public ProgramImage Build(
        DolFile dol,
        IReadOnlyList<RelImage>? rels = null,
        uint ramBase = MemoryLayout.RamBase,
        int ramSize = MemoryLayout.RamSize)
    {
        if (ramSize <= 0)
        {
            throw new ArgumentOutOfRangeException(nameof(ramSize));
        }

        // modules without an address of their own live past the end of ram
        rels ??= [];
        var imageEnd = rels.Select(rel => rel.Range.End).Append(checked(ramBase + (uint)ramSize)).Max();
        var ram = new byte[checked((int)(imageEnd - ramBase))];

        // Some DOL headers report a coarse BSS span that overlaps initialized small-data sections.
        // Clear first so the bytes that exist in the file win when ranges overlap.
        foreach (var bss in dol.Sections.Where(s => s.Kind == SectionKind.Bss))
        {
            var offset = checked((int)(bss.VirtualAddress - ramBase));
            var end = offset + (int)bss.Size;
            if (offset < 0 || end > ram.Length)
            {
                throw new InvalidOperationException($"BSS section spills outside RAM window (offset {offset}, end {end})");
            }

            ram.AsSpan(offset, (int)bss.Size).Clear();
        }

        foreach (var section in dol.Sections)
        {
            if (section.Size == 0 || section.Kind == SectionKind.Bss)
            {
                continue;
            }

            var offset = checked((int)(section.VirtualAddress - ramBase));
            var end = offset + (int)section.Size;
            if (offset < 0 || end > ram.Length)
            {
                throw new InvalidOperationException($"DOL section {section.Name} spills outside RAM window (offset {offset}, end {end})");
            }

            section.Data.Span.CopyTo(ram.AsSpan(offset, (int)section.Size));
        }

        foreach (var rel in rels)
        {
            if (rel.BaseAddress < ramBase)
            {
                throw new InvalidOperationException($"{rel.Module.Name} is below RAM at 0x{rel.BaseAddress:X8}");
            }

            if (rel.BranchIsland.Length != 0)
                rel.BranchIsland.CopyTo(ram, checked(rel.IslandRange.Start - ramBase));
            rel.Data.CopyTo(ram, rel.BaseAddress - ramBase);
        }

        var relRange = rels.Select(rel => rel.BranchIsland.Length == 0 ? rel.Range : AddressRange.Union(rel.Range, rel.IslandRange))
            .DefaultIfEmpty().Aggregate(AddressRange.Union);
        var usedRange = rels.Count == 0 ? dol.MemoryRange : AddressRange.Union(dol.MemoryRange, relRange);

        var sha = ChecksumUtilities.Sha256Hex(ram);
        return new ProgramImage(ram, usedRange, dol.MemoryRange, relRange, sha, ramBase);
    }
}
