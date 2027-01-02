using System.Text;
using WiiCompiled.Builder.Objects;
using WiiCompiled.Setup.Common;

namespace WiiCompiled.Builder;

/// <summary>one build from start to end.</summary>
internal sealed class BuildSession(BuildRequest request, BuildHost host, IProgress<BuildProgress>? progress)
{
    private const int OutOfMemory = 14, PackRefused = 2;
    private const string LogStart = "wiicompiled ";
    private const string MainProject = "local";
    // a big game needs about 1.2 GB for its translation and objects
    private const long WorkSpace = 1536L << 20, OutputSpace = 512L << 20, Exhausted = 64L << 20;

    private readonly ProgressMeter _meter = new(progress);
    private readonly string _output = Disk.FullPath(request.Output);
    private string _work = "", _partial = "";
    private TextWriter _log = TextWriter.Null;
    private RunTool _run = null!;

    private string Generated => Path.Combine(_work, "generated");
    private string Shards => Path.Combine(Generated, "build_shards");
    private string CodeObjects => Path.Combine(_work, "objects", "code");

    /// <param name="Name">empty for the main program.</param>
    /// <param name="Project">name of its folder in the projects folder of the workspace.</param>
    /// <param name="Title">what the player gets to read.</param>
    private sealed record GameProgram(string Name, string Project, string Title, string Executable, string? Pack, string? Payload)
    {
        public bool IsMain => Name.Length == 0;
    }

    private sealed record ProgramResult(string Modules, string? VersionFolder, string? Data, IReadOnlyList<string> Kinds,
        IReadOnlyList<string> DisabledNatives);

    public async Task<BuildResult> RunAsync(CancellationToken ct)
    {
        string? logPath = null;
        ToolRunner? tools = null;
        var started = false;
        try
        {
            _meter.Start(BuildStep.Prepare, 0, "Getting ready");
            var id = Guid.NewGuid().ToString("N")[..8];
            _work = Disk.FullPath(request.Work ?? $"{_output}.work-{id}");
            _partial = $"{_output}.partial-{id}";
            var log = Disk.FullPath(request.Log ?? _output + ".log");
            var sdk = Sdk.Open(request.Sdk);
            CheckPaths(log, sdk, request.Mod == null ? null : ModPack.Read(request.Mod));

            Directory.CreateDirectory(Path.GetDirectoryName(log)!);
            _log = OpenLog(log);
            logPath = log;
            if (host.Run == null) tools = new ToolRunner(_log);
            _run = host.Run ?? tools!.RunAsync;

            // from here on both folders are ours to remove
            started = true;
            Directory.CreateDirectory(_work);
            Directory.CreateDirectory(_partial);
            CheckSpace();
            return await BuildAsync(sdk, log, ct).ConfigureAwait(false);
        }
        catch (Exception ex)
        {
            _log.WriteLine(ex);
            // tools also fail when they are stopped
            ct.ThrowIfCancellationRequested();
            var error = BuildErrors.Explain(ex);
            if (started && error.Error is BuildError.BuildFailed or BuildError.Unexpected or BuildError.FilesBlocked && IsFull())
                error = BuildErrors.NoSpace(ex);
            error.Step = _meter.Step;
            error.LogPath = logPath;
            throw error;
        }
        finally
        {
            tools?.Dispose();
            if (started)
            {
                await RemoveAsync(_partial).ConfigureAwait(false);
                if (!request.KeepWork) await RemoveAsync(_work).ConfigureAwait(false);
            }
            await _log.DisposeAsync().ConfigureAwait(false);
        }
    }

    private static TextWriter OpenLog(string path)
    {
        var file = new FileStream(path, FileMode.OpenOrCreate, FileAccess.ReadWrite, FileShare.Read);
        try
        {
            // a wrong path or a link can lead to anything, so only an older log is ever replaced
            var start = new byte[LogStart.Length];
            var length = file.ReadAtLeast(start, start.Length, throwOnEndOfStream: false);
            if (length > 0 && !start.AsSpan().SequenceEqual(Encoding.UTF8.GetBytes(LogStart)))
                throw Usage($"{path} already exists and isn't a build log. Choose another file for the log.");
            file.Position = 0;
            file.SetLength(0);
            var log = TextWriter.Synchronized(new StreamWriter(file) { AutoFlush = true });
            log.WriteLine(LogStart + "build log");
            return log;
        }
        catch
        {
            file.Dispose();
            throw;
        }
    }

