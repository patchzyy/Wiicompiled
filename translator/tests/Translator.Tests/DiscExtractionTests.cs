using System.Diagnostics;
using System.Runtime.Versioning;
using System.Security.Cryptography;
using System.Text;
using WiiCompiled.Setup.Common;
using WiiCompiled.Setup.Linux;

namespace Translator.Tests;

public sealed class DiscExtractionTests : IDisposable
{
    private readonly string _root = Path.Combine(Path.GetTempPath(), "disc-extraction-tests-" + Guid.NewGuid().ToString("N"));
    private static readonly string[] Names = ["DATA", "main.dol", "StaticR.rel", ".disc-extracted"];
    private static readonly ProjectManifest Release = new()
    {
        GameId = "TEST01", Region = "test", DolSha256 = Hash("dol"), RelSha256 = Hash("rel")
    };

    public DiscExtractionTests() => Directory.CreateDirectory(_root);

    [Theory]
    [InlineData("exit")]
    [InlineData("bad-dol")]
    [InlineData("bad-rel")]
    [InlineData("missing-dol")]
    [InlineData("missing-rel")]
    [InlineData("info-exit")]
    public async Task FailedExtractionPreservesPriorAssetsAndRetryPublishes(string mode)
    {
        if (OperatingSystem.IsWindows()) return;
        Seed();
        var prior = Snapshot();
        await Assert.ThrowsAnyAsync<Exception>(() => Extract(mode));
        Assert.Equal(prior, Snapshot());
        Assert.Empty(Directory.GetDirectories(_root, ".disc-stage-*"));
        await Extract("success");
        Assert.Equal("dol", File.ReadAllText(Path.Combine(_root, "main.dol")));
        Assert.Equal("rel", File.ReadAllText(Path.Combine(_root, "StaticR.rel")));
        Assert.Equal("course", File.ReadAllText(Path.Combine(_root, "DATA", "files", "course")));
        Assert.Equal("keep", File.ReadAllText(Path.Combine(_root, "unrelated")));
        var published = Snapshot();
        // A valid marker reuses the extraction even when a subsequent extract would fail.
        await Extract("exit");
        Assert.Equal(published, Snapshot());
        Assert.False(Directory.Exists(Path.Combine(_root, ".disc-publication")));
    }

    [Theory]
    [InlineData("hang-info")]
    [InlineData("hang-extract")]
    [InlineData("orphan-info")]
    [InlineData("orphan-extract")]
    public async Task CancellationKillsNodtoolAndChildBeforeReturning(string mode)
    {
        if (OperatingSystem.IsWindows()) return;
        Seed();
        var prior = Snapshot();
        using var cancellation = new CancellationTokenSource();
        var extraction = Extract(mode, cancellation.Token);
        var pidFile = Path.Combine(_root, "pids");
        var workers = new List<(int Pid, long Started)>();
        try
        {
            using var timeout = new CancellationTokenSource(TimeSpan.FromSeconds(15));
            while (!File.Exists(pidFile) || File.ReadAllText(pidFile).Split(' ', StringSplitOptions.RemoveEmptyEntries).Length < 2)
                await Task.Delay(20, timeout.Token);
            var pids = File.ReadAllText(pidFile).Trim().Split(' ').Select(int.Parse).ToArray();
            foreach (var pid in pids)
            {
                using var worker = Process.GetProcessById(pid);
                workers.Add((pid, worker.StartTime.ToUniversalTime().Ticks));
            }
            if (mode.StartsWith("orphan-", StringComparison.Ordinal))
            {
                File.Delete(pidFile);
                while (IsRunning(pids[0])) await Task.Delay(20, timeout.Token);
                Assert.True(IsRunning(pids[1]));
                Assert.False(extraction.IsCompleted);
            }
            cancellation.Cancel();
            await Assert.ThrowsAnyAsync<OperationCanceledException>(() => extraction.WaitAsync(TimeSpan.FromSeconds(10)));
            foreach (var pid in pids) Assert.False(IsRunning(pid));
            Assert.Equal(prior, Snapshot());
            Assert.Empty(Directory.GetDirectories(_root, ".disc-stage-*"));
            await Extract("success");
        }
        finally
        {
            cancellation.Cancel();
            foreach (var (pid, started) in workers.AsEnumerable().Reverse())
                await StopFixtureProcess(pid, started);
            try { await extraction.WaitAsync(TimeSpan.FromSeconds(5)); }
            catch (Exception) { }
        }
    }

    [Fact]
    public async Task SuccessfulWrapperExitStillDrainsDescendantOutput()
    {
        if (OperatingSystem.IsWindows()) return;
        using var timeout = new CancellationTokenSource(TimeSpan.FromSeconds(15));
        await Extract("drain-after-exit", timeout.Token).WaitAsync(TimeSpan.FromSeconds(20));
        Assert.Same(Release, SelectExtracted());
        Assert.Empty(Directory.GetDirectories(_root, ".disc-stage-*"));
    }

