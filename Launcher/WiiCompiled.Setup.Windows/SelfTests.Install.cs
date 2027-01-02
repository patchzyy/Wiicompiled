using System.IO.Compression;
using System.Text.Json;
using WiiCompiled.Builder;
using WiiCompiled.Setup.Common;
using WiiCompiled.Setup.Products;
using WiiCompiled.Setup.Products.Tests;

namespace WiiCompiled.Setup.Windows;

/// <summary>Whole installations with made-up games and tools.</summary>
internal static partial class SelfTests
{
    private static void RegisterInstallTests(List<string> failures)
    {
        void Installs(string name, Func<FakeInstall, Task> test) => Test(name, () => WithTempDirectory("install", directory =>
            test(new FakeInstall(directory)).GetAwaiter().GetResult()), failures);

        Installs("A first installation", TestFirstInstall);
        Installs("Running the same setup again changes nothing", TestSameSetupAgain);
        Installs("An installation of the old toolchain is replaced", TestMigration);
        Installs("A failed update leaves the installed games alone", TestFailedUpdate);
        Installs("A damaged SDK is restored", TestDamagedSdk);
        Installs("Files that disappear during setup are not installed", TestSdkRemovedWhileUnpacking);
        Installs("Repair follows Retro Rewind", TestRepair);
        Installs("Repair asks for the setup when it can't help", TestRepairWithoutSdk);
        Installs("Unusable discs and options", TestRejectedInstall);
    }

    private static void Require(bool condition, string failure)
    {
        if (!condition) throw new Exception(failure);
    }

    private static async Task<Exception> Fails(Func<Task> action)
    {
        try { await action(); }
        catch (Exception ex) { return ex; }
        throw new Exception("The operation succeeded.");
    }

    /// <summary>A portable installation, so nothing outside its folder is touched.</summary>
    private sealed class FakeInstall
    {
        private readonly string _directory;
        private int _payloads;

        public FakeSdk Sdk { get; } = new();
        public RecordingReporter Reporter { get; } = new();
        public Installation Installation { get; }
        public string RetroRewind { get; }
        public string PayloadContent { get; set; } = "payload";
        public string Shared { get; set; } = "1";

        /// <summary>A part of the SDK that changes no game.</summary>
        public string SdkNote { get; set; } = "";
        public int Extractions { get; private set; }
        public List<bool> Integrations { get; } = [];

        /// <summary>Runs on the SDK before it is checked.</summary>
        public Action<string>? OnCheck { get; set; }

        public FakeInstall(string directory)
        {
            _directory = directory;
            Installation = new Installation(Path.Combine(directory, "portable", "Install"));
            RetroRewind = FakeSdk.WriteRetroRewind(Path.Combine(directory, "sd"));
            FakeSdk.Write(Path.Combine(directory, "game.iso"), "image");
        }

        public SetupHost Host => new()
        {
            Tools = Sdk.Tools with
            {
                Check = (folder, ct) =>
                {
                    OnCheck?.Invoke(folder);
                    return Sdk.Tools.Check(folder, ct);
                }
            },
            DownloadPayload = (_, folder, _) =>
            {
                FakeSdk.Write(Path.Combine(folder, RetroWfcPayload.PayloadRelativePath(FakeSdk.GameId)), PayloadContent);
                return Task.FromResult(new RetroWfcPayloadSnapshot(folder, "", PayloadContent.Length));
            },
            OpenPayload = OpenPayload,
            ReadDisc = (tool, _, _) =>
            {
                Require(File.Exists(tool) && File.Exists(Path.Combine(Path.GetDirectoryName(tool)!, "helper.dll")), "nodtool is not complete.");
                return Task.FromResult(new DiscHeader { GameId = FakeSdk.GameId });
            },
            ExtractDisc = (_, _, destination, _, _) =>
            {
                Extractions++;
                FakeSdk.WriteGame(destination);
                return Task.CompletedTask;
            },
            Integrate = (_, _, portable, firstInstall) =>
            {
                Require(portable, "A portable installation was treated as a normal one.");
                Integrations.Add(firstInstall);
            }
        };

