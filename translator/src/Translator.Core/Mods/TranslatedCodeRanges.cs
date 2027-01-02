using Translator.Core.Loading;

namespace Translator.Core.Mods;

internal static class TranslatedCodeRanges
{
    public static void Validate(IEnumerable<ModRange> ranges)
    {
        ModRange? previous = null;
        foreach (var range in ranges.Select(Canonical).OrderBy(range => range.Start))
        {
            if (previous is not null && previous.End > range.Start)
                throw new InvalidDataException(
                    $"Overlapping translated code at 0x{range.Start:X8}: {previous.Name} and {range.Name}.");
            previous = range;
        }
    }

    private static ModRange Canonical(ModRange range)
    {
        if (range.End <= range.Start)
            throw new InvalidDataException($"Empty or wrapped code range for {range.Name} at 0x{range.Start:X8}.");

        // match the physical, cached and uncached aliases in RecompMod::TranslatedCode.
        var physical = range.Start & 0x3FFFFFFFu;
        var end = (ulong)physical + (range.End - range.Start);
        if ((range.Start >> 30) != 1 &&
            (end <= MemoryLayout.RamSize || physical >= 0x10000000 && end <= 0x18000000))
            return range with { Start = MemoryLayout.RamBase + physical, End = MemoryLayout.RamBase + (uint)end };
        return range;
    }
}
