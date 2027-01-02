using System.Buffers;
using Translator.Core.IO;
using System.Security.Cryptography;
using System.Text;
using Translator.Core.Loading;

namespace Translator.Core.Build;

/// <summary>
/// One bundled translation unit. Sha256/SourceByteLength are populated by TranslationSourceBundle.Read
/// from the already-verified on-disk record, so consumers can validate against external metadata
/// without re-hashing; entries built by producers leave them unset.
/// </summary>
public sealed record TranslationSourceBundleEntry(
    uint EntryPoint,
    string VirtualPath,
    string Source,
    string? Sha256 = null,
    long SourceByteLength = -1);

/// <summary>Versioned deterministic source handoff between lowering and aggregate shard emission.</summary>
public sealed class TranslationSourceBundle
{
    private static readonly byte[] Magic = "MKWSRC01"u8.ToArray();
    public const int FormatVersion = 1;
    private readonly IReadOnlyList<TranslationSourceBundleEntry> _entries;
    // A null value marks an address carried by more than one virtual path. Such an
    // address is ambiguous and must not resolve, exactly as the previous linear
    // "exactly one match" probe behaved.
    private readonly Dictionary<uint, TranslationSourceBundleEntry?> _byEntryPoint;

    private TranslationSourceBundle(IReadOnlyList<TranslationSourceBundleEntry> entries)
    {
        _entries = entries;
        _byEntryPoint = new Dictionary<uint, TranslationSourceBundleEntry?>(entries.Count);
        foreach (var entry in entries)
        {
            if (!_byEntryPoint.TryAdd(entry.EntryPoint, entry)) _byEntryPoint[entry.EntryPoint] = null;
        }
    }

    public IReadOnlyList<TranslationSourceBundleEntry> Entries => _entries;
    public bool TryGet(uint entryPoint, out TranslationSourceBundleEntry entry)
    {
        if (_byEntryPoint.TryGetValue(entryPoint, out var match) && match is not null)
        {
            entry = match;
            return true;
        }
        entry = null!;
        return false;
    }

    public static void Write(string path, IEnumerable<TranslationSourceBundleEntry> entries)
    {
        var ordered = entries.OrderBy(static entry => entry.EntryPoint).ThenBy(static entry => entry.VirtualPath, StringComparer.Ordinal).ToArray();
        if (ordered.Select(static entry => (entry.EntryPoint, entry.VirtualPath)).Distinct().Count() != ordered.Length)
            throw new InvalidDataException("Translation source bundle contains duplicate address/path identities.");
        var fullPath = Path.GetFullPath(path);
        TrackedFs.CreateDirectory(Path.GetDirectoryName(fullPath)!);
        var temporary = $"{fullPath}.tmp.{Guid.NewGuid():N}";
        using (var stream = TrackedFs.Create(temporary))
        using (var writer = new BinaryWriter(stream, Encoding.UTF8, leaveOpen: false))
        {
            writer.Write(Magic);
            writer.Write(FormatVersion);
            writer.Write(ordered.Length);
            foreach (var entry in ordered)
            {
                var pathBytes = Encoding.UTF8.GetBytes(entry.VirtualPath.Replace('\\', '/'));
                var sourceBytes = Encoding.UTF8.GetBytes(entry.Source);
                writer.Write(entry.EntryPoint);
                writer.Write(pathBytes.Length);
                writer.Write(pathBytes);
                writer.Write(sourceBytes.Length);
                writer.Write(SHA256.HashData(sourceBytes));
                writer.Write(sourceBytes);
            }
        }
        FileOutput.MoveIfChanged(temporary, fullPath);
    }

    public static TranslationSourceBundleWriter CreateWriter(string path, int entryCount) => new(path, entryCount, Magic, FormatVersion);