        private PayloadArchive OpenPayload()
        {
            var root = Path.Combine(_directory, $"payload{_payloads++}");
            FakeSdk.Write(Path.Combine(root, "Sdk", "note.txt"), SdkNote);
            FakeSdk.WriteSdk(Path.Combine(root, "Sdk"), Shared);
            FakeSdk.Write(Path.Combine(root, "host", "WiiCompiled-Setup.exe"), "setup" + Shared);
            FakeSdk.Write(Path.Combine(root, "licenses", "license.txt"), "license");
            var game = Path.Combine(_directory, "expected");
            FakeSdk.WriteGame(game);
            FakeSdk.Write(Path.Combine(root, "payload-manifest.json"), JsonSerializer.Serialize(new PayloadManifest
            {
                SchemaVersion = PayloadManifest.CurrentSchemaVersion, ProductVersion = Shared,
                SupportedReleases =
                [
                    new GameRelease
                    {
                        GameId = FakeSdk.GameId, DolSha256 = FakeSdk.Hash(Path.Combine(game, "sys", "main.dol")),
                        RelSha256 = FakeSdk.Hash(Path.Combine(game, "files", "rel", "StaticR.rel"))
                    }
                ]
            }));
            ZipFile.CreateFromDirectory(root, root + ".zip");
            return PayloadArchive.OpenZip(root + ".zip");
        }

        public Task InstallAsync(bool retro = true, RetroWfcPayloadMode mode = RetroWfcPayloadMode.Online,
            CancellationToken cancellationToken = default) =>
            new InstallerEngine(Reporter, Host).InstallAsync(new InstallOptions
            {
                GamePath = Path.Combine(_directory, "game.iso"), InstallDirectory = Installation.Root, Portable = true,
                RetroDirectoryPath = retro ? RetroRewind : null,
                RetroWfcPayloadMode = retro ? mode : RetroWfcPayloadMode.NotApplicable
            }, cancellationToken);

        public async Task RepairAsync(RetroWfcPayloadMode mode = RetroWfcPayloadMode.Online)
        {
            using var operation = InstallOperationLock.Acquire(Installation.Root, Reporter);
            using var scratch = InstallScratchSpace.CreateInsideInstall(Installation.Root, Reporter);
            await new ProductRepairService(Installation, Reporter, Host).RepairAsync(RetroRewind, mode, scratch.Root);
        }

        public async Task RestoreAsync()
        {
            using var operation = InstallOperationLock.Acquire(Installation.Root, Reporter);
            using var scratch = InstallScratchSpace.CreateInsideInstall(Installation.Root, Reporter);
            await new PreviousBuildRestorer(Installation, Reporter, Host).RestoreAsync(null, scratch.Root);
        }

        public Task<ProductsReport> InspectAsync() => Installation.InspectAsync(Sdk.Tools, null, default);

        public async Task RequireCurrentAsync()
        {
            var report = await InspectAsync();
            Require(report is { Base.Status: ProductStatus.Current, RetroRewind.Status: ProductStatus.Current },
                "The installation is not current: " + string.Join("; ", report.ToLines()));
            RequireNoScratch();
        }

        public void WriteCode(string codePul) => FakeSdk.WriteRetroRewind(Path.GetDirectoryName(RetroRewind)!, codePul);

        /// <summary>Makes the installed release look like another one.</summary>
        public void WriteVersion(string version)
        {
            var state = Installation.ReadInstallState()!;
            state.SetupVersion = version;
            JsonState.Write(Installation.InstallStatePath, state);
        }

        /// <summary>Requires what WheelWizard needs to know after the player went back, or after that is over.</summary>
        public async Task RequireRestoredAsync(bool game, bool retro, string version, string? leftVersion)
        {
            var (report, state) = (await InspectAsync(), Installation.ReadInstallState()!);
            Require(report.Base.Restored == game && report.RetroRewind.Restored == retro, "The wrong games count as restored.");
            Require(state.SetupVersion == version && state.LeftVersion == leftVersion,
                $"The state has version {state.SetupVersion} and left {state.LeftVersion}.");
            Require(File.ReadAllText(Installation.InstallStatePath).Contains("LeftVersion") == leftVersion is not null, "The state has an empty left version.");
        }

        /// <summary>Requires that Retro Rewind can be started, with its saved code files or with the player's.</summary>
        public async Task RequireSavedCodeAsync(bool saved)
        {
            const string savedCode = ProductState.SavedCodeVariable;
            // as if the setup was started by something that has it set
            Environment.SetEnvironmentVariable(savedCode, "1");
            try
            {
                foreach (var kind in Enum.GetValues<ProductKind>())
                {
                    var state = await GameLaunchService.InspectForLaunchAsync(Installation, kind, Sdk.Tools, default);
                    state.EnsureLaunchable();
                    var environment = GameLaunchService.CreateStartInfo(Installation, kind, state).Environment;
                    var value = environment.TryGetValue(savedCode, out var set) ? set : null;
                    Require(value == (saved && kind == ProductKind.RetroRewind ? "1" : null), $"{kind} would start with the wrong code files.");
                }
            }
            finally { Environment.SetEnvironmentVariable(savedCode, null); }
        }

