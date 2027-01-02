using System.Text.Json;
using System.Text.Json.Nodes;
using Translator.Core.Mods.Packs;
using WiiCompiled.Setup.Common;
using Xunit;

namespace WiiCompiled.Builder.Tests;

public sealed class GameBuilderTests : IDisposable
{
    private readonly TestFiles _files = new();
    private readonly FakeTools _tools = new();

    public void Dispose() => _files.Dispose();

    private Task<BuildResult> Build(BuildRequest? request = null, IProgress<BuildProgress>? progress = null, CancellationToken ct = default) =>
        GameBuilder.BuildAsync(request ?? _files.Request(), _tools.Host, progress, ct);

    private async Task<BuildException> Fails(BuildError error, BuildRequest? request = null)
    {
        var exception = await Assert.ThrowsAsync<BuildException>(() => Build(request));
        Assert.Equal(error, exception.Error);
        Assert.False(Directory.Exists(_files.Output) && Directory.EnumerateFileSystemEntries(_files.Output).Any());
        Assert.Empty(Leftovers());
        return exception;
    }

    private IEnumerable<string> Leftovers() => !Directory.Exists(Path.Combine(_files.Root, "games")) ? [] :
        Directory.EnumerateDirectories(Path.Combine(_files.Root, "games")).Where(path => path.Contains(".work-") || path.Contains(".partial-"));

    [Fact]
    public async Task A_build_is_complete_and_leaves_nothing_else()
    {
        var result = await Build();

        var record = BuildRecord.Read(_files.Output)!;
        Assert.Equal(result.Record.Fingerprint, record.Fingerprint);
        Assert.Equal(("TSTE01", 0, 1, _files.DolHash), (record.GameId, record.Disc, record.Revision, record.Dol));
        Assert.Equal(("x86-64-v3", "TSTE01-1", "code1", "data1"), (record.Cpu, record.VersionFolder, record.Code, record.Data));
        Assert.Equal(TestFiles.Sha256("game: test\n"u8.ToArray()), record.Modules);
        Assert.Equal(TestFiles.Sha256("program"u8.ToArray()), record.ExeSha256);
        Assert.Equal(["0x80001234"], record.DisabledNatives);
        Assert.Empty(record.UnprovenKinds);
        Assert.Null(record.Mod);
        var names = Directory.EnumerateFiles(_files.Output, "*", SearchOption.AllDirectories)
            .Select(path => Path.GetRelativePath(_files.Output, path)).Order(StringComparer.Ordinal);
        Assert.Equal(new[] { result.Executable, "build.json", "build.log", "dsp_coef.bin", "level.dll", "pipelines.db" }.Order(StringComparer.Ordinal), names);
        Assert.Equal("v3", File.ReadAllText(Path.Combine(_files.Output, "level.dll")));
        Assert.Empty(Leftovers());
        Assert.Equal(Enum.GetValues<BuildStep>().Where(step => step != BuildStep.Extract), result.Seconds.Keys.Order());
    }

    [Fact]
    public async Task Every_key_of_the_record_is_written()
    {
        await Build();
        using var json = JsonDocument.Parse(File.ReadAllText(Path.Combine(_files.Output, "build.json")));
        string[] expected =
        [
            "schema", "sdkVersion", "sdkBuildId", "netplay", "guestAbi", "rid", "cpu", "gameId", "disc", "revision", "dol", "modules",
            "versionFolder", "project", "mod", "executable", "exeSha256", "programs", "skippedPrograms", "files", "fingerprint", "identity", "shared", "code", "data",
            "disabledNatives", "unprovenKinds", "builtUtc"
        ];
        Assert.Equal(expected, json.RootElement.EnumerateObject().Select(property => property.Name));
    }

    [Fact]
    public async Task The_workspace_has_no_files_of_other_games()
    {
        var work = Path.Combine(_files.Root, "work");
        await Build(_files.Request() with { Work = work, KeepWork = true });
        Assert.True(File.Exists(Path.Combine(work, "runtime", "src", "games", "TST", "TSTE01-1", "recomp.yml")));
        Assert.False(Directory.Exists(Path.Combine(work, "runtime", "src", "games", "XYZ")));
        Assert.True(File.Exists(Path.Combine(work, "link.rsp")));
    }

    [Theory]
    [InlineData(true)]
    [InlineData(false)]
    public async Task Only_games_with_their_own_runtime_code_link_it(bool hasCode)
    {
        if (!hasCode) _files.WriteSdk(info =>
        {
            var files = (Dictionary<string, string>)info["files"]!;
            files.Remove("lib/v3/games/TST/libmkw_runtime.a");
            return info;
        });
        var work = Path.Combine(_files.Root, "work");
        await Build(_files.Request() with { Work = work, KeepWork = true });
        Assert.Equal(hasCode, File.ReadAllText(Path.Combine(work, "link.rsp")).Contains("games/TST/libmkw_runtime.a"));
    }

    [Fact]
    public async Task Code_that_was_never_tested_is_reported()
    {
        _tools.Kinds = $"{TestFiles.Kind}\n{TestFiles.OtherKind}";
        Assert.Equal([TestFiles.OtherKind], (await Build()).Record.UnprovenKinds);
    }

