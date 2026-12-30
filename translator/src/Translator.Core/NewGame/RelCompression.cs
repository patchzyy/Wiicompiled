using System.Buffers.Binary;
using Translator.Core.Parsing.Rel;

namespace Translator.Core.NewGame;

public static class RelCompression
{
    // the start of a file is enough to recognise a module whatever its name is
    public const int HeaderBytes = 0x100;
    public static bool IsRel(byte[] start)
    {
        try { return RelFile.HasHeader(Decode(start, 0x4C)); }
        catch (InvalidDataException) { return false; }
    }

    public static byte[] Decode(byte[] file) => Decode(file, int.MaxValue);

    private static byte[] Decode(byte[] file, int limit)
    {
        var yaz = file.AsSpan().StartsWith("Yaz0"u8);
        if (!yaz && (file.Length == 0 || file[0] is not (0x10 or 0x11)))
            return file;

        var input = 0;
        int Next() => input < file.Length ? file[input++] : throw new InvalidDataException("Truncated compressed REL.");
        var size = 0;
        if (yaz)
        {
            if (file.Length < 16) throw new InvalidDataException("Truncated Yaz0 header.");
            size = BinaryPrimitives.ReadInt32BigEndian(file.AsSpan(4));
            input = 16;
        }
        else
        {
            input = 1;
            size = Next() | Next() << 8 | Next() << 16;
            if (size == 0)
                size = Next() | Next() << 8 | Next() << 16 | Next() << 24;
        }
        if (size is <= 0 or > 0x4000000)
            throw new InvalidDataException($"Invalid decompressed REL size {size}.");

        var total = size;
        size = Math.Min(size, limit);
        var output = new byte[size];
        var pos = 0;
        while (pos < size)
        {
            var flags = Next();
            for (var mask = 128; mask != 0 && pos < size; mask >>= 1)
            {
                if (((flags & mask) != 0) == yaz)
                {
                    output[pos++] = (byte)Next();
                    continue;
                }

                var pair = Next() << 8 | Next();
                var length = pair >> 12;
                if (yaz)
                    length = length == 0 ? Next() + 18 : length + 2;
                else if (file[0] == 0x10)
                    length += 3;
                else if (length >= 2)
                    length++;
                else
                {
                    // long lz11 runs have one or two extra length bytes before the distance
                    var extended = length == 1;
                    if (extended) pair = (pair & 0xFFF) << 8 | Next();
                    length = (pair >> 4) + (extended ? 273 : 17);
                    pair = pair << 8 | Next();
                }

                var distance = (pair & 0xFFF) + 1;
                if (distance > pos || length > total - pos)
                    throw new InvalidDataException("Invalid compressed REL back-reference.");
                for (var i = 0; i < length && pos < size; i++, pos++)
                    output[pos] = output[pos - distance];
            }
        }
        return output;
    }
}
