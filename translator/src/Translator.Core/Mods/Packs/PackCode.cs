using System.Buffers.Binary;
using System.Text;
using Translator.Core.Disassembly;
using Translator.Core.Loading;
using Translator.Core.NewGame;
using Translator.Core.Parsing.Kamek;

namespace Translator.Core.Mods.Packs;

/// <summary>Finds what a pack adds to the game's code.</summary>
public static class PackCode
{
    /// <summary>Whether a disc file holds code the translator reads, going by its name and then its contents.</summary>
    public static bool IsCode(string discPath, Func<Stream> open)
    {
        if (discPath == DiscTree.MainProgram) return true;
        var name = Path.GetFileName(discPath).ToLowerInvariant();
        var extension = Path.GetExtension(name);
        if (extension is ".lz" or ".szs") extension = Path.GetExtension(name = Path.GetFileNameWithoutExtension(name));
        if (extension is ".rel" or ".rso" or ".sel" or ".dol" || name == "rels.arc") return true;
        if (extension is not (".bin" or ".cpk")) return false;
        using var stream = open();
        return extension == ".cpk" ? CpkModules.Read(stream).Any()
            : RelCompression.IsRel(Start(stream, RelCompression.HeaderBytes));
    }

    /// <summary>
    /// Finds the Kamek module a pack's loader reads from the disc, and takes the loader out of
    /// <paramref name="memory"/>: the module is linked into the game before it runs, like a console
    /// does when it starts.
    /// </summary>
    /// <param name="open">Opens a changed file by its path, or gives null when the pack doesn't change it.</param>
    public static string? TakeKamekLoader(List<PackMemory> memory, IReadOnlyCollection<string> changedFiles, Func<string, Stream> open)
    {
        var modules = new List<(string Path, PackMemory Loader)>();
        var changed = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
        foreach (var path in changedFiles) changed.TryAdd(path, path);
        foreach (var patch in memory.Where(static patch => patch.Kind == PackMemory.Write))
            foreach (var name in FileNames(patch.ValueBytes))
                if (changed.TryGetValue(name, out var path) && IsKamek(path, open)) modules.Add((path, patch));
        var found = modules.Select(static module => module.Path).Distinct().ToArray();
        if (found.Length > 1)
            throw new PackException($"The mod can load more than one code file ({string.Join(", ", found)}).");
        if (found.Length == 0)
        {
            if (changedFiles.FirstOrDefault(path =>
                    (path.EndsWith(".pul", StringComparison.OrdinalIgnoreCase) || path.Contains("kamek", StringComparison.OrdinalIgnoreCase)) &&
                    IsKamek(path, open)) is { } unused)
                throw new PackException($"The mod has code in {unused}, but WiiCompiled can't tell how the game loads it.");
            return null;
        }

        var loaders = modules.Select(static module => module.Loader).Distinct().Select(static patch =>
        {
            var start = patch.Target | 0x80000000;
            return new AddressRange(start, start + (uint)patch.Value.Length / 2);
        }).ToArray();
        memory.RemoveAll(patch =>
        {
            if (patch.Kind != PackMemory.Write) return false;
            if (modules.Any(module => module.Loader == patch)) return true;
            // the hooks that start the loader
            var value = patch.ValueBytes;
            if (value.Length != 4) return false;
            var address = patch.Target | 0x80000000;
            var word = BinaryPrimitives.ReadUInt32BigEndian(value);
            return (PpcControlFlow.TryDecodeRelativeBranchTarget(address, word, out var target) ||
                    PpcControlFlow.TryDecodeRelativeBranchLinkTarget(address, word, out target)) &&
                loaders.Any(loader => loader.Contains(target));
        });
        return found[0];
    }

    /// <summary>Every text in some bytes that can be the full path of a disc file, without its first slash.</summary>
    private static IEnumerable<string> FileNames(byte[] bytes)
    {
        var text = Encoding.Latin1.GetString(bytes);
        var start = 0;
        for (var i = 0; i <= text.Length; i++)
        {
            if (i < text.Length && !char.IsControl(text[i])) continue;
            if (i - start is > 2 and < 0x400)
            {
                yield return text[start..i];
                // code right in front of a text can look like letters
                for (var slash = start; (slash = text.IndexOf('/', slash, i - slash)) >= 0; slash++)
                    if (slash == start || !char.IsAsciiLetterOrDigit(text[slash - 1])) yield return text[(slash + 1)..i];
            }
            start = i + 1;
        }
    }

    private static bool IsKamek(string path, Func<string, Stream> open)
    {
        using var stream = open(path);
        var start = Start(stream, 0x18);
        if (KamekChunk.HasMagic(start, 0) || KamekChunk.HasMagic(start, 0x10)) return true;
        if (start.AsSpan().StartsWith("Kamek\0"u8) || start.Length == 0x18 && start.AsSpan(0x10).StartsWith("Kamek\0"u8))
            throw new PackException($"The mod's code in {path} was made with a version of Kamek that WiiCompiled can't read.");
        return false;
    }

    private static byte[] Start(Stream stream, int size)
    {
        var bytes = new byte[Math.Min(size, stream.Length)];
        stream.ReadExactly(bytes);
        return bytes;
    }
}
