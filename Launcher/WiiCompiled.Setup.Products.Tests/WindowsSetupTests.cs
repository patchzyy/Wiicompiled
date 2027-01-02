using System.IO.Compression;
using System.Text.Json;
using WiiCompiled.Builder;
using WiiCompiled.Setup.Common;
using WiiCompiled.Setup.Windows;
using Xunit;

namespace WiiCompiled.Setup.Products.Tests;

/// <summary>whole installations of the windows setup. they are portable, so nothing outside their folder is touched.</summary>
public sealed class WindowsSetupTests : IDisposable
{
    private readonly string _root = Directory.CreateTempSubdirectory("wiicompiled-windows-").FullName;
    private readonly FakeSdk _sdk = new();
    private readonly RecordingReporter _reporter = new();
    private string _release = "1";
    private int _setups;

    /// <summary>gets every sdk right before it is checked.</summary>
    private Action<string>? _onCheck;

    private string Portable => Path.Combine(_root, "portable");
    private string RetroRewind => Path.Combine(_root, "sd", "RetroRewind6");
    private Installation Setup => new(Path.Combine(Portable, "Install"));

    public WindowsSetupTests()
    {
        // the marker comes first, without it the settings of the real user would be changed
        PortableRoot.Create(Portable);
        FakeSdk.WriteRetroRewind(Path.Combine(_root, "sd"));
        FakeSdk.WriteGame(Path.Combine(_root, "game"));
        FakeSdk.Write(Path.Combine(_root, "game.iso"), "image");
    }

    public void Dispose() => Directory.Delete(_root, recursive: true);

    private SetupHost Host => new()
    {
        Tools = _sdk.Tools with
        {
            Check = (folder, ct) =>
            {
                _onCheck?.Invoke(folder);
                return _sdk.Tools.Check(folder, ct);
            }
        },
        DownloadPayload = (_, folder, _) =>
        {
            FakeSdk.Write(Path.Combine(folder, RetroWfcPayload.PayloadRelativePath(FakeSdk.GameId)), "payload" + _release);
            return Task.FromResult(new RetroWfcPayloadSnapshot(folder, "", 8));
        },
        OpenPayload = () => PayloadArchive.OpenAppended(WriteSetup(WriteRelease())),
        ReadDisc = (_, _, _) => Task.FromResult(new DiscHeader { GameId = FakeSdk.GameId }),
        ExtractDisc = (_, _, destination, _, _) =>
        {
            FakeSdk.WriteGame(destination);
            return Task.CompletedTask;
        },
        Integrate = (_, _, _, _) => { }
    };

    /// <summary>the files of a release, like Build-Installer.ps1 packs them.</summary>
    private string WriteRelease()
    {
        var folder = Path.Combine(_root, $"release{_setups++}");
        FakeSdk.WriteSdk(Path.Combine(folder, "Sdk"), _release);
        FakeSdk.Write(Path.Combine(folder, "host", "WiiCompiled-Setup.exe"), "setup" + _release);
        FakeSdk.Write(Path.Combine(folder, "licenses", "license.txt"), "license");
        FakeSdk.Write(Path.Combine(folder, "payload-manifest.json"), JsonSerializer.Serialize(new PayloadManifest
        {
            SchemaVersion = PayloadManifest.CurrentSchemaVersion, ProductVersion = _release,
            SupportedReleases =
            [
                new GameRelease
                {
                    GameId = FakeSdk.GameId, DolSha256 = FakeSdk.Hash(Path.Combine(_root, "game", "sys", "main.dol")),
                    RelSha256 = FakeSdk.Hash(Path.Combine(_root, "game", "files", "rel", "StaticR.rel"))
                }
            ]
        }));
        return folder;
    }

    /// <summary>a setup program with these files behind it.</summary>
    private string WriteSetup(string release)
    {
        var (zip, setup) = (Path.Combine(_root, $"{_setups}.zip"), Path.Combine(_root, $"{_setups++}.exe"));
        ZipFile.CreateFromDirectory(release, zip);
        var payload = File.ReadAllBytes(zip);
        using var writer = new BinaryWriter(File.Create(setup));
        writer.Write("program"u8);
        writer.Write(payload);
        writer.Write("MKWCPAY1"u8);
        writer.Write((long)"program".Length);
        writer.Write((long)payload.Length);
        return setup;
    }

