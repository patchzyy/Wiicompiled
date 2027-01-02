using System.Diagnostics;
using System.Text.Json.Nodes;
using WiiCompiled.Builder;
using WiiCompiled.Setup.Common;
using WiiCompiled.Setup.Linux;
using Xunit;

namespace WiiCompiled.Setup.Products.Tests;

/// <summary>whole installations of the linux setup, with a made-up sdk and a game that is already extracted.</summary>
public sealed class LinuxSetupTests : IDisposable
{
    private readonly string _root = Directory.CreateTempSubdirectory("wiicompiled-linux-").FullName;
    private readonly FakeSdk _sdk = new();
    private readonly RecordingReporter _reporter = new();

    private string SdkFolder => Path.Combine(_root, "sdk");
    private string Sd => Path.Combine(_root, "sd");
    private string Pack => Path.Combine(Sd, "RetroRewind6");

    // the setup of the appimage, started once more for every command
    private Installation Setup => new(Path.Combine(_root, "share", "WiiCompiled"), SdkFolder, _sdk.Tools);

    public LinuxSetupTests()
    {
        FakeSdk.WriteSdk(SdkFolder);
        FakeSdk.WriteRetroRewind(Sd);
        FakeSdk.WriteGame(Setup.GameData);
        File.Copy(Path.Combine(Setup.GameData, "sys", "main.dol"), Path.Combine(Setup.Assets, "main.dol"));
        File.Copy(Path.Combine(Setup.GameData, "files", "rel", "StaticR.rel"), Path.Combine(Setup.Assets, "StaticR.rel"));
    }

    public void Dispose() => Directory.Delete(_root, recursive: true);

    private ProjectManifest Release => new()
    {
        GameId = FakeSdk.GameId, Region = "P", DolSha256 = FakeSdk.Hash(Path.Combine(Setup.Assets, "main.dol")),
        RelSha256 = FakeSdk.Hash(Path.Combine(Setup.Assets, "StaticR.rel"))
    };

    private Task InstallAsync(bool retro = true, string? folder = null, CancellationToken ct = default) =>
        new Installer(Setup, [Release], _reporter).InstallAsync(new InstallOptions(null, folder, retro ? Pack : null, false), ct);

    private Task<ProductsReport> CheckAsync(string? pack = null) => Setup.InspectAsync(pack, default);

    private Task RollBackAsync(string? pack = null) => Setup.RollBackAsync(pack, default);

    private static string Executable(ProductKind kind) => ProductInspector.ExecutableName(kind);

    private string Game(ProductKind kind) => File.ReadAllText(Path.Combine(Setup.DefaultFolder(kind), Executable(kind)));

    private void WriteOldInstall()
    {
        var state = new InstallState { Workspace = Setup.Workspace };
        foreach (var kind in new[] { ProductKind.Base, ProductKind.RetroRewind })
        {
            FakeSdk.Write(Path.Combine(Setup.DefaultFolder(kind), Executable(kind)), "old game".PadRight(70_000));
            FakeSdk.Write(Path.Combine(Setup.DefaultFolder(kind), "config", "mine.toml"), "mine");
            state.Products.Add(new ProductInstallRecord
            {
                Profile = Installation.Profile(kind), InstallDirectory = Setup.DefaultFolder(kind), ExecutableName = Executable(kind)
            });
        }
        JsonState.Write(Setup.StatePath, state);
        foreach (var name in new[] { ".bundle-version", "runtime/main.cpp", "generated/shard.cpp", "Launcher/local-build.sh" })
            FakeSdk.Write(Path.Combine(Setup.Workspace, name), "old");
        FakeSdk.Write(Path.Combine(Setup.Data, "retro-wfc-payload", "payload.bin"), "old");
        FakeSdk.Write(Setup.ConfigPath, "[video]\nscale = 3\n");
    }

