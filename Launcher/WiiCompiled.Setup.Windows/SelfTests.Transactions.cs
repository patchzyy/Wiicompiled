using System.Text.Json;
using WiiCompiled.Setup.Common;
using WiiCompiled.Setup.Products;
using WiiCompiled.Setup.Products.Tests;

namespace WiiCompiled.Setup.Windows;

/// <summary>What an installation may replace, and what it keeps to go back to.</summary>
internal static partial class SelfTests
{
    private static void RegisterTransactionTests(List<string> failures)
    {
        void Installs(string name, Func<FakeInstall, Task> test) => Test(name, () => WithTempDirectory("keep", directory =>
            test(new FakeInstall(directory)).GetAwaiter().GetResult()), failures);

        Installs("A folder with other files is left alone", TestForeignFolder);
        Installs("Files that appear during a first installation stay", TestForeignFilesDuringBuild);
        Installs("Only the old toolchain is taken away", TestForeignToolkit);
        Installs("Going back to the previous release", TestGoingBack);
        Installs("Setup without a new build keeps the previous one", TestPreviousStaysWhole);
        Installs("Broken files are not kept", TestBrokenIsNotKept);
        Installs("Going back after only Retro Rewind's code changed", TestGoingBackToOtherCode);
        Installs("Going forward again with newer code", TestGoingForwardWithNewerCode);
        Installs("Going back remembers the release the player left", TestLeftVersion);
        Installs("A restored game can be updated again", TestUpdatingRestored);
        Installs("A restored game notices later changes", TestRestoredWithLaterChanges);
        Installs("Going back needs the same Retro Rewind files", TestGoingBackWithOtherFiles);
        Installs("Going back needs the saved code files", TestGoingBackWithoutSavedCode);
        Installs("A failed way back changes nothing", TestFailedGoingBack);
        Installs("A damaged previous build is refused", TestDamagedPrevious);
        Installs("Going back to a release with the old toolchain", TestGoingBackToOldRelease);
        Test("A removal is undone", TestRemovalRollback, failures);
        Test("An interrupted update of an older setup is undone", TestOlderJournal, failures);
        Test("Interrupted keeping is finished", TestInterruptedKeeping, failures);
    }

    private static async Task TestForeignFolder(FakeInstall install)
    {
        var root = install.Installation.Root;
        // the program alone doesn't prove that a setup made this folder
        foreach (var file in new[] { "Base/photo.png", "Base/WiiCompiled.exe", "Toolkit/notes.txt", "Sdk/mine.txt", "GameAssets/mine.txt", "licenses/mine.txt" })
            FakeSdk.Write(Path.Combine(root, file), "mine");
        var before = install.Snapshot();
        var error = await Fails(() => install.InstallAsync());
        Require(error.Message.Contains("already has other files"), "The reason was not explained: " + error.Message);
        Require(install.Snapshot() == before && install.Sdk.Builds.Count == 0 &&
                PortableRoot.TryFind(root) is null, "A refused installation changed something.");

        foreach (var folder in Directory.GetDirectories(root)) Directory.Delete(folder, recursive: true);
        await install.InstallAsync();
        await install.RequireCurrentAsync();
    }

    private static async Task TestForeignFilesDuringBuild(FakeInstall install)
    {
        var mine = Path.Combine(install.Installation.BaseDirectory, "mine.txt");
        install.Sdk.OnBuild = _ => FakeSdk.Write(mine, "mine");
        Require((await Fails(() => install.InstallAsync())).Message.Contains("already has other files"), "New files were not noticed.");
        Require(File.ReadAllText(mine) == "mine" && !install.Installation.IsPresent, "New files were replaced.");
        install.RequireNoScratch();
    }

    private static async Task TestForeignToolkit(FakeInstall install)
    {
        await install.InstallAsync();
        var mine = FakeSdk.Write(Path.Combine(install.Installation.Root, "Toolkit", "notes.txt"), "mine");
        install.Shared = "2";
        await install.InstallAsync();
        Require(File.Exists(mine), "A folder no setup made was taken away.");
    }

