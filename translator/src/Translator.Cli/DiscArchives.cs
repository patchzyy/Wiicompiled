using System.Buffers.Binary;
using System.Text.Json;
using Translator.Core.IO;
using Translator.Core.NewGame;

internal static class DiscArchives
{
    private sealed record Archive(string Name, long Offset, long Size);

    /// <summary>The archives <see cref="Read"/> gets from the image, by their path below the files folder.</summary>
    public static IEnumerable<string> Names(string root) => ReadIndex(root).Select(static archive => archive.Name);

    private static Archive[] ReadIndex(string root)
    {
        var index = Path.Combine(root, "archives.json");
        if (!TrackedFs.FileExists(Path.Combine(root, "disc-image.path")) || !TrackedFs.FileExists(index)) return [];
        return JsonSerializer.Deserialize<Archive[]>(TrackedFs.ReadAllBytes(index)) ?? throw new InvalidDataException("Missing archive index.");
    }

    /// <param name="isReplaced">Whether a pack brings its own version of an archive, which then isn't in the image.</param>
    public static void Read(string root, Func<string, bool> isReplaced, Action<string, string, byte[]> add, Action<string, byte[]> addRel)
    {
        var archives = ReadIndex(root);
        if (archives.Length == 0) return;
        using var process = TrackedFs.OpenDiscReader(root);
        using var requests = process.StandardInput.BaseStream;
        using var replies = process.StandardOutput.BaseStream;
        Span<byte> ready = stackalloc byte[4];
        replies.ReadExactly(ready);
        if (!ready.SequenceEqual("DVD1"u8)) throw new IOException("Unexpected disc reader response.");
        foreach (var archive in archives)
        {
            if (archive is not { Name.Length: > 0, Offset: >= 0, Size: >= 0 and <= uint.MaxValue } ||
                archive.Offset > long.MaxValue - archive.Size ||
                archive.Name.Contains(':') || archive.Name.Split('/', '\\').Any(s => s is "" or "." or ".."))
                throw new InvalidDataException("Invalid disc archive.");
            if (isReplaced(archive.Name)) continue;
            using var file = new Slice(archive, requests, replies);
            if (archive.Name.EndsWith(".cpk", StringComparison.OrdinalIgnoreCase))
                foreach (var (name, data) in CpkModules.Read(file)) add(archive.Name, name, data);
            else if (ReadRel(file) is { } rel)
                addRel(archive.Name.Replace('/', Path.DirectorySeparatorChar), rel);
        }
    }

    public static byte[]? ReadRel(Stream file)
    {
        var start = new byte[Math.Min(file.Length, RelCompression.HeaderBytes)];
        file.ReadExactly(start);
        if (!RelCompression.IsRel(start)) return null;
        var data = new byte[file.Length];
        start.CopyTo(data, 0);
        file.ReadExactly(data.AsSpan(start.Length));
        return data;
    }

    // the cpk parser seeks to the tables and individual modules, skipping unrelated game data
    private sealed class Slice(Archive archive, Stream requests, Stream replies) : Stream
    {
        public override long Length => archive.Size;
        public override long Position { get; set; }
        public override bool CanRead => true;
        public override bool CanWrite => false;
        public override bool CanSeek => true;

        public override int Read(Span<byte> buffer)
        {
            if (Position < 0 || Position >= Length || buffer.IsEmpty) return 0;
            int count = (int)Math.Min(buffer.Length, Length - Position);
            Span<byte> request = stackalloc byte[12];
            BinaryPrimitives.WriteInt64LittleEndian(request, archive.Offset + Position);
            BinaryPrimitives.WriteInt32LittleEndian(request[8..], count);
            requests.Write(request);
            requests.Flush();
            try { replies.ReadExactly(buffer[..count]); }
            catch (EndOfStreamException ex) { throw new IOException("Disc reader disconnected.", ex); }
            Position += count;
            return count;
        }

        public override int Read(byte[] buffer, int offset, int count) => Read(buffer.AsSpan(offset, count));
        public override long Seek(long offset, SeekOrigin origin) => Position = checked(offset + (origin switch
        {
            SeekOrigin.Begin => 0, SeekOrigin.Current => Position, SeekOrigin.End => Length,
            _ => throw new ArgumentOutOfRangeException(nameof(origin))
        }));
        public override void Flush() { }
        public override void SetLength(long value) => throw new NotSupportedException();
        public override void Write(byte[] buffer, int offset, int count) => throw new NotSupportedException();
    }
}