    [Fact]
    public async Task InstallsBothAndThenHasNothingToDo()
    {
        Assert.Equal((false, 0), ((await CheckAsync()).RebuildRequired, (await CheckAsync()).ExitCode));
        await InstallAsync();
        var report = await CheckAsync(Pack);
        Assert.Equal((ProductStatus.Current, ProductStatus.Current, 0), (report.Base.Status, report.RetroRewind.Status, report.ExitCode));
        Assert.Equal(ProductStatus.Current, (await CheckAsync()).RetroRewind.Status);

        var state = Setup.ReadState();
        Assert.Equal((1, Setup.Workspace), (state.SchemaVersion, state.Workspace));
        Assert.Equal(["base", "retro-rewind"], state.Products.Select(product => product.Profile));
        Assert.All(state.Products, product => Assert.True(File.Exists(Path.Combine(product.InstallDirectory, product.ExecutableName))));
        var local = JsonState.TryRead<LocalBuild>(Path.Combine(Setup.DefaultFolder(ProductKind.RetroRewind), "local-build.json"));
        Assert.Equal((1, "retro-rewind", FakeSdk.Hash(Path.Combine(Pack, "Binaries", "Code.pul"))),
            (local!.SchemaVersion, local.Profile, local.CodePulSha256));
        Assert.Equal(Pack, RuntimeConfiguration.GetRetroRewindRoot(Setup.ConfigPath));
        Assert.Equal(Setup.GameData, RuntimeConfiguration.GetResolvedPath(Setup.ConfigPath, "dvd_root"));
        Assert.Contains(Setup.Icons, File.ReadAllText(Path.Combine(Setup.Applications, "wiicompiled-retro-rewind.desktop")));
        Assert.False(Directory.Exists(Setup.Scratch));

        var builds = _sdk.Builds.Count;
        await InstallAsync();
        Assert.Equal(builds, _sdk.Builds.Count);
        Assert.Equal(state.Products.Select(product => product.BuiltUtc), Setup.ReadState().Products.Select(product => product.BuiltUtc));
    }

    [Fact]
    public async Task AnOldInstallIsMadeAgainAndKeepsItsSettings()
    {
        WriteOldInstall();
        var old = await CheckAsync(Pack);
        Assert.Equal((ProductStatus.ToolkitChanged, ProductStatus.ToolkitChanged, 2), (old.Base.Status, old.RetroRewind.Status, old.ExitCode));

        await InstallAsync();
        Assert.Equal(0, (await CheckAsync(Pack)).ExitCode);
        foreach (var kind in new[] { ProductKind.Base, ProductKind.RetroRewind })
            Assert.Equal("mine", File.ReadAllText(Path.Combine(Setup.DefaultFolder(kind), "config", "mine.toml")));
        Assert.Contains("scale = 3", File.ReadAllText(Setup.ConfigPath));
        Assert.Equal(["Assets"], Directory.EnumerateFileSystemEntries(Setup.Workspace).Select(Path.GetFileName));
        Assert.False(Directory.Exists(Path.Combine(Setup.Data, "retro-wfc-payload")));
    }

    [Theory, InlineData(false), InlineData(true)]
    public async Task AFailedOrCancelledUpdateKeepsTheOldGames(bool cancelled)
    {
        WriteOldInstall();
        using var stop = new CancellationTokenSource();
        _sdk.OnBuild = request =>
        {
            if (request.Mod == null) return;
            if (!cancelled) throw new BuildException(BuildError.BuildFailed, "it broke");
            stop.Cancel();
        };
        var before = Installed();
        await Assert.ThrowsAnyAsync<Exception>(() => InstallAsync(ct: stop.Token));
        Assert.Equal(before, Installed());
        Assert.StartsWith("old game", Game(ProductKind.Base));
        Assert.StartsWith("old game", Game(ProductKind.RetroRewind));
        Assert.True(File.Exists(Path.Combine(Setup.Workspace, "runtime", "main.cpp")));
        Assert.False(Directory.Exists(Setup.Scratch));

        _sdk.OnBuild = null;
        await InstallAsync();
        Assert.Equal(0, (await CheckAsync(Pack)).ExitCode);
    }

    [Fact]
    public async Task ASourceCheckoutIsNotCleanedUp()
    {
        var source = FakeSdk.Write(Path.Combine(Setup.Workspace, "runtime", "main.cpp"), "mine");
        await InstallAsync(retro: false);
        Assert.True(File.Exists(source));
    }

    [Fact]
    public async Task NewTracksNeedNoBuildButNewCodeDoes()
    {
        await InstallAsync();
        var track = FakeSdk.Write(Path.Combine(Pack, "Tracks", "1.szs"), "track");
        Assert.Equal(0, (await CheckAsync(Pack)).ExitCode);
        Assert.Contains("Tracks/1.szs", File.ReadAllText(ProductInspector.InstalledPack(Setup.DefaultFolder(ProductKind.RetroRewind))));
        File.Delete(track);

        FakeSdk.WriteRetroRewind(Sd, codePul: "new code");
        Assert.Equal(ProductStatus.CodePulChanged, (await CheckAsync(Pack)).RetroRewind.Status);
        var builds = _sdk.Builds.Count;
        await InstallAsync();
        Assert.Equal(builds + 1, _sdk.Builds.Count);
        Assert.Equal(0, (await CheckAsync(Pack)).ExitCode);
    }

    [Fact]
    public async Task ABaseUpdateDoesNotForgetRetroRewind()
    {
        await InstallAsync();
        await InstallAsync(retro: false);
        Assert.Equal(2, Setup.ReadState().Products.Count);
        FakeSdk.WriteSdk(SdkFolder, "2");
        await Assert.ThrowsAsync<InvalidOperationException>(() => InstallAsync(retro: false));
        Assert.Equal(ProductStatus.ToolkitChanged, (await CheckAsync()).Base.Status);
    }

