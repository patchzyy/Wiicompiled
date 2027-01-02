using System.Buffers.Binary;
using System.Security.Cryptography;
using System.Text;
using System.Text.Json;
using WiiCompiled.Builder.Objects;
using WiiCompiled.Setup.Common;

namespace WiiCompiled.Builder.Tests;

/// <summary>a temporary folder with a made-up game, mod and sdk. nothing in it comes from a real one.</summary>
internal sealed class TestFiles : IDisposable
{
    public const string Kind = "add r64 reg none f0 s0", OtherKind = "call r64 mem direct f1 s1";
    private static readonly JsonSerializerOptions Json = new() { PropertyNamingPolicy = JsonNamingPolicy.CamelCase };
    private static readonly string Suffix = OperatingSystem.IsWindows() ? ".exe" : "";

    public string Root { get; } = Path.GetFullPath(Directory.CreateTempSubdirectory("wiicompiled-builder-").FullName);
    public string Sdk => Path.Combine(Root, "sdk");
    public string Disc => Path.Combine(Root, "disc");
    public string Pack => Path.Combine(Root, "sd");
    public string Output => Path.Combine(Root, "games", "new");
    public string DolHash => Sha256(File.ReadAllBytes(Path.Combine(Disc, "sys", "main.dol")));

    public TestFiles()
    {
        WriteDisc();
        WriteSdk();
    }

    public void Dispose() => Directory.Delete(Root, recursive: true);

    public string Write(string path, string text) => Write(path, Encoding.UTF8.GetBytes(text));

    public string Write(string path, byte[] bytes)
    {
        path = Path.Combine(Root, path);
        Directory.CreateDirectory(Path.GetDirectoryName(path)!);
        File.WriteAllBytes(path, bytes);
        return path;
    }

    public static string Sha256(byte[] bytes) => Convert.ToHexString(SHA256.HashData(bytes)).ToLowerInvariant();

    private void WriteDisc()
    {
        Write("disc/sys/boot.bin", [.. "TSTE01"u8, 0, 1, .. new byte[0x400]]);
        Write("disc/sys/main.dol", [.. Enumerable.Repeat((byte)7, 0x200)]);
        Write("disc/files/rel/module.rel", "module");
        Write("disc/files/music/song.brstm", "song");
    }

    public void WriteSdk(Func<Dictionary<string, object?>, object>? change = null)
    {
        foreach (var tool in new[] { "translator", "fastgen", "ld.lld", "nodtool" }) Write($"sdk/tools/{tool}{Suffix}", tool);
        foreach (var cpu in new[] { "v2", "v3" })
        {
            Write($"sdk/lib/{cpu}/helpers.txt", "helper");
            Write($"sdk/lib/{cpu}/kinds.txt", Kind + "\n");
            Write($"sdk/lib/{cpu}/link.json",
                """{"schema":1,"arguments":["-o","{out}","{objects}","{cpu}/libmkw_runtime.a","{game-runtime}","--pdb={pdb}"]}""");
            Write($"sdk/lib/{cpu}/games/TST/libmkw_runtime.a", "archive");
            Write($"sdk/assets/{cpu}/level.dll", cpu);
        }
        Write("sdk/workspace/translator/signatures.jsonl", "{}");
        Write("sdk/workspace/runtime/src/games/TST/TSTE01-1/recomp.yml", "version");
        Write("sdk/workspace/runtime/src/games/XYZ/XYZE01-0/recomp.yml", "other");
        Write("sdk/assets/common/dsp_coef.bin", "dsp");
        Write("sdk/assets/games/TST/pipelines.db", "pipelines");
        Write("sdk/assets/games/XYZ/other.db", "other");
        Write("sdk/resources/WiiCompiled.png", "icon");
        File.Delete(Path.Combine(Sdk, "sdk.json"));
        var hash = new string('a', 64);
        var info = new Dictionary<string, object?>
        {
            ["schema"] = 2, ["version"] = "1.2.3", ["buildId"] = "build", ["netplay"] = hash, ["guestAbi"] = 1, ["rid"] = Builder.Sdk.Rid,
            ["cpus"] = new[] { "v3", "v2" }, ["shared"] = new Dictionary<string, string> { ["runtime"] = "r1", ["compile"] = "c1" },
            ["games"] = new Dictionary<string, object>
            {
                ["TST"] = new { Code = "code1", Versions = new Dictionary<string, object> { ["TSTE01-1"] = new { Dol = DolHash, Data = "data1" } } }
            },
            ["files"] = Directory.EnumerateFiles(Sdk, "*", SearchOption.AllDirectories)
                .ToDictionary(path => Path.GetRelativePath(Sdk, path).Replace('\\', '/'), path => Sha256(File.ReadAllBytes(path)))
        };
        Write("sdk/sdk.json", JsonSerializer.Serialize(change?.Invoke(info) ?? info, Json));
    }

