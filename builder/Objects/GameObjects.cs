using System.Buffers.Binary;
using System.Text;

namespace WiiCompiled.Builder.Objects;

public enum ObjectTarget
{
    /// <summary>x86-64 COFF, .obj.</summary>
    Windows,

    /// <summary>x86-64 ELF, .o.</summary>
    Linux,

    /// <summary>AArch64 ELF, .o.</summary>
    LinuxArm64,

    /// <summary>arm64 Mach-O, .o.</summary>
    MacOSArm64
}

/// <param name="Generated">What the translator wrote for the game.</param>
/// <param name="Output">An existing, empty folder.</param>
/// <param name="Mod">Whether the game is built with a pack.</param>
/// <param name="Pack">The pack.json of that pack.</param>
/// <param name="Resources">The folder with the icons of the products.</param>
public sealed record GameObjectRequest(
    string Generated, string Output, ObjectTarget Target, string SdkVersion, bool Mod, string? Pack, string Resources);

/// <summary>
/// Puts everything a game has besides its translated code in object files. Together with the prebuilt
/// runtime they link into a game without a compiler.
/// </summary>
public static class GameObjects
{
    private const string GameData = "game_data.bin";
    private const string ModData = "mod_data.bin";

    // the formats and headers of runtime/include/game_data.h
    private const uint Format = 1;
    private const int FormatInGame = 24;
    private const int GameHeaderSize = 80;
    private const int ModHeaderSize = 96;
    private const int ProductInMod = 8;
    private const int DisplayNameInMod = 12;
    private const uint RetroRewind = 1;

    /// <summary>Writes the objects and returns their full paths. Bad input throws an <see cref="InvalidDataException"/>.</summary>
    public static IReadOnlyList<string> Write(GameObjectRequest request, CancellationToken ct)
    {
        var game = ReadData(Path.Combine(request.Generated, GameData), FormatInGame, GameHeaderSize);
        var mod = request.Mod
            ? ReadData(Path.Combine(request.Generated, "build_shards", ModData), 0, ModHeaderSize)
            : null;
        var icon = Path.Combine(request.Resources, mod is not null && Word(mod, ProductInMod) == RetroRewind ? "RetroRewind" : "WiiCompiled");

        var windows = request.Target == ObjectTarget.Windows;
        var data = new ObjectSection(windows ? ".rdata" : ".rodata", 16);
        data.Add(game, 16, "kGameData", "kGame");
        data.Add(mod ?? new byte[sizeof(uint)], 16, "kModData");
        data.Add(Encoding.UTF8.GetBytes(request.SdkVersion + '\0'), 1, "kMkwSetupVersion");
        if (!windows)
        {
            data.Add(ReadInput(icon + ".png"), 1, "kProductIcon");
            data.Add([], 1, "kProductIconEnd");
        }
        var symbols = Path.Combine(request.Generated, "guest_symbols.inc");
        if (!File.Exists(symbols)) throw Missing(symbols);
        GuestSymbols.AddTo(data, request.Target, GuestSymbols.Read(symbols));
        ct.ThrowIfCancellationRequested();

        var extension = windows ? ".obj" : ".o";
        var written = new List<string> { Save("game_data", [data]) };
        if (windows)
        {
            ct.ThrowIfCancellationRequested();
            if (!File.Exists(icon + ".ico")) throw Missing(icon + ".ico");
            var title = mod is null ? "WiiCompiled" : Text(mod, DisplayNameInMod);
            written.Add(Save("game_resources", WindowsResources.Build(icon + ".ico", title, request.SdkVersion)));
        }
        return written;

        string Save(string name, IReadOnlyList<ObjectSection> sections)
        {
            var path = Path.GetFullPath(Path.Combine(request.Output, name + extension));
            File.WriteAllBytes(path, ObjectFile.Build(request.Target, sections));
            return path;
        }
    }

    // the runtime trusts these files, so a cut off or older one has to be found here
    private static byte[] ReadData(string path, int header, int headerSize)
    {
        var file = ReadInput(path);
        if (file.Length < headerSize || Word(file, header + 4) != file.Length)
            throw new InvalidDataException($"{Path.GetFileName(path)} is damaged.");
        if (Word(file, header) != Format)
            throw new InvalidDataException($"{Path.GetFileName(path)} has format {Word(file, header)}, expected {Format}.");
        return file;
    }

    private static byte[] ReadInput(string path) => File.Exists(path) ? File.ReadAllBytes(path) : throw Missing(path);

    private static InvalidDataException Missing(string path) => new($"{Path.GetFileName(path)} is missing.");

    private static uint Word(byte[] file, int offset) => BinaryPrimitives.ReadUInt32LittleEndian(file.AsSpan(offset));

    private static string Text(byte[] file, int field)
    {
        var start = Word(file, field);
        var end = start < file.Length ? Array.IndexOf(file, (byte)0, (int)start) : -1;
        return end >= 0
            ? Encoding.UTF8.GetString(file, (int)start, end - (int)start)
            : throw new InvalidDataException($"{ModData} is damaged.");
    }
}