    [Fact]
    public async Task ADamagedSdkStopsBeforeAnythingIsBuilt()
    {
        File.WriteAllText(Path.Combine(SdkFolder, "tools", "helper.dll"), "changed");
        var error = await Assert.ThrowsAsync<ToolkitIntegrityException>(() => InstallAsync());
        Assert.Equal("toolkit-integrity", InstallFailureCodes.For(error));
        Assert.Empty(_sdk.Builds);
    }

    [Fact]
    public async Task ACustomFolderHasToBeFree()
    {
        var folder = Path.Combine(_root, "games", "mkwii");
        var mine = FakeSdk.Write(Path.Combine(folder, "notes.txt"), "mine");
        await Assert.ThrowsAsync<ArgumentException>(() => InstallAsync(folder: folder));
        await Assert.ThrowsAsync<ArgumentException>(() => InstallAsync(folder: Setup.DefaultFolder(ProductKind.Base)));
        await Assert.ThrowsAsync<ArgumentException>(() => InstallAsync(folder: Setup.Data));
        Assert.True(File.Exists(mine));
        Assert.Empty(_sdk.Builds);

        File.Delete(mine);
        await InstallAsync(folder: folder);
        Assert.Equal(0, (await CheckAsync(Pack)).ExitCode);
        Setup.Uninstall();
        Assert.False(Directory.Exists(folder));
        Assert.Equal(ProductStatus.Absent, (await CheckAsync()).Base.Status);
        Assert.False(File.Exists(Path.Combine(Setup.Applications, "wiicompiled-base.desktop")));
    }

    [Fact]
    public async Task ACheckDoesNotWaitForAnotherSetup()
    {
        await InstallAsync();
        using (DiscTool.OpenAssets(Setup.Assets)) await Assert.ThrowsAsync<InvalidOperationException>(() => CheckAsync(Pack));
        Assert.Equal(0, (await CheckAsync(Pack)).ExitCode);
    }

    [Fact]
    public async Task ThePreviousVersionCanBeUsedAgain()
    {
        await InstallAsync();
        await Assert.ThrowsAsync<InvalidOperationException>(() => RollBackAsync());
        var (first, state) = (Game(ProductKind.Base), File.ReadAllText(Setup.StatePath));
        FakeSdk.WriteSdk(SdkFolder, "2");
        await InstallAsync();
        var second = Game(ProductKind.Base);
        // nothing to do, so the previous version stays the previous one
        await InstallAsync();

        await RollBackAsync();
        Assert.Equal((first, state), (Game(ProductKind.Base), File.ReadAllText(Setup.StatePath)));
        // the sdk is still the new one, but the player chose these games
        for (var i = 0; i < 2; i++)
        {
            var report = await CheckAsync(Pack);
            Assert.Equal((0, true, true, false),
                (report.ExitCode, report.Base.Restored, report.RetroRewind.Restored, report.RetroRewind.UsesSavedCode));
        }
        await RollBackAsync();
        Assert.Equal(second, Game(ProductKind.Base));
        // the newest games are normal ones again
        var newest = await CheckAsync(Pack);
        Assert.Equal((0, false, false), (newest.ExitCode, newest.Base.Restored, newest.RetroRewind.Restored));

        Setup.Uninstall();
        Assert.Empty(Directory.EnumerateFileSystemEntries(Path.Combine(Setup.Data, "Install")));
        await Assert.ThrowsAsync<InvalidOperationException>(() => RollBackAsync());
    }

    [Fact]
    public async Task GoingBackAlsoTakesAwayWhatWasAdded()
    {
        await InstallAsync(retro: false);
        await InstallAsync();
        var shortcut = Path.Combine(Setup.Applications, "wiicompiled-retro-rewind.desktop");
        Assert.True(File.Exists(shortcut));
        await RollBackAsync();
        Assert.Equal(["base"], Setup.ReadState().Products.Select(product => product.Profile));
        Assert.False(File.Exists(shortcut));
        Assert.Equal((ProductStatus.Current, ProductStatus.Absent), ((await CheckAsync()).Base.Status, (await CheckAsync()).RetroRewind.Status));
        await RollBackAsync();
        Assert.True(File.Exists(shortcut));
        Assert.Equal(0, (await CheckAsync(Pack)).ExitCode);
    }