    /// <summary>
    /// The bundle a <see cref="Read"/> of a freshly written file would return, built from entries the
    /// caller already holds instead of re-reading, re-hashing and re-decoding hundreds of megabytes.
    /// Every entry must carry <see cref="TranslationSourceBundleEntry.Sha256"/> and
    /// <see cref="TranslationSourceBundleEntry.SourceByteLength"/> of its UTF-8 encoding, and its
    /// <see cref="TranslationSourceBundleEntry.Source"/> must be exactly what decoding those bytes
    /// yields (see <see cref="Utf8RoundTrip"/>), which is what makes the two indistinguishable.
    /// </summary>
    public static TranslationSourceBundle FromEncodedEntries(IReadOnlyList<TranslationSourceBundleEntry> entries)
    {
        var identities = new HashSet<(uint, string)>();
        foreach (var entry in entries)
        {
            if (entry.Sha256 is null || entry.SourceByteLength < 0)
                throw new ArgumentException($"Translation source 0x{entry.EntryPoint:X8} has no encoded digest.", nameof(entries));
            if (!identities.Add((entry.EntryPoint, entry.VirtualPath.Replace('\\', '/'))))
                throw new InvalidDataException($"Duplicate translation source 0x{entry.EntryPoint:X8} '{entry.VirtualPath}'.");
        }
        return new TranslationSourceBundle(entries);
    }

    /// <summary>
    /// The string a bundle read returns for a source whose UTF-8 encoding is <paramref name="utf8"/>.
    /// Equal to <paramref name="source"/> unless it holds unpaired surrogates (which UTF-8 cannot carry);
    /// an encoding as long as the text is pure ASCII and therefore decodes back unchanged.
    /// </summary>
    public static string Utf8RoundTrip(string source, ReadOnlySpan<byte> utf8) =>
        utf8.Length == source.Length ? source : Encoding.UTF8.GetString(utf8);

    public static TranslationSourceBundle Read(string path)
    {
        using var reader = TranslationSourceReader.Open(path);
        return new TranslationSourceBundle(reader.Sources.Select(source => new TranslationSourceBundleEntry(
            source.EntryPoint,
            source.VirtualPath,
            reader.Read(source),
            ChecksumUtilities.ToHex(source.Sha256),
            source.ByteLength)).ToArray());
    }

    /// <summary>Checks the layout of a whole bundle, but skips over the sources themselves.</summary>
    internal static IReadOnlyList<TranslationSourceLocation> ReadLocations(string path)
    {
        using var stream = TrackedFs.OpenRead(path);
        using var reader = new BinaryReader(stream, Encoding.UTF8, leaveOpen: false);
        var end = stream.Length;
        if (!reader.ReadBytes(Magic.Length).SequenceEqual(Magic) || reader.ReadInt32() != FormatVersion)
            throw new InvalidDataException($"Unsupported translation source bundle '{path}'.");
        var count = reader.ReadInt32();
        // address, path length, source length and digest
        const int SmallestEntry = 3 * sizeof(int) + SHA256.HashSizeInBytes;
        if (count < 0 || count > (end - stream.Position) / SmallestEntry)
            throw new InvalidDataException($"The entry count of translation source bundle '{path}' doesn't fit its size.");
        var sources = new List<TranslationSourceLocation>(count);
        var identities = new HashSet<(uint, string)>();
        for (var i = 0; i < count; i++)
        {
            var address = reader.ReadUInt32();
            var virtualPath = Encoding.UTF8.GetString(ReadBoundedBytes(reader, 1 << 20));
            var sourceLength = reader.ReadInt32();
            var hash = reader.ReadBytes(SHA256.HashSizeInBytes);
            if (hash.Length != SHA256.HashSizeInBytes || sourceLength < 0 || sourceLength > end - stream.Position)
                throw new InvalidDataException($"Translation source 0x{address:X8} is truncated or corrupt.");
            if (!identities.Add((address, virtualPath)))
                throw new InvalidDataException($"Duplicate translation source 0x{address:X8} '{virtualPath}'.");
            sources.Add(new TranslationSourceLocation(address, virtualPath, stream.Position, sourceLength, hash));
            stream.Seek(sourceLength, SeekOrigin.Current);
        }
        if (stream.Position != end) throw new InvalidDataException("Translation source bundle has trailing data.");
        return sources;
    }