    private Task InstallAsync(bool retro = true, CancellationToken ct = default) =>
        new InstallerEngine(_reporter, Host).InstallAsync(new InstallOptions
        {
            GamePath = Path.Combine(_root, "game.iso"), InstallDirectory = Setup.Root, Portable = true,
            RetroDirectoryPath = retro ? RetroRewind : null,
            RetroWfcPayloadMode = retro ? RetroWfcPayloadMode.Online : RetroWfcPayloadMode.NotApplicable
        }, ct);

    private async Task RepairAsync()
    {
        using var operation = InstallOperationLock.Acquire(Setup.Root, _reporter);
        using var scratch = InstallScratchSpace.CreateInsideInstall(Setup.Root, _reporter);
        await new ProductRepairService(Setup, _reporter, Host).RepairAsync(RetroRewind, RetroWfcPayloadMode.Online, scratch.Root);
    }

    private async Task GoBackAsync()
    {
        using var operation = InstallOperationLock.Acquire(Setup.Root, _reporter);
        using var scratch = InstallScratchSpace.CreateInsideInstall(Setup.Root, _reporter);
        await new PreviousBuildRestorer(Setup, _reporter, Host).RestoreAsync(null, scratch.Root);
    }

    private async Task AssertCurrentAsync()
    {
        var report = await Setup.InspectAsync(_sdk.Tools, null, default);
        Assert.Equal((ProductStatus.Current, ProductStatus.Current), (report.Base.Status, report.RetroRewind.Status));
        // an operation only leaves the previous build and the lock behind
        Assert.All(Directory.EnumerateFileSystemEntries(Setup.Root, ".mkwc-*"), path => Assert.True(PreviousBuild.IsFolder(path)));
        Assert.All(Directory.EnumerateFileSystemEntries(Portable, ".mkwc-*"), path => Assert.EndsWith(".lock", path));
    }

    private string[] Installed() => Directory.EnumerateFiles(Setup.Root, "*", SearchOption.AllDirectories)
        .Order(StringComparer.Ordinal).Select(path => path + FakeSdk.Hash(path)).ToArray();

    /// <summary>the installed files without the previous build, and without what remembers that the player went back.</summary>
    private string[] InstalledVersion() => Installed().Where(file => !file.Contains(".mkwc-previous-") &&
        !file.Contains("restored.json") && !file.Contains("install-state.json")).ToArray();

    [Fact]
    public async Task InstallsBothAndThenHasNothingToDo()
    {
        await InstallAsync();
        await AssertCurrentAsync();
        foreach (var file in new[] { "Sdk/sdk.json", "GameAssets/DATA/sys/main.dol", "licenses/license.txt", "WiiCompiled-Setup.exe" })
            Assert.True(File.Exists(Path.Combine(Setup.Root, file)), file);
        Assert.Equal(Setup.GameDataDirectory, RuntimeConfiguration.GetResolvedPath(Setup.ConfigPath, "dvd_root"));
        Assert.Equal(RetroRewind, RuntimeConfiguration.GetRetroRewindRoot(Setup.ConfigPath));

        await InstallAsync();
        Assert.Equal(2, _sdk.Builds.Count);
        await AssertCurrentAsync();
    }

    [Theory, InlineData(false), InlineData(true)]
    public async Task AFailedOrCancelledUpdateKeepsTheOldGames(bool cancelled)
    {
        await InstallAsync();
        var (before, config) = (Installed(), File.ReadAllText(Setup.ConfigPath));
        var game = File.ReadAllText(Setup.BaseExecutable);
        string? gameDuringUpdate = null;
        _release = "2";
        using var stop = new CancellationTokenSource();
        _sdk.OnBuild = request =>
        {
            if (request.Mod == null) return;
            // the first game of the update is already finished
            gameDuringUpdate = File.ReadAllText(Setup.BaseExecutable);
            if (!cancelled) throw new BuildException(BuildError.BuildFailed, "it broke");
            stop.Cancel();
        };
        await Assert.ThrowsAnyAsync<Exception>(() => InstallAsync(ct: stop.Token));
        Assert.Equal(game, gameDuringUpdate);
        Assert.Equal(before, Installed());
        Assert.Equal(config, File.ReadAllText(Setup.ConfigPath));
        await AssertCurrentAsync();

        _sdk.OnBuild = null;
        await InstallAsync();
        await AssertCurrentAsync();
        Assert.NotEqual(game, File.ReadAllText(Setup.BaseExecutable));
    }

