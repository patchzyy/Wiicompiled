using System.Buffers.Binary;
using System.Text;
using Translator.Cli.Configuration;
using Translator.Core;
using Translator.Core.CodeGen;
using Translator.Core.IO;
using Translator.Core.Loading;
using Translator.Core.NewGame;
using Translator.Core.Parsing.Dol;
using Translator.Core.Parsing.Rel;
using YamlDotNet.Serialization;
using YamlDotNet.Serialization.NamingConventions;

internal static class NewGameCommand
{
    private static string Catalog(string root) =>
        Path.Combine(root, "translator", "src", "Translator.Core", "NewGame", "Signatures.jsonl");

    public static int Run(string[] args, string usage)
    {
        try
        {
            var refresh = args[0] == "new-game" && args.Contains("--refresh");
            if (refresh) args = args.Where(static arg => arg != "--refresh").ToArray();
            switch (args)
            {
                case ["new-game", var disc]:
                    Create(disc, null, refresh);
                    break;
                case ["new-game", var folder, "--name", var name]:
                    Create(folder, name, refresh);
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

    // a dol of the disc. the main program has no path, the others are relative to the files folder.
    private sealed record DiscProgram(string Path, string File, DolFile Dol)
    {
        public string Stem => System.IO.Path.GetFileNameWithoutExtension(Path).ToLowerInvariant();
        public string Folder => Path.Contains('/') ? Path[..Path.LastIndexOf('/')] : "";
        public bool Holds(string path) => Folder.Length > 0 && path.StartsWith(Folder + "/", StringComparison.OrdinalIgnoreCase);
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

    private static bool NamesProgram(DolFile dol, string path, bool unique)
    {
        var name = Encoding.UTF8.GetBytes(Path.GetFileName(path) + "\0");
        foreach (var section in dol.Sections.Where(s => s.HasData))
        {
            var data = section.Data.Span;
            int index;
            while ((index = data.IndexOf(name)) >= 0)
            {
                // the name can have a device or a format in front of it, but not be the end of a longer one
                if (index == 0 || data[index - 1] is 0 or (byte)'/' or (byte)'\\' or (byte)':')
                {
                    var start = data[..index].LastIndexOf((byte)0) + 1;
                    var reference = "/" + Encoding.UTF8.GetString(data[start..(index + name.Length - 1)]);
                    if (unique || reference.EndsWith("/" + path, StringComparison.Ordinal)) return true;
                }
                data = data[(index + name.Length)..];
            }
        }
        return false;
    }

    private static string DiscPath(string path) => path.Replace('\\', '/');

    // the programs the main one can start. discs also hold stray dols that nothing names.
    private static List<DiscProgram> FindPrograms(string files, DiscProgram main)
    {
        var programs = new List<DiscProgram>();
        if (!TrackedFs.DirectoryExists(files)) return programs;
        string Relative(string path) => DiscPath(Path.GetRelativePath(files, path));
        var left = TrackedFs.EnumerateFiles(files, "*", SearchOption.AllDirectories)
            .Where(path => path.EndsWith(".dol", StringComparison.OrdinalIgnoreCase)).OrderBy(Relative, StringComparer.Ordinal).ToList();
        if (left.Count == 0) return programs;
        var names = left.ToLookup(path => Path.GetFileName(path));
        var known = new HashSet<string> { ChecksumUtilities.Sha256HexOfFile(main.File) };
        var callers = new Queue<DiscProgram>([main]);
        while (callers.TryDequeue(out var caller))
        {
            foreach (var path in left.Where(path => NamesProgram(caller.Dol, Relative(path),
                unique: names[Path.GetFileName(path)].Count() == 1)).ToArray())
            {
                left.Remove(path);
                // the main program is often on the disc a second time
                if (!known.Add(ChecksumUtilities.Sha256HexOfFile(path))) continue;
                DolFile dol;
                try { dol = DolFile.Load(path); }
                catch (InvalidDataException ex)
                {
                    Console.Error.WriteLine($"Skipping program {path}: {ex.Message}");
                    continue;
                }
                var program = new DiscProgram(Relative(path), path, dol);
                if (programs.Any(other => other.Stem == program.Stem))
                {
                    Console.WriteLine($"Skipping second program with the same name: {program.Path}");
                    continue;
                }
                programs.Add(program);
                callers.Enqueue(program);
            }
        }
        return programs;
    }

    // a sel states the small data base of the one program its modules were linked for
    private static bool KeepOwnModules(DolFile dol, Dictionary<string, byte[]> rsos, Dictionary<string, byte[]> sels)
    {
        static RsoFile Parse(KeyValuePair<string, byte[]> module, bool sel)
        {
            var (path, data) = ProjectInputs.Decode(module.Key, module.Value);
            return RsoFile.Parse(path, data, sel);
        }
        static string? Folder(string path) => Path.GetDirectoryName(path);

        var sda = BootRegisters.Read(dol).SdaBase;
        var own = sels.Select(sel => (sel.Key, File: Parse(sel, sel: true)))
            .Where(sel => sel.File.Exports.All(s => s.Name != "_SDA_BASE_" || s.Value == sda)).ToDictionary(sel => sel.Key, sel => sel.File);
        if (own.Count == sels.Count) return false;

        var folders = sels.Keys.ToLookup(Folder, own.ContainsKey);
        foreach (var path in rsos.Keys.ToArray())
        {
            var folder = Folder(path);
            while (folder != null && !folders.Contains(folder)) folder = Folder(folder);
            if (folder != null && !folders[folder].Contains(true)) rsos.Remove(path);
        }
        foreach (var path in sels.Keys.Except(own.Keys).ToArray()) sels.Remove(path);

        // a leftover of an older build can need functions the final program lost. the console can't link it either.
        var modules = rsos.ToDictionary(rso => rso.Key, rso => Parse(rso, sel: false));
        while (true)
        {
            var names = own.Values.Concat(modules.Values).SelectMany(file => file.Exports).Select(s => s.Name).ToHashSet();
            var broken = modules.Where(m => m.Value.Imports.Any(s => !names.Contains(s.Name))).Select(m => m.Key).ToArray();
            if (broken.Length == 0) return true;
            foreach (var path in broken)
            {
                Console.WriteLine($"Skipping module that can't link: {path}");
                modules.Remove(path);
                rsos.Remove(path);
            }
        }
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

    private static void Create(string folder, string? name, bool refresh)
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

        var dolPath = Path.Combine(disc, "sys", "main.dol");
        var main = new DiscProgram("", dolPath, DolFile.Load(dolPath));
        var programs = FindPrograms(Path.Combine(disc, "files"), main);
        foreach (var folderName in programs.Select(program => $"{name}-{program.Stem}").Prepend(name))
        {
            var project = Path.Combine(root, "projects", folderName);
            if (!refresh && TrackedFs.DirectoryExists(project))
                throw new IOException($"Project folder already exists: {project}. Choose another --name, or update it with --refresh.");
        }

        CreateProject(root, disc, id, title, name, main, programs);
        Console.WriteLine($"""
            Next:
              dotnet run --project translator/src/Translator.Cli -c Release -- translate --project "projects/{name}/recomp.yml"
              cmake -S runtime -B native-build -G Ninja -DCMAKE_BUILD_TYPE=Release
              cmake --build native-build --target WiiCompiled
            The first start writes Config.toml; set its dvd_root to "{disc}".
            """);
        foreach (var program in programs)
        {
            try
            {
                CreateProject(root, disc, id, title, $"{name}-{program.Stem}", program, programs);
                Console.WriteLine($"The game starts {program.Path} as a separate program. Build that project the same way and put it next to the game's executable, named {program.Stem}.");
            }
            catch (Exception ex)
            {
                Console.Error.WriteLine($"Skipping program {program.Path}: {ex.Message}");
            }
        }
    }

    private static void CreateProject(string root, string disc, string id, string title, string name,
        DiscProgram program, List<DiscProgram> programs)
    {
        var project = Path.Combine(root, "projects", name);
        var dolPath = program.File;
        var dol = program.Dol;
        var files = Path.Combine(disc, "files");
        // a program in a folder of its own keeps its modules there
        DiscProgram? Owner(string path) => programs.Where(p => p.Holds(DiscPath(path))).MaxBy(p => p.Folder.Length);
        bool IsMine(string path) => (Owner(path)?.Folder ?? "") == program.Folder;
        var relFiles = new Dictionary<string, byte[]>();
        var modules = new Dictionary<string, (string Path, RelFile File)>();
        var rsoFiles = new Dictionary<string, byte[]>();
        var selFiles = new Dictionary<string, byte[]>();
        if (TrackedFs.DirectoryExists(files))
        {
            // discovery order decides which copies survive and where the linker places them
            var paths = TrackedFs.EnumerateFiles(files, "*", SearchOption.AllDirectories)
                .Select(path => (File: path, Relative: Path.GetRelativePath(files, path)))
                .OrderBy(path => DiscPath(path.Relative), StringComparer.Ordinal).ToArray();
            void AddModule(string archive, string moduleName, byte[] data)
            {
                if (!IsMine(archive)) return;
                var target = moduleName.EndsWith(".rso", StringComparison.OrdinalIgnoreCase) ? rsoFiles : selFiles;
                var asset = Path.Combine(archive, moduleName);
                if (!target.TryAdd(asset, data))
                    throw new InvalidDataException($"Duplicate module path: {asset}.");
            }
            foreach (var (archive, relative) in paths.Where(p => p.Relative.EndsWith(".cpk", StringComparison.OrdinalIgnoreCase)))
                foreach (var (moduleName, data) in CpkModules.Read(archive))
                    AddModule(relative, moduleName, data);
            var unnamed = new Dictionary<string, byte[]>();
            DiscArchives.Read(disc, AddModule, (path, data) =>
            {
                if (IsMine(path)) unnamed.Add(path, data);
            });
            var hasRsos = rsoFiles.Count > 0 || paths.Any(path =>
                ProjectInputs.UnwrappedPath(path.Relative).EndsWith(".rso", StringComparison.OrdinalIgnoreCase) && IsMine(path.Relative));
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
            var hasPlayer = program.Path.Length == 0 && dol.Sections.Any(s =>
            {
                var data = s.Data.Span;
                return data.StartsWith("sys/mpls_movie/player.dol\0"u8) || data.StartsWith("/sys/mpls_movie/player.dol\0"u8) ||
                    data.IndexOf("\0sys/mpls_movie/player.dol\0"u8) >= 0 || data.IndexOf("\0/sys/mpls_movie/player.dol\0"u8) >= 0;
            });
            foreach (var (path, relative) in paths)
            {
                var unwrapped = ProjectInputs.UnwrappedPath(relative);
                var extension = Path.GetExtension(unwrapped).ToLowerInvariant();
                var archive = Path.GetFileName(unwrapped).Equals("rels.arc", StringComparison.OrdinalIgnoreCase);
                if (!IsMine(relative))
                {
                    if (extension is ".rel" or ".bin" or ".rso" or ".sel" || archive)
                        Console.WriteLine($"Skipping module for {Owner(relative)?.Path ?? "the main program"}: {relative}");
                    continue;
                }
                if ((extension is ".rel" or ".bin" || archive) && hasPlayer &&
                    DiscPath(relative).StartsWith("sys/mpls_movie/", StringComparison.OrdinalIgnoreCase))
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
                foreach (var (path, data) in kept.OrderBy(m => DiscPath(m.Key), StringComparer.Ordinal)) AddRel(path, data);
            }
        }

        if (programs.Count > 0 && rsoFiles.Count > 0) KeepOwnModules(dol, rsoFiles, selFiles);
        var allRsos = rsoFiles.ToArray();
        void RemoveCopies()
        {
            var copies = new HashSet<string>();
            foreach (var (path, data) in rsoFiles.ToArray())
                if (!copies.Add(ChecksumUtilities.Sha256Hex(RelCompression.Decode(data)))) rsoFiles.Remove(path);
        }
        RemoveCopies();

        var dolHash = ChecksumUtilities.Sha256HexOfFile(dolPath);
        var version = GameVersionFiles.Find(root, id, dolHash, relFiles, rsoFiles, selFiles);
        uint? FixedAddress(string path) => version is not null && version.Addresses.TryGetValue(path, out var address) ? address : null;
        IReadOnlyList<RelImage> Link() => RsoLinker.Link(dol, modules.Values.Select(module =>
                FixedAddress(module.Path) is { } address
                    ? (RelFile.Parse(module.Path, relFiles[module.Path]), address)
                    : (module.File, (uint?)null)),
            rsoFiles.Select(module => ProjectInputs.Decode(module.Key, module.Value)),
            selFiles.Select(module => ProjectInputs.Decode(module.Key, module.Value)));

        // some discs contain competing debug and retail symbol tables. prefer a set named by the dol.
        IReadOnlyList<RelImage> rels;
        try { rels = Link(); }
        catch (InvalidDataException) when (rsoFiles.Count > 0 && selFiles.Count > 1)
        {
            if (PreferReferenced(dol, selFiles)) PreferReferenced(dol, rsoFiles);
            else
            {
                // or the other programs weren't extracted with the rest of the disc
                foreach (var (path, data) in allRsos) rsoFiles.TryAdd(path, data);
                if (!KeepOwnModules(dol, rsoFiles, selFiles)) throw;
                RemoveCopies();
            }
            rels = Link();
        }

        if (rsoFiles.Count == 0) selFiles.Clear();
        var manifest = new Dictionary<string, object>
        {
            ["game_id"] = id,
            ["dol_sha256"] = dolHash
        };
        void AddInputs(string field, Dictionary<string, byte[]> inputs)
        {
            if (inputs.Count == 0) return;
            manifest[field] = inputs.Select(module => new
            {
                path = DiscPath(module.Key),
                sha256 = ChecksumUtilities.Sha256Hex(module.Value),
                address = FixedAddress(module.Key) is { } address ? $"0x{address:X8}" : null
            }).ToArray();
        }
        AddInputs("rels", relFiles);
        AddInputs("rsos", rsoFiles);
        AddInputs("sels", selFiles);
        if (version?.Profiles is { } profiles) manifest["profiles"] = profiles;
        var yaml = $"# {title}\n" + new SerializerBuilder().WithQuotingNecessaryStrings()
            .WithNamingConvention(UnderscoredNamingConvention.Instance)
            .ConfigureDefaultValuesHandling(DefaultValuesHandling.OmitNull).Build().Serialize(manifest);
        var lines = SdkMatcher.CreateMap(dol, SdkSignature.Read(Catalog(root)), rels).ToArray();
        if (version is not null)
            lines = MapFixes.Apply(lines, version.Fixes,
                rels.Where(rel => version.Addresses.Values.Contains(rel.BaseAddress)).Select(rel => rel.Range).ToArray(), Console.Out);
        var map = FunctionMap.Parse(lines, project);
        if (version is not null)
        {
            var sources = Path.Combine(root, "runtime", "src");
            RuntimeConfigGenerator.CheckGuestSymbols(
                RuntimeNativeIndexBuilder.Build(sources, id).WithNativeCallCatalog(sources), map);
            Console.WriteLine($"Using {version.Name} from games/{id[..3]}.");
        }
        var runtime = RuntimeNames(root).Shared;
        var outputs = relFiles.Keys.Concat(rsoFiles.Keys).Concat(selFiles.Keys).Append("main.dol")
            .ToHashSet(StringComparer.OrdinalIgnoreCase);
        foreach (var path in outputs)
            for (var parent = Path.GetDirectoryName(path); !string.IsNullOrEmpty(parent); parent = Path.GetDirectoryName(parent))
                if (outputs.Contains(parent))
                    throw new InvalidDataException($"Asset path conflict: {parent} is also a file.");

        // a refresh only touches what changed, so the next translate and build can reuse the rest
        var verb = TrackedFs.DirectoryExists(project) ? "Refreshed" : "Created";
        var assets = Path.Combine(project, "Assets");
        if (TrackedFs.OutputDirectoryExists(assets))
            foreach (var path in TrackedFs.EnumerateOutputFiles(assets, "*", SearchOption.AllDirectories).ToArray())
                if (!outputs.Contains(Path.GetRelativePath(assets, path))) TrackedFs.Delete(path);
        FileOutput.WriteBytesIfChanged(Path.Combine(assets, "main.dol"), TrackedFs.ReadAllBytes(dolPath));
        foreach (var (relative, bytes) in relFiles.Concat(rsoFiles).Concat(selFiles))
            FileOutput.WriteBytesIfChanged(Path.Combine(assets, relative), bytes);

        FileOutput.WriteTextIfChanged(Path.Combine(project, "MAP.txt"), string.Join(Environment.NewLine, lines) + Environment.NewLine);
        var applied = Path.Combine(project, GameVersionFiles.AppliedFileName);
        if (version is not null) FileOutput.WriteTextIfChanged(applied, version.Name);
        else if (TrackedFs.OutputFileExists(applied)) TrackedFs.Delete(applied);
        FileOutput.WriteTextIfChanged(Path.Combine(project, "recomp.yml"), yaml);
        var extras = rsoFiles.Count > 0 ? $", {rsoFiles.Count} RSOs, {selFiles.Count} SELs" : "";
        Console.WriteLine($"{verb} projects/{name} with main.dol, {relFiles.Count} RELs{extras}, recomp.yml and MAP.txt.");
        Console.WriteLine($"Found {runtime.Count(symbol => map.AddressesOf(symbol).Count != 0)} of {runtime.Length} runtime symbols.");
        string[] boot = ["OSCreateThread", "OSResumeThread", "OSDisableInterrupts",
            "OSRestoreInterrupts", "DVDLowRead", "IOS_Open", "VIInit", "GXInit"];
        if (relFiles.Count > 0) boot = [.. boot, "Link", "OSUnlink"];
        var missing = boot.Where(symbol => runtime.Contains(symbol) && map.AddressesOf(symbol).Count == 0).ToArray();
        if (missing.Length != 0)
            Console.WriteLine($"Check these boot functions in MAP.txt: {string.Join(", ", missing)}.");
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