    private void CheckPaths(string log, Sdk sdk, ModPack? mod)
    {
        if (request.Threads is < 1) throw Usage("The number of threads has to be at least 1.");
        if (!Disk.IsEmptyOrMissing(_output)) throw Usage($"{_output} already has files in it. Choose a new folder.");
        if (!Disk.IsEmptyOrMissing(_work)) throw Usage($"{_work} already has files in it. Choose a new folder.");
        if (Disk.IsInside(_output, _work) || Disk.IsInside(_work, _output))
            throw Usage("The work folder and the output folder can't be inside each other.");
        var disc = Disk.FullPath(request.Disc);
        var modFolders = mod?.FindLocations() ?? [];
        if (Disk.IsInside(disc, log) || Disk.IsInside(sdk.Root, log) || modFolders.Any(location => Disk.IsInside(location, log)))
            throw Usage("The log can't be in the folder of the game, its mod or the SDK.");
        foreach (var folder in new[] { _output, _work })
        {
            if (Disk.IsInside(folder, log)) throw Usage("The log can't be in the work or output folder.");
            if (Disk.IsInside(sdk.Root, folder)) throw Usage("A game can't be built inside the SDK.");
            if (Disk.IsInside(disc, folder)) throw Usage("A game can't be built inside its own disc folder.");
            if (modFolders.Any(location => Disk.IsInside(location, folder))) throw Usage("A game can't be built inside the folder of its mod.");
        }
    }

    private void CheckSpace()
    {
        // both can be on the same drive, this only catches the cases that have no chance
        if (Disk.FreeSpace(_work) < WorkSpace || Disk.FreeSpace(_partial) < OutputSpace) throw BuildErrors.NoSpace();
    }

    private bool IsFull() => Disk.FreeSpace(_work) < Exhausted || Disk.FreeSpace(_partial) < Exhausted;