    [Fact]
    public async Task RecoveryRetainsStageOwnedBySurvivingProcessGroup()
    {
        if (OperatingSystem.IsWindows()) return;
        var stage = Path.Combine(_root, ".disc-stage-" + Guid.NewGuid().ToString("N"));
        Directory.CreateDirectory(stage);
        var pidFile = Path.Combine(_root, "pids");
        using var wrapper = Process.Start(new ProcessStartInfo("/bin/bash")
        {
            ArgumentList = { "-c", "set -m; sleep 30 & child=$!; printf '%s\\n' \"$child\" > \"$1\"; wait \"$child\"", "fixture", pidFile },
            UseShellExecute = false,
        })!;
        Process? child = null;
        long childStarted = 0;
        var wrapperStarted = wrapper.StartTime.ToUniversalTime().Ticks;
        try
        {
            using var timeout = new CancellationTokenSource(TimeSpan.FromSeconds(10));
            while (!File.Exists(pidFile) || !int.TryParse(File.ReadAllText(pidFile).Trim(), out _))
                await Task.Delay(20, timeout.Token);
            child = Process.GetProcessById(int.Parse(File.ReadAllText(pidFile).Trim()));
            childStarted = child.StartTime.ToUniversalTime().Ticks;
            JsonState.Write(Path.Combine(stage, "owner.json"), new
            {
                Parent = new { Pid = wrapper.Id, Started = wrapperStarted - 1 },
                Child = new { Pid = wrapper.Id, Started = wrapperStarted - 1 },
                Group = child.Id,
            });
            using (DiscTool.OpenAssets(_root)) { }
            Assert.True(Directory.Exists(stage));
            Assert.True(IsRunning(child.Id));
        }
        finally
        {
            if (child is not null)
            {
                await StopFixtureProcess(child.Id, childStarted);
                child.Dispose();
            }
            await StopFixtureProcess(wrapper.Id, wrapperStarted);
        }
        using (DiscTool.OpenAssets(_root)) { }
        Assert.False(Directory.Exists(stage));
    }

    [Fact]
    public async Task PreCancelledOperationDoesNotStartNodtool()
    {
        if (OperatingSystem.IsWindows()) return;
        Seed();
        var prior = Snapshot();
        await Assert.ThrowsAnyAsync<OperationCanceledException>(() => Extract("hang-info", new CancellationToken(true)));
        Assert.False(File.Exists(Path.Combine(_root, "pids")));
        Assert.Equal(prior, Snapshot());
    }

    [Fact]
    public void PathLookupSkipsNonExecutableTool()
    {
        if (OperatingSystem.IsWindows()) return;
        var first = Directory.CreateDirectory(Path.Combine(_root, "first")).FullName;
        var second = Directory.CreateDirectory(Path.Combine(_root, "second")).FullName;
        var blocked = Path.Combine(first, "nodtool");
        var runnable = Path.Combine(second, "nodtool");
        File.WriteAllText(blocked, "");
        File.SetUnixFileMode(blocked, UnixFileMode.UserRead);
        File.WriteAllText(runnable, "");
        File.SetUnixFileMode(runnable, UnixFileMode.UserRead | UnixFileMode.UserExecute);
        Assert.Equal(runnable, DiscTool.ResolveExecutable("nodtool", first + Path.PathSeparator + second));
        Assert.Throws<FileNotFoundException>(() => DiscTool.ResolveExecutable("nodtool", first));
    }

    [Fact]
    public async Task ProcessStartFailurePreservesPriorAssets()
    {
        if (OperatingSystem.IsWindows()) return;
        Seed();
        var prior = Snapshot();
        await Assert.ThrowsAnyAsync<OperationCanceledException>(() => Extract("success", new CancellationToken(true)));
        File.SetUnixFileMode(Path.Combine(_root, "nodtool"), UnixFileMode.UserRead | UnixFileMode.UserWrite);
        await Assert.ThrowsAsync<System.ComponentModel.Win32Exception>(() => Extract("success"));
        Assert.Equal(prior, Snapshot());
    }

    [Fact]
    public async Task BothOutputPipesAreDrainedConcurrently()
    {
        if (OperatingSystem.IsWindows()) return;
        using var timeout = new CancellationTokenSource(TimeSpan.FromSeconds(15));
        await Extract("verbose", timeout.Token);
        Assert.Same(Release, SelectExtracted());
    }

    [Theory]
    [InlineData(0)]
    [InlineData(1)]
    [InlineData(2)]
    [InlineData(3)]
    [InlineData(4)]
    [InlineData(5)]
    [InlineData(6)]
    [InlineData(7)]
    [InlineData(8)]
    public void InterruptedPublicationRestoresAllPriorEntriesBeforeSelection(int moves)
    {
        Seed(clean: true);
        var prior = Snapshot();
        Interrupt(moves, originals: true, committed: false);
        Assert.Same(Release, SelectExtracted());
        Assert.Equal(prior, Snapshot());
        Assert.False(Directory.Exists(Path.Combine(_root, ".disc-publication")));
    }

