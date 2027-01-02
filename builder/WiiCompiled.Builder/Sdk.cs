using System.Runtime.InteropServices;
using System.Text.Json;
using WiiCompiled.Setup.Common;

namespace WiiCompiled.Builder;

/// <param name="Dol">the main.dol these files were made for.</param>
/// <param name="Data">hash of the recomp.yml and map fixes of this version.</param>
public sealed record SdkGameVersion(string Dol, string Data);

/// <param name="Code">hash of the game's own runtime code, if it has any.</param>
public sealed record SdkGame(string? Code, IReadOnlyDictionary<string, SdkGameVersion> Versions);

/// <summary>the parts of sdk.json that matter for a build.</summary>
public sealed record SdkDescription(int Schema, string Version, string BuildId, string Netplay, int GuestAbi, string Rid,
    IReadOnlyList<string> Cpus, IReadOnlyDictionary<string, string> Shared, IReadOnlyDictionary<string, SdkGame> Games,
    IReadOnlyDictionary<string, string> Files);

/// <summary>an unpacked sdk. nothing ever writes to it.</summary>
public sealed class Sdk
{
    public const string FileName = "sdk.json";
    private const int KnownSchema = 2;
    private static readonly string[] Tools = ["translator", "fastgen", "ld.lld", "nodtool"];

    private static readonly JsonSerializerOptions Json = new() { PropertyNamingPolicy = JsonNamingPolicy.CamelCase };

    public string Root { get; }
    public SdkDescription Info { get; }

    private Sdk(string root, SdkDescription info) => (Root, Info) = (root, info);

    public static string Rid => OperatingSystem.IsWindows() ? "win-x64" : "linux-x64";

    /// <param name="root">null finds the sdk this program was started from.</param>
    public static Sdk Open(string? root)
    {
        if (RuntimeInformation.ProcessArchitecture != Architecture.X64 || !OperatingSystem.IsWindows() && !OperatingSystem.IsLinux())
            throw new BuildException(BuildError.Unsupported, "Games can only be built on 64-bit Windows and Linux PCs.");

        // the program is in the sdk's tools folder
        root = Disk.FullPath(root ?? Path.Combine(AppContext.BaseDirectory, ".."));
        var info = Read(Path.Combine(root, FileName));
        if (info.Rid != Rid)
            throw new BuildException(BuildError.SdkDamaged, $"This WiiCompiled SDK is for {info.Rid}, but this computer needs {Rid}.");
        return new Sdk(root, info);
    }

    private static SdkDescription Read(string path)
    {
        try
        {
            using var file = File.OpenRead(path);
            return JsonSerializer.Deserialize<SdkDescription>(file, Json) is { } info && IsComplete(info) ? info : throw new JsonException();
        }
        catch (Exception ex) when (ex is FileNotFoundException or DirectoryNotFoundException)
        {
            throw Damaged($"{path} is missing", ex);
        }
        catch (JsonException ex)
        {
            throw Damaged($"{path} can't be read", ex);
        }
    }

    // the serializer leaves out what isn't in the file
    private static bool IsComplete(SdkDescription info) =>
        info is { Schema: KnownSchema, Version.Length: > 0, BuildId.Length: > 0, Netplay.Length: 64, Rid.Length: > 0,
            Cpus.Count: > 0, Shared.Count: > 0, Games: not null, Files.Count: > 0 } &&
        info.Games.Values.All(game => game?.Versions != null && game.Versions.Values.All(version => version is { Dol: not null, Data: not null }));

    public static BuildException Damaged(string problem, Exception? inner = null) =>
        new(BuildError.SdkDamaged, $"The WiiCompiled files are incomplete or damaged: {problem}. Download them again.", inner);

    public string Folder(string name) => Path.Combine(Root, name);

    public string Require(string name)
    {
        var path = Path.GetFullPath(Path.Combine(Root, name));
        return File.Exists(path) ? path : throw Damaged($"{name} is missing");
    }

    public string Tool(string name) => Require(Path.Combine("tools", OperatingSystem.IsWindows() ? name + ".exe" : name));

    /// <summary>the prebuilt parts for one processor level, relative to the sdk.</summary>
    public static string LibraryName(X86CpuProfile cpu) => Path.Combine("lib", ShortName(cpu));

    public static string ShortName(X86CpuProfile cpu) => cpu == X86CpuProfile.V3 ? "v3" : "v2";

    public static string LongName(X86CpuProfile cpu) => "x86-64-" + ShortName(cpu);

    /// <param name="wanted">null takes the best one both the sdk and this computer have.</param>
    public X86CpuProfile SelectCpu(X86CpuProfile? wanted, Func<X86CpuProfile> best)
    {
        // another level can be asked for to test it, this program itself already needs v2
        var cpu = wanted ?? best();
        if (wanted == null && !Info.Cpus.Contains(ShortName(cpu))) cpu = X86CpuProfile.V2;
        return Info.Cpus.Contains(ShortName(cpu)) ? cpu
            : throw new BuildException(BuildError.Unsupported, $"This WiiCompiled SDK has no {LongName(cpu)} files.");
    }

    public SdkGame? Game(string gameId) => Info.Games.GetValueOrDefault(gameId[..3]);

    /// <summary>makes sure that every file arrived whole and that the tools can run here.</summary>
    internal async Task CheckAsync(RunTool run, CancellationToken ct)
    {
        foreach (var name in Tools) Tool(name);
        await Parallel.ForEachAsync(Info.Files, ct, (entry, _) =>
        {
            if (!string.Equals(Disk.Hash(Require(entry.Key)), entry.Value, StringComparison.OrdinalIgnoreCase))
                throw Damaged($"{entry.Key} was changed");
            return ValueTask.CompletedTask;
        }).ConfigureAwait(false);

        // the output doesn't matter. a tool that can't start here throws.
        foreach (var name in Tools)
            if ((await run(new ToolCall(name, Tool(name), ["--help"], Root), ct).ConfigureAwait(false)).OutOfMemory) throw ToolRunner.OutOfMemory();
    }
}
