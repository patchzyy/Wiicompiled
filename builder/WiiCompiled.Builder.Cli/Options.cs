using WiiCompiled.Setup.Common;

namespace WiiCompiled.Builder.Cli;

/// <summary>what somebody typed after the name of the program.</summary>
internal sealed class Options
{
    public const string Game = "game", Fingerprint = "fingerprint", CheckSdk = "check-sdk";

    public const string Help = """
        wiicompiled-build game --disc <folder or image> --out <new folder>
            --mod <pack.json>          build it with a mod
            --payload <file>           the Retro WFC payload for Retro Rewind
            --project <recomp.yml>     use this project instead of the automatic one
            --sdk <folder>             default: the sdk this program is in
            --cpu auto|v3|v2|arm64     default: the best one for this computer
            --threads <number>         default: all of them
            --work <new folder>        default: next to the output
            --keep-work                don't remove the work folder
            --log <file>               default: next to the output
            --progress text|json
            --cancel-on-stdin-close
        wiicompiled-build fingerprint --disc <folder> [--mod --payload --project --sdk --cpu --progress]
        wiicompiled-build check-sdk [--sdk --progress]
        """;

    private const string Disc = "--disc", Out = "--out", Mod = "--mod", Payload = "--payload", Project = "--project", Sdk = "--sdk",
        Cpu = "--cpu", ThreadCount = "--threads", Work = "--work", KeepWork = "--keep-work", Log = "--log", Progress = "--progress",
        CancelOnClose = "--cancel-on-stdin-close";

    private static readonly string[] Switches = [KeepWork, CancelOnClose];

    private static readonly Dictionary<string, string[]> Commands = new()
    {
        [Game] = [Disc, Out, Mod, Payload, Project, Sdk, Cpu, ThreadCount, Work, KeepWork, Log, Progress, CancelOnClose],
        [Fingerprint] = [Disc, Mod, Payload, Project, Sdk, Cpu, Progress, CancelOnClose],
        [CheckSdk] = [Sdk, Progress, CancelOnClose]
    };

    private readonly Dictionary<string, string> _values = [];

    public string Command { get; }
    public bool CancelOnStdinClose => _values.ContainsKey(CancelOnClose);
    public string? SdkFolder => _values.GetValueOrDefault(Sdk);

    public Options(string[] args)
    {
        Command = args.FirstOrDefault() ?? "";
        if (!Commands.TryGetValue(Command, out var known)) throw Usage($"Unknown command '{Command}'.");
        for (var index = 1; index < args.Length; index++)
        {
            var name = args[index];
            if (!known.Contains(name)) throw Usage($"Unknown option '{name}' for {Command}.");
            var value = "";
            if (!Switches.Contains(name) && (++index == args.Length || (value = args[index]).Length == 0)) throw Usage($"{name} needs a value.");
            if (!_values.TryAdd(name, value)) throw Usage($"{name} can only be used once.");
        }
        if (_values.GetValueOrDefault(Progress) is { } progress and not ("text" or "json")) throw Usage($"--progress can't be '{progress}'.");
    }

    /// <summary>also works when the rest makes no sense, so a launcher always gets errors it can read.</summary>
    public static bool WantsJson(string[] args) => Array.IndexOf(args, Progress) is >= 0 and var index && args.ElementAtOrDefault(index + 1) == "json";

    public BuildInputs Inputs() => new(Required(Disc))
    {
        Sdk = SdkFolder, Mod = _values.GetValueOrDefault(Mod), Payload = _values.GetValueOrDefault(Payload),
        Project = _values.GetValueOrDefault(Project), Cpu = ReadCpu()
    };

    public BuildRequest Request() => new(Required(Disc), Required(Out))
    {
        Sdk = SdkFolder, Mod = _values.GetValueOrDefault(Mod), Payload = _values.GetValueOrDefault(Payload),
        Project = _values.GetValueOrDefault(Project), Cpu = ReadCpu(),
        Threads = ReadThreads(), Work = _values.GetValueOrDefault(Work), KeepWork = _values.ContainsKey(KeepWork),
        Log = _values.GetValueOrDefault(Log)
    };

    private string Required(string name) => _values.GetValueOrDefault(name) ?? throw Usage($"{name} is missing.");

    private CpuLevel? ReadCpu() => _values.GetValueOrDefault(Cpu) switch
    {
        null or "auto" => null,
        "v3" => CpuLevel.V3,
        "v2" => CpuLevel.V2,
        "arm64" => CpuLevel.Arm64,
        var other => throw Usage($"--cpu can't be '{other}'.")
    };

    private int? ReadThreads() => _values.GetValueOrDefault(ThreadCount) switch
    {
        null => null,
        var text when int.TryParse(text, out var count) && count > 0 => count,
        var other => throw Usage($"--threads can't be '{other}'.")
    };

    private static BuildException Usage(string message) => new(BuildError.Usage, message);
}
