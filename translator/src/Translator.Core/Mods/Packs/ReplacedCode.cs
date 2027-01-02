using System.Buffers.Binary;
using System.Globalization;
using System.Text;
using Translator.Core.Loading;
using Translator.Core.Parsing.Dol;
using Translator.Core.Parsing.Rel;

namespace Translator.Core.Mods.Packs;

/// <summary>A program of the game with its modules, by their path in the project.</summary>
public sealed record LinkedProgram(DolFile Dol, IReadOnlyDictionary<string, RelImage> Modules);

/// <summary>
/// How the code in a pack's own version of the game's files differs from the game's. Only new-game has
/// both, so it keeps this in the project for the translation.
/// </summary>
/// <param name="Originals">The game's word at every changed address, with the data a switch can need.</param>
/// <param name="Added">Code where the game has none.</param>
public sealed record ReplacedCode(IReadOnlyDictionary<uint, uint> Originals, IReadOnlyList<AddressRange> Added)
{
    public const string FileName = "replaced-code.txt";

    private sealed record Contents(AddressRange[] Code, AddressRange[] Data, Func<uint, uint> Read)
    {
        public static bool Contains(AddressRange[] ranges, uint address) =>
            ranges.Any(range => range.Contains(address) && range.End - address >= 4);

        public static IEnumerable<uint> Words(AddressRange[] ranges)
        {
            foreach (var range in ranges)
                for (var address = range.Start + 3 & ~3u; address + 4 <= range.End; address += 4) yield return address;
        }

        public static Contents Of(DolFile dol) => new(dol.ExecutableSections.Select(static section => section.Range).ToArray(),
            dol.Sections.Where(static section => section.HasData && !section.IsExecutable).Select(static section => section.Range).ToArray(),
            address => dol.TryReadWord(address, out var word) ? word : 0);

        public static Contents Of(RelImage module) => new(module.ModuleCode.ToArray(),
            module.Module.Sections.Where(static section => !section.Executable && section.FileOffset != 0 && section.Size != 0)
                .Select(section => AddressRange.FromStartAndSize(module.BaseAddress + section.FileOffset, section.Size)).ToArray(),
            address => BinaryPrimitives.ReadUInt32BigEndian(module.Data.AsSpan((int)(address - module.BaseAddress))));
    }

    /// <summary>Compares the game's own files with the ones it gets from a pack.</summary>
    /// <param name="unknown">Modules whose functions can be anywhere now, so nothing known about the original holds for them.</param>
    /// <exception cref="PackException">That goes for the program itself.</exception>
    public static ReplacedCode Find(LinkedProgram before, LinkedProgram after, out IReadOnlyList<string> unknown)
    {
        var originals = new Dictionary<uint, uint>();
        var added = new List<AddressRange>();
        var lost = new List<string>();
        if (!TryCompare(Contents.Of(before.Dol), Contents.Of(after.Dol), originals, added))
            throw new PackException("The mod comes with a program that was made again from scratch, so WiiCompiled can't tell which functions are the game's.");
        foreach (var (path, module) in after.Modules)
        {
            var contents = Contents.Of(module);
            if (before.Modules.TryGetValue(path, out var original) &&
                original.BaseAddress == module.BaseAddress && TryCompare(Contents.Of(original), contents, originals, added)) continue;
            if (original is not null) lost.Add(path);
            added.AddRange(contents.Code);
        }
        lost.AddRange(before.Modules.Keys.Where(path => !after.Modules.ContainsKey(path)));
        unknown = lost;
        return new ReplacedCode(originals, added.OrderBy(static range => range.Start).ToArray());
    }

    private static bool TryCompare(Contents before, Contents after, Dictionary<uint, uint> originals, List<AddressRange> added)
    {
        var changed = new Dictionary<uint, uint>();
        var (words, different) = (0, 0);
        foreach (var address in Contents.Words(before.Code))
        {
            var word = before.Read(address);
            // zeros only fill the space between functions
            if (word != 0) words++;
            if (!Contents.Contains(after.Code, address))
            {
                if (word != 0) return false;
                continue;
            }
            if (after.Read(address) == word) continue;
            changed[address] = word;
            if (word != 0) different++;
        }
        // code that moved differs nearly everywhere, and one that was patched nearly nowhere
        if (different * 2 > words) return false;

        foreach (var address in Contents.Words(before.Data))
            if (Contents.Contains(after.Data, address) && before.Read(address) is var word && after.Read(address) != word)
                changed.TryAdd(address, word);
        foreach (var (address, word) in changed) originals.TryAdd(address, word);
        added.AddRange(after.Code.SelectMany(range => Without(range, before.Code)));
        return true;
    }

    private static IEnumerable<AddressRange> Without(AddressRange range, AddressRange[] others)
    {
        var start = range.Start;
        foreach (var other in others.Where(other => other.Start < range.End && other.End > range.Start).OrderBy(static other => other.Start))
        {
            if (other.Start > start) yield return new AddressRange(start, other.Start);
            start = Math.Max(start, other.End);
        }
        if (start < range.End) yield return new AddressRange(start, range.End);
    }

    /// <summary>The contents of the file, which recomp.yml has the hash of.</summary>
    public byte[] ToBytes() => Encoding.ASCII.GetBytes(string.Concat(
        Added.Select(static range => $"added {range.Start:x8} {range.End:x8}\n")
            .Concat(Originals.OrderBy(static pair => pair.Key).Select(static pair => $"{pair.Key:x8} {pair.Value:x8}\n"))));

    /// <exception cref="InvalidDataException">These aren't the contents of such a file.</exception>
    public static ReplacedCode Parse(ReadOnlySpan<byte> contents)
    {
        var originals = new Dictionary<uint, uint>();
        var added = new List<AddressRange>();
        foreach (var line in Encoding.ASCII.GetString(contents).Split('\n', StringSplitOptions.RemoveEmptyEntries))
        {
            var isAdded = line.StartsWith("added ", StringComparison.Ordinal);
            var fields = (isAdded ? line[6..] : line).Split(' ');
            if (fields.Length != 2 || !TryParse(fields[0], out var first) || !TryParse(fields[1], out var second) || isAdded && second <= first)
                throw new InvalidDataException($"{FileName} has a line that can't be read: {line}");
            if (isAdded) added.Add(new AddressRange(first, second));
            else originals[first] = second;
        }
        return new ReplacedCode(originals, added);

        static bool TryParse(string field, out uint value) =>
            uint.TryParse(field, NumberStyles.AllowHexSpecifier, CultureInfo.InvariantCulture, out value);
    }
}
