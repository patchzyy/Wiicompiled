using System.Security.Cryptography;
using System.Text;
using System.Text.Json;
using WiiCompiled.Builder;
using WiiCompiled.Setup.Common;

namespace WiiCompiled.Setup.Products.Tests;

/// <summary>
/// made-up games and an sdk whose tools only pretend to work, so a whole installation can be tested in a second.
/// the self-tests of the windows setup use it too.
/// </summary>
internal sealed class FakeSdk
{
    public const string GameId = "RMCP01";
    private static readonly JsonSerializerOptions Json = new() { PropertyNamingPolicy = JsonNamingPolicy.CamelCase };

    public List<BuildRequest> Builds { get; } = [];
    public List<IReadOnlyList<string>> Translations { get; } = [];

    /// <summary>runs before a build does anything.</summary>
    public Action<BuildRequest>? OnBuild { get; set; }

    /// <summary>gets the finished folder, like security software does.</summary>
    public Action<string>? OnBuilt { get; set; }

    /// <summary>what the translator answers instead of reading the pack.</summary>
    public ToolOutput? Refusal { get; set; }

    public X86CpuProfile Cpu { get; set; } = X86CpuProfile.V3;

    public SdkTools Tools => new()
    {
        Build = (request, progress, ct) => Task.Run(() => Build(request, progress, ct), ct),
        Fingerprint = (inputs, _) => Task.FromResult(Fingerprint(inputs)),
        Check = (folder, _) => { Check(folder); return Task.CompletedTask; },
        Translate = (program, arguments, _) => Task.FromResult(ResolveMod(program, arguments))
    };

    public static string Write(string path, string text)
    {
        Directory.CreateDirectory(Path.GetDirectoryName(path)!);
        File.WriteAllText(path, text);
        return path;
    }

    public static string Hash(string path) => Hash(File.ReadAllBytes(path));

    private static string Hash(byte[] bytes) => Convert.ToHexString(SHA256.HashData(bytes)).ToLowerInvariant();

    /// <summary>a file that every game needs next to it.</summary>
    public const string Asset = "dsp_coef.bin";

    /// <param name="shared">another value is another release.</param>
    /// <param name="nodtool">a script that can be run, where a disc has to be extracted.</param>
    public static void WriteSdk(string folder, string shared = "1", string? nodtool = null)
    {
        foreach (var tool in new[] { "translator", "fastgen", "ld.lld", "nodtool" })
            Write(Path.Combine(folder, "tools", tool + (OperatingSystem.IsWindows() ? ".exe" : "")), tool + shared);
        if (nodtool != null) Write(Path.Combine(folder, "tools", "nodtool"), nodtool);
        Write(Path.Combine(folder, "tools", "helper.dll"), "helper");
        Write(Path.Combine(folder, "assets", "common", Asset), "asset");
        Write(Path.Combine(folder, "resources", "WiiCompiled.png"), "icon");
        Write(Path.Combine(folder, "resources", "RetroRewind.png"), "retro icon");
        File.Delete(Path.Combine(folder, Sdk.FileName));
        var files = Directory.EnumerateFiles(folder, "*", SearchOption.AllDirectories)
            .ToDictionary(path => Path.GetRelativePath(folder, path).Replace('\\', '/'), Hash);
        Write(Path.Combine(folder, Sdk.FileName), JsonSerializer.Serialize(new SdkDescription(2, "1.0.0", "build" + shared,
            new string('a', 64), 1, Sdk.Rid, ["v2", "v3"], new Dictionary<string, string> { ["runtime"] = shared },
            new Dictionary<string, SdkGame> { ["RMC"] = new("code", new Dictionary<string, SdkGameVersion>()) }, files), Json));
    }

    public static void WriteGame(string data)
    {
        Write(Path.Combine(data, "sys", "boot.bin"), GameId + new string('\0', 26));
        Write(Path.Combine(data, "sys", "main.dol"), "dol");
        Write(Path.Combine(data, "sys", "fst.bin"), "fst");
        Write(Path.Combine(data, "files", "rel", "StaticR.rel"), "rel");
    }

    public static string WriteRetroRewind(string folder, string codePul = "code", string xml = "xml")
    {
        Write(Path.Combine(folder, "RetroRewind6", "Binaries", "Code.pul"), codePul);
        Write(Path.Combine(folder, "RetroRewind6", "xml", "RetroRewind6.xml"), xml);
        return Path.Combine(folder, "RetroRewind6");
    }

    private static void Check(string folder)
    {
        foreach (var (name, hash) in Sdk.Open(folder).Info.Files)
        {
            var path = Path.Combine(folder, name);
            if (!File.Exists(path) || Hash(path) != hash) throw Sdk.Damaged($"{name} was changed");
        }
    }