    [Theory]
    [InlineData("Binaries/Code.pul", "mod")]
    [InlineData(null, "base")]
    public async Task A_mod_is_passed_on_and_kept_with_the_game(string? kamek, string profile)
    {
        var payload = _files.Write("payload.bin", "payload");
        var result = await Build(_files.Request() with { Mod = _files.WritePack(kamek), Payload = payload });

        Assert.StartsWith("RetroRewind", result.Executable);
        Assert.Equal(profile, FakeTools.Option(_tools.Call("fastgen"), "--profile"));
        Assert.True(Assert.Single(_tools.Objects).Mod);
        Assert.NotNull(FakeTools.Option(_tools.Call("new-game"), "--mod"));
        Assert.NotNull(FakeTools.Option(_tools.Call("translate"), "--mod"));
        Assert.Equal("payload.bin", Path.GetFileName(FakeTools.Option(_tools.Call("translate"), "--payload")));
        Assert.Equal(TestFiles.Sha256("payload"u8.ToArray()), result.Record.Mod!.Payload);

        var inputs = Path.Combine(_files.Output, "inputs");
        Assert.Equal(File.ReadAllText(Path.Combine(_files.Root, "pack.json")), File.ReadAllText(Path.Combine(inputs, "pack.json")));
        Assert.True(File.Exists(Path.Combine(inputs, "payload.bin")));
        Assert.Equal(new byte[] { 1, 2, 3 }, File.ReadAllBytes(Path.Combine(inputs, "files", "Mod", "Code.pul")));
        Assert.False(File.Exists(Path.Combine(inputs, "files", "Mod", "track.szs")));
        using var index = JsonDocument.Parse(File.ReadAllText(Path.Combine(inputs, "index.json")));
        Assert.Equal([true, false], index.RootElement.GetProperty("files").EnumerateArray().Select(file => file.GetProperty("code").GetBoolean()));
    }

    [Fact]
    public async Task A_mod_without_a_product_keeps_the_normal_name() =>
        Assert.StartsWith("WiiCompiled", (await Build(_files.Request() with { Mod = _files.WritePack(product: null) })).Executable);

    [Fact]
    public async Task A_mod_file_that_changed_stops_the_build()
    {
        var mod = _files.WritePack();
        _files.Write("sd/Mod/Code.pul", "other");
        await Fails(BuildError.ModUnusable, _files.Request() with { Mod = mod });
    }

    [Theory]
    [InlineData("../outside.pul")]
    [InlineData("/etc/file")]
    [InlineData("C:/file")]
    [InlineData("a\\b")]
    public async Task A_mod_can_only_name_files_below_its_folder(string path) =>
        await Fails(BuildError.ModUnusable, _files.Request() with { Mod = _files.WritePack(codePath: path) });

    [Fact]
    public async Task A_mod_for_another_game_is_refused() =>
        await Fails(BuildError.ModUnusable, _files.Request() with { Mod = _files.WritePack(gameId: "TSTP01") });

    [Fact]
    public async Task A_payload_needs_retro_rewind()
    {
        var payload = _files.Write("payload.bin", "payload");
        await Fails(BuildError.Usage, _files.Request() with { Payload = payload });
        await Fails(BuildError.Usage, _files.Request() with { Payload = payload, Mod = _files.WritePack(product: null) });
    }

    [Fact]
    public async Task The_reason_a_pack_is_refused_reaches_the_player()
    {
        _tools.Instead = call => call.Arguments[0] == "translate" ? new ToolResult(2, ["This mod uses cheat codes."]) : null;
        Assert.Equal("This mod uses cheat codes.", (await Fails(BuildError.ModUnusable, _files.Request() with { Mod = _files.WritePack() })).Message);
    }

    [Fact]
    public async Task A_project_is_copied_without_its_other_files()
    {
        var work = Path.Combine(_files.Root, "work");
        var result = await Build(_files.Request() with { Project = _files.WriteProject(), Work = work, KeepWork = true });
        var assets = Path.Combine(work, "projects", "local", "Assets");
        Assert.True(File.Exists(Path.Combine(assets, "rel", "module.rel")));
        Assert.False(File.Exists(Path.Combine(assets, "notes.txt")));
        Assert.DoesNotContain(_tools.Calls, call => call.Arguments[0] == "new-game");
        Assert.Equal(TestFiles.Sha256("own project\0map"u8.ToArray()), result.Record.Project);
        Assert.Null(result.Record.VersionFolder);
        Assert.Null(result.Record.Data);
    }

    [Fact]
    public async Task What_a_mod_replaced_goes_along_with_its_projects()
    {
        _files.WriteProgram("player", project: true);
        var request = _files.Request() with { Project = _files.WriteProject(), Mod = _files.WritePack(changedCode: ["rel/module.rel"]) };
        async Task<BuildRecord> Make(string name) =>
            (await Build(request with { Output = Path.Combine(_files.Root, "games", name), Work = Path.Combine(_files.Root, name), KeepWork = true })).Record;
        var without = await Make("without");
        Assert.False(File.Exists(Path.Combine(_files.Root, "without", "projects", "local", "replaced-code.txt")));

        _files.Write("project/replaced-code.txt", "80004000 60000000\r\n");
        _files.Write("project-player/replaced-code.txt", "80005000 60000000\n");
        var first = await Make("first");
        var copies = Path.Combine(_files.Root, "first", "projects");
        Assert.Equal("80004000 60000000\r\n", File.ReadAllText(Path.Combine(copies, "local", "replaced-code.txt")));
        Assert.Equal("80005000 60000000\n", File.ReadAllText(Path.Combine(copies, "local-player", "replaced-code.txt")));
        Assert.Equal(TestFiles.Sha256("own project\0map\080004000 60000000\n"u8.ToArray()), first.Project);

        _files.Write("project/replaced-code.txt", "80004000 60000001\n");
        var main = await Make("main");
        _files.Write("project-player/replaced-code.txt", "80005000 60000001\n");
        var other = await Make("other");
        Assert.Equal(main.Project, other.Project);
        // another list leaves other natives out, so neither a build nor a room may mix them
        var records = new[] { without, first, main, other };
        Assert.Equal(4, records.Select(record => record.Fingerprint).Distinct().Count());
        Assert.Equal(4, records.Select(record => record.Identity).Distinct().Count());
    }

    [Theory]
    [InlineData("project")]
    [InlineData("project-player")]
    public async Task A_project_made_with_a_mod_needs_one(string folder)
    {
        _files.WriteProgram("player", project: true);
        var project = _files.WriteProject();
        _files.Write($"{folder}/replaced-code.txt", "80004000 60000000\n");
        Assert.Contains("made with a mod", (await Fails(BuildError.GameUnusable, _files.Request() with { Project = project })).Message);
        Assert.Empty(_tools.Calls);
    }

    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public async Task A_link_in_a_project_is_refused(bool dangling)
    {
        var request = _files.Request() with { Project = _files.WriteProject(), Mod = _files.WritePack(changedCode: ["rel/module.rel"]) };
        var target = dangling ? Path.Combine(_files.Root, "missing.txt") : _files.Write("elsewhere.txt", "80004000 60000000\n");
        try { File.CreateSymbolicLink(Path.Combine(_files.Root, "project", "replaced-code.txt"), target); }
        // windows only lets developers and administrators make one
        catch (Exception ex) when (OperatingSystem.IsWindows() && ex is IOException or UnauthorizedAccessException) { return; }
        Assert.Contains("is a link", (await Fails(BuildError.GameUnusable, request)).Message);
        Assert.Empty(_tools.Calls);
    }

