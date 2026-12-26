using System.Text;
using Translator.Cli.Configuration;
using Translator.Core;
using Translator.Core.IO;
using Translator.Core.Loading;
using Translator.Core.NewGame;
using Translator.Core.Parsing.Dol;
using Translator.Core.Parsing.Rel;
using YamlDotNet.Serialization;

internal static class NewGameCommand
{
    private static string Catalog(string root) =>
        Path.Combine(root, "translator", "src", "Translator.Core", "NewGame", "Signatures.jsonl");

    public static int Run(string[] args, string usage)
    {
        try
        {
            switch (args)
            {
                case ["new-game", var disc]:
                    Create(disc, null);
                    break;
                case ["new-game", var folder, "--name", var name]:
                    Create(folder, name);
                    break;
                case ["make-signatures", "--project", var project]:
                    MakeSignatures(TranslationProjectConfig.Load(project));
                    break;
                default:
                    Console.Error.WriteLine(usage);
                    return 2;
            }
            return 0;
        }
        catch (Exception ex) when (ex is IOException or InvalidDataException or ArgumentException or
            InvalidOperationException or UnauthorizedAccessException or NotSupportedException or System.Text.Json.JsonException)
        {
            Console.Error.WriteLine($"{args[0]} failed: {ex.Message}");
            return 1;
        }
    }

    private static (string[] Shared, HashSet<string> GameOnly) RuntimeNames(string root) =>
        SdkSignature.RuntimeNames(Path.Combine(root, "runtime", "src"));

    private static void MakeSignatures(TranslationProjectConfig project)
    {
        var dol = DolFile.Load(project.Inputs.Dol.Path);
        var map = FunctionMap.Load(project.FunctionMapPath);
        var rels = RelLinker.Link(project.Inputs.Rels.Select(rel =>
            (RelFile.Load(rel.Path, floating: rel.LoadAddress is null), rel.LoadAddress)));
        var (shared, games) = RuntimeNames(project.WorkspaceRoot);
        var entries = SdkSignature.Generate(dol, map, shared, rels, games).ToArray();
        var path = Catalog(project.WorkspaceRoot);
        SdkSignature.Merge(path, entries);
        Console.WriteLine($"Merged {entries.Length} signatures from {project.Identity.GameId} into {path}.");
    }