    private BuildFingerprint Fingerprint(BuildInputs inputs)
    {
        var sdk = Sdk.Open(inputs.Sdk);
        var dol = Path.Combine(inputs.Disc, "sys", "main.dol");
        if (!File.Exists(dol)) throw new BuildException(BuildError.GameUnusable, "This game can't be used: main.dol is missing.");
        var text = string.Join('|', sdk.Info.Shared["runtime"], Cpu, Hash(dol),
            inputs.Mod == null ? "" : RetroRewindPack.Read(inputs.Mod).Code, inputs.Payload == null ? "" : Hash(inputs.Payload));
        return new BuildFingerprint(Hash(Encoding.UTF8.GetBytes(text)), GameId, Cpu);
    }

    private BuildResult Build(BuildRequest request, IProgress<BuildProgress> progress, CancellationToken ct)
    {
        lock (Builds) Builds.Add(request);
        progress.Report(new BuildProgress(BuildStep.Prepare, 0, "Getting ready"));
        OnBuild?.Invoke(request);
        ct.ThrowIfCancellationRequested();
        progress.Report(new BuildProgress(BuildStep.Compile, 0.5, "Compiling the game"));

        var sdk = Sdk.Open(request.Sdk);
        var name = ProductInspector.ExecutableName(request.Mod == null ? ProductKind.Base : ProductKind.RetroRewind);
        var executable = Write(Path.Combine(request.Output, name), $"{Builds.Count}".PadRight(70_000, 'x'));
        var asset = Path.Combine(request.Output, Asset);
        File.Copy(Path.Combine(sdk.Root, "assets", "common", Asset), asset);
        var payload = request.Payload == null ? null : Hash(request.Payload);
        BuildMod? mod = null;
        if (request.Mod != null)
        {
            var pack = RetroRewindPack.Read(request.Mod);
            mod = new BuildMod("Retro Rewind", pack.Code, new string('c', 64), payload);
            var inputs = Directory.CreateDirectory(Path.Combine(request.Output, "inputs")).FullName;
            File.Copy(request.Mod, Path.Combine(inputs, "pack.json"));
            if (request.Payload != null) File.Copy(request.Payload, Path.Combine(inputs, "payload.bin"));
            foreach (var file in pack.Files.Where(file => file.Code))
                Write(Path.Combine(inputs, "files", file.Path), File.ReadAllText(Path.Combine(pack.Root, file.Path)));
        }
        var record = new BuildRecord
        {
            SdkVersion = sdk.Info.Version, SdkBuildId = sdk.Info.BuildId, Netplay = sdk.Info.Netplay, GuestAbi = sdk.Info.GuestAbi,
            Rid = sdk.Info.Rid, Cpu = Sdk.LongName(Cpu), GameId = GameId, Disc = 0, Revision = 0,
            Dol = Hash(Path.Combine(request.Disc, "sys", "main.dol")), Modules = "", VersionFolder = null, Project = null, Mod = mod,
            Executable = name, ExeSha256 = Hash(executable),
            Files = new Dictionary<string, string> { [name] = Hash(executable), [Asset] = Hash(asset) }, Fingerprint = Fingerprint(request).Value, Identity = "", Shared = sdk.Info.Shared,
            Code = "code", Data = null, DisabledNatives = [], UnprovenKinds = ["add r64 reg"], BuiltUtc = DateTime.UtcNow
        };
        Write(Path.Combine(request.Output, BuildRecord.FileName), JsonSerializer.Serialize(record, Json));
        OnBuilt?.Invoke(request.Output);
        progress.Report(new BuildProgress(BuildStep.Finish, 1, "Done"));
        return new BuildResult(request.Output, name, record, new Dictionary<BuildStep, double>());
    }

    private ToolOutput ResolveMod(string program, IReadOnlyList<string> arguments)
    {
        Translations.Add([program, .. arguments]);
        if (Refusal != null) return Refusal;
        string Option(string name) => arguments[arguments.ToList().IndexOf(name) + 1];
        var pack = Option("--pack");
        var (codePul, xml) = (Path.Combine(pack, "Binaries", "Code.pul"), Path.Combine(pack, "xml", "RetroRewind6.xml"));
        // space around the xml is a change the translation doesn't see
        Write(Option("--out"), JsonSerializer.Serialize(new
        {
            Schema = 1, Name = "Retro Rewind", Product = "retro-rewind", Code = Hash(Encoding.UTF8.GetBytes(Hash(codePul) + File.ReadAllText(xml).Trim())),
            Root = Path.GetDirectoryName(pack),
            Files = Directory.EnumerateFiles(pack, "*", SearchOption.AllDirectories).Order(StringComparer.Ordinal).Select(path => new
            {
                Path = "RetroRewind6/" + Path.GetRelativePath(pack, path).Replace('\\', '/'), Sha256 = Hash(path), Code = path == codePul || path == xml
            })
        }, Json));
        return new ToolOutput(0, "");
    }
}

/// <summary>keeps what a setup reports.</summary>
internal sealed class RecordingReporter : IInstallReporter
{
    public List<(string Stage, string Message, int Percent)> Steps { get; } = [];
    public List<string> Lines { get; } = [];

    public void Progress(string stage, string message, int percent) { lock (Lines) Steps.Add((stage, message, percent)); }
    public void Diagnostic(string line) { lock (Lines) Lines.Add(line); }
}