    [Fact]
    public async Task An_older_project_in_the_workspace_is_never_used()
    {
        _files.Write("sdk/workspace/projects/local/replaced-code.txt", "old");
        _files.Write("sdk/workspace/projects/local-old/recomp.yml", "old");
        _files.WriteSdk();
        var work = Path.Combine(_files.Root, "work");
        var request = _files.Request() with { Project = _files.WriteProject(), Mod = _files.WritePack(), Work = work, KeepWork = true };
        Assert.Empty((await Build(request)).Record.Programs);
        Assert.False(File.Exists(Path.Combine(work, "projects", "local", "replaced-code.txt")));
        Assert.Equal(["local"], _tools.Translated);
    }

    [Theory]
    [InlineData("recomp.yml")]
    [InlineData("MAP.txt")]
    [InlineData("replaced-code.txt")]
    public void A_project_that_changes_before_it_is_copied_is_not_used(string name)
    {
        var path = _files.WriteProject();
        _files.Write("project/replaced-code.txt", "80004000 60000000\n");
        var project = GameProject.Read(path, GameDisc.Read(_files.Disc, default), ModPack.Read(_files.WritePack(changedCode: ["rel/module.rel"])));
        _files.Write($"project/{name}", "newer");
        var error = Assert.Throws<BuildException>(() => project.CopyTo(Path.Combine(_files.Root, "copy")));
        Assert.Equal(BuildError.GameChanged, error.Error);
    }

    [Theory]
    [InlineData("sys/main.dol", "project")]
    [InlineData("player.dol", "project-player")]
    public async Task A_project_can_have_the_programs_of_the_mod(string changed, string folder)
    {
        _files.WriteProgram("player", project: true);
        var project = _files.WriteProject();
        _files.Write($"{folder}/Assets/main.dol", "the mod's program");
        _files.Write($"{folder}/replaced-code.txt", "80004000 60000000\n");

        await Fails(BuildError.GameUnusable, _files.Request() with { Project = project, Mod = _files.WritePack(changedCode: ["rel/module.rel"]) });
        await Build(_files.Request() with { Project = project, Mod = _files.WritePack(changedCode: [changed]) });
        Assert.Equal(["local-player", "local"], _tools.Translated);
    }

    [Fact]
    public async Task A_project_for_another_game_is_refused()
    {
        var project = _files.WriteProject();
        _files.Write("project/Assets/main.dol", "other");
        await Fails(BuildError.GameUnusable, _files.Request() with { Project = project });
    }

    [Theory]
    [InlineData("player.rso")]
    [InlineData("player.rso.lz")]
    public async Task A_project_needs_the_rso_modules_of_the_game(string name)
    {
        _files.Write($"disc/files/{name}", "module");
        await Fails(BuildError.GameUnusable, _files.Request() with { Project = _files.WriteProject() });
    }

    [Fact]
    public async Task An_image_is_extracted_first()
    {
        var result = await Build(_files.Request() with { Disc = _files.Write("game.rvz", "image") });
        Assert.Equal("nodtool", _tools.Calls[0].Name);
        Assert.Equal("TSTE01", result.Record.GameId);
        Assert.Contains(BuildStep.Extract, result.Seconds.Keys);
    }

    [Fact]
    public async Task A_damaged_image_says_so()
    {
        _tools.Instead = call => call.Name == "nodtool" ? new ToolResult(1, ["Failed: reading", "Caused by: hash mismatch"]) : null;
        var error = await Fails(BuildError.GameUnusable, _files.Request() with { Disc = _files.Write("game.rvz", "image") });
        Assert.Equal(NodToolFailure.DamagedImageMessage, error.Message);
    }

    [Fact]
    public async Task A_full_disk_during_extraction_is_not_a_bad_game()
    {
        var text = OperatingSystem.IsWindows() ? "(os error 112)" : "(os error 28)";
        _tools.Instead = call => call.Name == "nodtool" ? new ToolResult(1, [$"Caused by: full {text}"]) : null;
        await Fails(BuildError.NoSpace, _files.Request() with { Disc = _files.Write("game.rvz", "image") });
    }

    [Fact]
    public async Task A_file_without_a_game_is_refused()
    {
        File.Delete(Path.Combine(_files.Disc, "sys", "main.dol"));
        await Fails(BuildError.GameUnusable);
    }

    [Fact]
    public async Task The_translators_reason_is_shown()
    {
        _tools.Instead = call => call.Arguments[0] == "new-game" ? new ToolResult(1, ["new-game failed: no entry point."]) : null;
        Assert.Equal("This game can't be used: no entry point.", (await Fails(BuildError.GameUnusable)).Message);
    }

    [Fact]
    public async Task Small_machines_use_bounded_ir_on_the_first_attempt()
    {
        var host = _tools.Host with { MemoryBudget = 8L << 30 };
        await GameBuilder.BuildAsync(_files.Request(), host, null, default);
        Assert.Contains("--bounded-ir", _tools.Call("translate").Arguments);
    }

    [Fact]
    public async Task A_bounded_translation_is_not_retried_on_another_memory_error()
    {
        var host = _tools.Host with { MemoryBudget = 12L << 30 };
        _tools.Instead = call => call.Arguments[0] == "translate" ? new ToolResult(14, []) : null;
        var failure = await Assert.ThrowsAsync<BuildException>(() => GameBuilder.BuildAsync(_files.Request(), host, null, default));
        Assert.Contains("memory", failure.Message);
        Assert.Equal(BuildError.OutOfMemory, failure.Error);
        Assert.Contains("--bounded-ir", _tools.Call("translate").Arguments);
    }

