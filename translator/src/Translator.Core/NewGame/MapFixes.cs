using System.Globalization;
using Translator.Core.IO;
using Translator.Core.Loading;

namespace Translator.Core.NewGame;

/// <summary>The final state of one address. Without a name it is a function nobody named yet.</summary>
public sealed record MapFix(uint Address, string? Name, bool Remove);

/// <summary>
/// A maintainer's corrections to the automatic map of one game version, one address per line:
/// <c>80019024 Name</c> names it, <c>80019024</c> is a function without a name, <c>-80019024</c> is not a function.
/// </summary>
public static class MapFixes
{
    public const string FileName = "map-fixes.txt";

    public static IReadOnlyList<MapFix> Read(string path)
    {
        var fixes = new List<MapFix>();
        var seen = new HashSet<uint>();
        var number = 0;
        foreach (var raw in TrackedFs.ReadLines(path))
        {
            number++;
            var line = raw.Trim();
            if (line.Length == 0 || line[0] == '#') continue;
            var remove = line[0] == '-';
            if (remove) line = line[1..];
            var end = line.IndexOfAny([' ', '\t']);
            var digits = end < 0 ? line : line[..end];
            var name = end < 0 ? null : line[end..].Trim();
            if (digits.Length != 8 || !digits.All(char.IsAsciiHexDigit))
                throw new InvalidDataException($"{path} line {number}: '{raw}' does not start with an address of eight hex digits.");
            if (remove && name is not null)
                throw new InvalidDataException($"{path} line {number}: a removed address has no name.");
            var address = ParseAddress(digits);
            if (!seen.Add(address))
                throw new InvalidDataException($"{path} line {number}: {digits} is in the file twice.");
            fixes.Add(new MapFix(address, name, remove));
        }
        return fixes;
    }

    /// <summary>
    /// Applies <paramref name="fixes"/> to the lines <see cref="SdkMatcher.CreateMap"/> made.
    /// <paramref name="pinned"/> has the modules with a fixed address. The linker can move the others, so a
    /// fix inside them would end up on other code.
    /// </summary>
    public static string[] Apply(IEnumerable<string> map, IReadOnlyList<MapFix> fixes, IReadOnlyList<AddressRange> pinned, TextWriter log)
    {
        var lines = new SortedDictionary<uint, string>(map.ToDictionary(static line => ParseAddress(line[..8])));
        foreach (var (address, name, remove) in fixes)
        {
            if (address is >= MemoryLayout.RelHomes and < MemoryLayout.RelHomesEnd && !pinned.Any(range => range.Contains(address)))
                throw new InvalidDataException(
                    $"{FileName} changes {address:x8}, which is not in a module with a fixed address. Set the address of that module in recomp.yml.");
            if (!remove)
                lines[address] = $"{address:x8} {name ?? $"0x{address:x8}"}";
            else if (!lines.Remove(address))
                log.WriteLine($"{FileName} removes {address:x8}, but the automatic map does not have it.");
        }
        return lines.Values.ToArray();
    }

    private static uint ParseAddress(string digits) =>
        uint.Parse(digits, NumberStyles.AllowHexSpecifier, CultureInfo.InvariantCulture);
}