    [Fact]
    public void InterruptedPublicationWithMissingPriorMarkerRestoresPartialPriorLayout()
    {
        Seed(clean: true);
        File.Delete(Path.Combine(_root, ".disc-extracted"));
        var prior = Snapshot();
        Interrupt(8, originals: true, committed: false, markerMissing: true);
        Assert.Same(Release, SelectExtracted());
        Assert.Equal(prior, Snapshot());
    }

    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public void InterruptedPublicationWithoutPriorAssetsRemovesPartialOutput(bool committed)
    {
        Interrupt(8, originals: false, committed);
        if (committed)
        {
            Assert.Same(Release, SelectExtracted());
            Assert.True(File.Exists(Path.Combine(_root, ".disc-extracted")));
        }
        else
        {
            Assert.Throws<FileNotFoundException>(() => SelectExtracted());
            foreach (var name in Names)
                Assert.False(File.Exists(Path.Combine(_root, name)) || Directory.Exists(Path.Combine(_root, name)));
        }
    }

    [Fact]
    public void CommittedPublicationKeepsNewAssetsAndCleansBackups()
    {
        Seed();
        Interrupt(8, originals: true, committed: true);
        Assert.Same(Release, SelectExtracted());
        Assert.False(Directory.Exists(Path.Combine(_root, ".disc-publication")));
    }

    [Theory]
    [InlineData("sys/main.dol")]
    [InlineData("files/rel/StaticR.rel")]
    public async Task SameSizeCorruptionInDataForcesExtraction(string relativePath)
    {
        if (OperatingSystem.IsWindows()) return;
        await Extract("success");
        File.WriteAllText(Path.Combine(_root, "DATA", relativePath), "bad");
        var prior = Snapshot();
        await Assert.ThrowsAsync<InvalidOperationException>(() => Extract("exit"));
        Assert.Equal(prior, Snapshot());
        await Extract("success");
        Assert.Same(Release, SelectExtracted());
    }

    [Fact]
    public async Task ConcurrentExtractionCannotPublishOrRecoverWhileNodtoolRuns()
    {
        if (OperatingSystem.IsWindows()) return;
        using var cancellation = new CancellationTokenSource(TimeSpan.FromSeconds(15));
        var first = Extract("hang-extract", cancellation.Token);
        try
        {
            while (!File.Exists(Path.Combine(_root, "pids")))
                await Task.Delay(20, cancellation.Token);
            await Assert.ThrowsAsync<IOException>(() => Extract("success"));
            Assert.Throws<IOException>(() => SelectExtracted());
        }
        finally
        {
            cancellation.Cancel();
            await Assert.ThrowsAnyAsync<OperationCanceledException>(() => first);
        }
        await Extract("success");
    }

    [Fact]
    public async Task WrongDestinationTypePreservesPriorData()
    {
        if (OperatingSystem.IsWindows()) return;
        Seed();
        File.Delete(Path.Combine(_root, "StaticR.rel"));
        Directory.CreateDirectory(Path.Combine(_root, "StaticR.rel"));
        var prior = Snapshot();
        await Assert.ThrowsAsync<IOException>(() => Extract("success"));
        Assert.Equal(prior, Snapshot());
        Assert.True(Directory.Exists(Path.Combine(_root, "StaticR.rel")));
    }

    [Theory]
    [InlineData("DATA", false)]
    [InlineData("DATA", true)]
    [InlineData("main.dol", false)]
    [InlineData("main.dol", true)]
    public async Task PublicationRejectsLinkedOriginalsBeforeMovingAssets(string name, bool dangling)
    {
        if (OperatingSystem.IsWindows()) return;
        Seed();
        var live = Path.Combine(_root, name);
        var target = Path.Combine(_root, "target");
        if (name == "DATA")
        {
            Directory.Move(live, target);
            Directory.CreateSymbolicLink(live, dangling ? target + "-absent" : target);
        }
        else
        {
            File.Move(live, target);
            File.CreateSymbolicLink(live, dangling ? target + "-absent" : target);
        }
        var error = await Assert.ThrowsAsync<IOException>(() => Extract("success"));
        Assert.Contains(live, error.Message);
        Assert.NotNull(new FileInfo(live).LinkTarget);
        Assert.False(Directory.Exists(Path.Combine(_root, ".disc-publication")));
        Assert.Equal("old-marker", File.ReadAllText(Path.Combine(_root, ".disc-extracted")));
    }

    [Theory]
    [InlineData("{}")]
    [InlineData("{\"Originals\":[true,true,true,true]}")]
    [InlineData("{\"Committed\":null,\"Originals\":[true,true,true,true]}")]
    [InlineData("{\"Committed\":false}")]
    [InlineData("{\"Committed\":false,\"Originals\":[true,null,true,true]}")]
    [InlineData("{\"Committed\":\"false\",\"Originals\":[true,true,true,true]}")]
    [InlineData("{\"Committed\":false,\"Originals\":[true]}")]
    [InlineData("{\"Committed\":false,\"committed\":true,\"Originals\":[true,true,true,true]}")]
    [InlineData("broken")]
    public void InvalidJournalNeverChangesAssets(string journal)
    {
        Seed(clean: true);
        var root = Path.Combine(_root, ".disc-publication");
        Directory.CreateDirectory(root);
        File.WriteAllText(Path.Combine(root, "journal.json"), journal);
        var prior = Snapshot();
        Assert.Throws<InvalidDataException>(() => SelectExtracted());
        Assert.Equal(prior, Snapshot());
    }

    [Fact]
    public void MissingJournalBlocksConsumption()
    {
        Seed(clean: true);
        Directory.CreateDirectory(Path.Combine(_root, ".disc-publication"));
        Assert.Throws<InvalidDataException>(() => SelectExtracted());
    }