    [Fact]
    public async Task A_smaller_retry_keeps_its_own_translation_error()
    {
        _tools.Instead = call => call.Arguments[0] != "translate" ? null :
            call.Arguments.Contains("--bounded-ir") ? new ToolResult(1, ["unsupported expression"]) : new ToolResult(14, []);
        Assert.Contains("unsupported expression", (await Fails(BuildError.BuildFailed)).Message);
    }

    [Fact]
    public async Task A_translation_without_enough_memory_gets_a_smaller_second_try()
    {
        _tools.Instead = call => call.Arguments[0] == "translate" && !call.Arguments.Contains("--bounded-ir") ? new ToolResult(14, []) : null;
        await Build();
        Assert.Equal(2, _tools.Calls.Count(call => call.Arguments[0] == "translate"));
    }

    [Fact]
    public async Task A_translator_the_system_stopped_gets_a_smaller_second_try()
    {
        var work = Path.Combine(_files.Root, "work");
        var leftover = Path.Combine(work, "generated", "half.cpp");
        _tools.Instead = call =>
        {
            if (call.Arguments[0] != "translate") return null;
            if (call.Arguments.Contains("--bounded-ir"))
            {
                Assert.False(File.Exists(leftover));
                return null;
            }
            _files.Write(leftover, "half");
            return new ToolResult(-1, [], OutOfMemory: true);
        };
        await Build(_files.Request() with { Work = work });
        Assert.Equal(2, _tools.Translated.Count());
    }

    [Fact]
    public async Task A_small_machine_the_system_stopped_is_not_tried_again()
    {
        _tools.Instead = call => call.Arguments[0] == "translate" ? new ToolResult(-1, [], OutOfMemory: true) : null;
        var failure = await Assert.ThrowsAsync<BuildException>(() =>
            GameBuilder.BuildAsync(_files.Request(), _tools.Host with { MemoryBudget = 8L << 30 }, null, default));
        Assert.Contains("memory", failure.Message);
        Assert.Equal(BuildError.OutOfMemory, failure.Error);
        Assert.Single(_tools.Translated);
    }

    [Theory]
    [InlineData("fastgen")]
    [InlineData("ld.lld")]
    public async Task Other_tools_without_memory_say_so(string tool)
    {
        _tools.Instead = call => call.Name == tool ? new ToolResult(-1, [], OutOfMemory: true) : null;
        Assert.Contains("memory", (await Fails(BuildError.OutOfMemory)).Message);
    }

    [Fact]
    public async Task A_game_that_never_fits_in_memory_says_so()
    {
        _tools.Instead = call => call.Arguments[0] == "translate" ? new ToolResult(14, []) : null;
        var failure = await Fails(BuildError.OutOfMemory);
        Assert.Equal(("out-of-memory", 5), (failure.Code, failure.ExitCode));
        Assert.Contains("memory", failure.Message);
    }

    [Theory]
    [InlineData("fastgen", BuildStep.Compile)]
    [InlineData("ld.lld", BuildStep.Link)]
    public async Task A_failed_tool_names_its_step_and_keeps_the_log(string tool, BuildStep step)
    {
        _tools.Instead = call => call.Name == tool ? new ToolResult(2, ["first", "the real problem"]) : null;
        var error = await Fails(BuildError.BuildFailed);
        Assert.Equal(step, error.Step);
        Assert.Contains("the real problem", error.Message);
        Assert.Equal(_files.Output + ".log", error.LogPath);
        Assert.Contains("the real problem", File.ReadAllText(error.LogPath!));
    }

    [Fact]
    public async Task A_removed_program_is_not_a_finished_build()
    {
        _tools.Instead = call => call.Name == "ld.lld" ? new ToolResult(0, []) : null;
        await Fails(BuildError.FilesBlocked);
    }

    [Fact]
    public async Task A_game_that_changes_during_the_build_is_not_finished()
    {
        _tools.Instead = call =>
        {
            if (call.Name == "fastgen") _files.Write("disc/files/rel/module.rel", "MODULE");
            return null;
        };
        await Fails(BuildError.GameChanged);
    }

    [Fact]
    public async Task An_older_build_is_never_touched()
    {
        var save = _files.Write("games/new/UserData/save.bin", "save");
        var error = await Assert.ThrowsAsync<BuildException>(() => Build());
        Assert.Equal(BuildError.Usage, error.Error);
        Assert.Equal("save", File.ReadAllText(save));
    }

    [Fact]
    public async Task Folders_that_would_destroy_something_are_refused()
    {
        await Fails(BuildError.Usage, _files.Request() with { Work = Path.Combine(_files.Output, "work") });
        await Fails(BuildError.Usage, _files.Request() with { Work = Path.Combine(_files.Disc, "work") });
        await Fails(BuildError.Usage, _files.Request() with { Work = Path.Combine(_files.Sdk, "work") });
        await Fails(BuildError.Usage, _files.Request() with { Log = Path.Combine(_files.Output, "build.log") });
        await Fails(BuildError.Usage, _files.Request() with { Work = Path.Combine(_files.Pack, "work"), Mod = _files.WritePack() });
    }