    [Fact]
    public async Task GoingBackAfterOnlyTheCodeChanged()
    {
        string Shortcut() => File.ReadAllText(Path.Combine(Setup.Applications, "wiicompiled-retro-rewind.desktop"));
        var track = FakeSdk.Write(Path.Combine(Pack, "Tracks", "1.szs"), "track");
        await InstallAsync();
        var first = Game(ProductKind.RetroRewind);
        FakeSdk.WriteRetroRewind(Sd, codePul: "new code");
        await InstallAsync();
        Assert.DoesNotContain(ProductState.SavedCodeVariable, Shortcut());

        // a refused attempt changes nothing
        File.WriteAllText(track, "new track");
        var before = Installed();
        var error = await Assert.ThrowsAsync<InvalidOperationException>(() => RollBackAsync());
        Assert.Contains("Tracks/1.szs", error.Message);
        Assert.Equal(before, Installed());
        File.WriteAllText(track, "track");

        var builds = _sdk.Builds.Count;
        await RollBackAsync();
        Assert.Equal(first, Game(ProductKind.RetroRewind));
        Assert.Contains($"Exec=env {ProductState.SavedCodeVariable}=1 {Setup.DefaultFolder(ProductKind.RetroRewind)}", Shortcut());
        for (var i = 0; i < 2; i++)
        {
            var report = await CheckAsync(i == 0 ? Pack : null);
            Assert.Equal((0, true), (report.ExitCode, report.RetroRewind.UsesSavedCode));
        }
        Assert.Equal("new code", File.ReadAllText(Path.Combine(Pack, "Binaries", "Code.pul")));
        Assert.Equal(builds, _sdk.Builds.Count);

        await InstallAsync();
        Assert.Equal(builds + 1, _sdk.Builds.Count);
        Assert.DoesNotContain(ProductState.SavedCodeVariable, Shortcut());
        Assert.False((await CheckAsync(Pack)).RetroRewind.Restored);
    }

    [Fact]
    public async Task GoingBackCanNameAnotherRetroRewindFolder()
    {
        await InstallAsync();
        FakeSdk.WriteRetroRewind(Sd, codePul: "new code");
        await InstallAsync();
        var moved = Path.Combine(_root, "moved");
        Directory.Move(Sd, moved);
        var before = Installed();
        await Assert.ThrowsAsync<InvalidOperationException>(() => RollBackAsync());
        Assert.Equal(before, Installed());
        await RollBackAsync(Path.Combine(moved, "RetroRewind6"));
        Assert.Equal(Path.Combine(moved, "RetroRewind6"), RuntimeConfiguration.GetRetroRewindRoot(Setup.ConfigPath));
        Assert.True((await CheckAsync()).RetroRewind.UsesSavedCode);
    }

    [Fact]
    public async Task AReleaseFromBeforeTheSdkNeedsItsCode()
    {
        WriteOldInstall();
        JsonState.Write(Path.Combine(Setup.DefaultFolder(ProductKind.RetroRewind), LocalBuild.FileName),
            new LocalBuild(1, "retro-rewind", FakeSdk.Hash(Path.Combine(Pack, "Binaries", "Code.pul"))));
        FakeSdk.WriteRetroRewind(Sd, codePul: "new code");
        await InstallAsync();
        var before = Installed();
        await Assert.ThrowsAsync<InvalidOperationException>(() => RollBackAsync());
        Assert.Equal(before, Installed());
        FakeSdk.WriteRetroRewind(Sd);
        await RollBackAsync();
        Assert.StartsWith("old game", Game(ProductKind.RetroRewind));
    }

    [Fact]
    public async Task ACheckUndoesAnInterruptedSetupWithoutItsState()
    {
        await InstallAsync();
        const string id = "0123456789abcdef0123456789abcdef";
        string Sibling(string kind) => Path.Combine(Setup.Data, $".install-state.json.{id}.{kind}");
        JsonState.Write(Path.Combine(Setup.Data, "install-transaction.json"), new
        {
            Id = id, Publishing = true, Entries = new[] { new { Live = Setup.StatePath, Existed = true, Replaced = true, Keep = true } }
        });
        File.Move(Setup.StatePath, Sibling("old"));
        File.WriteAllText(Sibling("new"), "{}");
        Assert.Equal((ProductStatus.Current, 0), ((await CheckAsync(Pack)).Base.Status, (await CheckAsync(Pack)).ExitCode));
        Assert.Empty(Directory.EnumerateFiles(Setup.Data, ".install-state*"));
    }

    [Fact]
    public async Task ACustomFolderIsRemembered()
    {
        var (main, retro) = (Path.Combine(_root, "games", "mkwii"), Path.Combine(_root, "games", "retro"));
        await InstallAsync(retro: false, folder: main);
        FakeSdk.Write(Path.Combine(main, "config", "mine.toml"), "mine");
        await InstallAsync(folder: retro);
        FakeSdk.WriteSdk(SdkFolder, "2");
        await InstallAsync();
        Assert.Equal([main, retro], Setup.ReadState().Products.Select(product => product.InstallDirectory));
        Assert.Equal("mine", File.ReadAllText(Path.Combine(main, "config", "mine.toml")));
        Assert.False(Directory.Exists(Path.Combine(Setup.Data, "Install")));
        Assert.Equal(0, (await CheckAsync(Pack)).ExitCode);
    }