    [Fact]
    public async Task ARepairFollowsRetroRewind()
    {
        await InstallAsync();
        FakeSdk.WriteRetroRewind(Path.Combine(_root, "sd"), codePul: "new code");
        var (before, game) = (Installed(), File.ReadAllText(Setup.BaseExecutable));
        _sdk.OnBuild = _ => throw new BuildException(BuildError.BuildFailed, "it broke");
        await Assert.ThrowsAnyAsync<Exception>(() => RepairAsync());
        Assert.Equal(before, Installed());

        _sdk.OnBuild = null;
        await RepairAsync();
        await AssertCurrentAsync();
        Assert.Equal(game, File.ReadAllText(Setup.BaseExecutable));
    }

    /// <summary>an installation of a release from before the sdk.</summary>
    private void WriteOldInstall()
    {
        FakeSdk.WriteGame(Setup.GameDataDirectory);
        foreach (var executable in new[] { Setup.BaseExecutable, Setup.RetroExecutable })
        {
            FakeSdk.Write(executable, "old game".PadRight(70_000));
            FakeSdk.Write(Path.Combine(Path.GetDirectoryName(executable)!, "config", "input.toml"), "mine");
        }
        foreach (var file in new[] { "Toolkit/CMake/bin/cmake.exe", "BuildWorkspace/LocalBuild.ps1", "toolkit-state.json" })
            FakeSdk.Write(Path.Combine(Setup.Root, file), "old");
        JsonState.Write(Setup.InstallStatePath, new InstallState
        {
            InstallDir = Setup.Root, RetroRewindInstalled = true, RetroRewindRoot = RetroRewind,
            RetroRewindCodePulSha256 = FakeSdk.Hash(Path.Combine(RetroRewind, "Binaries", "Code.pul"))
        });
    }

    [Fact]
    public async Task AnOldInstallIsReplacedAndKeepsTheFilesOfThePlayer()
    {
        WriteOldInstall();
        var save = FakeSdk.Write(Path.Combine(Portable, "UserData", "NAND", "rksys.dat"), "save");
        File.WriteAllText(Setup.ConfigPath, "[video]\nwidescreen = true\n");
        var old = InstalledVersion();
        // without its folder Retro Rewind would be left behind
        await Assert.ThrowsAsync<InvalidOperationException>(() => InstallAsync(retro: false));
        Assert.Equal(old, InstalledVersion());

        await InstallAsync();
        await AssertCurrentAsync();
        Assert.Equal(2, _sdk.Builds.Count);
        Assert.All(InstalledLayout.Retired, name => Assert.False(Path.Exists(Path.Combine(Setup.Root, name))));
        Assert.Equal("save", File.ReadAllText(save));
        Assert.Contains("widescreen = true", File.ReadAllText(Setup.ConfigPath));
        foreach (var folder in new[] { Setup.BaseDirectory, Setup.RetroDirectory })
            Assert.Equal("mine", File.ReadAllText(Path.Combine(folder, "config", "input.toml")));

        await GoBackAsync();
        Assert.Equal(old, InstalledVersion());
    }

    [Fact]
    public async Task ThePreviousVersionCanBeUsedAgain()
    {
        await InstallAsync();
        await Assert.ThrowsAsync<InvalidOperationException>(() => GoBackAsync());
        var first = InstalledVersion();
        _release = "2";
        await InstallAsync();
        var second = InstalledVersion();

        await GoBackAsync();
        await AssertCurrentAsync();
        Assert.Equal(first, InstalledVersion());
        Assert.Equal("1", Setup.ReadInstallState()!.ProductVersion);
        await GoBackAsync();
        await AssertCurrentAsync();
        Assert.Equal(second, InstalledVersion());

        var settings = FakeSdk.Write(Path.Combine(Setup.BaseDirectory, "config", "input.toml"), "mine");
        await GoBackAsync();
        Assert.Equal("mine", File.ReadAllText(settings));
        Assert.Equal(4, _sdk.Builds.Count);
    }