    [Fact]
    public async Task A_library_can_be_next_to_the_folder_of_a_mod()
    {
        // a root folder and two files
        _files.Write("disc/sys/fst.bin",
        [
            1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 3, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 4, 0, 0, 0, 7, 0, 0, 0, 0, 0, 0, 0, 4, .. "\0a.txt\0b.txt\0"u8
        ]);
        _files.Write("sd/MyPack/a.txt", "changed");
        _files.Write("sd/Shared/b.txt", "changed too");
        _files.Write("sd/MyPack/xml/pack.xml", """
            <wiidisc version="1"><options><section name="Main"><option name="Mod" default="1"><choice name="On"><patch id="p"/></choice></option></section></options>
            <patch id="p"><file disc="/a.txt" external="/MyPack/a.txt"/><file disc="/b.txt" external="/Shared/b.txt"/></patch></wiidisc>
            """);
        var pack = PackResolver.Resolve(new PackRequest(_files.Disc, Path.Combine(_files.Pack, "MyPack"), [], null, null, null));
        Assert.Equal(_files.Pack, pack.Root);
        Assert.Equal(["a.txt", "b.txt"], pack.DiscFiles.Select(file => file.Path));
        var description = Path.Combine(_files.Root, "pack.json");
        pack.Write(description);

        string Card(params string[] path) => Path.Combine([_files.Pack, .. path]);
        string[] Files() => Directory.EnumerateFileSystemEntries(_files.Pack, "*", SearchOption.AllDirectories).Order().ToArray();
        var request = _files.Request() with
        {
            Mod = description, Output = Card("Library", "games", "new"), Work = Card("Library", "work"), Log = Card("Library", "new.log")
        };
        var before = Files();
        // what the mod uses stays off limits, also outside its own folder
        foreach (var folder in new[] { "MyPack", "Shared" })
        {
            await Fails(BuildError.Usage, request with { Output = Card(folder, "new") });
            await Fails(BuildError.Usage, request with { Work = Card(folder, "work") });
            await Fails(BuildError.Usage, request with { Log = Card(folder, "new.log") });
        }
        Assert.Equal(before, Files());

        await Build(request);
        Assert.NotNull(BuildRecord.Read(request.Output));
        Assert.True(File.Exists(request.Log));
        Assert.Equal(before, Files().Where(path => !Disk.IsInside(Card("Library"), path)));
    }

    private string WriteNestedPack(string? subfolder, string[]? xml)
    {
        var path = _files.WritePack();
        var json = JsonNode.Parse(File.ReadAllText(path))!;
        json["subfolder"] = subfolder;
        json["xml"] = JsonSerializer.SerializeToNode(xml);
        File.WriteAllText(path, json.ToJsonString());
        return path;
    }

    [Theory]
    [InlineData("", "/pack.xml")]
    [InlineData(".", "./pack.xml")]
    [InlineData("..", "../pack.xml")]
    [InlineData("Mod/xml", "Mod/xml/pack.xml")]
    [InlineData("Mod\\xml", "Mod\\xml/pack.xml")]
    [InlineData("C:", "C:/pack.xml")]
    [InlineData("Elsewhere", "Mod/xml/pack.xml")]
    [InlineData("Elsewhere", null)]
    public async Task A_mod_cannot_hide_its_real_folder(string subfolder, string? xml)
    {
        var work = Path.Combine(_files.Pack, "work");
        await Fails(BuildError.ModUnusable, _files.Request() with { Work = work, Mod = WriteNestedPack(subfolder, xml == null ? null : [xml]) });
        Assert.False(Directory.Exists(work));
    }

    [Fact]
    public async Task Files_outside_the_named_folder_of_a_mod_stay_protected() =>
        await Fails(BuildError.Usage, _files.Request() with
        {
            Work = Path.Combine(_files.Pack, "Mod", "work"), Mod = WriteNestedPack("Elsewhere", ["Elsewhere/xml/pack.xml"])
        });

    [Fact]
    public void A_mod_on_the_top_of_a_drive_does_not_take_all_of_it()
    {
        var drive = Path.GetPathRoot(_files.Root)!;
        var pack = ModPack.Read(WriteNestedPack("MyPack", ["MyPack/xml/pack.xml"])) with { Root = drive };
        Assert.Equal([Path.Combine(drive, "MyPack"), Path.Combine(drive, "Mod")], pack.FindLocations());
        // a file right at the top only protects itself
        pack = pack with { Files = [new ModFile("shared.bin", 1, new string('a', 64), false)] };
        Assert.Equal([Path.Combine(drive, "MyPack"), Path.Combine(drive, "shared.bin")], pack.FindLocations());
    }

    [Theory]
    [InlineData("image")]
    [InlineData("pack")]
    [InlineData("payload")]
    [InlineData("project")]
    public async Task A_log_never_replaces_an_input(string input)
    {
        var request = _files.Request() with { Mod = _files.WritePack(), Payload = _files.Write("payload.bin", "payload") };
        request = input == "image" ? request with { Disc = _files.Write("game.rvz", "image") }
            : input == "project" ? request with { Project = _files.WriteProject() } : request;
        var path = input switch { "image" => request.Disc, "pack" => request.Mod!, "payload" => request.Payload!, _ => request.Project! };
        var before = File.ReadAllBytes(path);

        await Fails(BuildError.Usage, request with { Log = path });

        Assert.Equal(before, File.ReadAllBytes(path));
        Assert.Empty(_tools.Calls);
    }

    [Fact]
    public async Task A_log_stays_out_of_the_folders_a_build_reads()
    {
        var request = _files.Request() with { Mod = _files.WritePack() };
        foreach (var folder in new[] { _files.Disc, _files.Sdk, _files.Pack })
        {
            var log = Path.Combine(folder, "new.log");
            await Fails(BuildError.Usage, request with { Log = log });
            Assert.False(File.Exists(log));
        }
    }

    [Fact]
    public async Task Only_an_older_log_is_replaced()
    {
        var log = Path.Combine(_files.Root, "my.log");
        _tools.Instead = call => call.Name == "fastgen" ? new ToolResult(1, ["an old problem"]) : null;
        await Fails(BuildError.BuildFailed, _files.Request() with { Log = log });
        Assert.Contains("an old problem", File.ReadAllText(log));

        _tools.Instead = null;
        await Build(_files.Request() with { Log = log });
        Assert.DoesNotContain("an old problem", File.ReadAllText(log));
        // launchers can make an empty one first
        File.WriteAllText(log, "");
        await Build(_files.Request() with { Log = log, Output = Path.Combine(_files.Root, "games", "second") });
    }

