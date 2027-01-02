using Translator.Core.IO;

namespace Translator.Core.Mods.Packs;

/// <summary>Reads a changed disc file from its parts, which stay where they are.</summary>
public sealed class PackStream : Stream
{
    private readonly IReadOnlyList<PackPart> _parts;
    private readonly string?[] _paths;
    private readonly long[] _starts;
    private readonly string _name;
    private (string Path, FileStream File)? _open;

    public PackStream(string discRoot, string root, IReadOnlyList<PackFile> files, PackDiscFile file)
    {
        _name = file.Path;
        _parts = file.Parts;
        _paths = file.Parts.Select(part => part.From switch
        {
            PackPart.Pack => Path.Combine(root, files[part.File!.Value].Path),
            PackPart.Disc => HostPath(discRoot, file.Path),
            PackPart.Zero => null,
            _ => throw new PackException("The mod's description is damaged. Add the mod again.")
        }).ToArray();
        _starts = new long[_parts.Count];
        for (var i = 1; i < _starts.Length; i++) _starts[i] = _starts[i - 1] + _parts[i - 1].Size;
        Length = _parts.Sum(static part => part.Size);
    }

    /// <summary>Where the original of a disc file is in an extracted disc.</summary>
    public static string HostPath(string discRoot, string discPath) => discPath == DiscTree.MainProgram
        ? Path.Combine(discRoot, "sys", "main.dol") : Path.Combine(discRoot, "files", discPath);

    public override long Length { get; }
    public override long Position { get; set; }
    public override bool CanRead => true;
    public override bool CanSeek => true;
    public override bool CanWrite => false;

    public override int Read(Span<byte> buffer)
    {
        if (Position < 0 || Position >= Length || buffer.IsEmpty) return 0;
        // the last part that starts here or before, which skips empty ones
        var index = _parts.Count - 1;
        while (_starts[index] > Position || _parts[index].Size == 0) index--;
        var part = _parts[index];
        var inside = Position - _starts[index];
        buffer = buffer[..(int)Math.Min(buffer.Length, part.Size - inside)];
        if (_paths[index] is { } path)
        {
            if (_open?.Path != path)
            {
                _open?.File.Dispose();
                _open = null;
                if (!TrackedFs.FileExists(path)) throw Missing(path);
                _open = (path, TrackedFs.OpenRead(path));
            }
            var file = _open!.Value.File;
            file.Position = (part.Offset ?? 0) + inside;
            if (file.ReadAtLeast(buffer, buffer.Length, throwOnEndOfStream: false) < buffer.Length) throw Missing(path);
        }
        else buffer.Clear();
        Position += buffer.Length;
        return buffer.Length;
    }

    private PackException Missing(string path) => new(TrackedFs.FileExists(path)
        ? $"{path} is shorter than it should be."
        : $"The mod changes {_name}, but {path} is missing.");

    public override int Read(byte[] buffer, int offset, int count) => Read(buffer.AsSpan(offset, count));

    public override long Seek(long offset, SeekOrigin origin) => Position = checked(offset + origin switch
    {
        SeekOrigin.Begin => 0,
        SeekOrigin.Current => Position,
        SeekOrigin.End => Length,
        _ => throw new ArgumentOutOfRangeException(nameof(origin))
    });

    public override void Flush() { }
    public override void SetLength(long value) => throw new NotSupportedException();
    public override void Write(byte[] buffer, int offset, int count) => throw new NotSupportedException();

    protected override void Dispose(bool disposing)
    {
        if (disposing) _open?.File.Dispose();
        _open = null;
        base.Dispose(disposing);
    }
}