    private static byte[] ReadBoundedBytes(BinaryReader reader, int maximum)
    {
        var length = reader.ReadInt32();
        if (length < 0 || length > maximum) throw new InvalidDataException("Invalid translation bundle string length.");
        var bytes = reader.ReadBytes(length);
        if (bytes.Length != length) throw new EndOfStreamException();
        return bytes;
    }
}

/// <summary>Where one source sits in a written bundle.</summary>
public readonly record struct TranslationSourceLocation(
    uint EntryPoint, string VirtualPath, long Offset, int ByteLength, byte[] Sha256);

/// <summary>
/// Reads single sources from a bundle, so generated code doesn't have to be in memory until its shard is
/// emitted. Every read is checked against the digest in the bundle. Safe to use from many threads at once.
/// </summary>
public sealed class TranslationSourceReader : IDisposable
{
    private readonly ReadBackFile _file;
    // null marks an address that more than one path carries, which can't be looked up
    private readonly Dictionary<uint, TranslationSourceLocation?> _byEntryPoint;

    /// <summary>For a bundle this process has just written.</summary>
    /// <param name="sources">The <see cref="TranslationSourceBundleWriter.Sources"/> of the completed bundle.</param>
    public TranslationSourceReader(string path, IReadOnlyList<TranslationSourceLocation> sources)
    {
        Sources = sources;
        _byEntryPoint = new Dictionary<uint, TranslationSourceLocation?>(sources.Count);
        foreach (var source in sources)
        {
            if (!_byEntryPoint.TryAdd(source.EntryPoint, source)) _byEntryPoint[source.EntryPoint] = null;
        }
        _file = TrackedFs.OpenForReadBack(path);
    }

    /// <summary>For any bundle on disk. Only its headers are read here.</summary>
    public static TranslationSourceReader Open(string path) => new(path, TranslationSourceBundle.ReadLocations(path));

    public IReadOnlyList<TranslationSourceLocation> Sources { get; }

    public bool TryGet(uint entryPoint, out TranslationSourceLocation source)
    {
        var match = _byEntryPoint.GetValueOrDefault(entryPoint);
        source = match.GetValueOrDefault();
        return match.HasValue;
    }

    public string Read(TranslationSourceLocation source)
    {
        var buffer = ArrayPool<byte>.Shared.Rent(source.ByteLength);
        try
        {
            var bytes = buffer.AsSpan(0, source.ByteLength);
            if (_file.Read(source.Offset, bytes) != bytes.Length || !SHA256.HashData(bytes).AsSpan().SequenceEqual(source.Sha256))
                throw new InvalidDataException($"Translation source 0x{source.EntryPoint:X8} is truncated or corrupt.");
            return Encoding.UTF8.GetString(bytes);
        }
        finally
        {
            ArrayPool<byte>.Shared.Return(buffer);
        }
    }

    public void Dispose() => _file.Dispose();
}

public sealed class TranslationSourceBundleWriter : IDisposable
{
    private readonly string _path;
    private readonly string _temporary;
    private readonly int _expectedCount;
    private readonly BinaryWriter _writer;
    private readonly List<TranslationSourceLocation> _sources;
    private long _position;
    private bool _completed;
    private (uint Address, string Path)? _previous;

    internal TranslationSourceBundleWriter(string path, int entryCount, byte[] magic, int version)
    {
        if (entryCount < 0) throw new ArgumentOutOfRangeException(nameof(entryCount));
        _path = Path.GetFullPath(path);
        TrackedFs.CreateDirectory(Path.GetDirectoryName(_path)!);
        SweepAbandonedTemporaries(_path);
        _temporary = $"{_path}.tmp.{Guid.NewGuid():N}";
        _expectedCount = entryCount;
        _sources = new List<TranslationSourceLocation>(entryCount);
        _writer = new BinaryWriter(TrackedFs.Create(_temporary), Encoding.UTF8, leaveOpen: false);
        _writer.Write(magic);
        _writer.Write(version);
        _writer.Write(entryCount);
        _position = magic.Length + 2 * sizeof(int);
    }