    [Theory, InlineData(false), InlineData(true)]
    public async Task AGameCanMove(bool outdated)
    {
        await InstallAsync();
        var (old, folder) = (Setup.DefaultFolder(ProductKind.RetroRewind), Path.Combine(_root, "games", "retro"));
        FakeSdk.Write(Path.Combine(old, "config", "mine.toml"), "mine");
        var builds = _sdk.Builds.Count;
        if (outdated) FakeSdk.WriteRetroRewind(Sd, codePul: "new code");
        await InstallAsync(folder: folder);
        Assert.Equal(builds + (outdated ? 1 : 0), _sdk.Builds.Count);
        Assert.Equal("mine", File.ReadAllText(Path.Combine(folder, "config", "mine.toml")));
        Assert.True(File.Exists(Path.Combine(folder, "local-build.json")));
        Assert.False(Directory.Exists(old));
        Assert.Contains(folder, File.ReadAllText(Path.Combine(Setup.Applications, "wiicompiled-retro-rewind.desktop")));
        Assert.Equal(0, (await CheckAsync(Pack)).ExitCode);

        await RollBackAsync();
        Assert.False(Directory.Exists(folder));
        Assert.Equal(old, Setup.ReadState().Products[1].InstallDirectory);
        var report = await CheckAsync(Pack);
        Assert.Equal((0, true, outdated), (report.ExitCode, report.RetroRewind.Restored, report.RetroRewind.UsesSavedCode));
    }

    [Fact]
    public async Task AMissingRuntimeFileIsRepaired()
    {
        await InstallAsync();
        var first = Game(ProductKind.RetroRewind);
        FakeSdk.WriteSdk(SdkFolder, "2");
        await InstallAsync();
        File.Delete(Path.Combine(Setup.DefaultFolder(ProductKind.RetroRewind), FakeSdk.Asset));
        Assert.Equal((ProductStatus.Current, ProductStatus.Broken), ((await CheckAsync(Pack)).Base.Status, (await CheckAsync(Pack)).RetroRewind.Status));
        await InstallAsync();
        Assert.Equal(0, (await CheckAsync(Pack)).ExitCode);

        // the damaged build did not take the place of the previous version
        await RollBackAsync();
        Assert.Equal(first, Game(ProductKind.RetroRewind));
    }

    /// <summary>the ways a player or a full disk can break an installed Retro Rewind.</summary>
    private void BreakRetroRewind(string how)
    {
        var folder = Setup.DefaultFolder(ProductKind.RetroRewind);
        switch (how)
        {
            case "deleted": Directory.Delete(folder, recursive: true); break;
            case "executable": File.Delete(Path.Combine(folder, Executable(ProductKind.RetroRewind))); break;
            case "file": File.WriteAllText(Path.Combine(folder, FakeSdk.Asset), "damage"); break;
            case "saved code": File.Delete(Path.Combine(folder, "inputs", "files", "RetroRewind6", "Binaries", "Code.pul")); break;
            default: throw new ArgumentException(how);
        }
    }

    private string[] KeptGames() => Directory.EnumerateDirectories(Path.Combine(Setup.Data, "Install"), ".*")
        .Select(folder => Path.GetFileName(folder).Split('.')[1]).Order(StringComparer.Ordinal).ToArray();

    [Theory, InlineData("deleted"), InlineData("executable"), InlineData("file")]
    public async Task ARepairIsNothingToGoBackFrom(string how)
    {
        await InstallAsync();
        BreakRetroRewind(how);
        await InstallAsync();
        Assert.Equal(0, (await CheckAsync(Pack)).ExitCode);
        var before = Installed();
        var error = await Assert.ThrowsAsync<InvalidOperationException>(() => RollBackAsync());
        Assert.Contains("no previous version", error.Message);
        Assert.Equal(before, Installed());
        Assert.Empty(KeptGames());
    }

    [Theory, InlineData("deleted"), InlineData("executable"), InlineData("file")]
    public async Task ARepairKeepsThePreviousVersion(string how)
    {
        await InstallAsync();
        var first = (Game(ProductKind.Base), Game(ProductKind.RetroRewind));
        FakeSdk.WriteSdk(SdkFolder, "2");
        await InstallAsync();
        BreakRetroRewind(how);
        await InstallAsync();
        var repaired = (Game(ProductKind.Base), Game(ProductKind.RetroRewind));

        await RollBackAsync();
        Assert.Equal(first, (Game(ProductKind.Base), Game(ProductKind.RetroRewind)));
        Assert.Equal(0, (await CheckAsync(Pack)).ExitCode);
        await RollBackAsync();
        Assert.Equal(repaired, (Game(ProductKind.Base), Game(ProductKind.RetroRewind)));
        Assert.Equal(0, (await CheckAsync(Pack)).ExitCode);
    }