    private static async Task TestGoingBack(FakeInstall install)
    {
        await install.InstallAsync();
        Require((await Fails(install.RestoreAsync)).Message.Contains("no previous build"), "A first installation has a previous build.");
        var first = install.Snapshot(kept: false);
        install.Shared = "2";
        install.PayloadContent = "new payload";
        await install.InstallAsync();
        await install.RequireCurrentAsync();
        var second = install.Snapshot(kept: false);
        Require(first != second, "The update was not installed.");

        var builds = install.Sdk.Builds.Count;
        await install.RestoreAsync();
        await install.RequireCurrentAsync();
        Require(install.Snapshot(kept: false) == first, "The previous release did not come back whole.");
        Require(File.ReadAllText(ProductInspector.InstalledPayload(install.Installation.RetroDirectory)!) == "payload",
            "The previous game has another payload than it was built with.");
        await install.RestoreAsync();
        await install.RequireCurrentAsync();
        Require(install.Snapshot(kept: false) == second && install.Sdk.Builds.Count == builds, "Going back can't be undone.");

        var settings = FakeSdk.Write(Path.Combine(install.Installation.BaseDirectory, "config", "input.toml"), "mine");
        await install.RestoreAsync();
        Require(File.ReadAllText(settings) == "mine", "Going back lost the player's settings.");
        Require(install.Integrations.SequenceEqual([true, false, false, false, false]), "Going back was not integrated as an update.");
    }

    private static async Task TestPreviousStaysWhole(FakeInstall install)
    {
        await install.InstallAsync();
        var first = install.Snapshot(kept: false);

        // only Retro Rewind is replaced, and then only the SDK below both games
        install.PayloadContent = "new payload";
        await install.RepairAsync();
        var builds = install.Sdk.Builds.Count;
        install.SdkNote = "changes no game";
        await install.InstallAsync();
        await install.InstallAsync();
        Require(install.Sdk.Builds.Count == builds, "An SDK without changes for the games built them again.");
        await install.RestoreAsync();
        await install.RequireCurrentAsync();
        Require(install.Snapshot(kept: false) == first, "The previous build came back with parts of another release.");
    }

    private static async Task TestBrokenIsNotKept(FakeInstall install)
    {
        var installation = install.Installation;
        await install.InstallAsync();
        var first = FakeSdk.Hash(installation.RetroExecutable);
        install.PayloadContent = "new payload";
        await install.RepairAsync();

        File.Delete(installation.BaseExecutable);
        await install.RepairAsync();
        Directory.Delete(installation.BaseDirectory, recursive: true);
        await install.RepairAsync();
        File.Delete(Path.Combine(installation.SdkDirectory, "tools", "fastgen.exe"));
        await install.InstallAsync();
        var game = FakeSdk.Hash(installation.BaseExecutable);

        await install.RestoreAsync();
        await install.RequireCurrentAsync();
        Require(FakeSdk.Hash(installation.RetroExecutable) == first && FakeSdk.Hash(installation.BaseExecutable) == game,
            "A broken file took the place of the previous build.");
    }

    /// <summary>Two builds of one release that only differ in Code.pul, and the older one's files.</summary>
    private static async Task<string> UpdateCode(FakeInstall install)
    {
        FakeSdk.Write(Path.Combine(install.RetroRewind, "Tracks", "1.szs"), "track");
        await install.InstallAsync();
        var first = install.Snapshot(kept: false);
        install.WriteCode("new code");
        install.PayloadContent = "new payload";
        await install.RepairAsync();
        await install.RequireCurrentAsync();
        return first;
    }

    private static async Task TestGoingBackToOtherCode(FakeInstall install)
    {
        var first = await UpdateCode(install);
        var (pack, builds) = (install.RetroSnapshot(), install.Sdk.Builds.Count);
        var retro = install.Installation.RetroDirectory;
        await install.RequireSavedCodeAsync(false);

        await install.RestoreAsync();
        var restored = install.Snapshot();
        Require(install.Snapshot(kept: false) == first, "The previous game did not come back with its own description.");
        Require(File.ReadAllText(Path.Combine(retro, "inputs", "files", "RetroRewind6", "Binaries", "Code.pul")) == "code" &&
                File.ReadAllText(ProductInspector.InstalledPayload(retro)!) == "payload", "The previous game lost what it was built from.");

        // neither a check nor a start may undo it
        for (var i = 0; i < 2; i++)
        {
            await install.RequireCurrentAsync();
            await install.RequireSavedCodeAsync(true);
        }
        Require(install.Snapshot() == restored && install.RetroSnapshot() == pack && install.Sdk.Builds.Count == builds,
            "A check changed the restored game or the player's Retro Rewind.");

        await install.RestoreAsync();
        await install.RequireCurrentAsync();
        await install.RequireSavedCodeAsync(false);
        await install.RestoreAsync();
        await install.RequireSavedCodeAsync(true);

        // the folder has the code of this build again, so it is a normal one
        install.WriteCode("code");
        await install.RequireCurrentAsync();
        await install.RequireSavedCodeAsync(false);
        Require(install.Snapshot(kept: false) == first, "The game still counts as restored.");
    }

