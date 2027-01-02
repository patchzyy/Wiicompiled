using System.Buffers.Binary;
using System.Globalization;
using System.Text;

namespace WiiCompiled.Builder.Objects;

/// <summary>
/// The addresses behind GUEST_ADDRESS in the runtime. Each one is a constant of its own that the
/// prebuilt runtime is linked with, see runtime/include/guest_abi/guest_symbols.h.
/// </summary>
internal static class GuestSymbols
{
    private const string Start = "GUEST_SYMBOL(";
    private const string End = "u)";

    public static IEnumerable<(string Name, uint Address)> Read(string path)
    {
        var number = 0;
        foreach (var line in File.ReadLines(path))
        {
            number++;
            if (line.Length == 0 || line.StartsWith("//", StringComparison.Ordinal)) continue;
            // a name can have everything but a comma in front of a number
            var comma = line.LastIndexOf(", 0x", StringComparison.Ordinal);
            if (!line.StartsWith(Start, StringComparison.Ordinal) || !line.EndsWith(End, StringComparison.Ordinal) ||
                comma <= Start.Length || comma + 4 > line.Length - End.Length ||
                !uint.TryParse(line.AsSpan(comma + 4, line.Length - End.Length - comma - 4), NumberStyles.AllowHexSpecifier,
                    CultureInfo.InvariantCulture, out var address))
                throw new InvalidDataException($"{Path.GetFileName(path)}:{number} is not a guest symbol: {line}");
            var name = line[Start.Length..comma];
            if (!name.All(char.IsAscii))
                throw new InvalidDataException($"{Path.GetFileName(path)}:{number} has a symbol that is not ascii: {name}");
            yield return (name, address);
        }
    }

    public static void AddTo(ObjectSection section, ObjectTarget target, IEnumerable<(string Name, uint Address)> symbols)
    {
        var value = new byte[sizeof(uint)];
        foreach (var (name, address) in symbols)
        {
            BinaryPrimitives.WriteUInt32LittleEndian(value, address);
            section.Add(value, sizeof(uint), Mangle(name, target));
        }
    }

    /// <summary>
    /// What clang calls GuestSymbol&lt;"name"&gt;::address. The name is an array of characters in a
    /// template argument, and its size has the type of size_t, which differs per system.
    /// </summary>
    public static string Mangle(string name, ObjectTarget target)
    {
        var size = name.Length + 1;
        var mangled = new StringBuilder("_ZN11GuestSymbolIXtl15GuestSymbolNameIL")
            .Append(target == ObjectTarget.Windows ? 'y' : 'm').Append(size)
            .Append("EEtlA").Append(size).Append("_c");
        // the zero at the end is left out
        foreach (var character in name) mangled.Append("Lc").Append((int)character).Append('E');
        return mangled.Append("EEEE7addressE").ToString();
    }
}