    [Theory]
    [InlineData("deleted", true), InlineData("executable", true), InlineData("file", true), InlineData("saved code", true)]
    [InlineData("deleted", false), InlineData("executable", false), InlineData("file", false), InlineData("saved code", false)]
    public async Task ABrokenGameIsNotKeptByAnUpdate(string how, bool hasPrevious)
    {
        await InstallAsync();
        if (hasPrevious)
        {
            FakeSdk.WriteSdk(SdkFolder, "2");
            await InstallAsync();
        }
        var (oldBase, oldRetro) = hasPrevious ? ("1", "2") : (Game(ProductKind.Base).TrimEnd('x'), "");
        BreakRetroRewind(how);
        FakeSdk.WriteSdk(SdkFolder, "3");
        await InstallAsync();
        var (newBase, newRetro) = (Game(ProductKind.Base), Game(ProductKind.RetroRewind));
        // without a whole version only the main game has an older one, and the new Retro Rewind stays
        Assert.Equal(hasPrevious ? "Base RetroRewind" : "Base", string.Join(' ', KeptGames()));

        await RollBackAsync();
        Assert.Equal(oldBase, Game(ProductKind.Base).TrimEnd('x'));
        Assert.Equal(hasPrevious ? oldRetro : newRetro.TrimEnd('x'), Game(ProductKind.RetroRewind).TrimEnd('x'));
        Assert.Equal(2, Setup.ReadState().Products.Count);
        Assert.Equal(0, (await CheckAsync(Pack)).ExitCode);
        await RollBackAsync();
        Assert.Equal((newBase, newRetro), (Game(ProductKind.Base), Game(ProductKind.RetroRewind)));
        Assert.Equal(0, (await CheckAsync(Pack)).ExitCode);
    }

    [Fact]
    public async Task ABrokenPreviousVersionIsReplaced()
    {
        await InstallAsync();
        FakeSdk.WriteSdk(SdkFolder, "2");
        await InstallAsync();
        var second = Game(ProductKind.Base);
        var kept = Directory.EnumerateDirectories(Path.Combine(Setup.Data, "Install"), ".RetroRewind.*").Single();
        File.Delete(Path.Combine(kept, FakeSdk.Asset));
        BreakRetroRewind("deleted");
        FakeSdk.WriteSdk(SdkFolder, "3");
        await InstallAsync();
        var retro = Game(ProductKind.RetroRewind);
        await RollBackAsync();
        Assert.Equal((second, retro), (Game(ProductKind.Base), Game(ProductKind.RetroRewind)));
    }

    [Fact]
    public async Task AnAddedGameDoesNotHideABrokenOne()
    {
        await InstallAsync(retro: false);
        Directory.Delete(Setup.DefaultFolder(ProductKind.Base), recursive: true);
        await InstallAsync();
        var game = Game(ProductKind.Base);
        await RollBackAsync();
        Assert.Equal(game, Game(ProductKind.Base));
        Assert.False(Directory.Exists(Setup.DefaultFolder(ProductKind.RetroRewind)));
        Assert.Equal((ProductStatus.Current, ProductStatus.Absent), ((await CheckAsync()).Base.Status, (await CheckAsync()).RetroRewind.Status));
    }

    [Fact]
    public async Task ABrokenGameThatMovedCanNotGoBack()
    {
        await InstallAsync();
        BreakRetroRewind("deleted");
        FakeSdk.WriteSdk(SdkFolder, "2");
        await InstallAsync(folder: Path.Combine(_root, "games", "retro"));
        var before = Installed();
        // the older version has no Retro Rewind where it expects one
        var error = await Assert.ThrowsAsync<InvalidOperationException>(() => RollBackAsync());
        Assert.Contains("retro-rewind game is missing", error.Message);
        Assert.Equal(before, Installed());
        Assert.Equal(0, (await CheckAsync(Pack)).ExitCode);
    }

    [Theory, InlineData("RetroRewind"), InlineData("Base")]
    public async Task AJournalWithoutAGameIsRefused(string name)
    {
        await InstallAsync();
        FakeSdk.WriteSdk(SdkFolder, "2");
        await InstallAsync();
        // what earlier builds wrote when the folder was gone
        var path = Path.Combine(Setup.Data, "previous-install.json");
        var journal = JsonNode.Parse(File.ReadAllText(path))!;
        journal["Entries"]!.AsArray().Single(entry => Path.GetFileName((string)entry!["Live"]!) == name)!["Existed"] = false;
        File.WriteAllText(path, journal.ToJsonString());
        Directory.Delete(Directory.EnumerateDirectories(Path.Combine(Setup.Data, "Install"), $".{name}.*").Single(), recursive: true);

        var before = Installed();
        await Assert.ThrowsAsync<InvalidOperationException>(() => RollBackAsync());
        Assert.Equal(before, Installed());
        Assert.Equal(0, (await CheckAsync(Pack)).ExitCode);
    }