    /// <summary>a mod with one code file and one other file.</summary>
    /// <param name="changedCode">programs and modules of the disc it replaces or adds.</param>
    public string WritePack(string? kamek = "Binaries/Code.pul", string? product = "retro-rewind", string gameId = "TSTE01", string codePath = "Mod/Code.pul",
        string[]? changedCode = null)
    {
        IEnumerable<string?> changed = changedCode ?? [];
        byte[] code = [1, 2, 3], track = [4, 5];
        Write("sd/Mod/Code.pul", code);
        Write("sd/Mod/track.szs", track);
        return Write("pack.json", JsonSerializer.Serialize(new
        {
            Schema = 1, Name = "Test Mod", Product = product, GameId = gameId, Disc = 0, Revision = 1, DiscRoot = Disc, Root = Pack,
            Code = new string('b', 64), Content = new string('c', 64), Kamek = kamek,
            Files = new object[]
            {
                new { Path = codePath, Size = code.Length, Sha256 = Sha256(code), Code = true },
                new { Path = "Mod/track.szs", Size = track.Length, Sha256 = Sha256(track), Code = false }
            },
            DiscFiles = changed.Append(kamek).Where(path => path != null).Select(path => new { Path = path, Code = true })
                .Append(new { Path = (string?)"track.szs", Code = false })
        }, Json));
    }

    public string WriteProject()
    {
        Write("project/MAP.txt", "map");
        Write("project/Assets/main.dol", File.ReadAllBytes(Path.Combine(Disc, "sys", "main.dol")));
        Write("project/Assets/rel/module.rel", "module");
        Write("project/Assets/notes.txt", "notes");
        return Write("project/recomp.yml", "own project");
    }

    /// <summary>sdk files for the second program too.</summary>
    public void WriteSdkForProgram(string data) => WriteSdk(info =>
    {
        info["games"] = new Dictionary<string, object>
        {
            ["TST"] = new
            {
                Code = "code1",
                Versions = new Dictionary<string, object>
                {
                    ["TSTE01-1"] = new { Dol = DolHash, Data = "data1" },
                    [FakeTools.ProgramVersion] = new { Dol = Sha256(FakeTools.Program), Data = data }
                }
            }
        };
        return info;
    });

    /// <summary>puts a second program on the disc. a project for it is only made when asked.</summary>
    public void WriteProgram(string name, string text = "second program", bool project = false)
    {
        Write($"disc/files/{name}.dol", text);
        if (!project) return;
        Write($"project-{name}/MAP.txt", "map");
        Write($"project-{name}/Assets/main.dol", text);
        Write($"project-{name}/recomp.yml", $"own project of {name}");
    }

    /// <summary>an archive with one file in it.</summary>
    public static byte[] Archive(string name, byte[] data)
    {
        const int contents = 0x200;
        var archive = new byte[contents + data.Length];
        Table("CPK ", ("TocOffset", 0x100L), ("ContentOffset", (long)contents)).CopyTo(archive, 0);
        // positions count from the table
        Table("TOC ", ("FileName", name), ("DirName", ""), ("FileSize", (long)data.Length), ("ExtractSize", (long)data.Length),
            ("FileOffset", contents - 0x100L)).CopyTo(archive, 0x100);
        data.CopyTo(archive, contents);
        return archive;
    }

    // one row, with every value in the column itself
    private static byte[] Table(string tag, params (string Name, object Value)[] columns)
    {
        static byte[] Number(long value, int size)
        {
            var bytes = new byte[8];
            BinaryPrimitives.WriteInt64BigEndian(bytes, value);
            return bytes[^size..];
        }
        var (schema, strings) = (new List<byte>(), new List<byte>());
        byte[] Text(string text)
        {
            var offset = strings.Count;
            strings.AddRange(Encoding.ASCII.GetBytes(text + "\0"));
            return Number(offset, 4);
        }
        foreach (var (name, value) in columns)
        {
            schema.Add((byte)(value is string ? 0x3a : 0x36));
            schema.AddRange(Text(name));
            schema.AddRange(value is string text ? Text(text) : Number((long)value, 8));
        }
        var (start, end) = (32 + schema.Count, 32 + schema.Count + strings.Count);
        var size = new byte[8];
        BinaryPrimitives.WriteInt64LittleEndian(size, end);
        return
        [
            .. Encoding.ASCII.GetBytes(tag), 0, 0, 0, 0, .. size, .. "@UTF"u8, .. Number(end - 8, 4), .. Number(start - 8, 4),
            .. Number(start - 8, 4), .. Number(end - 8, 4), .. new byte[4], .. Number(columns.Length, 2), 0, 0, .. Number(1, 4),
            .. schema, .. strings
        ];
    }

    public BuildRequest Request() => new(Disc, Output) { Sdk = Sdk, Threads = 2 };
}