        public void RequireNoScratch() =>
            Require(Directory.EnumerateFileSystemEntries(Installation.Root, ".mkwc-*").All(PreviousBuild.IsFolder) &&
                    Directory.EnumerateFileSystemEntries(Installation.Root, ".mkwc-*").Count() <= 1 &&
                    Directory.EnumerateFileSystemEntries(Path.GetDirectoryName(Installation.Root)!, ".mkwc-*").All(path => path.EndsWith(".lock")),
                "An operation left its scratch space behind.");

        /// <summary>Every installed file with its content.</summary>
        /// <param name="kept">false leaves out the previous build, and what remembers that the player went back to this one.</param>
        public string Snapshot(bool kept = true) => string.Join('\n', Directory.EnumerateFiles(Installation.Root, "*", SearchOption.AllDirectories)
            .Where(path => kept || Path.GetFileName(path) != "restored.json" &&
                !PreviousBuild.IsFolder(Path.GetRelativePath(Installation.Root, path).Split('\\')[0]))
            .Order(StringComparer.Ordinal)
            .Select(path => $"{path} {(kept || path != Installation.InstallStatePath ? FakeSdk.Hash(path) : StateWithoutLeftVersion())}"));

        private string StateWithoutLeftVersion()
        {
            var state = Installation.ReadInstallState()!;
            state.LeftVersion = null;
            return JsonSerializer.Serialize(state);
        }

        /// <summary>Every file of the player's Retro Rewind with its content and age.</summary>
        public string RetroSnapshot() => string.Join('\n', Directory.EnumerateFiles(RetroRewind, "*", SearchOption.AllDirectories)
            .Order(StringComparer.Ordinal).Select(path => $"{path} {FakeSdk.Hash(path)} {File.GetLastWriteTimeUtc(path).Ticks}"));
    }

    private static async Task TestFirstInstall(FakeInstall install)
    {
        Require((await install.InspectAsync()).ExitCode == 0, "An empty folder asked for a repair.");
        await install.InstallAsync();
        await install.RequireCurrentAsync();
        var (root, state) = (install.Installation.Root, install.Installation.ReadInstallState()!);
        foreach (var file in new[] { "Sdk/sdk.json", "GameAssets/DATA/sys/main.dol", "licenses/license.txt", "payload-manifest.json", "WiiCompiled-Setup.exe" })
            Require(File.Exists(Path.Combine(root, file)), $"{file} was not installed.");
        Require(state is { RetroRewindInstalled: true, RetroWfcPayloadMode: "downloaded", RetroWfcPayloadLength: 7 } &&
                state.RetroWfcPayloadSha256 == BuildRecord.Read(install.Installation.RetroDirectory)!.Mod!.Payload &&
                state.RetroRewindCodePulSha256 == FakeSdk.Hash(Path.Combine(install.RetroRewind, "Binaries", "Code.pul")) &&
                FileSystemUtilities.PathsEqual(state.InstallDir, root) && FileSystemUtilities.PathsEqual(state.RetroRewindRoot, install.RetroRewind),
            "The state does not describe the installation.");
        Require(RuntimeConfiguration.GetResolvedPath(install.Installation.ConfigPath, "dvd_root") == install.Installation.GameDataDirectory &&
                FileSystemUtilities.PathsEqual(RuntimeConfiguration.GetRetroRewindRoot(install.Installation.ConfigPath)!, install.RetroRewind),
            "The runtime was not pointed at the game.");
        Require(install.Integrations.SequenceEqual([true]), "A first installation was not recognized.");
        var percents = install.Reporter.Steps.Select(step => step.Percent).ToList();
        Require(percents.SequenceEqual(percents.Order()) && percents[^1] == 99, "Progress went back: " + string.Join(",", percents));
    }

    private static async Task TestSameSetupAgain(FakeInstall install)
    {
        await install.InstallAsync();
        var builds = install.Sdk.Builds.Count;
        var written = File.GetCreationTimeUtc(install.Installation.SdkDirectory);
        await install.InstallAsync();
        await install.RequireCurrentAsync();
        Require(install.Sdk.Builds.Count == builds && install.Extractions == 1 &&
                File.GetCreationTimeUtc(install.Installation.SdkDirectory) == written, "An unchanged release was installed again.");
        Require(install.Integrations.SequenceEqual([true, false]), "An update brought the shortcuts back.");

        // without Retro Rewind it stays as it is
        await install.InstallAsync(retro: false);
        Require(install.Sdk.Builds.Count == builds && install.Installation.ReadInstallState()!.RetroRewindInstalled,
            "A base-only update changed Retro Rewind.");
        await install.RequireCurrentAsync();
    }