    [Fact]
    public async Task ADamagedPreviousVersionIsRefused()
    {
        await InstallAsync();
        _release = "2";
        await InstallAsync();
        var kept = PreviousBuild.Find(Setup.Root)!.Items.Single(item => item.Name == "Base").Kept!;
        File.AppendAllText(Path.Combine(kept, "WiiCompiled.exe"), "damage");
        var before = Installed();
        var error = await Assert.ThrowsAsync<InvalidOperationException>(() => GoBackAsync());
        Assert.Contains("can't be used", error.Message);
        Assert.Equal(before, Installed());
        await AssertCurrentAsync();
    }

    [Theory, InlineData("Base/photo.png"), InlineData("Sdk/mine.txt")]
    public async Task AFolderWithOtherFilesIsLeftAlone(string file)
    {
        FakeSdk.Write(Path.Combine(Setup.Root, file), "mine");
        var before = Installed();
        var error = await Assert.ThrowsAsync<InvalidOperationException>(() => InstallAsync());
        Assert.Contains("already has other files", error.Message);
        Assert.Equal(before, Installed());
        Assert.Empty(_sdk.Builds);
    }

    [Fact]
    public async Task AFileThatAppearsDuringTheFirstInstallStays()
    {
        var mine = Path.Combine(Setup.BaseDirectory, "mine.txt");
        _sdk.OnBuild = _ => FakeSdk.Write(mine, "mine");
        await Assert.ThrowsAsync<InvalidOperationException>(() => InstallAsync());
        Assert.Equal("mine", File.ReadAllText(mine));
        Assert.False(Setup.IsPresent);
    }

    [Fact]
    public async Task AMovedPortableInstallStillWorks()
    {
        await InstallAsync();
        var moved = Path.Combine(_root, "moved");
        Directory.Move(Portable, moved);
        var installation = new Installation(Path.Combine(moved, "Install"));
        Assert.True(PortableInstallHealing.HealMovedInstall(installation));
        Assert.Equal(0, (await installation.InspectAsync(_sdk.Tools, null, default)).ExitCode);
        Assert.Equal(installation.GameDataDirectory, RuntimeConfiguration.GetResolvedPath(installation.ConfigPath, "dvd_root"));
    }

    [Fact]
    public async Task UninstallingLeavesTheFilesOfThePlayer()
    {
        await InstallAsync();
        var config = Setup.ConfigPath;
        var save = FakeSdk.Write(Path.Combine(Portable, "UserData", "NAND", "rksys.dat"), "save");
        File.AppendAllText(config, "\n[video]\nwidescreen = true\n");
        // the folder around the setup is not one, and its files belong to the player
        Assert.Throws<InvalidOperationException>(() => UninstallService.RunWorker(Portable, quiet: true));
        Assert.Throws<InvalidOperationException>(() => UninstallService.StartWorker(Portable, quiet: true));
        Assert.True(File.Exists(save));
        Setup.EnsureCanUninstall();
        // the whole uninstaller would also remove the shortcuts of the real user
        Assert.Null(UninstallService.RemoveInstallation(Setup.Root, quiet: true));
        Assert.False(Directory.Exists(Setup.Root));
        Assert.Equal("save", File.ReadAllText(save));
        Assert.Contains("widescreen = true", File.ReadAllText(config));
        Assert.Null(RuntimeConfiguration.GetPath(config, "dvd_root"));
        Assert.Null(RuntimeConfiguration.GetRetroRewindRoot(config));
        Assert.True(File.Exists(Path.Combine(RetroRewind, "Binaries", "Code.pul")));
    }