    private static async Task TestGoingForwardWithNewerCode(FakeInstall install)
    {
        await UpdateCode(install);
        install.WriteVersion("2.0.0");
        await install.RestoreAsync();
        install.WriteCode("newest code");

        // the newer build needs its saved code now too, but it is still the one the player left
        await install.RestoreAsync();
        await install.RequireCurrentAsync();
        await install.RequireSavedCodeAsync(true);
        await install.RequireRestoredAsync(game: false, retro: true, "2.0.0", leftVersion: null);

        await install.RestoreAsync();
        await install.RequireSavedCodeAsync(true);
        await install.RequireRestoredAsync(game: false, retro: true, ProductInfo.Version, leftVersion: "2.0.0");
    }

    private static async Task TestLeftVersion(FakeInstall install)
    {
        await install.InstallAsync();
        install.WriteVersion("1.0.0");
        install.Shared = "2";
        await install.InstallAsync();
        install.WriteVersion("2.0.0");
        await install.RequireRestoredAsync(game: false, retro: false, "2.0.0", leftVersion: null);

        await install.RestoreAsync();
        await install.RequireRestoredAsync(game: true, retro: true, "1.0.0", leftVersion: "2.0.0");
        await install.RestoreAsync();
        await install.RequireRestoredAsync(game: false, retro: false, "2.0.0", leftVersion: null);

        // an update the player asks for ends it, also when there is nothing to build
        var builds = install.Sdk.Builds.Count;
        await install.RestoreAsync();
        await install.RepairAsync();
        await install.RequireRestoredAsync(game: false, retro: false, "1.0.0", leftVersion: null);
        await install.RestoreAsync();
        await install.RequireRestoredAsync(game: true, retro: true, "2.0.0", leftVersion: "1.0.0");
        await install.InstallAsync();
        await install.RequireRestoredAsync(game: false, retro: false, ProductInfo.Version, leftVersion: null);
        Require(install.Sdk.Builds.Count == builds, "A current game was built again.");
    }

    private static async Task TestUpdatingRestored(FakeInstall install)
    {
        await UpdateCode(install);
        await install.RestoreAsync();
        var (pack, builds) = (install.RetroSnapshot(), install.Sdk.Builds.Count);
        foreach (var update in (Func<Task>[])[() => install.RepairAsync(), () => install.InstallAsync()])
        {
            await update();
            await install.RequireCurrentAsync();
            await install.RequireSavedCodeAsync(false);
            Require(install.Sdk.Builds.Count == ++builds && RetroRewindPack.Read(ProductInspector.InstalledPack(install.Installation.RetroDirectory))
                .CodePulSha256 == FakeSdk.Hash(Path.Combine(install.RetroRewind, "Binaries", "Code.pul")), "The update did not use the player's Retro Rewind.");

            // the restored build was kept in turn
            await install.RestoreAsync();
            await install.RequireSavedCodeAsync(true);
        }
        Require(install.RetroSnapshot() == pack, "The player's Retro Rewind was changed.");
    }

    private static async Task TestRestoredWithLaterChanges(FakeInstall install)
    {
        await UpdateCode(install);
        await install.RestoreAsync();
        var before = install.Snapshot();

        install.WriteCode("newest code");
        Require((await install.InspectAsync()).RetroRewind.Status == ProductStatus.CodePulChanged, "A later update was not offered.");
        install.WriteCode("new code");
        await install.RequireSavedCodeAsync(true);

        var track = Path.Combine(install.RetroRewind, "Tracks", "1.szs");
        File.WriteAllText(track, "new track");
        Require((await install.InspectAsync()).RetroRewind.ActionRequired, "Another track was accepted.");
        File.WriteAllText(track, "track");
        await install.RequireSavedCodeAsync(true);

        var saved = Path.Combine(install.Installation.RetroDirectory, "inputs", "files", "RetroRewind6", "Binaries", "Code.pul");
        File.WriteAllText(saved, "damage");
        Require((await install.InspectAsync()).RetroRewind.ActionRequired, "A damaged code file was accepted.");
        File.WriteAllText(saved, "code");
        Require(install.Snapshot() == before, "A check changed the restored game.");
    }

