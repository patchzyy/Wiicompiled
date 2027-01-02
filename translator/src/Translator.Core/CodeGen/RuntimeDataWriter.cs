using System.Buffers.Binary;
using System.Text;

namespace Translator.Core.CodeGen;

/// <summary>
/// Lays out the binary files the runtime reads with runtime/include/game_data.h: a header, followed by
/// texts, blobs and tables that the header and other tables point at by offset. Little-endian.
/// </summary>
internal sealed class RuntimeDataWriter
{
    private const int BlobAlignment = 16;

    private readonly MemoryStream _body = new();
    private readonly Dictionary<string, uint> _texts = new(StringComparer.Ordinal);

    public RuntimeDataWriter(int headerSize) => _body.SetLength(_body.Position = headerSize);

    /// <summary>A RuntimeData::Text.</summary>
    public uint Text(string value)
    {
        if (_texts.TryGetValue(value, out var offset)) return offset;
        if (value.Contains('\0'))
            throw new InvalidDataException($"'{value}' contains a zero character.");
        offset = Position;
        _body.Write(Encoding.UTF8.GetBytes(value));
        _body.WriteByte(0);
        return _texts[value] = offset;
    }

    /// <summary>A RuntimeData::Blob.</summary>
    public uint[] Blob(ReadOnlySpan<byte> bytes)
    {
        Align(BlobAlignment);
        uint[] blob = [Position, (uint)bytes.Length];
        _body.Write(bytes);
        return blob;
    }

    /// <summary>A RuntimeData::Table of rows that only hold 32-bit fields. The rows may add texts and blobs.</summary>
    public uint[] Table<T>(IEnumerable<T> items, Func<T, uint[]> row)
    {
        var rows = items.Select(row).ToArray();
        Align(sizeof(uint));
        uint[] table = [Position, (uint)rows.Length];
        foreach (var words in rows) WriteWords(words);
        return table;
    }

    public byte[] Finish(ReadOnlySpan<byte> header)
    {
        header.CopyTo(_body.GetBuffer());
        return _body.ToArray();
    }

    /// <summary>The size of the whole file once nothing is added any more.</summary>
    public uint Position => checked((uint)_body.Position);

    public static byte[] Words(params uint[] words)
    {
        var bytes = new byte[words.Length * sizeof(uint)];
        for (var i = 0; i < words.Length; i++)
            BinaryPrimitives.WriteUInt32LittleEndian(bytes.AsSpan(i * sizeof(uint)), words[i]);
        return bytes;
    }

    private void WriteWords(uint[] words) => _body.Write(Words(words));

    private void Align(int alignment)
    {
        while (_body.Position % alignment != 0) _body.WriteByte(0);
    }
}