    /// <summary>Every source written so far. They can be read from the target path after <see cref="Complete"/>.</summary>
    public IReadOnlyList<TranslationSourceLocation> Sources => _sources;

    /// <summary>
    /// A killed run leaves its in-progress temporary behind, and those orphans are
    /// hundreds of megabytes each. Only the exact "target.tmp." prefix is swept, and a
    /// file another process still holds open is left alone.
    /// </summary>
    private static void SweepAbandonedTemporaries(string targetPath)
    {
        var directory = Path.GetDirectoryName(targetPath)!;
        var prefix = Path.GetFileName(targetPath) + ".tmp.";
        // The pattern is a Win32 wildcard, so re-check the prefix explicitly and
        // snapshot the listing before deleting from it.
        foreach (var candidate in TrackedFs.EnumerateOutputFiles(directory, prefix + "*").ToArray())
        {
            if (!Path.GetFileName(candidate).StartsWith(prefix, StringComparison.Ordinal)) continue;
            try
            {
                TrackedFs.Delete(candidate);
            }
            catch (IOException)
            {
            }
            catch (UnauthorizedAccessException)
            {
            }
        }
    }

    public void Write(TranslationSourceBundleEntry entry)
    {
        var sourceBytes = Encoding.UTF8.GetBytes(entry.Source);
        WriteEncoded(entry.EntryPoint, entry.VirtualPath, sourceBytes, SHA256.HashData(sourceBytes));
    }

    /// <summary>
    /// Appends a source the caller has already UTF-8 encoded and hashed, so encoding and hashing can
    /// run on the emitting workers instead of this single ordered writer. Byte-identical to
    /// <see cref="Write"/>; <paramref name="sha256"/> must be the SHA-256 of <paramref name="sourceBytes"/>.
    /// </summary>
    public void WriteEncoded(uint entryPoint, string virtualPathText, byte[] sourceBytes, byte[] sha256)
    {
        if (_completed || _sources.Count >= _expectedCount) throw new InvalidOperationException("Translation source bundle writer is complete.");
        if (sha256.Length != SHA256.HashSizeInBytes) throw new ArgumentException("Expected a SHA-256 digest.", nameof(sha256));
        var virtualPath = virtualPathText.Replace('\\', '/');
        if (_previous is { } previous &&
            (entryPoint < previous.Address ||
             (entryPoint == previous.Address && string.CompareOrdinal(virtualPath, previous.Path) <= 0)))
            throw new InvalidDataException("Translation source bundle entries must be written in deterministic address/path order.");
        var pathBytes = Encoding.UTF8.GetBytes(virtualPath);
        _writer.Write(entryPoint);
        _writer.Write(pathBytes.Length);
        _writer.Write(pathBytes);
        _writer.Write(sourceBytes.Length);
        _writer.Write(sha256);
        _writer.Write(sourceBytes);
        _previous = (entryPoint, virtualPath);
        // address, path length, path, source length and digest come before the source
        var offset = _position + sizeof(uint) + sizeof(int) + pathBytes.Length + sizeof(int) + sha256.Length;
        _sources.Add(new TranslationSourceLocation(entryPoint, virtualPath, offset, sourceBytes.Length, sha256));
        _position = offset + sourceBytes.Length;
    }

    public void Complete()
    {
        if (_sources.Count != _expectedCount)
            throw new InvalidOperationException($"Translation source bundle expected {_expectedCount} entries but received {_sources.Count}.");
        _writer.Dispose();
        FileOutput.MoveIfChanged(_temporary, _path);
        _completed = true;
    }

    public void Dispose()
    {
        _writer.Dispose();
        if (!_completed && TrackedFs.FileExists(_temporary)) TrackedFs.Delete(_temporary);
    }
}