    [Fact]
    public void IncompleteCommittedJournalRetainsBackups()
    {
        Seed();
        Interrupt(8, originals: true, committed: true);
        File.Delete(Path.Combine(_root, "StaticR.rel"));
        var prior = Snapshot();
        Assert.Throws<IOException>(() => DiscTool.OpenAssets(_root));
        Assert.Equal(prior, Snapshot());
    }

    [Fact]
    public void InvalidRecoveryPlanDoesNotPartiallyRollBack()
    {
        Seed(clean: true);
        Interrupt(8, originals: true, committed: false);
        Directory.Delete(Path.Combine(_root, ".disc-publication", "DATA"), true);
        Directory.Delete(Path.Combine(_root, "DATA"), true);
        var prior = Snapshot();
        Assert.Throws<IOException>(() => DiscTool.OpenAssets(_root));
        Assert.Equal(prior, Snapshot());
    }

    [Fact]
    public async Task InstallReclaimsInterruptedMacStagesUnderLease()
    {
        Seed(clean: true);
        var old = Path.Combine(_root, ".extract-stage-99999999");
        var current = Path.Combine(_root, ".shell-extract.aBcd1234");
        var unrelated = Directory.CreateDirectory(Path.Combine(_root, ".shell-extract.personal")).FullName;
        File.WriteAllText(Path.Combine(unrelated, "keep"), "unrelated");
        var prior = Snapshot();
        using (DiscTool.OpenAssets(_root))
        {
            Directory.CreateDirectory(Path.Combine(old, "DATA"));
            Directory.CreateDirectory(Path.Combine(current, "DATA"));
            Assert.Throws<IOException>(() => DiscTool.OpenAssets(_root));
            Assert.True(Directory.Exists(current));
        }
        using (await DiscTool.WaitForAssetsAsync(_root, new DelegatingInstallReporter(_ => { }), CancellationToken.None))
        {
            Assert.False(Directory.Exists(old));
            Assert.False(Directory.Exists(current));
            Assert.True(Directory.Exists(unrelated));
        }
        Assert.Same(Release, SelectExtracted());
        Assert.Equal(prior, Snapshot());
    }

    [Fact]
    public async Task LegacyStageCleanupWaitsForSurvivingNodtool()
    {
        if (OperatingSystem.IsWindows()) return;
        var stage = Directory.CreateDirectory(Path.Combine(_root, ".extract-stage-99999999")).FullName;
        var tool = Path.Combine(_root, "nodtool");
        File.Copy("/bin/sleep", tool);
        using var writer = Process.Start(new ProcessStartInfo(tool, "30") { UseShellExecute = false })!;
        try
        {
            using var lease = DiscTool.OpenAssets(_root);
            Assert.True(Directory.Exists(stage));
        }
        finally
        {
            writer.Kill();
            await writer.WaitForExitAsync();
        }
        using (DiscTool.OpenAssets(_root)) { }
        Assert.False(Directory.Exists(stage));
    }

    [Theory]
    [InlineData("main.dol")]
    [InlineData("StaticR.rel")]
    [InlineData(".data-manifest")]
    [InlineData("previous/main.dol")]
    [InlineData("publication/unrelated")]
    public void ShellStageWithUnexpectedDirectoryIsPreserved(string name)
    {
        var directory = Directory.CreateDirectory(Path.Combine(_root, ".shell-extract.personal", name));
        var file = Path.Combine(directory.FullName, "keep");
        File.WriteAllText(file, "unrelated");
        using var lease = DiscTool.OpenAssets(_root);
        Assert.True(File.Exists(file));
    }

    [Fact]
    public void LiveMacExtractionBlocksRecovery()
    {
        var stage = Directory.CreateDirectory(Path.Combine(_root, $".extract-stage-{Environment.ProcessId}"));
        Assert.Throws<IOException>(() => DiscTool.OpenAssets(_root));
        Assert.True(Directory.Exists(stage.FullName));
    }

    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public void LegacyMacBackupRestoresWithoutMixingReleases(bool publishedData)
    {
        Seed(clean: true);
        var data = Path.Combine(_root, "DATA");
        var prior = Snapshot();
        var backup = Directory.CreateDirectory(Path.Combine(_root, ".previous-extraction-99999999-20260101-120000")).FullName;
        Directory.Move(data, Path.Combine(backup, "DATA"));
        File.Move(Path.Combine(_root, "main.dol"), Path.Combine(backup, "main.dol"));
        if (publishedData)
        {
            File.Move(Path.Combine(_root, "StaticR.rel"), Path.Combine(backup, "StaticR.rel"));
            Directory.CreateDirectory(Path.Combine(data, "sys"));
            File.WriteAllText(Path.Combine(data, "sys", "main.dol"), "other release");
            File.WriteAllText(Path.Combine(_root, ".data-manifest"), "new");
        }
        Assert.Same(Release, SelectExtracted());
        Assert.Equal(prior, Snapshot());
        Assert.False(Directory.Exists(backup));
    }