    private static async Task TestGoingBackWithOtherFiles(FakeInstall install)
    {
        await UpdateCode(install);
        var before = install.Snapshot();
        var track = Path.Combine(install.RetroRewind, "Tracks", "1.szs");
        var added = Path.Combine(install.RetroRewind, "Tracks", "2.szs");

        async Task RequireRefused()
        {
            var pack = install.RetroSnapshot();
            Require((await Fails(install.RestoreAsync)).Message.Contains("can't be used"), "Other Retro Rewind files were accepted.");
            Require(install.Snapshot() == before && install.RetroSnapshot() == pack, "A refused attempt changed something.");
            install.RequireNoScratch();
        }

        // also when the code is the one of the previous build
        foreach (var code in new[] { "new code", "code" })
        {
            install.WriteCode(code);
            File.WriteAllText(track, "new track");
            await RequireRefused();
            File.Delete(track);
            await RequireRefused();
            File.WriteAllText(track, "track");
            File.WriteAllText(added, "track");
            await RequireRefused();
            File.Delete(added);
        }
        await install.RestoreAsync();
        await install.RequireCurrentAsync();
        await install.RequireSavedCodeAsync(false);
    }

    private static async Task TestGoingBackWithoutSavedCode(FakeInstall install)
    {
        await UpdateCode(install);
        var kept = PreviousBuild.Find(install.Installation.Root)!.Items.Single(item => item.Name == "RetroRewind").Kept!;
        foreach (var file in new[] { "inputs/files/RetroRewind6/Binaries/Code.pul", "inputs/files/RetroRewind6/xml/RetroRewind6.xml", "inputs/payload.bin" })
        {
            var path = Path.Combine(kept, file);
            var content = File.ReadAllText(path);
            foreach (var spoil in (Action[])[() => File.WriteAllText(path, "damage"), () => File.Delete(path)])
            {
                spoil();
                var before = install.Snapshot();
                var error = await Fails(install.RestoreAsync);
                Require(error.Message.Contains("can't be used") && InstallFailureCodes.For(error) is null, $"{file} was not checked: {error.Message}");
                Require(install.Snapshot() == before, "A refused attempt changed the installation.");
            }
            File.WriteAllText(path, content);
        }
        await install.RestoreAsync();
        await install.RequireSavedCodeAsync(true);
    }

    private static async Task TestFailedGoingBack(FakeInstall install)
    {
        await UpdateCode(install);
        var (before, pack) = (install.Snapshot(), install.RetroSnapshot());
        // an open file can't be moved, and the state comes after the game
        using (File.OpenRead(install.Installation.InstallStatePath))
            Require(await Fails(install.RestoreAsync) is IOException or UnauthorizedAccessException, "It failed before anything was moved.");
        Require(install.Snapshot() == before && install.RetroSnapshot() == pack, "A failed attempt changed something.");
        await install.RequireCurrentAsync();
        await install.RequireSavedCodeAsync(false);
        await install.RestoreAsync();
        await install.RequireSavedCodeAsync(true);
    }

    private static async Task TestDamagedPrevious(FakeInstall install)
    {
        await install.InstallAsync();
        install.Shared = "2";
        await install.InstallAsync();
        var kept = PreviousBuild.Find(install.Installation.Root)!.Items.Single(item => item.Name == "Base").Kept!;
        File.AppendAllText(Path.Combine(kept, "WiiCompiled.exe"), "damage");
        var installed = install.Snapshot(kept: false);
        var error = await Fails(install.RestoreAsync);
        // the integrity code would make WheelWizard run setup again
        Require(error.Message.Contains("can't be used") && InstallFailureCodes.For(error) is null, "A damaged build was accepted: " + error.Message);
        Directory.Delete(kept, recursive: true);
        Require((await Fails(install.RestoreAsync)).Message.Contains("Base is missing"), "An incomplete build was accepted.");
        Require(install.Snapshot(kept: false) == installed && install.Installation.ReadInstallState()!.LeftVersion is null &&
                !File.Exists(Path.Combine(install.Installation.RetroDirectory, "restored.json")), "A refused attempt changed the installation.");
        await install.RequireCurrentAsync();
    }

    private static async Task TestGoingBackToOldRelease(FakeInstall install)
    {
        WriteOldInstallation(install);
        install.WriteVersion("0.9.0");
        var old = install.Snapshot(kept: false);
        await install.InstallAsync();
        await install.RequireCurrentAsync();
        // it kept no code files to run with
        var before = install.Snapshot();
        install.WriteCode("new code");
        Require((await Fails(install.RestoreAsync)).Message.Contains("Retro Rewind changed") && install.Snapshot() == before,
            "Another Code.pul was accepted.");
        install.WriteCode("code");
        await install.RestoreAsync();
        install.RequireNoScratch();
        Require(install.Snapshot(kept: false) == old, "The old release did not come back whole.");
        Require(install.Installation.ReadInstallState()!.LeftVersion == ProductInfo.Version,
            "The release the player left was not remembered.");

        await install.RestoreAsync();
        await install.RequireCurrentAsync();
        await install.RequireRestoredAsync(game: false, retro: false, ProductInfo.Version, leftVersion: null);
        await install.RestoreAsync();
        Require(install.Snapshot(kept: false) == old, "The old release did not come back a second time.");

        await install.InstallAsync();
        await install.RequireCurrentAsync();
        Require(install.Sdk.Builds.Count == 4, "The old release was not replaced again.");
    }

