using System.Buffers.Binary;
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
        var rels = project.Inputs.Link(dol);
        var (shared, games) = RuntimeNames(project.WorkspaceRoot);
        var entries = SdkSignature.Generate(dol, map, shared, rels, games).ToArray();
        var path = Catalog(project.WorkspaceRoot);
        SdkSignature.Merge(path, entries);
        Console.WriteLine($"Merged {entries.Length} signatures from {project.Identity.GameId} into {path}.");
    }

    private static bool PreferReferenced(DolFile dol, Dictionary<string, byte[]> files)
    {
        if (files.Count < 2) return false;
        var unused = files.Keys.Where(path =>
        {
            var name = Encoding.UTF8.GetBytes(Path.GetFileName(ProjectInputs.UnwrappedPath(path)) + "\0");
            return !dol.Sections.Any(s => s.HasData && s.Data.Span.IndexOf(name) >= 0);
        }).ToArray();
        if (unused.Length == 0 || unused.Length == files.Count) return false;
        foreach (var path in unused)
        {
            Console.WriteLine($"Skipping unreferenced module variant: {path}");
            files.Remove(path);
        }
        return true;
    }

    // some resource files also use .rel. their endian marker occupies the module's section count.
    private static bool IsReloResource(ReadOnlySpan<byte> data)
    {
        while (data.Length >= 20 && data.StartsWith("RELO"u8) && BinaryPrimitives.ReadUInt32BigEndian(data[12..]) == 0x44332211)
        {
            var size = BinaryPrimitives.ReadInt32BigEndian(data[4..]);
            if (size < 20 || size > data.Length) return false;
            if (size == data.Length) return true;
            data = data[size..];
        }
        return false;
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
        var relFiles = new Dictionary<string, byte[]>();
        var modules = new Dictionary<string, (string Path, RelFile File)>();
        var rsoFiles = new Dictionary<string, byte[]>();
        var selFiles = new Dictionary<string, byte[]>();
        if (TrackedFs.DirectoryExists(files))
        {
            var paths = TrackedFs.EnumerateFiles(files, "*", SearchOption.AllDirectories).Order(StringComparer.Ordinal).ToArray();
            void AddModule(string archive, string moduleName, byte[] data)
            {
                var target = moduleName.EndsWith(".rso", StringComparison.OrdinalIgnoreCase) ? rsoFiles : selFiles;
                var asset = Path.Combine(archive, moduleName);
                if (!target.TryAdd(asset, data))
                    throw new InvalidDataException($"Duplicate module path: {asset}.");
            }
            foreach (var archive in paths.Where(p => p.EndsWith(".cpk", StringComparison.OrdinalIgnoreCase)))
                foreach (var (moduleName, data) in CpkModules.Read(archive))
                    AddModule(Path.GetRelativePath(files, archive), moduleName, data);
            var unnamed = new Dictionary<string, byte[]>();
            DiscArchives.Read(disc, AddModule, unnamed.Add);
            var hasRsos = rsoFiles.Count > 0 || paths.Any(path => ProjectInputs.UnwrappedPath(path).EndsWith(".rso", StringComparison.OrdinalIgnoreCase));
            var seen = new HashSet<string>(rsoFiles.Keys.Concat(selFiles.Keys), StringComparer.OrdinalIgnoreCase);
            void AddRel(string asset, byte[] raw)
            {
                var (path, data) = ProjectInputs.Decode(asset, raw);
                if (IsReloResource(data))
                {
                    Console.WriteLine($"Skipping RELO resource: {asset}");
                    return;
                }
                var file = RelFile.Parse(path, data, floating: true);
                if (!modules.TryAdd(file.Identity, (path, file)))
                {
                    var first = modules[file.Identity].Path;
                    if (!data.AsSpan().SequenceEqual(relFiles[first]))
                        throw new InvalidDataException($"{first} and {path} both have module id {file.Id} and the same header but different contents.");
                    Console.WriteLine($"Skipping identical REL copy: {asset}");
                    return;
                }
                if (!seen.Add(path))
                    throw new InvalidDataException($"Duplicate module path: {path}.");
                relFiles.Add(path, data);
            }

            // the motionplus movie player has a separate dol and its own module ids.
            var hasPlayer = dol.Sections.Any(s =>
            {
                var data = s.Data.Span;
                return data.StartsWith("sys/mpls_movie/player.dol\0"u8) || data.StartsWith("/sys/mpls_movie/player.dol\0"u8) ||
                    data.IndexOf("\0sys/mpls_movie/player.dol\0"u8) >= 0 || data.IndexOf("\0/sys/mpls_movie/player.dol\0"u8) >= 0;
            });
            foreach (var path in paths)
            {
                var relative = Path.GetRelativePath(files, path);
                var unwrapped = ProjectInputs.UnwrappedPath(relative);
                var extension = Path.GetExtension(unwrapped).ToLowerInvariant();
                var archive = Path.GetFileName(unwrapped).Equals("rels.arc", StringComparison.OrdinalIgnoreCase);
                if ((extension is ".rel" or ".bin" || archive) && hasPlayer &&
                    relative.Replace('\\', '/').StartsWith("sys/mpls_movie/", StringComparison.OrdinalIgnoreCase))
                {
                    Console.WriteLine($"Skipping module for sys/mpls_movie/player.dol: {relative}");
                    continue;
                }
                if (archive)
                {
                    foreach (var (member, data) in RelArchive.Read(path))
                        AddRel(Path.Combine(relative, member.Replace('/', Path.DirectorySeparatorChar)), data);
                    continue;
                }
                if (extension == ".bin")
                {
                    using var file = TrackedFs.OpenRead(path);
                    if (DiscArchives.ReadRel(file) is { } rel) unnamed.Add(relative, rel);
                    continue;
                }
                if (extension is not (".rel" or ".rso" or ".sel"))
                {
                    var file = Path.GetFileName(unwrapped);
                    if (file.Contains(".rso.", StringComparison.OrdinalIgnoreCase) ||
                        hasRsos && file.Contains(".sel.", StringComparison.OrdinalIgnoreCase))
                        throw new InvalidDataException($"Unsupported RSO or SEL wrapper: {path}");
                    if (file.Contains(".rel.", StringComparison.OrdinalIgnoreCase))
                        Console.Error.WriteLine($"Skipping unsupported REL wrapper: {path}");
                    continue;
                }
                if (extension == ".sel" && !hasRsos)
                    continue;
                var bytes = TrackedFs.ReadAllBytes(path);
                if (bytes.AsSpan().StartsWith("Yay0"u8) || bytes.AsSpan().StartsWith("BZh"u8) ||
                    bytes is [0x1F, 0x8B, ..])
                {
                    if (extension != ".rel")
                        throw new InvalidDataException($"Unsupported RSO or SEL wrapper: {path}");
                    Console.Error.WriteLine($"Skipping unsupported REL wrapper: {path}");
                    continue;
                }
                if (extension == ".rel")
                {
                    AddRel(relative, bytes);
                    continue;
                }
                if (!seen.Add(unwrapped))
                    throw new InvalidDataException($"Duplicate module path: {unwrapped}.");
                (extension == ".rso" ? rsoFiles : selFiles).Add(relative, bytes);
            }
            // discs can ship debug builds of a renamed module, the dol names the one it loads
            foreach (var variants in unnamed.GroupBy(m => BinaryPrimitives.ReadUInt32BigEndian(RelCompression.Decode(m.Value))))
            {
                var kept = variants.ToDictionary();
                PreferReferenced(dol, kept);
                foreach (var (path, data) in kept.OrderBy(m => m.Key, StringComparer.Ordinal)) AddRel(path, data);
            }
        }

        if (rsoFiles.Count == 0) selFiles.Clear();
        var copies = new HashSet<string>();
        foreach (var (path, data) in rsoFiles.ToArray())
            if (!copies.Add(ChecksumUtilities.Sha256Hex(RelCompression.Decode(data)))) rsoFiles.Remove(path);

        IReadOnlyList<RelImage> Link() => RsoLinker.Link(dol, modules.Values.Select(module => (module.File, (uint?)null)),
            rsoFiles.Select(module => ProjectInputs.Decode(module.Key, module.Value)),
            selFiles.Select(module => ProjectInputs.Decode(module.Key, module.Value)));

        // some discs contain competing debug and retail symbol tables. prefer a set named by the dol.
        IReadOnlyList<RelImage> rels;
        try { rels = Link(); }
        catch (InvalidDataException) when (selFiles.Count > 1)
        {
            if (!PreferReferenced(dol, selFiles)) throw;
            PreferReferenced(dol, rsoFiles);
            rels = Link();
        }

        var manifest = new Dictionary<string, object>
        {
            ["game_id"] = id,
            ["dol_sha256"] = ChecksumUtilities.Sha256HexOfFile(dolPath)
        };
        void AddInputs(string field, Dictionary<string, byte[]> inputs)
        {
            if (inputs.Count == 0) return;
            manifest[field] = inputs.Select(module => new
            {
                path = module.Key.Replace('\\', '/'),
                sha256 = ChecksumUtilities.Sha256Hex(module.Value)
            }).ToArray();
        }
        AddInputs("rels", relFiles);
        AddInputs("rsos", rsoFiles);
        AddInputs("sels", selFiles);
        var yaml = $"# {title}\n" + new SerializerBuilder().WithQuotingNecessaryStrings().Build().Serialize(manifest);
        var lines = SdkMatcher.CreateMap(dol, SdkSignature.Read(catalog), rels).ToArray();
        var map = FunctionMap.Parse(lines, project);
        var runtime = RuntimeNames(root).Shared;
        var outputs = relFiles.Keys.Concat(rsoFiles.Keys).Concat(selFiles.Keys).Append("main.dol")
            .ToHashSet(StringComparer.OrdinalIgnoreCase);
        foreach (var path in outputs)
            for (var parent = Path.GetDirectoryName(path); !string.IsNullOrEmpty(parent); parent = Path.GetDirectoryName(parent))
                if (outputs.Contains(parent))
                    throw new InvalidDataException($"Asset path conflict: {parent} is also a file.");

        var assets = Path.Combine(project, "Assets");
        TrackedFs.CreateDirectory(assets);
        TrackedFs.Copy(dolPath, Path.Combine(assets, "main.dol"), overwrite: false);
        foreach (var (relative, bytes) in relFiles.Concat(rsoFiles).Concat(selFiles))
        {
            var path = Path.Combine(assets, relative);
            TrackedFs.CreateDirectory(Path.GetDirectoryName(path)!);
            using var output = TrackedFs.CreateNew(path, 4096);
            output.Write(bytes);
        }

        WriteNew(Path.Combine(project, "MAP.txt"), string.Join(Environment.NewLine, lines) + Environment.NewLine);
        var config = Path.Combine(project, "recomp.yml");
        WriteNew(config, yaml);
        var extras = rsoFiles.Count > 0 ? $", {rsoFiles.Count} RSOs, {selFiles.Count} SELs" : "";
        Console.WriteLine($"Created projects/{name} with main.dol, {relFiles.Count} RELs{extras}, recomp.yml and MAP.txt.");
        Console.WriteLine($"Found {runtime.Count(symbol => map.AddressesOf(symbol).Count != 0)} of {runtime.Length} runtime symbols.");
        string[] boot = ["OSCreateThread", "OSResumeThread", "OSDisableInterrupts",
            "OSRestoreInterrupts", "DVDLowRead", "IOS_Open", "VIInit", "GXInit"];
        if (relFiles.Count > 0) boot = [.. boot, "Link", "OSUnlink"];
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