/// <summary>acts like the tools of the sdk and remembers how they were called.</summary>
internal sealed class FakeTools
{
    public List<ToolCall> Calls { get; } = [];
    public List<GameObjectRequest> Objects { get; } = [];
    public string Kinds { get; set; } = TestFiles.Kind;

    /// <summary>the other programs new-game makes a project for.</summary>
    public List<string> Programs { get; } = [];

    public const string ProgramVersion = "TSTE01-2";
    public static byte[] Program => "second program"u8.ToArray();

    /// <summary>what a mod replaces these programs with.</summary>
    public byte[]? ChangedProgram { get; set; }

    /// <summary>the sdk has files that fit these programs.</summary>
    public bool HasProgramVersion { get; set; }

    /// <summary>the programs it can't make one for, with the reason.</summary>
    public List<string> Skipped { get; } = [];

    /// <summary>runs instead of a tool. null lets the tool do its normal work.</summary>
    public Func<ToolCall, ToolResult?>? Instead { get; set; }

    public X86CpuProfile BestCpu { get; set; } = X86CpuProfile.V3;

    public BuildHost Host => new(() => BestCpu, WriteObjects, (call, ct) =>
    {
        ct.ThrowIfCancellationRequested();
        Calls.Add(call);
        if (Instead?.Invoke(call) is { } result) return Task.FromResult(result);
        Work(call);
        return Task.FromResult(new ToolResult(0, []));
    });

    public ToolCall Call(string first) => Calls.Single(call => call.Name == first || call.Arguments.FirstOrDefault() == first);

    /// <summary>the projects that were translated, in order.</summary>
    public IEnumerable<string> Translated => Calls.Where(call => call.Arguments[0] == "translate")
        .Select(call => Path.GetFileName(Path.GetDirectoryName(Option(call, "--project"))!));

    public static string? Option(ToolCall call, string name)
    {
        var index = call.Arguments.ToList().IndexOf(name);
        return index < 0 ? null : call.Arguments[index + 1];
    }

    private IReadOnlyList<string> WriteObjects(GameObjectRequest request, CancellationToken ct)
    {
        Objects.Add(request);
        var path = Path.Combine(request.Output, "game_data.o");
        File.WriteAllText(path, "data");
        return [path];
    }

    private void Work(ToolCall call)
    {
        switch (call.Name, call.Arguments[0])
        {
            case ("nodtool", "extract"):
                Directory.CreateDirectory(Path.Combine(call.Arguments[2], "sys"));
                File.WriteAllBytes(Path.Combine(call.Arguments[2], "sys", "boot.bin"), [.. "TSTE01"u8, 0, 1, .. new byte[0x20]]);
                File.WriteAllBytes(Path.Combine(call.Arguments[2], "sys", "main.dol"), new byte[0x200]);
                break;
            case ("translator", "new-game"):
                var project = Directory.CreateDirectory(Path.Combine(call.Folder, "projects", "local")).FullName;
                File.WriteAllText(Path.Combine(project, "recomp.yml"), "game: test\r\n");
                File.WriteAllText(Path.Combine(project, "game-version.txt"), "TSTE01-1");
                if (Skipped.Count > 0) File.WriteAllLines(Path.Combine(project, "skipped-programs.txt"), Skipped);
                foreach (var name in Programs)
                {
                    var assets = Directory.CreateDirectory(Path.Combine($"{project}-{name}", "Assets")).FullName;
                    File.WriteAllBytes(Path.Combine(assets, "main.dol"), ChangedProgram ?? Program);
                    File.WriteAllText(Path.Combine($"{project}-{name}", "original-dol.txt"), TestFiles.Sha256(Program));
                    if (HasProgramVersion) File.WriteAllText(Path.Combine($"{project}-{name}", "game-version.txt"), ProgramVersion);
                    File.WriteAllText(Path.Combine($"{project}-{name}", "recomp.yml"), $"game: {name}\n");
                }
                break;
            case ("translator", "translate"):
                var generated = Directory.CreateDirectory(Path.Combine(call.Folder, "generated")).FullName;
                File.WriteAllText(Path.Combine(generated, "disabled_natives.txt"), "0x80001234\n");
                break;
            case ("fastgen", _) when Option(call, "--out") is { } output:
                File.WriteAllText(Path.Combine(output, "shard_0.o"), "code");
                File.WriteAllText(Path.Combine(output, "objects.txt"), "shard_0.o\n");
                File.WriteAllText(Path.Combine(output, "kinds.txt"), Kinds + "\n");
                break;
            case ("ld.lld", var response) when response.StartsWith('@'):
                var lines = File.ReadAllLines(response[1..]).Select(line => line.Trim('"')).ToList();
                File.WriteAllText(lines[lines.IndexOf("-o") + 1], "program");
                break;
        }
    }
}
