using System.Text.Encodings.Web;
using System.Text.Json;

namespace WiiCompiled.Builder;

/// <param name="Code">hash of everything in the mod that was translated.</param>
/// <param name="Content">hash of the whole mod at build time.</param>
public sealed record BuildMod(string Name, string Code, string Content, string? Payload);

/// <summary>another program on the disc that the game can start. it has an executable of its own.</summary>
/// <param name="Name">of its dol, without the extension and in lowercase.</param>
/// <param name="Dol">hash of the program that was built, which can be the one of a mod.</param>
/// <param name="DiscDol">hash of the game's own version of it, which the sdk's files are for. null with a developer's project.</param>
/// <param name="Modules">hash of its generated recomp.yml.</param>
/// <param name="VersionFolder">the sdk's own files for it, null when they did not apply.</param>
/// <param name="Data">hash of the sdk's own files for <paramref name="DiscDol"/>, also when they did not apply.</param>
public sealed record BuildProgram(string Name, string Dol, string? DiscDol, string Modules, string? VersionFolder, string? Data,
    string Executable, string ExeSha256);

/// <summary>build.json, what a finished build was made from. it is next to the game's program.</summary>
public sealed record BuildRecord
{
    public const string FileName = "build.json";
    private const int KnownSchema = 1;

    internal static readonly JsonSerializerOptions Json = new()
    {
        PropertyNamingPolicy = JsonNamingPolicy.CamelCase,
        WriteIndented = true,
        // names of mods stay readable, this never ends up in a web page
        Encoder = JavaScriptEncoder.UnsafeRelaxedJsonEscaping
    };

    public int Schema { get; init; } = KnownSchema;
    public required string SdkVersion { get; init; }
    public required string SdkBuildId { get; init; }
    public required string Netplay { get; init; }
    public required int GuestAbi { get; init; }
    public required string Rid { get; init; }
    public required string Cpu { get; init; }
    public required string GameId { get; init; }
    public required int Disc { get; init; }
    public required int Revision { get; init; }
    public required string Dol { get; init; }

    /// <summary>hash of the generated recomp.yml, which pins every module.</summary>
    public required string Modules { get; init; }

    /// <summary>the sdk's own files for this version of the game, null when they did not apply.</summary>
    public required string? VersionFolder { get; init; }
    public required string? Project { get; init; }
    public required BuildMod? Mod { get; init; }
    public required string Executable { get; init; }
    public required string ExeSha256 { get; init; }

    public IReadOnlyList<BuildProgram> Programs { get; init; } = [];

    /// <summary>programs the game can start but that can't be translated, each with the reason. the game goes on without them.</summary>
    public IReadOnlyList<string> SkippedPrograms { get; init; } = [];

    /// <summary>every file the game needs to run, with its hash. launchers may replace what is in the inputs folder, so that isn't in here.</summary>
    public IReadOnlyDictionary<string, string> Files { get; init; } = new Dictionary<string, string>();

    public required string Fingerprint { get; init; }

    /// <summary>the same on every computer that runs the same translated game.</summary>
    public required string Identity { get; init; }

    public required IReadOnlyDictionary<string, string> Shared { get; init; }
    public required string? Code { get; init; }
    public required string? Data { get; init; }
    public required IReadOnlyList<string> DisabledNatives { get; init; }

    /// <summary>kinds of machine code in any program of this game that were never compared with the reference compiler.</summary>
    public required IReadOnlyList<string> UnprovenKinds { get; init; }
    public required DateTime BuiltUtc { get; init; }

    /// <summary>null when the folder has no complete build.</summary>
    public static BuildRecord? Read(string folder)
    {
        try
        {
            using var file = File.OpenRead(Path.Combine(folder, FileName));
            return JsonSerializer.Deserialize<BuildRecord>(file, Json) is { Schema: KnownSchema } record ? record : null;
        }
        catch (Exception ex) when (ex is JsonException or FileNotFoundException or DirectoryNotFoundException)
        {
            return null;
        }
    }

    /// <summary>looks for a file of this build that is gone or changed.</summary>
    /// <returns>its path in the folder, or null when the build is whole.</returns>
    public string? FindDamage(string folder, CancellationToken ct = default)
    {
        foreach (var (name, hash) in Files)
        {
            ct.ThrowIfCancellationRequested();
            var path = Path.Combine(folder, name);
            if (!File.Exists(path) || Disk.Hash(path) != hash) return name;
        }
        return null;
    }

    internal void Write(string folder) => File.WriteAllText(Path.Combine(folder, FileName), JsonSerializer.Serialize(this, Json));
}