    private async Task RemoveAsync(string folder)
    {
        // the result matters more than some files that stay behind
        try { await Disk.DeleteFolderAsync(folder).ConfigureAwait(false); }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException) { _log.WriteLine($"{folder} could not be removed: {ex.Message}"); }
    }

    private async Task<BuildResult> BuildAsync(Sdk sdk, string log, CancellationToken ct)
    {
        var cpu = sdk.SelectCpu(request.Cpu, host.BestCpu);
        _log.WriteLine($"wiicompiled {sdk.Info.Version} ({sdk.Info.BuildId}), {sdk.Info.Rid}, {Sdk.LongName(cpu)}");

        // the build works with its own copies, so nothing can change them halfway
        var pack = Take(request.Mod, "pack.json", "The mod's description");
        var payload = Take(request.Payload, "payload.bin", "The Retro WFC payload");

        var disc = request.Disc;
        if (File.Exists(disc)) disc = await ExtractAsync(sdk, disc, ct).ConfigureAwait(false);

        _meter.Start(BuildStep.Identify, 0.05, "Reading the game");
        var sources = BuildSources.Read(sdk, cpu, disc, request.Project, pack, payload, ct);
        var game = sources.Disc.Id[..3];
        // this build makes its own projects, an older one must never end up between them
        Disk.CopyFolder(sdk.Folder("workspace"), _work, ct, path => !IsOtherGame(path, game) && !path.StartsWith("projects/", StringComparison.Ordinal));
        await CreateProjectsAsync(sources, pack, ct).ConfigureAwait(false);

        var main = new GameProgram("", MainProject, "the game", Executable(sources.Mod is { IsRetroRewind: true } ? "RetroRewind" : "WiiCompiled"),
            pack, payload);
        var skipped = new List<string>();
        var programs = FindPrograms(main, skipped);
        if (sources.Mod != null) CheckChangedPrograms(sources, sources.Mod, programs, skipped);
        foreach (var reason in skipped) _log.WriteLine($"skipped program {reason}");
        const double first = 0.1, last = 0.95;
        var share = (last - first) / (programs.Count + 1);
        var built = new List<BuildProgram>();
        var kinds = new SortedSet<string>(StringComparer.Ordinal);
        // all programs use the same folders, and the main one is the one that stays in a kept work folder
        foreach (var program in programs)
        {
            var other = await BuildProgramAsync(sources, program, first + share * built.Count, share, ct).ConfigureAwait(false);
            kinds.UnionWith(other.Kinds);
            var original = sources.Project == null ? ReadOriginalDol(program) : null;
            built.Add(new BuildProgram(program.Name, Disk.Hash(Path.Combine(ProjectFolder(program), "Assets", "main.dol")),
                original, other.Modules, other.VersionFolder, original == null ? null : sources.FindData(original),
                program.Executable, Disk.Hash(Path.Combine(_partial, program.Executable))));
            await PutAwayAsync(program, ct).ConfigureAwait(false);
        }
        var result = await BuildProgramAsync(sources, main, last - share, share, ct).ConfigureAwait(false);
        kinds.UnionWith(result.Kinds);

        _meter.Start(BuildStep.Finish, last, "Finishing up");
        foreach (var assets in new[] { "common", Sdk.ShortName(cpu), $"games/{game}" })
            if (sdk.Folder($"assets/{assets}") is var folder && Directory.Exists(folder)) Disk.CopyFolder(folder, _partial, ct);
        var files = HashFiles(ct);
        sources.Mod?.Save(pack!, payload, Path.Combine(_partial, "inputs"), ct);

        // the translator read the disc long after it was hashed
        if (!GameDisc.Read(disc, ct).IsSameAs(sources.Disc))
            throw new BuildException(BuildError.GameChanged, "The game's files changed while it was being built. Try again.");
        var record = Describe(sources, main, result, built, skipped, kinds, files);
        record.Write(_partial);

        _log.WriteLine($"built {record.Fingerprint}");
        Disk.CopyShared(log, Path.Combine(_partial, "build.log"));
        ct.ThrowIfCancellationRequested();
        if (Directory.Exists(_output)) Directory.Delete(_output);
        await Disk.MoveFolderAsync(_partial, _output, ct).ConfigureAwait(false);
        _meter.Complete();
        return new BuildResult(_output, main.Executable, record, _meter.Seconds);
    }

    private string? Take(string? path, string name, string description)
    {
        if (path == null) return null;
        if (!File.Exists(path)) throw new BuildException(BuildError.ModUnusable, $"{description} {path} is missing.");
        var copy = Path.Combine(_work, name);
        Disk.Copy(path, copy);
        return copy;
    }

    private async Task<string> ExtractAsync(Sdk sdk, string image, CancellationToken ct)
    {
        _meter.Start(BuildStep.Extract, 0.01, "Extracting the disc");
        image = Path.GetFullPath(image);
        var folder = Path.Combine(_work, "disc");
        var result = await RunAsync(sdk, "nodtool", ["extract", image, folder, "-q"], ct).ConfigureAwait(false);
        if (result.ExitCode == 0) return folder;
        if (Disk.IsFull(result)) throw BuildErrors.NoSpace();
        throw NodToolFailure.Create("The disc image can't be read.", string.Join('\n', result.Errors), image,
            (message, inner) => new BuildException(BuildError.GameUnusable, message, inner));
    }

    // the translator only needs the files of the game it works on
    private static bool IsOtherGame(string path, string game)
    {
        const string games = "runtime/src/games/";
        return path.StartsWith(games, StringComparison.Ordinal) && !path.AsSpan(games.Length).StartsWith($"{game}/", StringComparison.Ordinal);
    }

    private async Task CreateProjectsAsync(BuildSources sources, string? pack, CancellationToken ct)
    {
        var folder = Path.Combine(_work, "projects", MainProject);
        if (sources.Project is { } project)
        {
            project.CopyTo(folder);
            foreach (var (name, program) in project.Programs) program.CopyTo($"{folder}-{name}");
            return;
        }
        var result = await RunAsync(sources.Sdk, "translator",
            ["new-game", sources.Disc.Root, "--name", MainProject, .. Optional("--mod", pack)], ct).ConfigureAwait(false);
        if (result.ExitCode == 0) return;
        const string prefix = "new-game failed: ";
        var reason = result.Errors.LastOrDefault() is { } line && line.StartsWith(prefix, StringComparison.Ordinal) ? line[prefix.Length..] : LastError(result);
        throw pack != null && result.ExitCode == PackRefused
            ? new BuildException(BuildError.ModUnusable, LastError(result))
            : new BuildException(BuildError.GameUnusable, $"This game can't be used: {reason}");
    }

    /// <summary>the other programs of the disc, which each have a project next to the main one.</summary>
    private List<GameProgram> FindPrograms(GameProgram main, List<string> skipped)
    {
        var projects = Path.Combine(_work, "projects");
        // the translator lists the ones it can't make a project for here
        var list = Path.Combine(projects, MainProject, "skipped-programs.txt");
        if (File.Exists(list)) skipped.AddRange(ReadLines(list));

        var programs = new List<GameProgram>();
        foreach (var project in Directory.EnumerateDirectories(projects, MainProject + "-*").Select(path => Path.GetFileName(path)).Order(StringComparer.Ordinal))
        {
            if (!File.Exists(Path.Combine(projects, project, "recomp.yml"))) continue;
            var name = project[(MainProject.Length + 1)..];
            // the runtime only starts these, see BuiltProgram in os_exit.cpp
            if (name.Any(c => !char.IsAsciiLetterLower(c) && !char.IsAsciiDigit(c) && c is not ('_' or '-' or '.')))
                skipped.Add($"{name}: its name can't be used for a program");
            else if (Executable(name).Equals(main.Executable, StringComparison.OrdinalIgnoreCase))
                skipped.Add($"{name}: it has the same name as the game's own executable");
            // the payload belongs to the main program
            else programs.Add(new GameProgram(name, project, $"the game's {name} program", Executable(name), main.Pack, null));
        }
        return programs;
    }

    // the game can go on without a program, but not when the mod has its changes in there
    private static void CheckChangedPrograms(BuildSources sources, ModPack mod, List<GameProgram> programs, List<string> skipped)
    {
        var changed = mod.ChangedCode.ToArray();
        foreach (var path in sources.Disc.Programs.Select(program => program.Path).Concat(changed.Where(DiscProgram.IsProgram))
            .Distinct(StringComparer.OrdinalIgnoreCase).ToArray())
        {
            var isChanged = changed.Contains(path, StringComparer.OrdinalIgnoreCase);
            // the modules next to a program belong to it
            var folder = path[..(path.LastIndexOf('/') + 1)];
            if (!isChanged && (folder.Length == 0 || !changed.Any(file => file.StartsWith(folder, StringComparison.OrdinalIgnoreCase)))) continue;

            var name = DiscProgram.NameOf(path);
            // the translator knows the path of a program, and the project folders only its name
            var reason = skipped.FirstOrDefault(line => line.StartsWith($"{path}: ", StringComparison.OrdinalIgnoreCase) ||
                line.StartsWith($"{name}: ", StringComparison.Ordinal));
            if (reason != null)
                throw new BuildException(BuildError.ModUnusable, $"{mod.Name} changes a program of this game that can't be built. {reason}");
            if (programs.Any(program => program.Name == name)) continue;
            if (sources.Project != null)
                throw new BuildException(BuildError.ModUnusable,
                    $"{mod.Name} changes {path}, but your project has no program for it. Make the project again with this mod.");
            if (isChanged) skipped.Add($"{path}: the mod changes it, but nothing in the game seems to start it");
        }
    }

    private static string Executable(string name) => OperatingSystem.IsWindows() ? name + ".exe" : name;

    private string ProjectFolder(GameProgram program) => Path.Combine(_work, "projects", program.Project);

    /// <param name="start">how far the whole build is now.</param>
    /// <param name="share">how much of the build this program is.</param>
    private async Task<ProgramResult> BuildProgramAsync(BuildSources sources, GameProgram program, double start, double share, CancellationToken ct)
    {
        _meter.Start(BuildStep.Translate, start, $"Translating {program.Title}");
        await TranslateAsync(sources.Sdk, program, ct).ConfigureAwait(false);

        _meter.Start(BuildStep.Compile, start + share * 0.7, $"Compiling {program.Title}");
        var objects = await CompileAsync(sources, program, ct).ConfigureAwait(false);

        _meter.Start(BuildStep.Link, start + share * 0.9, $"Putting {program.Title} together");
        await LinkAsync(sources, objects, program, ct).ConfigureAwait(false);

        var project = ProjectFolder(program);
        var modules = Disk.HashText(File.ReadAllText(Path.Combine(project, "recomp.yml")).ReplaceLineEndings("\n"));
        var applied = Path.Combine(project, "game-version.txt");
        var version = File.Exists(applied) ? File.ReadAllText(applied).Trim() : null;
        string? data = null;
        if (version != null)
            data = sources.Sdk.Game(sources.Disc.Id)?.Versions.GetValueOrDefault(version)?.Data
                ?? throw Sdk.Damaged($"{Sdk.FileName} doesn't have {version}");
        return new ProgramResult(modules, version, data, ReadLines(Path.Combine(CodeObjects, "kinds.txt")),
            ReadLines(Path.Combine(Generated, "disabled_natives.txt")));
    }

    // a mod can replace a program, but the sdk's files are for the one it was made from
    private string ReadOriginalDol(GameProgram program)
    {
        var path = Path.Combine(ProjectFolder(program), "original-dol.txt");
        var hash = File.Exists(path) ? File.ReadAllText(path).Trim() : null;
        return Disk.IsHash(hash) ? hash! : throw Sdk.Damaged($"the translator left out the original of {program.Name}");
    }

    // the next program needs the same folders empty
    private async Task PutAwayAsync(GameProgram program, CancellationToken ct)
    {
        var target = Path.Combine(_work, "programs", program.Name);
        if (request.KeepWork) Directory.CreateDirectory(target);
        foreach (var name in new[] { "generated", "objects" })
            if (request.KeepWork) await Disk.MoveFolderAsync(Path.Combine(_work, name), Path.Combine(target, name), ct).ConfigureAwait(false);
            else await Disk.DeleteFolderAsync(Path.Combine(_work, name), ct).ConfigureAwait(false);
    }

    private async Task TranslateAsync(Sdk sdk, GameProgram program, CancellationToken ct)
    {
        // a large title can use over 10 GiB before emission. avoid swapping or getting killed before a retry
        var bounded = host.MemoryBudget is > 0 and <= (12L << 30);
        string[] arguments =
        [
            "translate", "--project", Path.Combine(ProjectFolder(program), "recomp.yml"), "--threads", Threads,
            .. bounded ? new[] { "--bounded-ir" } : Array.Empty<string>(),
            .. Optional("--mod", program.Pack), .. Optional("--payload", program.Payload),
            // a mod's patches in memory and its own module are only for the main program, this gets the rest of its checks
            .. Optional("--program", program.Pack == null || program.IsMain ? null : program.Name)
        ];
        var result = await TryAsync(sdk, "translator", arguments, ct).ConfigureAwait(false);
        if (!bounded && HasNoMemory(result))
        {
            // slower, but keeps much less of the game in memory at once. a killed translator leaves half written files.
            _log.WriteLine("not enough memory, trying again with less");
            await Disk.DeleteFolderAsync(Generated, ct).ConfigureAwait(false);
            await Disk.DeleteFolderAsync(Path.Combine(_work, "build"), ct).ConfigureAwait(false);
            result = await TryAsync(sdk, "translator", [.. arguments, "--bounded-ir"], ct).ConfigureAwait(false);
        }
        if (HasNoMemory(result)) throw ToolRunner.OutOfMemory();
        if (program.Pack != null && result.ExitCode == PackRefused)
            throw new BuildException(BuildError.ModUnusable,
                program.IsMain ? LastError(result) : $"The mod can't be used with {program.Title}. {LastError(result)}");
        if (result.ExitCode != 0) throw Failed(program, "translated", result);
    }

    // the translator can say so itself, or the system stops it first
    private static bool HasNoMemory(ToolResult result) => result.ExitCode == OutOfMemory || result.OutOfMemory;

    private async Task<IReadOnlyList<string>> CompileAsync(BuildSources sources, GameProgram program, CancellationToken ct)
    {
        var (sdk, cpu) = (sources.Sdk, Sdk.ShortName(sources.Cpu));
        Directory.CreateDirectory(CodeObjects);
        var result = await RunAsync(sdk, "fastgen",
        [
            "--shards", Shards, "--dsp", Path.Combine(Generated, "dsp_programs.cpp"),
            "--natives", Path.Combine(Generated, "guest_symbols_translated.inc"),
            "--helpers", sdk.Require($"lib/{cpu}/helpers.txt"), "--out", CodeObjects,
            "--target", OperatingSystem.IsWindows() ? "windows" : "linux", "--cpu", cpu, "--threads", Threads,
            "--profile", program.IsMain && sources.Mod?.Kamek != null ? "mod" : "base",
            "--disabled-natives", Path.Combine(Generated, "disabled_natives.txt"), "--manifest", Path.Combine(Shards, "fastgen.tsv")
        ], ct).ConfigureAwait(false);
        if (result.ExitCode != 0) throw Failed(program, "compiled", result);

        var folder = Path.Combine(_work, "objects", "game");
        Directory.CreateDirectory(folder);
        IReadOnlyList<string> data;
        try
        {
            data = host.WriteObjects(new GameObjectRequest(Generated, folder, OperatingSystem.IsWindows() ? ObjectTarget.Windows : ObjectTarget.Linux,
                sdk.Info.Version, program.Pack != null, program.Pack, sdk.Folder("resources")), ct);
        }
        catch (InvalidDataException ex)
        {
            throw new BuildException(BuildError.BuildFailed, $"{Sentence(program.Title)} could not be compiled: {ex.Message}", ex);
        }
        var code = ReadLines(Path.Combine(CodeObjects, "objects.txt")).Select(name => Path.Combine(CodeObjects, name)).ToArray();
        if (code.Length == 0 || !code.Concat(data).All(File.Exists))
            throw new BuildException(BuildError.FilesBlocked, "Some compiled files are gone. Your security software may have removed them.");
        return [.. code, .. data];
    }

    private async Task LinkAsync(BuildSources sources, IReadOnlyList<string> objects, GameProgram program, CancellationToken ct)
    {
        var executable = Path.Combine(_partial, program.Executable);
        var sdk = sources.Sdk;
        var library = Sdk.LibraryName(sources.Cpu);
        // most games have no runtime code of their own
        var archive = $"lib/{Sdk.ShortName(sources.Cpu)}/games/{sources.Disc.Id[..3]}/libmkw_runtime.a";
        var runtime = sdk.Info.Files.ContainsKey(archive) ? sdk.Require(archive) : null;
        var arguments = LinkLine.Read(sdk.Require($"{library}/{LinkLine.FileName}"));
        var response = Path.Combine(_work, "link.rsp");
        LinkLine.WriteResponse(response, LinkLine.Expand(arguments, new LinkFiles(sdk.Root, sdk.Folder(library), objects, runtime,
            executable, Path.ChangeExtension(executable, ".pdb"), Path.Combine(_work, "link.map"))));
        var result = await RunAsync(sdk, "ld.lld", [$"@{response}"], ct, sdk.Folder(library)).ConfigureAwait(false);
        if (result.ExitCode != 0) throw Failed(program, "put together", result);
        if (!File.Exists(executable))
            throw new BuildException(BuildError.FilesBlocked, "The finished game is gone. Your security software may have removed it.");
    }

    // debug symbols and licenses don't matter for playing, and launchers look after the inputs themselves
    private Dictionary<string, string> HashFiles(CancellationToken ct)
    {
        var files = new Dictionary<string, string>();
        foreach (var name in Directory.EnumerateFiles(_partial, "*", SearchOption.AllDirectories)
            .Select(path => Disk.Portable(_partial, path)).Order(StringComparer.Ordinal))
        {
            ct.ThrowIfCancellationRequested();
            if (!name.EndsWith(".pdb", StringComparison.OrdinalIgnoreCase) && !name.StartsWith("licenses/", StringComparison.Ordinal))
                files.Add(name, Disk.Hash(Path.Combine(_partial, name)));
        }
        return files;
    }

    private static BuildRecord Describe(BuildSources sources, GameProgram main, ProgramResult result, List<BuildProgram> programs,
        List<string> skipped, IEnumerable<string> kinds, Dictionary<string, string> files)
    {
        var sdk = sources.Sdk;
        var proven = ReadLines(sdk.Require($"{Sdk.LibraryName(sources.Cpu)}/kinds.txt"));
        return new BuildRecord
        {
            SdkVersion = sdk.Info.Version,
            SdkBuildId = sdk.Info.BuildId,
            Netplay = sdk.Info.Netplay,
            GuestAbi = sdk.Info.GuestAbi,
            Rid = sdk.Info.Rid,
            Cpu = Sdk.LongName(sources.Cpu),
            GameId = sources.Disc.Id,
            Disc = sources.Disc.Number,
            Revision = sources.Disc.Revision,
            Dol = sources.Disc.Dol,
            Modules = result.Modules,
            VersionFolder = result.VersionFolder,
            Project = sources.Project?.Hash,
            Mod = sources.Mod is { } mod ? new BuildMod(mod.Name, mod.Code, mod.Content, sources.Payload) : null,
            Executable = main.Executable,
            ExeSha256 = files[main.Executable],
            Programs = programs,
            SkippedPrograms = skipped,
            Files = files,
            Fingerprint = sources.Fingerprint(),
            Identity = sources.Identity(result.Modules, result.Data, programs),
            Shared = sdk.Info.Shared,
            Code = sources.Code,
            Data = sources.Data,
            DisabledNatives = result.DisabledNatives,
            UnprovenKinds = kinds.Except(proven).ToArray(),
            BuiltUtc = DateTime.UtcNow
        };
    }

    private string Threads => (request.Threads ?? Environment.ProcessorCount).ToString();

    private async Task<ToolResult> RunAsync(Sdk sdk, string tool, IReadOnlyList<string> arguments, CancellationToken ct, string? folder = null)
    {
        var result = await TryAsync(sdk, tool, arguments, ct, folder).ConfigureAwait(false);
        return result.OutOfMemory ? throw ToolRunner.OutOfMemory() : result;
    }

    private Task<ToolResult> TryAsync(Sdk sdk, string tool, IReadOnlyList<string> arguments, CancellationToken ct, string? folder = null) =>
        _run(new ToolCall(tool, sdk.Tool(tool), arguments, folder ?? _work), ct);

    private static string[] Optional(string name, string? value) => value == null ? [] : [name, value];

    private static string[] ReadLines(string path) =>
        File.ReadAllLines(path, Encoding.UTF8).Select(line => line.Trim()).Where(line => line.Length > 0).ToArray();

    private static string LastError(ToolResult result) => result.Errors.LastOrDefault() ?? $"it ended with error {result.ExitCode}.";

    private static BuildException Failed(GameProgram program, string verb, ToolResult result) =>
        new(BuildError.BuildFailed, $"{Sentence(program.Title)} could not be {verb}: {LastError(result)}");

    private static string Sentence(string text) => char.ToUpperInvariant(text[0]) + text[1..];

    private static BuildException Usage(string message) => new(BuildError.Usage, message);
}