    /// <summary>An installation as releases from before the SDK left it, with Retro Rewind.</summary>
    private static void WriteOldInstallation(FakeInstall install)
    {
        var installation = install.Installation;
        PortableRoot.Create(Path.GetDirectoryName(installation.Root)!);
        FakeSdk.WriteGame(installation.GameDataDirectory);
        foreach (var (folder, executable) in new[] { (installation.BaseDirectory, installation.BaseExecutable), (installation.RetroDirectory, installation.RetroExecutable) })
        {
            FakeSdk.Write(executable, new string('o', 70_000));
            FakeSdk.Write(Path.Combine(folder, "config", "input.toml"), "mine");
        }
        foreach (var file in new[] { "Toolkit/CMake/bin/cmake.exe", "BuildWorkspace/LocalBuild.ps1", "toolkit-state.json" })
            FakeSdk.Write(Path.Combine(installation.Root, file), "old");
        JsonState.Write(installation.InstallStatePath, new InstallState
        {
            InstallDir = installation.Root, RetroRewindInstalled = true, RetroRewindRoot = install.RetroRewind,
            RetroRewindCodePulSha256 = FakeSdk.Hash(Path.Combine(install.RetroRewind, "Binaries", "Code.pul"))
        });
    }

    private static async Task TestMigration(FakeInstall install)
    {
        var installation = install.Installation;
        WriteOldInstallation(install);
        var save = FakeSdk.Write(Path.Combine(Path.GetDirectoryName(installation.Root)!, "UserData", "NAND", "rksys.dat"), "save");
        File.WriteAllText(installation.ConfigPath, "[video]\nwidescreen = true\n");
        Require((await install.InspectAsync()).Base.Status == ProductStatus.ToolkitChanged, "An old build was not recognized.");

        var error = await Fails(() => install.InstallAsync(retro: false));
        Require(error.Message.Contains("Retro Rewind folder") && File.Exists(Path.Combine(installation.Root, "toolkit-state.json")),
            "An update without Retro Rewind was not refused: " + error.Message);

        await install.InstallAsync();
        await install.RequireCurrentAsync();
        Require(install.Sdk.Builds.Count == 2 && install.Extractions == 0, "The old games were not built again from the installed disc.");
        Require(InstalledLayout.Retired.All(name => !Path.Exists(Path.Combine(installation.Root, name))), "The old toolchain is still there.");
        Require(File.ReadAllText(save) == "save" && File.ReadAllText(installation.ConfigPath).Contains("widescreen = true") &&
                File.ReadAllText(Path.Combine(installation.BaseDirectory, "config", "input.toml")) == "mine" &&
                File.ReadAllText(Path.Combine(installation.RetroDirectory, "config", "input.toml")) == "mine",
            "The player's files did not survive the update.");
    }

    private static async Task TestFailedUpdate(FakeInstall install)
    {
        await install.InstallAsync();
        var (before, config) = (install.Snapshot(), File.ReadAllText(install.Installation.ConfigPath));
        install.Shared = "2";
        install.Sdk.OnBuild = request =>
        {
            // the first game of the update is already finished
            if (request.Mod is not null) throw new BuildException(BuildError.BuildFailed, "no luck");
        };
        Require((await Fails(() => install.InstallAsync())).Message == "no luck", "The build error was not reported.");
        Require(install.Snapshot() == before && File.ReadAllText(install.Installation.ConfigPath) == config, "A failed update changed the installation.");
        await install.RequireCurrentAsync();

        using var stop = new CancellationTokenSource();
        install.Sdk.OnBuild = _ => stop.Cancel();
        Require(await Fails(() => install.InstallAsync(cancellationToken: stop.Token)) is OperationCanceledException, "A cancelled update did not stop.");
        Require(install.Snapshot() == before, "A cancelled update changed the installation.");

        install.Sdk.OnBuild = null;
        await install.InstallAsync();
        await install.RequireCurrentAsync();
        Require(install.Snapshot() != before, "The update was not installed.");
    }

    private static async Task TestDamagedSdk(FakeInstall install)
    {
        await install.InstallAsync();
        var tool = Path.Combine(install.Installation.SdkDirectory, "tools", "fastgen.exe");
        File.Delete(tool);
        var builds = install.Sdk.Builds.Count;
        await install.InstallAsync();
        Require(File.Exists(tool) && install.Sdk.Builds.Count == builds, "The SDK was not restored on its own.");
        await install.RequireCurrentAsync();
    }