    [Theory]
    [InlineData("sys/main.dol")]
    [InlineData("files/rel/StaticR.rel")]
    public void DisjointLegacyBackupWithMismatchedBinariesPreservesBothCopies(string binary)
    {
        Seed(clean: true);
        var embedded = Path.Combine(_root, "DATA", binary);
        Directory.CreateDirectory(Path.GetDirectoryName(embedded)!);
        File.WriteAllText(embedded, "different");
        File.WriteAllText(Path.Combine(_root, ".data-manifest"), "restored");
        var backup = Directory.CreateDirectory(Path.Combine(_root, ".previous-extraction-99999999-20260101-120000")).FullName;
        foreach (var name in new[] { "main.dol", "StaticR.rel" })
            File.Move(Path.Combine(_root, name), Path.Combine(backup, name));
        var prior = Snapshot();
        var error = Assert.Throws<IOException>(() => SelectExtracted());
        Assert.Contains(backup, error.Message);
        Assert.Equal(prior, Snapshot());
    }

    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public void InterruptedShellRollbackPreservesRestoredData(bool restoredManifest)
    {
        Seed(clean: true);
        File.WriteAllText(Path.Combine(_root, ".data-manifest"), "original");
        var prior = Snapshot();
        var backup = Directory.CreateDirectory(Path.Combine(_root, ".previous-extraction-99999999-20260101-120000")).FullName;
        foreach (var name in new[] { ".data-manifest", "main.dol", "StaticR.rel" })
        {
            if (restoredManifest && name == ".data-manifest") continue;
            File.Move(Path.Combine(_root, name), Path.Combine(backup, name));
        }
        Assert.Same(Release, SelectExtracted());
        Assert.Equal(prior, Snapshot());
    }

    [Theory]
    [InlineData(null)]
    [InlineData("10x0")]
    public void InvalidShellJournalBlocksCliWithoutChangingAssets(string? bits)
    {
        Seed(clean: true);
        var journal = Directory.CreateDirectory(Path.Combine(_root, ".disc-shell-publication")).FullName;
        if (bits is not null) File.WriteAllText(Path.Combine(journal, "originals"), bits);
        var prior = Snapshot();
        Assert.Throws<InvalidDataException>(() => SelectExtracted());
        Assert.Equal(prior, Snapshot());
    }

    [Fact]
    public void PreservesLegacyBackupWithoutPidForManualRecovery()
    {
        Seed(clean: true);
        var backup = Directory.CreateDirectory(Path.Combine(_root, ".previous-extraction-20260101-120000")).FullName;
        File.WriteAllText(Path.Combine(backup, "main.dol"), "saved");
        var prior = Snapshot();
        var error = Assert.Throws<IOException>(() => DiscTool.OpenAssets(_root));
        Assert.Contains(backup, error.Message);
        Assert.Contains("Move it outside", error.Message);
        Assert.Equal(prior, Snapshot());
    }

    [Fact]
    public async Task InstallWaitsForPreviousLeaseAndRecoversAfterRelease()
    {
        Seed(clean: true);
        var prior = Snapshot();
        var messages = new List<string>();
        Task<FileStream> pending;
        using (DiscTool.OpenAssets(_root))
        {
            Interrupt(8, originals: true, committed: false);
            pending = DiscTool.WaitForAssetsAsync(_root, new DelegatingInstallReporter(messages.Add), CancellationToken.None);
            Assert.False(pending.IsCompleted);
        }
        using var lease = await pending;
        Assert.Single(messages);
        Assert.Equal(prior, Snapshot());
        Assert.Throws<IOException>(() => DiscTool.OpenAssets(_root));
    }

    [Fact]
    public async Task CancelledInstallLeavesExistingLeaseAlone()
    {
        using var lease = DiscTool.OpenAssets(_root);
        using var cancel = new CancellationTokenSource();
        var pending = DiscTool.WaitForAssetsAsync(_root, new DelegatingInstallReporter(_ => { }), cancel.Token);
        cancel.Cancel();
        await Assert.ThrowsAnyAsync<OperationCanceledException>(() => pending);
        Assert.Throws<IOException>(() => DiscTool.OpenAssets(_root));
    }

    [Fact]
    public void LeaseRecoversBeforeConsumptionAndExcludesPublication()
    {
        Seed(clean: true);
        var prior = Snapshot();
        Interrupt(8, originals: true, committed: false);
        using (DiscTool.OpenAssets(_root))
        {
            Assert.Equal(prior, Snapshot());
            Assert.Throws<IOException>(() => DiscTool.OpenAssets(_root));
        }
    }

    [Fact]
    public void OlderLayoutWithoutMarkersRemainsSelectable()
    {
        Seed(clean: true);
        Directory.Delete(Path.Combine(_root, "DATA"), true);
        File.Delete(Path.Combine(_root, ".disc-extracted"));
        Assert.Same(Release, SelectExtracted());
    }

    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public void StageReclamationUsesBothProcessIdentities(bool childAlive)
    {
        var stage = Path.Combine(_root, ".disc-stage-" + Guid.NewGuid().ToString("N"));
        Directory.CreateDirectory(stage);
        using var process = Process.GetCurrentProcess();
        JsonState.Write(Path.Combine(stage, "owner.json"), new
        {
            Parent = new { Pid = process.Id, Started = process.StartTime.ToUniversalTime().Ticks - 1 },
            Child = childAlive ? new { Pid = process.Id, Started = process.StartTime.ToUniversalTime().Ticks } : null
        });
        File.WriteAllText(Path.Combine(stage, "large-disc"), "data");
        using (DiscTool.OpenAssets(_root)) { }
        Assert.Equal(childAlive, Directory.Exists(stage));
        Assert.False(process.HasExited);
    }