    [Fact]
    public async Task Another_program_of_the_game_is_built_like_the_main_one()
    {
        _files.WriteProgram("player");
        _tools.Programs.Add("player");
        // only the second program has code that was never tested
        _tools.Instead = call =>
        {
            if (call.Arguments[0] == "translate") _tools.Kinds = _tools.Translated.Last() == "local" ? TestFiles.Kind : TestFiles.OtherKind;
            return null;
        };
        var result = await Build(_files.Request() with { Mod = _files.WritePack(), Payload = _files.Write("payload.bin", "payload") });

        Assert.Equal(["local-player", "local"], _tools.Translated);
        var translations = _tools.Calls.Where(call => call.Arguments[0] == "translate").ToArray();
        // both are checked against the mod, but only the main one gets its module
        Assert.All(translations, call => Assert.Equal("pack.json", Path.GetFileName(FakeTools.Option(call, "--mod"))));
        Assert.Equal(["player", null], translations.Select(call => FakeTools.Option(call, "--program")));
        Assert.Equal([null, "payload.bin"], translations.Select(call => Path.GetFileName(FakeTools.Option(call, "--payload"))));
        Assert.Equal(["base", "mod"], _tools.Calls.Where(call => call.Name == "fastgen").Select(call => FakeTools.Option(call, "--profile")));
        Assert.All(_tools.Objects, objects => Assert.True(objects.Mod && objects.Pack != null));

        var program = Assert.Single(BuildRecord.Read(_files.Output)!.Programs);
        Assert.Equal(("player", TestFiles.Sha256("second program"u8.ToArray())), (program.Name, program.Dol));
        Assert.Equal(TestFiles.Sha256("game: player\n"u8.ToArray()), program.Modules);
        Assert.Equal(program.ExeSha256, TestFiles.Sha256(File.ReadAllBytes(Path.Combine(_files.Output, program.Executable))));
        Assert.Contains(program.Executable, result.Record.Files.Keys);
        Assert.StartsWith("RetroRewind", result.Executable);
        Assert.Equal([TestFiles.OtherKind], result.Record.UnprovenKinds);
    }

    [Fact]
    public async Task A_program_the_mod_replaced_is_still_known_by_the_one_on_the_disc()
    {
        _files.WriteProgram("player");
        _files.WriteSdkForProgram("player data");
        _tools.Programs.Add("player");
        _tools.HasProgramVersion = true;
        _tools.ChangedProgram = "the mod's program"u8.ToArray();
        await Build(_files.Request() with { Mod = _files.WritePack(changedCode: ["player.dol"]) });

        var program = Assert.Single(BuildRecord.Read(_files.Output)!.Programs);
        Assert.Equal(TestFiles.Sha256(_tools.ChangedProgram), program.Dol);
        Assert.Equal(TestFiles.Sha256(FakeTools.Program), program.DiscDol);
        Assert.Equal((FakeTools.ProgramVersion, "player data"), (program.VersionFolder, program.Data));
        // a launcher finds the same files again with it
        Assert.Equal(program.Data, Sdk.Open(_files.Sdk).Game("TSTE01")!.Versions.Values.Single(version => version.Dol == program.DiscDol).Data);
    }

    [Theory]
    [InlineData(true)]
    [InlineData(false)]
    public async Task Sdk_files_that_do_not_fit_a_program_are_remembered_but_change_nothing(bool fits)
    {
        _files.WriteProgram("player");
        _tools.Programs.Add("player");
        _tools.HasProgramVersion = fits;
        async Task<BuildRecord> WithData(string data)
        {
            _files.WriteSdkForProgram(data);
            return (await Build(_files.Request() with { Output = Path.Combine(_files.Root, "games", data) })).Record;
        }
        var (first, second) = (await WithData("first"), await WithData("second"));

        var program = Assert.Single(second.Programs);
        Assert.Equal((fits ? FakeTools.ProgramVersion : null, "second"), (program.VersionFolder, program.Data));
        // other files can fit the next time, so there is something to build. it is still the same game for a room.
        Assert.NotEqual(first.Fingerprint, second.Fingerprint);
        Assert.Equal(!fits, first.Identity == second.Identity);
    }

    [Fact]
    public async Task A_project_never_uses_the_sdk_files_of_another_program()
    {
        _files.WriteProgram("player", project: true);
        _files.WriteSdkForProgram("player data");
        var program = Assert.Single((await Build(_files.Request() with { Project = _files.WriteProject() })).Record.Programs);
        Assert.Null(program.DiscDol);
        Assert.Null(program.VersionFolder);
        Assert.Null(program.Data);
    }

    [Theory]
    [InlineData("translate")]
    [InlineData("fastgen")]
    [InlineData("ld.lld")]
    public async Task A_game_is_not_finished_without_its_other_program(string tool)
    {
        _files.WriteProgram("player");
        _tools.Programs.Add("player");
        _tools.Instead = call => call.Name == tool || call.Arguments[0] == tool ? new ToolResult(1, ["the real problem"]) : null;
        var error = await Fails(BuildError.BuildFailed);
        Assert.Contains("player", error.Message);
        Assert.Contains("the real problem", error.Message);
        Assert.Equal(["local-player"], _tools.Translated);
    }

    [Fact]
    public async Task Another_program_without_a_mod_has_no_mod_options()
    {
        _tools.Programs.Add("player");
        await Build();
        Assert.All(_tools.Calls, call => Assert.Null(FakeTools.Option(call, "--mod") ?? FakeTools.Option(call, "--program")));
        Assert.All(_tools.Objects, objects => Assert.False(objects.Mod));
    }

    [Fact]
    public async Task A_mod_that_does_not_fit_another_program_is_refused()
    {
        _files.WriteProgram("player");
        _tools.Programs.Add("player");
        _tools.Instead = call => FakeTools.Option(call, "--program") == "player" ? new ToolResult(2, ["It changes a function."]) : null;
        var error = await Fails(BuildError.ModUnusable, _files.Request() with { Mod = _files.WritePack(changedCode: ["player.dol"]) });
        Assert.Contains("player", error.Message);
        Assert.Contains("It changes a function.", error.Message);
        Assert.Equal(["local-player"], _tools.Translated);
    }

