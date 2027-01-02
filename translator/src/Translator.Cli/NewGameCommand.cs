using System.Text;
using Translator.Cli.Configuration;
using Translator.Core;
using Translator.Core.CodeGen;
using Translator.Core.IO;
using Translator.Core.Loading;
using Translator.Core.Mods.Packs;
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
            PackDescription? pack = null;
            if (args[0] == "new-game" && Array.IndexOf(args, "--mod") is > 0 and var option && option + 1 < args.Length)
            {
                pack = PackDescription.Read(args[option + 1]);
                args = [.. args[..option], .. args[(option + 2)..]];
            }
            switch (args)
            {
                case ["new-game", var disc]:
                    Create(disc, null, refresh, pack);
                    break;
                case ["new-game", var folder, "--name", var name]:
                    Create(folder, name, refresh, pack);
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
        catch (PackException ex)
        {
            Console.Error.WriteLine(ex.Message);
            return 2;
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
        project.RequireOwnCode();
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

    private static string DiscPath(string path) => DiscContents.DiscPath(path);

    // the programs the main one can start. discs also hold stray dols that nothing names.
    private static List<DiscProgram> FindPrograms(DiscContents disc, DiscProgram main, List<string> skipped)
    {
        var programs = new List<DiscProgram>();
        var left = disc.Paths.Where(path => path.EndsWith(".dol", StringComparison.OrdinalIgnoreCase)).ToList();
        if (left.Count == 0) return programs;
        var names = left.ToLookup(path => Path.GetFileName(path));
        var known = new HashSet<string> { main.Original.Hash };
        var callers = new Queue<DiscProgram>([main]);
        while (callers.TryDequeue(out var caller))
        {
            foreach (var path in left.Where(path => NamesProgram(caller.Dol, DiscPath(path),
                unique: names[Path.GetFileName(path)].Count() == 1)).ToArray())
            {
                left.Remove(path);
                var bytes = disc.ReadAllBytes(path);
                var isChanged = disc.IsChanged(path);
                var hasChangedModules = disc.HasChangedModules(path);
                // the main program is often on the disc a second time. that's no reason to drop one a pack changed,
                // because the game still starts it by its own name
                if (!isChanged && !known.Add(ChecksumUtilities.Sha256Hex(bytes)) && !hasChangedModules) continue;
                DiscProgram program;
                try { program = DiscProgram.Load(DiscPath(path), bytes); }
                catch (InvalidDataException ex)
                {
                    Skip(skipped, DiscPath(path), ex.Message);
                    continue;
                }
                if (programs.Find(other => other.Stem == program.Stem) is { } namesake)
                {
                    // the game finds the built program by this name, so one is enough when they are the same
                    if (namesake.Hash != program.Hash || hasChangedModules) Skip(skipped, program.Path, "another program has the same name");
                    continue;
                }
                if (isChanged)
                {
                    var original = disc.Original.Exists(path) ? DiscProgram.Load(program.Path, disc.Original.ReadAllBytes(path))
                        // or the pack added a copy of a program that is known already
                        : programs.Prepend(main).FirstOrDefault(other => program.Hash == other.Hash || program.Hash == other.Original.Hash)?.Original;
                    program = program with
                    {
                        Original = original ??
                            throw new PackException($"The mod adds the program {program.Path} to the game, and WiiCompiled can't tell which of its functions are the game's.")
                    };
                    known.Add(program.Original.Hash);
                }
                programs.Add(program);
                callers.Enqueue(program);
            }
        }
        return programs;
    }

    private static void Skip(List<string> skipped, string path, string reason)
    {
        Console.Error.WriteLine($"Skipping program {path}: {reason}");
        skipped.Add($"{path}: {reason.ReplaceLineEndings(" ")}");
    }

    private static void Create(string folder, string? name, bool refresh, PackDescription? pack)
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

        if (pack is not null && pack.GameId != id) throw new PackException($"The mod is for {pack.GameId} and this game is {id}.");
        pack?.CheckCode();
        var contents = new DiscContents(disc, pack);
        var main = DiscProgram.Load("", contents.ReadProgram());
        if (contents.IsChanged(DiscTree.MainProgram))
            main = main with { Original = DiscProgram.Load("", contents.Original.ReadProgram()) };
        var skipped = new List<string>();
        var programs = FindPrograms(contents, main, skipped);
        foreach (var folderName in programs.Select(program => $"{name}-{program.Stem}").Prepend(name))
        {
            var project = Path.Combine(root, "projects", folderName);
            if (!refresh && TrackedFs.DirectoryExists(project))
                throw new IOException($"Project folder already exists: {project}. Choose another --name, or update it with --refresh.");
        }

        CreateProject(root, contents, id, title, name, main, programs);
        Console.WriteLine($"Prepared {id} in projects/{name}.");
        foreach (var program in programs)
        {
            try
            {
                CreateProject(root, contents, id, title, $"{name}-{program.Stem}", program, programs);
                Console.WriteLine($"Prepared {program.Path} in projects/{name}-{program.Stem}.");
            }
            // only a program that can't be translated is skipped. a full disk or a bad mod stops everything.
            catch (Exception ex) when (ex is EndOfStreamException or
                not (IOException or UnauthorizedAccessException or OutOfMemoryException or PackException))
            {
                Skip(skipped, program.Path, ex.Message);
            }
        }
        // a build tells the player about these
        var list = Path.Combine(root, "projects", name, "skipped-programs.txt");
        if (skipped.Count > 0) FileOutput.WriteTextIfChanged(list, string.Join('\n', skipped) + "\n");
        else if (TrackedFs.OutputFileExists(list)) TrackedFs.Delete(list);
    }

    private static void CreateProject(string root, DiscContents disc, string id, string title, string name,
        DiscProgram program, List<DiscProgram> programs)
    {
        var project = Path.Combine(root, "projects", name);
        // a pack changes what runs, but the map and the game's version are still those of the game's own files
        var isChanged = disc.ProjectCode is not null;
        var own = new ProgramModules(isChanged ? disc.Original : disc, program, program.Original.Dol, programs);
        var version = GameVersionFiles.Find(root, id, program.Original.Hash, own.Rels, own.Rsos, own.Sels);
        var addresses = version?.Addresses ?? new Dictionary<string, uint>();
        T ReadChanged<T>(Func<T> read)
        {
            try { return read(); }
            catch (InvalidDataException ex)
            {
                throw new PackException($"The mod's version of the game's modules can't be used: {ex.Message.ReplaceLineEndings(" ")}", ex);
            }
        }
        var modules = !isChanged ? own : ReadChanged(() =>
        {
            var changed = new ProgramModules(disc, program, program.Dol, programs);
            changed.AlignWith(own);
            return changed;
        });
        var original = new LinkedProgram(program.Original.Dol, own.Link(addresses));
        var linked = isChanged ? new LinkedProgram(program.Dol, ReadChanged(() => modules.Link(addresses))) : original;
        IReadOnlyList<string> unknown = [];
        var replaced = isChanged ? ReplacedCode.Find(original, linked, out unknown) : null;
        var manifest = new Dictionary<string, object>
        {
            ["game_id"] = id,
            ["dol_sha256"] = program.Hash
        };
        if (program.Path.Length > 0) manifest["program"] = program.Path;
        if (disc.ProjectCode is { } modCode) manifest["mod_code"] = modCode;
        var replacedBytes = replaced?.ToBytes();
        if (replacedBytes is not null) manifest["replaced_code_sha256"] = ChecksumUtilities.Sha256Hex(replacedBytes);
        void AddInputs(string field, IReadOnlyDictionary<string, byte[]> inputs)
        {
            if (inputs.Count == 0) return;
            manifest[field] = inputs.Select(module => new
            {
                path = DiscPath(module.Key),
                sha256 = ChecksumUtilities.Sha256Hex(module.Value),
                address = addresses.TryGetValue(module.Key, out var address) ? $"0x{address:X8}" : null
            }).ToArray();
        }
        AddInputs("rels", modules.Rels);
        AddInputs("rsos", modules.Rsos);
        AddInputs("sels", modules.Sels);
        if (version?.Profiles is { } profiles) manifest["profiles"] = profiles;
        var yaml = $"# {title}\n" + new SerializerBuilder().WithQuotingNecessaryStrings()
            .WithNamingConvention(UnderscoredNamingConvention.Instance)
            .ConfigureDefaultValuesHandling(DefaultValuesHandling.OmitNull).Build().Serialize(manifest);
        var lines = SdkMatcher.CreateMap(original.Dol, SdkSignature.Read(Catalog(root)), original.Modules.Values.ToArray()).ToArray();
        if (version is not null)
            lines = MapFixes.Apply(lines, version.Fixes,
                original.Modules.Values.Where(rel => addresses.Values.Contains(rel.BaseAddress)).Select(rel => rel.Range).ToArray(), Console.Out);
        RuntimeNativeIndex Natives()
        {
            var sources = Path.Combine(root, "runtime", "src");
            return RuntimeNativeIndexBuilder.Build(sources, id).WithNativeCallCatalog(sources);
        }
        if (replaced is not null)
            lines = PackMap.Adapt(lines, original, linked, replaced, unknown,
                Natives().GuestNames.Select(static symbol => symbol.Split("+0x", 2)[0]).ToHashSet());
        var map = FunctionMap.Parse(lines, project);
        if (version is not null)
        {
            RuntimeConfigGenerator.CheckGuestSymbols(Natives(), map);
            Console.WriteLine($"Using {version.Name} from games/{id[..3]}.");
        }
        var runtime = RuntimeNames(root).Shared;
        var outputs = modules.All.Select(static module => module.Key).Append("main.dol")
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
        FileOutput.WriteBytesIfChanged(Path.Combine(assets, "main.dol"), program.Bytes);
        foreach (var (relative, bytes) in modules.All)
            FileOutput.WriteBytesIfChanged(Path.Combine(assets, relative), bytes);

        FileOutput.WriteTextIfChanged(Path.Combine(project, "MAP.txt"), string.Join(Environment.NewLine, lines) + Environment.NewLine);
        var applied = Path.Combine(project, GameVersionFiles.AppliedFileName);
        if (version is not null) FileOutput.WriteTextIfChanged(applied, version.Name);
        else if (TrackedFs.OutputFileExists(applied)) TrackedFs.Delete(applied);
        // a build writes down which program of the disc this was, so an update finds the same version files
        if (program.Path.Length > 0) FileOutput.WriteTextIfChanged(Path.Combine(project, "original-dol.txt"), program.Original.Hash);
        var changes = Path.Combine(project, ReplacedCode.FileName);
        if (replacedBytes is not null) FileOutput.WriteBytesIfChanged(changes, replacedBytes);
        else if (TrackedFs.OutputFileExists(changes)) TrackedFs.Delete(changes);
        FileOutput.WriteTextIfChanged(Path.Combine(project, "recomp.yml"), yaml);
        var extras = modules.Rsos.Count > 0 ? $", {modules.Rsos.Count} RSOs, {modules.Sels.Count} SELs" : "";
        Console.WriteLine($"{verb} projects/{name} with main.dol, {modules.Rels.Count} RELs{extras}, recomp.yml and MAP.txt.");
        Console.WriteLine($"Found {runtime.Count(symbol => map.AddressesOf(symbol).Count != 0)} of {runtime.Length} runtime symbols.");
        string[] boot = ["OSCreateThread", "OSResumeThread", "OSDisableInterrupts",
            "OSRestoreInterrupts", "DVDLowRead", "IOS_Open", "VIInit", "GXInit"];
        if (modules.Rels.Count > 0) boot = [.. boot, "Link", "OSUnlink"];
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