    [Fact]
    public async Task UnreadableSettingsAreSetAside()
    {
        FakeSdk.Write(Setup.ConfigPath, "not toml [");
        await InstallAsync(retro: false);
        Assert.Equal("not toml [", File.ReadAllText(Setup.ConfigPath + ".corrupt"));
        Assert.Equal(Setup.GameData, RuntimeConfiguration.GetResolvedPath(Setup.ConfigPath, "dvd_root"));
    }

    /// <summary>installs from an image that has this main.dol.</summary>
    private Task InstallDiscAsync(string gameId, string dol)
    {
        FakeSdk.WriteSdk(SdkFolder, nodtool: $"""
            #!/bin/sh
            if [ "$1" = info ]; then echo 'Game ID: {gameId}'; exit 0; fi
            mkdir -p "$3/sys" "$3/files/rel"
            printf '{dol}' > "$3/sys/main.dol"
            printf rel > "$3/files/rel/StaticR.rel"
            """.Replace("\r\n", "\n"));
        if (!OperatingSystem.IsWindows())
            File.SetUnixFileMode(Path.Combine(SdkFolder, "tools", "nodtool"), UnixFileMode.UserRead | UnixFileMode.UserWrite | UnixFileMode.UserExecute);
        var release = new ProjectManifest
        {
            GameId = gameId, Region = "X",
            DolSha256 = FakeSdk.Hash(FakeSdk.Write(Path.Combine(_root, "dol"), dol)),
            RelSha256 = FakeSdk.Hash(FakeSdk.Write(Path.Combine(_root, "rel"), "rel"))
        };
        return new Installer(Setup, [release], _reporter).InstallAsync(new InstallOptions("image.iso", null, Pack, false), default);
    }

    private string[] Installed() => Directory.EnumerateFiles(Setup.Data, "*", SearchOption.AllDirectories)
        .Where(path => Path.GetFileName(path) != ".disc-extraction.lock").Order(StringComparer.Ordinal)
        .Select(path => path + FakeSdk.Hash(path)).ToArray();

    [Theory, InlineData(false), InlineData(true)]
    public async Task AnotherDiscArrivesTogetherWithItsGames(bool fails)
    {
        if (OperatingSystem.IsWindows()) return;
        await InstallAsync();
        var before = Installed();
        // the second game fails, when the first one is already there
        if (fails) _sdk.OnBuild = request => { if (request.Mod != null) throw new BuildException(BuildError.BuildFailed, "it broke"); };
        var update = InstallDiscAsync("RMCE01", "new dol");
        var dol = Path.Combine(Setup.GameData, "sys", "main.dol");
        if (fails)
        {
            await Assert.ThrowsAnyAsync<Exception>(() => update);
            Assert.Equal(before, Installed());
            Assert.Equal(0, (await CheckAsync(Pack)).ExitCode);
            return;
        }
        await update;
        Assert.Equal("new dol", File.ReadAllText(dol));
        Assert.Equal(0, (await CheckAsync(Pack)).ExitCode);
        Assert.Empty(Directory.EnumerateDirectories(Setup.Assets, ".disc-stage-*"));

        await RollBackAsync();
        Assert.Equal("dol", File.ReadAllText(dol));
        Assert.Equal(0, (await CheckAsync(Pack)).ExitCode);
    }

    [Theory, InlineData(false), InlineData(true)]
    public async Task ABrokenGameAndAnotherDisc(bool hasPrevious)
    {
        if (OperatingSystem.IsWindows()) return;
        FakeSdk.WriteSdk(SdkFolder, "2");
        await InstallAsync();
        var first = (Game(ProductKind.Base), Game(ProductKind.RetroRewind));
        if (hasPrevious)
        {
            FakeSdk.WriteSdk(SdkFolder, "3");
            await InstallAsync();
        }
        BreakRetroRewind("deleted");
        await InstallDiscAsync("RMCE01", "new dol");
        var dol = Path.Combine(Setup.GameData, "sys", "main.dol");
        if (hasPrevious)
        {
            // the older games come back with the disc they were made from
            await RollBackAsync();
            Assert.Equal(("dol", first), (File.ReadAllText(dol), (Game(ProductKind.Base), Game(ProductKind.RetroRewind))));
        }
        else
        {
            // the new Retro Rewind would be left with the old disc
            var before = Installed();
            var error = await Assert.ThrowsAsync<InvalidOperationException>(() => RollBackAsync());
            Assert.Contains("another disc", error.Message);
            Assert.Equal(before, Installed());
        }
        Assert.Equal(0, (await CheckAsync(Pack)).ExitCode);
    }