    [Fact]
    public async Task StageIsReclaimedOnlyAfterItsActualWriterExits()
    {
        if (OperatingSystem.IsWindows()) return;
        var stage = Path.Combine(_root, ".disc-stage-" + Guid.NewGuid().ToString("N"));
        Directory.CreateDirectory(stage);
        using var parent = Process.GetCurrentProcess();
        using var child = Process.Start(new ProcessStartInfo("/bin/sleep") { ArgumentList = { "120" }, UseShellExecute = false })!;
        try
        {
            JsonState.Write(Path.Combine(stage, "owner.json"), new
            {
                Parent = new { Pid = parent.Id, Started = parent.StartTime.ToUniversalTime().Ticks - 1 },
                Child = new { Pid = child.Id, Started = child.StartTime.ToUniversalTime().Ticks }
            });
            using (DiscTool.OpenAssets(_root)) { }
            Assert.True(Directory.Exists(stage));
            Assert.False(child.HasExited);
        }
        finally
        {
            child.Kill();
            await child.WaitForExitAsync();
        }
        using (DiscTool.OpenAssets(_root)) { }
        Assert.False(Directory.Exists(stage));
    }

    [Fact]
    public void UnknownAndLiveStagesAreNeverReclaimed()
    {
        using var process = Process.GetCurrentProcess();
        foreach (var owner in new object?[] { null, new { Parent = new { Pid = process.Id, Started = process.StartTime.ToUniversalTime().Ticks } } })
        {
            var stage = Path.Combine(_root, ".disc-stage-" + Guid.NewGuid().ToString("N"));
            Directory.CreateDirectory(stage);
            if (owner is not null) JsonState.Write(Path.Combine(stage, "owner.json"), owner);
        }
        using (DiscTool.OpenAssets(_root)) { }
        Assert.Equal(2, Directory.GetDirectories(_root, ".disc-stage-*").Length);
    }

    [Fact]
    public void EveryPartialOriginalLayoutRollsBackAtEveryPublicationBoundary()
    {
        for (var mask = 0; mask < 16; mask++)
        for (var moves = 0; moves <= 8; moves++)
        {
            foreach (var name in Names)
            {
                var path = Path.Combine(_root, name);
                if (Directory.Exists(path)) Directory.Delete(path, true);
                else File.Delete(path);
            }
            Seed(clean: true);
            var flags = Enumerable.Range(0, 4).Select(i => (mask & (1 << i)) != 0).ToArray();
            for (var i = 0; i < 4; i++)
                if (!flags[i])
                {
                    var path = Path.Combine(_root, Names[i]);
                    if (i == 0) Directory.Delete(path, true);
                    else File.Delete(path);
                }
            var prior = Snapshot();
            Interrupt(moves, originals: false, committed: false, flags: flags);
            using (DiscTool.OpenAssets(_root)) { }
            Assert.Equal(prior, Snapshot());
        }
    }

    [Fact]
    public async Task ShellRefusesPendingCliPublicationBeforeStartingNodtool()
    {
        if (OperatingSystem.IsWindows()) return;
        Seed(clean: true);
        Interrupt(3, originals: true, committed: false);
        File.WriteAllText(Path.Combine(_root, "image"), "disc");
        var prior = Snapshot();
        var result = await RunShell();
        Assert.NotEqual(0, result.Code);
        Assert.Contains("CLI disc extraction is active or pending", result.Error);
        Assert.Equal(prior, Snapshot());
    }

    [Theory]
    [InlineData(true)]
    [InlineData(false)]
    public async Task ShellJournalRestoresPartialOriginalsAtEveryPublicationBoundary(bool useCli)
    {
        if (!useCli && OperatingSystem.IsWindows()) return;
        string[] names = ["DATA", ".data-manifest", "main.dol", "StaticR.rel"];
        File.WriteAllText(Path.Combine(_root, "image"), "disc");
        for (var mask = 0; mask < 16; mask++)
        for (var moves = 0; moves <= 8; moves++)
        {
            foreach (var name in names)
            {
                var path = Path.Combine(_root, name);
                if (Directory.Exists(path)) Directory.Delete(path, true);
                else File.Delete(path);
                if ((mask & (1 << Array.IndexOf(names, name))) != 0) WriteEntry(path, name, "old");
            }
            var prior = Snapshot();
            var journal = Path.Combine(_root, ".disc-shell-publication");
            Directory.CreateDirectory(journal);
            File.WriteAllText(Path.Combine(journal, "originals"), string.Concat(Enumerable.Range(0, 4).Select(i => (mask & (1 << i)) != 0 ? "1" : "0")));
            for (var i = 0; i < 4; i++)
            {
                var live = Path.Combine(_root, names[i]);
                if (moves > 2 * i && (mask & (1 << i)) != 0)
                {
                    if (i == 0) Directory.Move(live, Path.Combine(journal, names[i]));
                    else File.Move(live, Path.Combine(journal, names[i]));
                }
                if (moves > 2 * i + 1) WriteEntry(live, names[i], "new");
            }
            await RecoverShellJournal(useCli);
            Assert.Equal(prior, Snapshot());
        }

        static void WriteEntry(string path, string name, string content)
        {
            if (name == "DATA")
            {
                Directory.CreateDirectory(path);
                path = Path.Combine(path, "course");
            }
            File.WriteAllText(path, content);
        }
    }

