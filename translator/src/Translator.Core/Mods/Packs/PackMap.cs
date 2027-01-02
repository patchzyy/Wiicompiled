using System.Globalization;
using Translator.Core.Loading;
using Translator.Core.NewGame;

namespace Translator.Core.Mods.Packs;

/// <summary>
/// The function map of a program a pack brings its own version of. Signatures leave out where code jumps to,
/// so they would still find a function the pack hooked. The names come from the game's own files instead.
/// </summary>
public static class PackMap
{
    /// <param name="map">The lines of the map for <paramref name="before"/>.</param>
    /// <param name="unknown">The modules nothing is known about, from <see cref="ReplacedCode.Find"/>.</param>
    /// <param name="needed">The names the runtime looks for.</param>
    /// <exception cref="PackException">One of those is in an unknown module.</exception>
    public static string[] Adapt(IEnumerable<string> map, LinkedProgram before, LinkedProgram after,
        ReplacedCode code, IReadOnlyList<string> unknown, IReadOnlySet<string> needed)
    {
        var names = new SortedDictionary<uint, string>(map.ToDictionary(Address, static line => line[9..]));
        foreach (var path in unknown)
            foreach (var address in names.Keys.Where(before.Modules[path].Range.Contains).ToArray())
            {
                if (needed.Contains(names[address]))
                    throw new PackException($"The mod comes with another version of {path.Replace('\\', '/')}, and WiiCompiled can't tell where {names[address]} is in it.");
                names.Remove(address);
            }

        // the linker makes the branch islands again, and a pack can have more constructors
        static IEnumerable<AddressRange> Islands(LinkedProgram program) =>
            program.Modules.Values.Where(static module => module.BranchIsland.Length != 0).Select(static module => module.IslandRange);
        static bool IsConstructorTable(string name) => name is "_ctors" or "_ctors_end";
        var islands = Islands(before).ToArray();
        foreach (var address in names.Where(line => IsConstructorTable(line.Value) || islands.Any(range => range.Contains(line.Key)))
                     .Select(static line => line.Key).ToArray()) names.Remove(address);

        // what the pack added runs as it is, so it needs no names
        AddressRange[] added = [.. code.Added, .. Islands(after)];
        foreach (var line in SdkMatcher.CreateMap(after.Dol, [], after.Modules.Values.ToArray()))
        {
            var address = Address(line);
            if (IsConstructorTable(line[9..])) names[address] = line[9..];
            else if (added.Any(range => range.Contains(address))) names.TryAdd(address, $"0x{address:x8}");
        }
        return names.Select(static line => $"{line.Key:x8} {line.Value}").ToArray();
    }

    private static uint Address(string line) => uint.Parse(line.AsSpan(0, 8), NumberStyles.AllowHexSpecifier, CultureInfo.InvariantCulture);
}