    private static async Task TestSdkRemovedWhileUnpacking(FakeInstall install)
    {
        install.OnCheck = folder => File.Delete(Path.Combine(folder, "tools", "fastgen.exe"));
        var error = await Fails(() => install.InstallAsync());
        // with the integrity code WheelWizard would run this same setup again and again
        Require(InstallFailureCodes.For(error) is null && error.Message.Contains("Security software"), "The reason was not explained: " + error.Message);
        Require(!install.Installation.IsPresent && install.Sdk.Builds.Count == 0, "A damaged SDK was used.");
    }

    private static async Task TestRepair(FakeInstall install)
    {
        await install.InstallAsync(retro: false);
        Require((await install.InspectAsync()).RetroRewind.Status == ProductStatus.Absent, "Retro Rewind is there without an installation.");
        await install.RepairAsync(RetroWfcPayloadMode.Skipped);
        Require(install.Installation.ReadInstallState() is { RetroRewindInstalled: true, RetroWfcPayloadMode: "skipped", RetroWfcPayloadSha256: "" },
            "A repair did not add Retro Rewind.");
        await install.RequireCurrentAsync();

        async Task BuildsAsync(int count, string reason, RetroWfcPayloadMode mode = RetroWfcPayloadMode.Online)
        {
            var before = install.Sdk.Builds.Count;
            await install.RepairAsync(mode);
            Require(install.Sdk.Builds.Count - before == count, $"{reason} needed {install.Sdk.Builds.Count - before} builds.");
            await install.RequireCurrentAsync();
        }

        await BuildsAsync(1, "Turning Retro WFC on");
        await BuildsAsync(0, "Nothing");
        install.PayloadContent = "new payload";
        await BuildsAsync(1, "A new payload");
        FakeSdk.WriteRetroRewind(Path.GetDirectoryName(install.RetroRewind)!, codePul: "new code");
        Require((await install.InspectAsync()).RetroRewind.Status == ProductStatus.CodePulChanged, "A new Code.pul was not noticed.");
        await BuildsAsync(1, "A new Code.pul");
        File.Delete(install.Installation.BaseExecutable);
        await BuildsAsync(1, "A missing base game");

        FakeSdk.Write(Path.Combine(install.RetroRewind, "Tracks", "1.szs"), "track");
        await install.InspectAsync();
        Require(File.ReadAllText(ProductInspector.InstalledPack(install.Installation.RetroDirectory)).Contains("Tracks/1.szs"),
            "A check did not refresh the description of Retro Rewind.");
        await BuildsAsync(0, "A new track");

        var moved = Path.Combine(Path.GetDirectoryName(install.Installation.Root)!, "RetroRewind6");
        RuntimeConfiguration.SetRetroRewindRoot(install.Installation.ConfigPath, moved);
        Require((await install.InspectAsync()).RetroRewind.Status == ProductStatus.InputsMissing, "A missing Retro Rewind folder was not noticed.");
        await BuildsAsync(0, "Another recorded folder");
    }

    private static async Task TestRepairWithoutSdk(FakeInstall install)
    {
        await install.InstallAsync();
        var before = install.Snapshot();
        var description = Path.Combine(install.Installation.SdkDirectory, "sdk.json");
        var content = File.ReadAllText(description);
        File.Delete(description);
        Require(InstallFailureCodes.For(await Fails(() => install.RepairAsync())) == InstallFailureCodes.ToolkitIntegrity, "A missing SDK has no code.");
        File.WriteAllText(description, content);
        Require(install.Snapshot() == before, "A failed repair changed the installation.");

        var state = File.ReadAllText(install.Installation.InstallStatePath);
        File.Delete(install.Installation.InstallStatePath);
        Require((await install.InspectAsync()).Base.Status == ProductStatus.Blocked, "An installation without a state was trusted.");
        Require(InstallFailureCodes.For(await Fails(() => install.RepairAsync())) == InstallFailureCodes.ToolkitIntegrity, "A missing state has no code.");
        File.WriteAllText(install.Installation.InstallStatePath, state);
        await install.RequireCurrentAsync();
    }

    private static async Task TestRejectedInstall(FakeInstall install)
    {
        Require(await Fails(() => install.InstallAsync(mode: RetroWfcPayloadMode.NotApplicable)) is InvalidOperationException,
            "Retro Rewind without a payload decision was accepted.");
        install.Sdk.Refusal = new ToolOutput(2, "This version can't be used.");
        Require((await Fails(() => install.InstallAsync())).Message == "This version can't be used.", "The reason of the translator was lost.");
        Require(!install.Installation.IsPresent && install.Sdk.Builds.Count == 0, "A refused installation left something behind.");
    }
}