    [Theory]
    [InlineData("")]
    [InlineData("10")]
    [InlineData("true")]
    public async Task ShellInvalidJournalPreservesAllEntries(string originals)
    {
        if (OperatingSystem.IsWindows()) return;
        Seed(clean: true);
        File.WriteAllText(Path.Combine(_root, "image"), "disc");
        var journal = Path.Combine(_root, ".disc-shell-publication");
        Directory.CreateDirectory(journal);
        File.WriteAllText(Path.Combine(journal, "originals"), originals);
        var prior = Snapshot();
        var result = await RunShell();
        Assert.NotEqual(0, result.Code);
        Assert.Contains("invalid extraction journal", result.Error);
        Assert.Equal(prior, Snapshot());
    }

    [Theory]
    [InlineData(true)]
    [InlineData(false)]
    public async Task ShellCommittedJournalRetainsNewAssets(bool useCli)
    {
        if (!useCli && OperatingSystem.IsWindows()) return;
        Seed(clean: true);
        File.WriteAllText(Path.Combine(_root, "image"), "disc");
        File.WriteAllText(Path.Combine(_root, ".data-manifest"), "new");
        var journal = Path.Combine(_root, ".disc-shell-publication");
        Directory.CreateDirectory(journal);
        File.WriteAllText(Path.Combine(journal, "originals"), "1111");
        File.WriteAllText(Path.Combine(journal, "committed"), "");
        File.WriteAllText(Path.Combine(journal, "main.dol"), "old");
        await RecoverShellJournal(useCli);
        Assert.Equal("dol", File.ReadAllText(Path.Combine(_root, "main.dol")));
        Assert.False(Directory.Exists(journal));
    }

    private async Task RecoverShellJournal(bool useCli)
    {
        if (useCli)
        {
            using var lease = DiscTool.OpenAssets(_root);
        }
        else if (!OperatingSystem.IsWindows())
        {
            var result = await RunShell();
            Assert.NotEqual(0, result.Code);
            Assert.Contains("nodtool could not read", result.Error);
        }
    }

    [UnsupportedOSPlatform("windows")]
    private async Task<(int Code, string Error)> RunShell()
    {
        var directory = new DirectoryInfo(AppContext.BaseDirectory);
        while (directory is not null && !File.Exists(Path.Combine(directory.FullName, "Launcher", "macos", "extract-disc.command")))
            directory = directory.Parent;
        Assert.NotNull(directory);
        var script = Path.Combine(directory!.FullName, "Launcher", "macos", "extract-disc.command");
        var nodtool = Path.Combine(_root, "nodtool");
        File.WriteAllText(nodtool, "#!/bin/sh\nexit 1\n");
        File.SetUnixFileMode(nodtool, UnixFileMode.UserRead | UnixFileMode.UserExecute | UnixFileMode.UserWrite);
        var start = new ProcessStartInfo("/bin/bash")
        {
            ArgumentList = { script, "--game", Path.Combine(_root, "image"), "--assets-dir", _root, "--nodtool", nodtool },
            RedirectStandardOutput = true, RedirectStandardError = true, UseShellExecute = false
        };
        using var process = Process.Start(start)!;
        var stdout = process.StandardOutput.ReadToEndAsync();
        var stderr = process.StandardError.ReadToEndAsync();
        await process.WaitForExitAsync().WaitAsync(TimeSpan.FromSeconds(10));
        await stdout;
        return (process.ExitCode, await stderr);
    }

    private void Interrupt(int moves, bool originals, bool committed, bool markerMissing = false, bool[]? flags = null)
    {
        var journalRoot = Path.Combine(_root, ".disc-publication");
        Directory.CreateDirectory(journalRoot);
        var originalFlags = flags ?? Enumerable.Range(0, 4).Select(i => originals && !(i == 3 && markerMissing)).ToArray();
        JsonState.Write(Path.Combine(journalRoot, "journal.json"), new
        {
            Committed = committed, Originals = originalFlags
        });
        for (var i = 0; i < Names.Length; i++)
        {
            var live = Path.Combine(_root, Names[i]);
            var backup = Path.Combine(journalRoot, Names[i]);
            if (moves > 2 * i && originalFlags[i])
            {
                if (i == 0) Directory.Move(live, backup);
                else File.Move(live, backup);
            }
            if (moves > 2 * i + 1)
            {
                if (i == 0)
                {
                    Directory.CreateDirectory(Path.Combine(live, "files"));
                    File.WriteAllText(Path.Combine(live, "files", "new"), "new");
                }
                else File.WriteAllText(live, i == 1 ? "dol" : i == 2 ? "rel" : "new-marker");
            }
        }
    }