    [Theory]
    [InlineData("movie/player.dol", "movie/player.dol")]
    [InlineData("movie/player.dol", "Movie/PLAYER.DOL")]
    [InlineData("movie/player.dol", "movie/rel/part.rel")]
    public async Task A_program_the_mod_changes_is_never_skipped(string program, string changed)
    {
        _files.Write($"disc/files/{program}", "broken");
        _tools.Skipped.Add($"{program}: no entry point");
        var error = await Fails(BuildError.ModUnusable, _files.Request() with { Mod = _files.WritePack(changedCode: [changed]) });
        Assert.Contains($"{program}: no entry point", error.Message);
        Assert.Contains("Test Mod", error.Message);
        Assert.Empty(_tools.Translated);
    }

    [Fact]
    public async Task A_program_the_mod_adds_is_never_skipped()
    {
        _tools.Programs.Add("my player");
        await Fails(BuildError.ModUnusable, _files.Request() with { Mod = _files.WritePack(changedCode: ["my player.dol"]) });
        Assert.Empty(_tools.Translated);
    }

    [Fact]
    public async Task A_skipped_program_the_mod_leaves_alone_is_only_reported()
    {
        _files.Write("disc/files/movie/player.dol", "broken");
        _tools.Skipped.Add("movie/player.dol: no entry point");
        var record = (await Build(_files.Request() with { Mod = _files.WritePack(changedCode: ["sys/main.dol", "rel/module.rel"]) })).Record;
        Assert.Equal(["movie/player.dol: no entry point"], record.SkippedPrograms);
    }

    [Fact]
    public async Task A_changed_program_nothing_starts_is_reported()
    {
        _files.WriteProgram("leftover");
        var record = (await Build(_files.Request() with { Mod = _files.WritePack(changedCode: ["leftover.dol"]) })).Record;
        Assert.StartsWith("leftover.dol: ", Assert.Single(record.SkippedPrograms));
    }

    [Fact]
    public async Task A_project_needs_the_programs_the_mod_changes()
    {
        _files.WriteProgram("player");
        var request = _files.Request() with { Project = _files.WriteProject(), Mod = _files.WritePack(changedCode: ["player.dol"]) };
        Assert.Contains("player.dol", (await Fails(BuildError.ModUnusable, request)).Message);

        _files.WriteProgram("player", project: true);
        Assert.Equal("player", Assert.Single((await Build(request)).Record.Programs).Name);
        Assert.Equal("player", FakeTools.Option(_tools.Calls.First(call => call.Arguments[0] == "translate"), "--program"));
    }

    [Fact]
    public async Task Players_in_a_room_need_the_same_other_programs()
    {
        var alone = (await Build()).Record;
        _tools.Programs.Add("player");
        var both = (await Build(_files.Request() with { Output = Path.Combine(_files.Root, "games", "both") })).Record;
        Assert.NotEqual(alone.Identity, both.Identity);
    }

    [Fact]
    public async Task A_program_that_cannot_be_started_is_reported()
    {
        _tools.Programs.AddRange(["my player", "wiicompiled"]);
        _tools.Skipped.Add("broken.dol: no entry point");
        var record = (await Build()).Record;
        Assert.Empty(record.Programs);
        Assert.Equal(["broken.dol", "my player", "wiicompiled"], record.SkippedPrograms.Select(reason => reason.Split(':')[0]));
        Assert.Equal(["local"], _tools.Translated);
    }

    [Fact]
    public async Task A_project_brings_the_ones_of_the_other_programs()
    {
        _files.WriteProgram("player", project: true);
        var request = _files.Request() with { Project = _files.WriteProject() };
        var first = (await Build(request with { Output = Path.Combine(_files.Root, "games", "first") })).Record;
        Assert.Equal("player", Assert.Single(first.Programs).Name);
        Assert.Equal(["local-player", "local"], _tools.Translated);

        _files.Write("project-player/MAP.txt", "other map");
        var second = (await Build(request with { Output = Path.Combine(_files.Root, "games", "second") })).Record;
        Assert.Equal(first.Project, second.Project);
        Assert.NotEqual(first.Fingerprint, second.Fingerprint);
        Assert.NotEqual(first.Identity, second.Identity);

        _files.WriteProgram("player", "another version");
        await Fails(BuildError.GameUnusable, request);
    }

    [Fact]
    public async Task A_kept_work_folder_has_every_program()
    {
        _files.WriteProgram("player");
        _tools.Programs.Add("player");
        var work = Path.Combine(_files.Root, "work");
        await Build(_files.Request() with { Work = work, KeepWork = true });
        Assert.True(File.Exists(Path.Combine(work, "programs", "player", "objects", "code", "shard_0.o")));
        Assert.True(File.Exists(Path.Combine(work, "programs", "player", "generated", "disabled_natives.txt")));
        Assert.True(File.Exists(Path.Combine(work, "objects", "code", "shard_0.o")));
    }

    [Fact]
    public async Task Missing_and_changed_files_of_a_build_are_found()
    {
        _files.WriteProgram("player");
        _tools.Programs.Add("player");
        var record = (await Build(_files.Request() with { Mod = _files.WritePack() })).Record;
        Assert.Null(record.FindDamage(_files.Output));
        // the launcher's own business
        _files.Write("games/new/inputs/pack.json", "newer");
        _files.Write("games/new/config/Config.toml", "settings");
        Assert.Null(record.FindDamage(_files.Output));

        foreach (var name in new[] { "dsp_coef.bin", "level.dll", record.Programs[0].Executable, record.Executable })
        {
            var path = Path.Combine(_files.Output, name);
            var content = File.ReadAllBytes(path);
            File.Delete(path);
            Assert.Equal(name, record.FindDamage(_files.Output));
            File.WriteAllText(path, "changed");
            Assert.Equal(name, record.FindDamage(_files.Output));
            File.WriteAllBytes(path, content);
        }
    }

    [Fact]
    public async Task Cancelling_cleans_up()
    {
        using var cancel = new CancellationTokenSource();
        _tools.Instead = call =>
        {
            if (call.Name == "fastgen") cancel.Cancel();
            return call.Name == "fastgen" ? new ToolResult(1, ["stopped"]) : null;
        };
        await Assert.ThrowsAnyAsync<OperationCanceledException>(() => Build(ct: cancel.Token));
        Assert.False(Directory.Exists(_files.Output));
        Assert.Empty(Leftovers());
    }