    private static void TestRemovalRollback() => WithTempDirectory("removal", parent =>
    {
        var install = Path.Combine(parent, "install");
        var folder = Path.GetDirectoryName(FakeSdk.Write(Path.Combine(install, "Old", "file.txt"), "old"))!;
        var file = FakeSdk.Write(Path.Combine(install, "old.json"), "old");
        InstallTransaction Publish()
        {
            var transaction = InstallTransaction.Begin(install, null, InstallTransactionEntry.Removal(folder), InstallTransactionEntry.Removal(file));
            transaction.Publish();
            Require(!Directory.Exists(folder) && !File.Exists(file), "The paths were not removed.");
            return transaction;
        }

        Publish().Dispose();
        Require(File.ReadAllText(Path.Combine(folder, "file.txt")) == "old" && File.ReadAllText(file) == "old", "A removal was not undone.");
        using (var transaction = Publish()) transaction.Commit();
        Require(!Directory.Exists(folder) && !File.Exists(file) && Directory.GetFileSystemEntries(parent).Length == 1, "A removal was not finished.");
    });

    /// <summary>The journal exactly as released setups write it, stopped after the first move.</summary>
    private static void TestOlderJournal() => WithTempDirectory("journal", parent =>
    {
        var root = InstallOperationPaths.NormalizeRoot(Path.Combine(parent, "install"));
        var id = Guid.NewGuid();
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
                    PreparedPath = Path.Combine(parent, "prepared"), DestinationPath = Path.Combine(root, "Base"),
                    BackupPath = Path.Combine(work, "backup", "0000"), Kind = 0, OriginalExisted = true
                }
            },
            RuntimeConfigMutationPlanned = false, RuntimeConfigExisted = false, RuntimeConfigContents = (byte[]?)null
        }));
        using var operation = InstallOperationLock.Acquire(root);
        Require(File.Exists(Path.Combine(root, "Base", "old.txt")) && !File.Exists(Path.Combine(root, "Base", "new.txt")) &&
                !Directory.Exists(work) && !File.Exists(InstallOperationPaths.GetJournalPath(root)), "The old game was not restored.");
    });

    private static void TestInterruptedKeeping() => WithTempDirectory("keeping", parent =>
    {
        var install = Path.Combine(parent, "install");
        var live = Path.Combine(install, "Base");
        FakeSdk.Write(Path.Combine(live, "game.txt"), "1");
        void Replace(string content)
        {
            var prepared = Path.Combine(parent, "prepared");
            FakeSdk.Write(Path.Combine(prepared, "game.txt"), content);
            using var transaction = InstallTransaction.Begin(install, null, InstallTransactionEntry.Directory(prepared, live));
            transaction.Publish();
            transaction.Commit(ReplacedFiles.KeepAsPrevious);
        }

        Replace("2");
        var older = PreviousBuild.Find(install)!.Folder;
        using (File.OpenRead(Path.Combine(older, "0000", "game.txt")))
        {
            Replace("3");
            // as if the setup had been stopped before this move
            var newer = Directory.GetDirectories(install, ".mkwc-previous-*").Single(folder => folder != older);
            var work = Directory.GetDirectories(parent, ".mkwc-transaction-*").Single();
            Directory.Move(Path.Combine(newer, "0000"), Path.Combine(work, "backup", "0000"));
            try
            {
                InstallOperationLock.Acquire(install).Dispose();
                throw new Exception("An unfinished operation was ignored.");
            }
            catch (IOException) { }
        }

        InstallOperationLock.Acquire(install).Dispose();
        var kept = PreviousBuild.Find(install)!.Items.Single();
        Require(Directory.GetDirectories(install, ".mkwc-previous-*").Length == 1 && File.ReadAllText(Path.Combine(kept.Kept!, "game.txt")) == "2" &&
                File.ReadAllText(Path.Combine(live, "game.txt")) == "3", "The previous build was not kept.");
        Require(Directory.GetDirectories(parent, ".mkwc-transaction-*").Length == 0, "The finished operation left its files behind.");
    });
}