    private ProjectManifest SelectExtracted()
    {
        using var lease = DiscTool.OpenAssets(_root);
        return DiscTool.SelectExtracted([Release], _root);
    }

    private async Task<ProjectManifest> Extract(string mode, CancellationToken token = default)
    {
        var script = Path.Combine(_root, "nodtool");
        if (!File.Exists(script))
        {
            File.WriteAllText(script, """
                #!/bin/sh
                cd "$(dirname "$0")" || exit 1
                if { [ "$1" = "info" ] && { [ "$2" = "hang-info" ] || [ "$2" = "orphan-info" ]; }; } ||
                   { [ "$1" = "extract" ] && { [ "$2" = "hang-extract" ] || [ "$2" = "orphan-extract" ]; }; }; then
                    sleep 30 &
                    child=$!
                    echo "$$ $child" > pids
                    case "$2" in
                        orphan-*) while [ -f pids ]; do sleep .02; done; exit 0 ;;
                    esac
                    wait "$child"
                fi
                if [ "$2" = "drain-after-exit" ]; then
                    (
                        sleep 1
                        if [ "$1" = "info" ]; then
                            echo 'Game ID: TEST01'
                        else
                            mkdir -p "$3/sys" "$3/files/rel"
                            printf dol > "$3/sys/main.dol"
                            printf rel > "$3/files/rel/StaticR.rel"
                            printf course > "$3/files/course"
                        fi
                    ) &
                    exit 0
                fi
                if [ "$2" = "verbose" ]; then
                    i=0
                    while [ "$i" -lt 5000 ]; do
                        printf 'padding-padding-padding-padding-padding-padding-padding-padding\n' >&2
                        if [ "$1" = "info" ]; then printf 'padding-padding-padding-padding-padding-padding-padding-padding\n'; fi
                        i=$((i+1))
                    done
                fi
                if [ "$1" = "info" ]; then
                    [ "$2" = "info-exit" ] && exit 7
                    echo 'Game ID: TEST01'
                    exit 0
                fi
                mkdir -p "$3/sys" "$3/files/rel"
                printf dol > "$3/sys/main.dol"
                printf rel > "$3/files/rel/StaticR.rel"
                printf course > "$3/files/course"
                case "$2" in
                    exit) exit 7 ;;
                    bad-dol) printf bad > "$3/sys/main.dol" ;;
                    bad-rel) printf bad > "$3/files/rel/StaticR.rel" ;;
                    missing-dol) rm "$3/sys/main.dol" ;;
                    missing-rel) rm "$3/files/rel/StaticR.rel" ;;
                esac
                exit 0
                """.Replace("\r\n", "\n"));
            if (!OperatingSystem.IsWindows())
                File.SetUnixFileMode(script, UnixFileMode.UserRead | UnixFileMode.UserWrite | UnixFileMode.UserExecute);
        }
        using var lease = DiscTool.OpenAssets(_root);
        return await DiscTool.ValidateAndExtractAsync(mode, [Release], _root, _root, script,
            new DelegatingInstallReporter(_ => { }), token);
    }

    private void Seed(bool clean = false)
    {
        Directory.CreateDirectory(Path.Combine(_root, "DATA", "files"));
        File.WriteAllText(Path.Combine(_root, "DATA", "files", "old"), "old-course");
        File.WriteAllText(Path.Combine(_root, "main.dol"), clean ? "dol" : "old-dol");
        File.WriteAllText(Path.Combine(_root, "StaticR.rel"), clean ? "rel" : "old-rel");
        File.WriteAllText(Path.Combine(_root, ".disc-extracted"), "old-marker");
        File.WriteAllText(Path.Combine(_root, "unrelated"), "keep");
    }

    private string[] Snapshot() => Directory.EnumerateFiles(_root, "*", SearchOption.AllDirectories)
        .Where(path => !new[] { ".disc-extraction.lock", "nodtool", "pids" }.Contains(Path.GetFileName(path)))
        .Order(StringComparer.Ordinal)
        .Select(path => Path.GetRelativePath(_root, path) + ":" + File.ReadAllText(path)).ToArray();

    private static string Hash(string value) => Convert.ToHexString(SHA256.HashData(Encoding.UTF8.GetBytes(value))).ToLowerInvariant();

    private static bool IsRunning(int pid)
    {
        try
        {
            using var process = Process.GetProcessById(pid);
            if (process.HasExited) return false;
            // Linux can retain a killed orphan as a zombie until its new parent reaps it.
            var status = $"/proc/{pid}/status";
            return !OperatingSystem.IsLinux() || !File.Exists(status) ||
                   !File.ReadAllText(status).Contains("State:\tZ", StringComparison.Ordinal);
        }
        catch (ArgumentException) { return false; }
    }

    private static async Task StopFixtureProcess(int pid, long started)
    {
        try
        {
            using var process = Process.GetProcessById(pid);
            if (process.HasExited || process.StartTime.ToUniversalTime().Ticks != started) return;
            process.Kill(entireProcessTree: true);
            await process.WaitForExitAsync().WaitAsync(TimeSpan.FromSeconds(2));
        }
        catch (ArgumentException) { }
        catch (InvalidOperationException) { }
        catch (TimeoutException) { }
    }

    public void Dispose() => Directory.Delete(_root, recursive: true);
}
