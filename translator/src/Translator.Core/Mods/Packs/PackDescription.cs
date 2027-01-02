using System.Globalization;
using System.Text;
using System.Text.Json;
using System.Text.Json.Serialization;
using Translator.Core.IO;
using Translator.Core.Loading;

namespace Translator.Core.Mods.Packs;

/// <param name="Xml">Index into the description's patch files.</param>
/// <param name="Choice">Counted from 1, zero is off.</param>
public sealed record PackOption(
    int Xml, string Section, string Id, string Option, uint Choice, string ChoiceName);

/// <param name="Path">Below the pack's root, with forward slashes.</param>
/// <param name="Modified">Unix time in milliseconds, to see later whether the hashes still hold.</param>
/// <param name="Code">It decided how the game is translated, which options are on or what they do.</param>
/// <param name="Blocks">Hashes of each MiB.</param>
public sealed record PackFile(
    string Path, long Size, long Modified, string Sha256, bool Code, IReadOnlyList<string> Blocks);

/// <param name="From">"pack", "disc" or "zero".</param>
/// <param name="File">Index into the description's files, for pack.</param>
public sealed record PackPart(
    string From,
    [property: JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)] int? File,
    [property: JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)] long? Offset,
    long Size)
{
    public const string Pack = "pack", Disc = "disc", Zero = "zero";
}

/// <summary>A disc file that differs from the original, as its parts in order.</summary>
public sealed record PackDiscFile(string Path, long Size, bool Code, IReadOnlyList<PackPart> Parts);

/// <param name="Kind">"write", "search" or "ocarina".</param>
/// <param name="Value">Bytes in hex. An ocarina patch searches these.</param>
/// <param name="Original">Bytes that have to be there, or empty.</param>
public sealed record PackMemory(string Kind, string Address, string Value, string Original, uint Align)
{
    public const string Write = "write", Search = "search", Ocarina = "ocarina";

    [JsonIgnore] public uint Target => GuestTargetParser.ParseHexAddress(Address);
    [JsonIgnore] public byte[] ValueBytes => Convert.FromHexString(Value);
    [JsonIgnore] public byte[] OriginalBytes => Convert.FromHexString(Original);

    public static PackMemory Create(string kind, uint address, byte[] value, byte[] original, uint align) =>
        new(kind, $"0x{address:X8}", ChecksumUtilities.ToHex(value), ChecksumUtilities.ToHex(original), align);
}

public sealed record PackSave(string Path, [property: JsonPropertyName("clone")] bool CopiesOriginal);

/// <summary>
/// A pack resolved for one game: pack.json. Everything that decides what the pack does is settled
/// here, later steps only read it. <see cref="DiscRoot"/> and <see cref="Root"/> are paths on this
/// computer and not part of any hash.
/// </summary>
public sealed record PackDescription(
    int Schema,
    string Name,
    string? Product,
    string GameId,
    int Disc,
    int Revision,
    string DiscRoot,
    string Root,
    string Code,
    string Content,
    string? Kamek,
    IReadOnlyList<string> Xml,
    IReadOnlyList<PackOption> Options,
    IReadOnlyList<PackFile> Files,
    IReadOnlyList<PackDiscFile> DiscFiles,
    IReadOnlyList<PackMemory> Memory,
    PackSave? Save,
    IReadOnlyList<string> Warnings)
{
    public const int CurrentSchema = 1;
    public const int BlockSize = 1024 * 1024;
    public const string RetroRewind = "retro-rewind";

    // for sd/pack/xml, resolve again from sd/pack but read file paths from sd
    [JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)]
    public string? Subfolder { get; init; }

    public static PackDescription Read(string path)
    {
        PackDescription? pack;
        try { pack = JsonSerializer.Deserialize<PackDescription>(TrackedFs.ReadAllBytes(path), JsonOutput.CompactCamelCase); }
        catch (JsonException ex) { throw new PackException("The mod's description is damaged. Add the mod again.", ex); }
        if (pack is not
            {
                Schema: CurrentSchema, GameId.Length: 6, Root.Length: > 0, DiscRoot.Length: > 0,
                Files: not null, DiscFiles: not null, Memory: not null, Options: not null, Xml: not null
            })
            throw new PackException("The mod's description is not complete. Add the mod again.");
        return pack;
    }

    /// <summary>The bytes the game gets from a changed disc file.</summary>
    public Stream Open(PackDiscFile file) => new PackStream(DiscRoot, Root, Files, file);

    public byte[] ReadAllBytes(PackDiscFile file)
    {
        using var stream = Open(file);
        var bytes = new byte[stream.Length];
        stream.ReadExactly(bytes);
        return bytes;
    }

    public PackDiscFile? Find(string discPath) =>
        DiscFiles.FirstOrDefault(file => file.Path.Equals(discPath, StringComparison.OrdinalIgnoreCase));

    /// <summary>
    /// What a project has to be made with when the pack replaces some of the game's own program or
    /// modules. Null when the normal project fits, as for patches in memory and a Kamek module.
    /// </summary>
    public string? ProjectCode() => DiscFiles.Any(file => file.Code && file.Path != Kamek) ? Code : null;

    /// <exception cref="PackException">A file that decides what gets translated is not the one that was resolved.</exception>
    public void CheckCode()
    {
        foreach (var file in Files.Where(static file => file.Code))
        {
            var path = Path.Combine(Root, file.Path);
            if (!TrackedFs.FileExists(path) || ChecksumUtilities.Sha256HexOfFile(path) != file.Sha256)
                throw new PackException($"The mod's file {file.Path} changed while it was being installed. Try again.");
        }
    }

    public void Write(string path) => JsonOutput.WriteIfChanged(path, this, JsonOutput.CompactCamelCase);

    /// <summary>
    /// Fills in both hashes. Code covers what the translated game is made of, and the content
    /// everything a player can notice. They only hold bytes and paths inside the game or the pack.
    /// </summary>
    /// <param name="codeHash">The hash of a changed disc file that holds code.</param>
    internal PackDescription WithHashes(Func<PackDiscFile, string> codeHash)
    {
        var text = new StringBuilder();
        // every field on a line of its own, its length first, so no two packs give the same text
        void Add(params object?[] fields)
        {
            foreach (var field in fields)
            {
                var value = Convert.ToString(field, CultureInfo.InvariantCulture) ?? "";
                text.Append(value.Length).Append(' ').Append(value).Append('\n');
            }
        }
        string Hash() => ChecksumUtilities.Sha256Hex(Encoding.UTF8.GetBytes(text.ToString()));

        Add("code", CurrentSchema, GameId, Disc, Revision, Product, Kamek);
        foreach (var memory in Memory) Add("memory", memory.Kind, memory.Address, memory.Value, memory.Original, memory.Align);
        foreach (var file in DiscFiles.Where(static file => file.Code).OrderBy(static file => file.Path, StringComparer.Ordinal))
            Add("file", file.Path, file.Size, codeHash(file));
        var code = Hash();

        foreach (var file in DiscFiles.OrderBy(static file => file.Path, StringComparer.Ordinal))
        {
            Add("disc", file.Path, file.Size);
            foreach (var part in file.Parts)
                Add(part.From, part.File is { } index ? Files[index].Sha256 : "", part.Offset, part.Size);
        }
        Add("save", Save?.Path, Save?.CopiesOriginal);
        return this with { Code = code, Content = Hash() };
    }
}