    private static void Create(string folder, string? name)
    {
        var root = TrackedFs.GetCurrentDirectory();
        var catalog = Catalog(root);
        if (!TrackedFs.FileExists(catalog))
            throw new FileNotFoundException($"Run new-game from the workspace root. Missing {catalog}.");

        var disc = Path.GetFullPath(folder);
        if (Path.GetFileName(Path.TrimEndingDirectorySeparator(disc)).Equals("sys", StringComparison.OrdinalIgnoreCase))
            disc = Path.GetDirectoryName(Path.TrimEndingDirectorySeparator(disc))!;
        if (!TrackedFs.DirectoryExists(Path.Combine(disc, "sys")))
            disc = Path.Combine(disc, "DATA");
        var (id, title) = ReadHeader(Path.Combine(disc, "sys", "boot.bin"));
        name ??= id.ToLowerInvariant();
        if (string.IsNullOrWhiteSpace(name) || name != name.Trim() || name.EndsWith('.') ||
            name.IndexOfAny(Path.GetInvalidFileNameChars()) >= 0 || name.IndexOfAny(['/', '\\', ':']) >= 0)
            throw new ArgumentException("--name must be a single project folder name.");

        var project = Path.Combine(root, "projects", name);
        if (TrackedFs.DirectoryExists(project))
            throw new IOException($"Project folder already exists: {project}. Choose another --name.");

        var dolPath = Path.Combine(disc, "sys", "main.dol");
        var dol = DolFile.Load(dolPath);
        var files = Path.Combine(disc, "files");
        var modules = new Dictionary<string, byte[]>(StringComparer.OrdinalIgnoreCase);
        if (TrackedFs.DirectoryExists(files))
        {
            foreach (var path in TrackedFs.EnumerateFiles(files, "*", SearchOption.AllDirectories).Order(StringComparer.Ordinal))
            {
                var relative = Path.GetRelativePath(files, path);
                var extension = Path.GetExtension(relative);
                if (extension.Equals(".lz", StringComparison.OrdinalIgnoreCase) ||
                    extension.Equals(".szs", StringComparison.OrdinalIgnoreCase))
                    relative = relative[..^extension.Length];
                if (!relative.EndsWith(".rel", StringComparison.OrdinalIgnoreCase))
                {
                    if (Path.GetFileName(relative).Contains(".rel.", StringComparison.OrdinalIgnoreCase))
                        Console.Error.WriteLine($"Skipping unsupported REL wrapper: {path}");
                    continue;
                }
                var bytes = TrackedFs.ReadAllBytes(path);
                if (bytes.AsSpan().StartsWith("Yay0"u8) || bytes.AsSpan().StartsWith("BZh"u8) ||
                    bytes is [0x1F, 0x8B, ..])
                {
                    Console.Error.WriteLine($"Skipping unsupported REL wrapper: {path}");
                    continue;
                }
                if (!modules.TryAdd(relative, RelCompression.Decode(bytes)))
                    throw new InvalidDataException($"Duplicate module path: {relative}.");
            }
        }

        var manifest = new Dictionary<string, object>
        {
            ["game_id"] = id,
            ["dol_sha256"] = ChecksumUtilities.Sha256HexOfFile(dolPath)
        };
        if (modules.Count > 0)
            manifest["rels"] = modules.Select(module => new
            {
                path = module.Key.Replace('\\', '/'),
                sha256 = ChecksumUtilities.Sha256Hex(module.Value)
            }).ToArray();
        var yaml = $"# {title}\n" + new SerializerBuilder().WithQuotingNecessaryStrings().Build().Serialize(manifest);
        var rels = RelLinker.Link(modules.Select(module =>
            (RelFile.Parse(module.Key, module.Value, floating: true), (uint?)null)));
        var lines = SdkMatcher.CreateMap(dol, SdkSignature.Read(catalog), rels).ToArray();
        var map = FunctionMap.Parse(lines, project);
        var runtime = RuntimeNames(root).Shared;
        var assets = Path.Combine(project, "Assets");
        TrackedFs.CreateDirectory(assets);
        TrackedFs.Copy(dolPath, Path.Combine(assets, "main.dol"), overwrite: false);
        foreach (var (relative, bytes) in modules)
        {
            var path = Path.Combine(assets, relative);
            TrackedFs.CreateDirectory(Path.GetDirectoryName(path)!);
            using var output = TrackedFs.CreateNew(path, 4096);
            output.Write(bytes);
        }

        WriteNew(Path.Combine(project, "MAP.txt"), string.Join(Environment.NewLine, lines) + Environment.NewLine);
        var config = Path.Combine(project, "recomp.yml");
        WriteNew(config, yaml);
        Console.WriteLine($"Created projects/{name} with main.dol, {rels.Count} RELs, recomp.yml and MAP.txt.");
        Console.WriteLine($"Found {runtime.Count(symbol => map.AddressesOf(symbol).Count != 0)} of {runtime.Length} runtime symbols.");
        string[] boot = ["OSCreateThread", "OSResumeThread", "OSDisableInterrupts",
            "OSRestoreInterrupts", "DVDLowRead", "IOS_Open", "VIInit", "GXInit"];
        if (rels.Count > 0) boot = [.. boot, "Link", "OSUnlink"];
        var missing = boot.Where(symbol => runtime.Contains(symbol) && map.AddressesOf(symbol).Count == 0).ToArray();
        if (missing.Length != 0)
            Console.WriteLine($"Check these boot functions in MAP.txt: {string.Join(", ", missing)}.");
        Console.WriteLine($"""
            Next:
              dotnet run --project translator/src/Translator.Cli -c Release -- translate --project "projects/{name}/recomp.yml"
              cmake -S runtime -B native-build -G Ninja -DCMAKE_BUILD_TYPE=Release
              cmake --build native-build --target WiiCompiled
            The first start writes Config.toml; set its dvd_root to "{disc}".
            """);
    }

    private static void WriteNew(string path, string content)
    {
        using var stream = TrackedFs.CreateNew(path, 4096);
        stream.Write(Encoding.UTF8.GetBytes(content));
    }

    private static (string Id, string Title) ReadHeader(string path)
    {
        using var stream = TrackedFs.OpenRead(path);
        Span<byte> header = stackalloc byte[0x60];
        stream.ReadExactly(header);
        var id = Encoding.ASCII.GetString(header[..6]);
        if (!id.All(char.IsAsciiLetterOrDigit))
            throw new InvalidDataException($"Invalid game ID in {path}.");
        var title = header[0x20..];
        var end = title.IndexOf((byte)0);
        if (end >= 0) title = title[..end];
        Encoding.RegisterProvider(CodePagesEncodingProvider.Instance);
        var text = Encoding.GetEncoding(id[3] == 'J' ? 932 : 1252).GetString(title).Trim();
        return (id, text.Length > 0 ? text.ReplaceLineEndings(" ") : id);
    }
}
