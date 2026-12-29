using System.Text;
using Translator.Core.IO;
using static System.Buffers.Binary.BinaryPrimitives;

namespace Translator.Core.NewGame;

public static class CpkModules
{
    public static IEnumerable<(string Name, byte[] Data)> Read(string path)
    {
        try
        {
            using var file = TrackedFs.OpenRead(path);
            return Read(file);
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        {
            return [];
        }
    }

    public static IEnumerable<(string Name, byte[] Data)> Read(Stream file)
    {
        try
        {
            var header = new Utf(file, 0, "CPK "u8);
            var offset = header.Number("TocOffset");
            var toc = new Utf(file, offset, "TOC "u8);
            var start = Math.Min(offset, header.Number("ContentOffset"));
            var modules = new List<(string, byte[])>();
            long total = 0;
            for (var i = 0; i < toc.Count; i++)
            {
                var name = toc.Text("FileName", i);
                if (!name.EndsWith(".rso", StringComparison.OrdinalIgnoreCase) && !name.EndsWith(".sel", StringComparison.OrdinalIgnoreCase))
                    continue;
                if (name.Length is <= 4 or > 255 || name[0] is '.' or ' ' ||
                    name.Any(c => !char.IsAsciiLetterOrDigit(c) && c is not ('_' or '-' or '.' or ' ')))
                    continue;
                var dir = toc.Text("DirName", i);
                if (dir.StartsWith('/') || dir.Contains('\\') || dir.Contains(':') || dir.Split('/').Contains(".."))
                    continue;

                var size = toc.Number("FileSize", i);
                var unpacked = toc.Number("ExtractSize", i);
                var position = checked(start + toc.Number("FileOffset", i));
                if (size is <= 0 or > 0x4000000 || unpacked is <= 0 or > 0x4000000 || position > file.Length - size)
                    continue;
                if ((total += unpacked) > 0x8000000) throw new InvalidDataException();
                file.Position = position;
                var bytes = new byte[size];
                file.ReadExactly(bytes);
                if (size != unpacked)
                {
                    if (!bytes.AsSpan().StartsWith("CRILAYLA"u8)) continue;
                    try { bytes = Decode(bytes, (int)unpacked); }
                    catch (InvalidDataException)
                    {
                        Console.WriteLine($"Skipping damaged archive member: {name}");
                        continue;
                    }
                }
                modules.Add((name, bytes));
            }
            return modules;
        }
        catch (Exception ex) when (ex is EndOfStreamException or InvalidDataException or ArgumentOutOfRangeException or OverflowException)
        {
            // optional archives can use encrypted tables or a different index format
            return [];
        }
    }

    private sealed class Utf
    {
        private readonly byte[] _bytes;
        private readonly int _strings, _end, _stride;
        private readonly Dictionary<string, (int At, int Size, int Step, int Type)> _columns = [];
        public int Count { get; }

        public Utf(Stream file, long offset, ReadOnlySpan<byte> tag)
        {
            file.Position = offset;
            Span<byte> packet = stackalloc byte[16];
            file.ReadExactly(packet);
            var size = ReadInt64LittleEndian(packet[8..]);
            if (!packet[..4].SequenceEqual(tag) || size is < 32 or > 0x2000000 || size > file.Length - file.Position)
                throw new InvalidDataException();
            _bytes = new byte[size];
            file.ReadExactly(_bytes);
            if (!_bytes.AsSpan().StartsWith("@UTF"u8)) throw new InvalidDataException();
            var rows = 8 + ReadUInt16BigEndian(_bytes.AsSpan(10));
            _strings = checked(8 + Word(12));
            _end = checked(8 + Word(16));
            _stride = ReadUInt16BigEndian(_bytes.AsSpan(26));
            Count = Word(28);
            if (Count is < 1 or > 1_000_000 || rows + (long)_stride * Count > _strings ||
                _strings > _end || _end > Word(4) + 8L || Word(4) + 8L > size)
                throw new InvalidDataException();

            var cursor = 32;
            var row = rows;
            var count = ReadUInt16BigEndian(_bytes.AsSpan(24));
            for (var i = 0; i < count; i++)
            {
                if (cursor + 5 > rows) throw new InvalidDataException();
                var flags = _bytes[cursor];
                var name = StringAt(Word(cursor + 1));
                cursor += 5;
                var type = flags & 15;
                var width = type switch { 0 or 1 => 1, 2 or 3 => 2, 4 or 5 or 8 or 10 => 4, 6 or 7 or 9 or 11 => 8, _ => 0 };
                var storage = flags >> 4;
                if (width == 0 || storage is not (1 or 3 or 5)) throw new InvalidDataException();
                if (!_columns.TryAdd(name, (storage == 3 ? cursor : row, storage == 1 ? 0 : width, storage == 5 ? _stride : 0, type)))
                    throw new InvalidDataException();
                if (storage == 3) cursor += width;
                if (storage == 5) row += width;
            }
            if (cursor > rows || row > rows + _stride) throw new InvalidDataException();
        }

        private int Word(int at) => ReadInt32BigEndian(_bytes.AsSpan(at));
        private string StringAt(int offset)
        {
            if (offset < 0 || offset >= _end - _strings) throw new InvalidDataException();
            var text = _bytes.AsSpan(_strings + offset, Math.Min(_end - _strings - offset, 4096));
            var length = text.IndexOf((byte)0);
            return length < 0 ? throw new InvalidDataException() : Encoding.UTF8.GetString(text[..length]);
        }

        public string Text(string name, int row)
        {
            if (!_columns.TryGetValue(name, out var column) || column.Size == 0) return "";
            if (column.Type != 10) throw new InvalidDataException();
            return StringAt(Word(column.At + row * column.Step));
        }

        public long Number(string name, int row = 0)
        {
            if (!_columns.TryGetValue(name, out var column) || column.Type > 7) throw new InvalidDataException();
            var bytes = _bytes.AsSpan(column.At + row * column.Step, column.Size);
            return bytes.Length switch { 0 => 0, 1 => bytes[0], 2 => ReadUInt16BigEndian(bytes), 4 => ReadUInt32BigEndian(bytes),
                _ => checked((long)ReadUInt64BigEndian(bytes)) };
        }
    }

    private static byte[] Decode(byte[] source, int size)
    {
        // the first 256 bytes are stored verbatim after the backwards bitstream
        var cursor = source.Length - 256;
        if (cursor < 16 || size < 256 || ReadInt32LittleEndian(source.AsSpan(8)) != size - 256 ||
            ReadInt32LittleEndian(source.AsSpan(12)) != cursor - 16) throw new InvalidDataException();
        var result = new byte[size];
        source.AsSpan(cursor).CopyTo(result);
        int buffer = 0, bits = 0;
        int ReadBits(int count)
        {
            while (bits < count)
            {
                if (cursor <= 16) throw new InvalidDataException();
                buffer = (buffer << 8) | source[--cursor];
                bits += 8;
            }
            bits -= count;
            return (buffer >> bits) & ((1 << count) - 1);
        }

        for (var pos = size; pos > 256;)
        {
            if (ReadBits(1) == 0) { result[--pos] = (byte)ReadBits(8); continue; }
            var distance = 3 + ReadBits(13);
            if (pos + distance > size) throw new InvalidDataException();
            var length = 3;
            for (var width = 2; ; width = width switch { 2 => 3, 3 => 5, _ => 8 })
            {
                var extra = ReadBits(width);
                length += extra;
                if (length > pos - 256) throw new InvalidDataException();
                if (extra != (1 << width) - 1) break;
            }
            for (var i = 0; i < length; i++, pos--) result[pos - 1] = result[pos - 1 + distance];
        }
        return result;
    }
}