    [Fact]
    public void ADamagedSetupIsRefused()
    {
        var release = WriteRelease();
        var setup = WriteSetup(release);
        using (var payload = PayloadArchive.OpenAppended(setup)) payload.VerifySdk();
        // the end of a broken download is missing
        File.WriteAllBytes(setup, File.ReadAllBytes(setup)[..^100]);
        Assert.Throws<InvalidDataException>(() => PayloadArchive.OpenAppended(setup));

        File.AppendAllText(Path.Combine(release, "Sdk", "tools", "fastgen.exe"), "changed");
        using var changed = PayloadArchive.OpenAppended(WriteSetup(release));
        Assert.Throws<InvalidDataException>(() => changed.VerifySdk());
    }

    [Fact]
    public async Task ADamagedSdkIsNeverUsed()
    {
        // security software often deletes a tool right after it was unpacked
        _onCheck = folder => File.Delete(Path.Combine(folder, "tools", "fastgen.exe"));
        var error = await Assert.ThrowsAsync<InvalidOperationException>(() => InstallAsync());
        Assert.Contains("Security software", error.Message);
        Assert.False(Setup.IsPresent);
        Assert.Empty(_sdk.Builds);

        _onCheck = null;
        await InstallAsync();
        var tool = Path.Combine(Setup.SdkDirectory, "tools", "fastgen.exe");
        File.Delete(tool);
        await InstallAsync();
        Assert.True(File.Exists(tool));
        Assert.Equal(2, _sdk.Builds.Count);
        await AssertCurrentAsync();
    }

    [Fact]
    public void AnUnfinishedPublicationIsUndone()
    {
        var game = FakeSdk.Write(Path.Combine(Setup.BaseDirectory, "game"), "old");
        var retired = FakeSdk.Write(Path.Combine(Setup.Root, "Toolkit", "tool"), "old");
        var newGame = FakeSdk.Write(Path.Combine(_root, "prepared", "game"), "new");
        var newState = FakeSdk.Write(Path.Combine(_root, "state.json"), "new");
        using (var transaction = InstallTransaction.Begin(Setup.Root, null,
                   InstallTransactionEntry.Directory(Path.GetDirectoryName(newGame)!, Setup.BaseDirectory),
                   InstallTransactionEntry.File(newState, Setup.InstallStatePath),
                   InstallTransactionEntry.Removal(Path.GetDirectoryName(retired)!)))
        {
            transaction.Publish();
            Assert.Equal("new", File.ReadAllText(game));
            Assert.True(File.Exists(Setup.InstallStatePath));
            Assert.False(File.Exists(retired));
        }
        Assert.Equal(("old", "old"), (File.ReadAllText(game), File.ReadAllText(retired)));
        Assert.Equal(2, Installed().Length);
    }

    /// <summary>the journal exactly as released setups write it, stopped after the first game was moved.</summary>
    [Fact]
    public void AnInterruptedUpdateOfAnOlderSetupIsUndone()
    {
        var (root, id) = (Setup.Root, Guid.NewGuid());
        var work = InstallOperationPaths.GetWorkRoot(root, id);
        FakeSdk.Write(Path.Combine(root, "Base", "new.txt"), "new");
        FakeSdk.Write(Path.Combine(work, "backup", "0000", "old.txt"), "old");
        FakeSdk.Write(InstallOperationPaths.GetJournalPath(root), JsonSerializer.Serialize(new
        {
            SchemaVersion = 3, TransactionId = id, InstallRoot = root, WorkRoot = work, State = 0,
            Entries = new[]
            {
                new
                {
                    PreparedPath = Path.Combine(_root, "prepared"), DestinationPath = Path.Combine(root, "Base"),
                    BackupPath = Path.Combine(work, "backup", "0000"), Kind = 0, OriginalExisted = true
                }
            },
            RuntimeConfigMutationPlanned = false, RuntimeConfigExisted = false, RuntimeConfigContents = (byte[]?)null
        }));
        InstallOperationLock.Acquire(root).Dispose();
        Assert.Equal(["old.txt"], Directory.EnumerateFiles(Setup.BaseDirectory).Select(Path.GetFileName));
        Assert.False(Directory.Exists(work));
        Assert.False(File.Exists(InstallOperationPaths.GetJournalPath(root)));
    }
}