    [Fact]
    public async Task Progress_only_goes_forward()
    {
        var reports = new Reports();
        _tools.Programs.AddRange(["one", "two"]);
        await Build(_files.Request() with { Disc = _files.Write("game.rvz", "image") }, reports);
        Assert.Equal(reports.Values.Select(report => report.Fraction).Order(), reports.Values.Select(report => report.Fraction));
        Assert.Equal(1, reports.Values[^1].Fraction);
    }

    private sealed class Reports : IProgress<BuildProgress>
    {
        public List<BuildProgress> Values { get; } = [];
        public void Report(BuildProgress value) => Values.Add(value);
    }

    [Fact]
    public async Task The_fingerprint_matches_the_build_until_an_input_changes()
    {
        var mod = _files.WritePack();
        var request = _files.Request() with { Mod = mod };
        async Task<string> Fingerprint(BuildInputs inputs) => (await GameBuilder.FingerprintAsync(inputs, _tools.Host, default)).Value;

        var built = (await Build(request)).Record.Fingerprint;
        Assert.Equal(built, await Fingerprint(request));
        Assert.NotEqual(built, await Fingerprint(request with { Cpu = X86CpuProfile.V2 }));
        Assert.NotEqual(built, await Fingerprint(request with { Mod = null }));
        Assert.NotEqual(built, await Fingerprint(request with { Project = _files.WriteProject() }));
        Assert.NotEqual(built, await Fingerprint(request with { Payload = _files.Write("payload.bin", "payload") }));

        // junk of the system doesn't count, modules do
        _files.Write("disc/files/Thumbs.db", "junk");
        Assert.Equal(built, await Fingerprint(request));
        _files.Write("disc/files/rel/module.rel", "MODULE");
        Assert.NotEqual(built, await Fingerprint(request));
        _files.Write("disc/files/rel/module.rel", "module");

        _files.WriteSdk(info => { info["shared"] = new Dictionary<string, string> { ["runtime"] = "r2", ["compile"] = "c1" }; return info; });
        Assert.NotEqual(built, await Fingerprint(request));
    }

    public static TheoryData<string, byte[], byte[]> HiddenCode()
    {
        static byte[] Module(byte variant) => [0, 0, 0, 1, .. new byte[8], 0, 0, 0, 2, 0, 0, 0, 0x48, .. new byte[8], 0, 0, 0, 2, .. new byte[0x200], variant];
        return new()
        {
            { "data/scripts.cpk", TestFiles.Archive("script.rso", [1, 2]), TestFiles.Archive("script.rso", [1, 3]) },
            { "rels.arc", [1, 2], [1, 3] },
            { "rels.arc.lz", [1, 2], [1, 3] },
            { "data/code.bin", Module(1), Module(2) },
            { "data/code.rel.szs", [1, 2], [1, 3] },
            { "player.dol", [1, 2], [1, 3] }
        };
    }

    // the sizes stay the same, so only the contents can tell
    [Theory]
    [MemberData(nameof(HiddenCode))]
    public async Task Code_inside_other_files_counts(string name, byte[] before, byte[] after)
    {
        Assert.Equal(before.Length, after.Length);
        _files.Write($"disc/files/{name}", before);
        async Task<string> Fingerprint() => (await GameBuilder.FingerprintAsync(_files.Request(), _tools.Host, default)).Value;
        var first = await Fingerprint();
        _files.Write($"disc/files/{name}", after);
        Assert.NotEqual(first, await Fingerprint());

        _files.Write($"disc/files/{name}", before);
        _tools.Instead = call =>
        {
            if (call.Name == "fastgen") _files.Write($"disc/files/{name}", after);
            return null;
        };
        await Fails(BuildError.GameChanged);
    }

    [Fact]
    public async Task Ordinary_data_of_the_same_size_does_not_count()
    {
        async Task<string> Fingerprint(byte variant)
        {
            _files.Write("disc/files/data/course.bin", [9, 9, variant]);
            _files.Write("disc/files/data/music.cpk", TestFiles.Archive("song.adx", [1, variant]));
            return (await GameBuilder.FingerprintAsync(_files.Request(), _tools.Host, default)).Value;
        }
        Assert.Equal(await Fingerprint(1), await Fingerprint(2));
    }

    [Fact]
    public async Task A_replaced_image_of_a_linked_game_counts()
    {
        var image = _files.Write("game.iso", "image");
        _files.Write("disc/archives.json", "[]");
        _files.Write("disc/disc-image.path", image);
        async Task<string> Fingerprint() => (await GameBuilder.FingerprintAsync(_files.Request(), _tools.Host, default)).Value;
        var before = await Fingerprint();
        Assert.Equal(before, await Fingerprint());
        File.SetLastWriteTimeUtc(image, File.GetLastWriteTimeUtc(image).AddMinutes(1));
        Assert.NotEqual(before, await Fingerprint());
    }

    [Fact]
    public async Task New_sdk_files_for_another_program_count()
    {
        _files.WriteProgram("player");
        var request = _files.Request();
        _files.WriteSdkForProgram("old");
        var before = (await GameBuilder.FingerprintAsync(request, _tools.Host, default)).Value;
        _files.WriteSdkForProgram("new");
        Assert.NotEqual(before, (await GameBuilder.FingerprintAsync(request, _tools.Host, default)).Value);
    }

    [Fact]
    public async Task Players_with_other_processors_can_share_a_room()
    {
        var v3 = (await Build()).Record;
        var v2 = (await Build(_files.Request() with { Output = Path.Combine(_files.Root, "games", "v2"), Cpu = X86CpuProfile.V2 })).Record;
        Assert.Equal(v3.Identity, v2.Identity);
        Assert.NotEqual(v3.Fingerprint, v2.Fingerprint);
        var mod = (await Build(_files.Request() with { Output = Path.Combine(_files.Root, "games", "mod"), Mod = _files.WritePack() })).Record;
        Assert.NotEqual(v3.Identity, mod.Identity);
    }
}
