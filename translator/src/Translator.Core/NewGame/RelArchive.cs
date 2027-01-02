using System.Text;
using Translator.Core.IO;
using static System.Buffers.Binary.BinaryPrimitives;

namespace Translator.Core.NewGame;

public static class RelArchive
{
    /// <param name="path">Only for messages.</param>
    public static IEnumerable<(string Name, byte[] Data)> Read(Stream file, string path)
    {
        if (file.Length > 0x8000000) throw new InvalidDataException($"REL archive too large: {path}.");
        var bytes = new byte[file.Length];
        file.ReadExactly(bytes);
        return Parse(RelCompression.Decode(bytes), path);
    }

    internal static IReadOnlyList<(string Name, byte[] Data)> Parse(byte[] bytes, string path = "rels.arc")
    {
        int Word(int offset) => ReadInt32BigEndian(bytes.AsSpan(offset));
        if (bytes.Length < 4 || Word(0) != 0x55AA382D)
            throw new InvalidDataException($"Unsupported REL archive format in {path}. Expected a U8 archive.");
        if (bytes.Length < 0x20) throw new InvalidDataException("Truncated U8 header.");
        var root = Word(4);
        var size = Word(8);
        if (root < 0x20 || size < 13 || root > bytes.Length - size ||
            Word(root) != 0x01000000 || Word(root + 4) != 0)
            throw new InvalidDataException("Invalid U8 root.");

        var count = Word(root + 8);
        if (count < 1 || count * 12L >= size) throw new InvalidDataException("Invalid U8 node table.");
        var names = root + count * 12;
        var end = root + size;
        var dataStart = Word(12);
        if (dataStart < end || dataStart > bytes.Length) throw new InvalidDataException("Invalid U8 data offset.");
        var ranges = new List<(int Start, int End)>();
        var modules = new List<(string Name, int Offset, int Size)>();
        var dirs = new Stack<(int Index, int End, string Prefix)>();
        dirs.Push((0, count, ""));
        for (var i = 1; i < count; i++)
        {
            // u8 lists descendants immediately after their directory, up to its exclusive end.
            while (dirs.Peek().End == i) dirs.Pop();
            var parent = dirs.Peek();
            var node = root + i * 12;
            var nameOffset = Word(node) & 0xFFFFFF;
            if (nameOffset >= end - names) throw new InvalidDataException("Invalid U8 name offset.");
            var start = names + nameOffset;
            var length = Array.IndexOf(bytes, (byte)0, start, Math.Min(end - start, 256)) - start;
            if (length <= 0) throw new InvalidDataException("Invalid U8 name.");
            var name = Encoding.ASCII.GetString(bytes, start, length);
            if (name[0] is '.' or ' ' || name[^1] is '.' or ' ' ||
                name.Any(c => !char.IsAsciiLetterOrDigit(c) && c is not ('_' or '-' or '.' or ' ')))
                throw new InvalidDataException($"Unsafe U8 path component: {name}.");

            var offset = Word(node + 4);
            var sizeOrEnd = Word(node + 8);
            if (bytes[node] == 1)
            {
                if (offset != parent.Index || sizeOrEnd <= i || sizeOrEnd > parent.End || dirs.Count >= 64)
                    throw new InvalidDataException($"Invalid U8 directory: {name}.");
                dirs.Push((i, sizeOrEnd, parent.Prefix + name + "/"));
                continue;
            }
            if (bytes[node] != 0 || offset < dataStart || sizeOrEnd < 0 || offset > bytes.Length - sizeOrEnd)
                throw new InvalidDataException($"Invalid U8 file: {name}.");
            if (sizeOrEnd > 0) ranges.Add((offset, offset + sizeOrEnd));
            if (!name.EndsWith(".rel", StringComparison.OrdinalIgnoreCase) &&
                !name.EndsWith(".rel.lz", StringComparison.OrdinalIgnoreCase) &&
                !name.EndsWith(".rel.szs", StringComparison.OrdinalIgnoreCase)) continue;
            modules.Add((parent.Prefix + name, offset, sizeOrEnd));
        }
        // validate all payloads before copying any module, regardless of node order.
        ranges.Sort();
        for (var i = 1; i < ranges.Count; i++)
            if (ranges[i].Start < ranges[i - 1].End)
                throw new InvalidDataException("Overlapping U8 files.");
        return modules.ConvertAll(m => (m.Name, bytes.AsSpan(m.Offset, m.Size).ToArray()));
    }
}