    [Theory, InlineData("DATA"), InlineData("main.dol"), InlineData("DATA/sys/main.dol")]
    public async Task GoingBackKeepsARepairedDisc(string missing)
    {
        if (OperatingSystem.IsWindows()) return;
        FakeSdk.WriteSdk(SdkFolder, "2");
        await InstallAsync();
        var first = Game(ProductKind.Base);
        var path = Path.Combine(Setup.Assets, missing);
        if (Directory.Exists(path)) Directory.Delete(path, recursive: true);
        else File.Delete(path);
        File.Delete(Path.Combine(Setup.Assets, "main.dol"));
        await InstallDiscAsync(FakeSdk.GameId, "dol");
        await RollBackAsync();
        Assert.Equal(first, Game(ProductKind.Base));
        Assert.Equal("dol", File.ReadAllText(Path.Combine(Setup.GameData, "sys", "main.dol")));
        Assert.True(File.Exists(Path.Combine(Setup.Assets, "main.dol")));
        Assert.Equal(0, (await CheckAsync(Pack)).ExitCode);
    }

    [Fact]
    public async Task TheSameDiscIsNotKeptTwice()
    {
        if (OperatingSystem.IsWindows()) return;
        await InstallAsync();
        var builds = _sdk.Builds.Count;
        await InstallDiscAsync(FakeSdk.GameId, "dol");
        Assert.Equal(builds, _sdk.Builds.Count);
        Assert.True(File.Exists(Path.Combine(Setup.Assets, ".disc-extracted")));
        Assert.Equal([Setup.GameData], Directory.EnumerateDirectories(Setup.Assets));
    }

    [Theory, InlineData(""), InlineData("trap '' TERM; ")]
    public async Task CancellingEndsTheGame(string stubborn)
    {
        if (OperatingSystem.IsWindows()) return;
        var started = Path.Combine(_root, "started");
        using var stop = new CancellationTokenSource();
        var game = GameLauncher.RunAsync(new ProcessStartInfo("/bin/sh",
            ["-c", $"{stubborn}touch \"$1\"; while :; do sleep 0.1; done", "game", started]), stop.Token);
        while (!File.Exists(started) && !game.IsCompleted) await Task.Delay(20);
        var time = Stopwatch.StartNew();
        stop.Cancel();
        await Assert.ThrowsAnyAsync<OperationCanceledException>(() => game);
        Assert.True(time.Elapsed < TimeSpan.FromSeconds(10));
    }

    [Fact]
    public async Task ARunningGameIsNamed()
    {
        if (!OperatingSystem.IsLinux()) return;
        await InstallAsync();
        var folder = Setup.DefaultFolder(ProductKind.RetroRewind);
        var program = Path.Combine(folder, "game");
        File.Copy("/bin/sleep", program);
        using var game = Process.Start(program, "30");
        try
        {
            foreach (var attempt in new Func<Task>[] { () => CheckAsync(Pack), () => InstallAsync() })
            {
                var error = await Assert.ThrowsAsync<InvalidOperationException>(attempt);
                Assert.StartsWith("Mario Kart Wii is still running (game)", error.Message);
            }
        }
        finally
        {
            game.Kill();
            await game.WaitForExitAsync();
        }
    }

    [Fact]
    public void TheCommandLineIsWhatWheelWizardSends()
    {
        var (command, flags) = Program.ParseArgs(["install", "--game", "a b.iso", "--retro-dir", "/sd/RetroRewind6", "--download-retro-wfc-payload", "--progress-json"]);
        Assert.Equal("install", command);
        Assert.Equal(new InstallOptions("a b.iso", null, "/sd/RetroRewind6", true), Program.ReadInstallOptions(flags));
        Assert.True(flags.ContainsKey("progress-json"));
        foreach (var wrong in new[] { "--retro-dir x", "--skip-retro-wfc-payload", "--game", "--retro-dir x --skip-retro-wfc-payload --download-retro-wfc-payload" })
            Assert.Throws<ArgumentException>(() => Program.ReadInstallOptions(Program.ParseArgs(wrong.Split(' ')).Flags));
    }

    [Fact]
    public void TheReleasesOfThePackageAreRead()
    {
        var file = FakeSdk.Write(Path.Combine(_root, "releases.json"),
            """[{"gameId":"RMCP01","region":"P","dolSha256":"aa","relSha256":"bb"},{"gameId":"RMCE01","region":"E","dolSha256":"cc","relSha256":"dd"}]""");
        var releases = ProjectManifest.LoadAll(file);
        Assert.Equal(("RMCP01", "P", "aa", "bb"), (releases[0].GameId, releases[0].Region, releases[0].DolSha256, releases[0].RelSha256));
        Assert.Equal(2, releases.Count);
        Assert.Throws<InvalidDataException>(() => ProjectManifest.LoadAll(FakeSdk.Write(file, "[]")));
    }
}
