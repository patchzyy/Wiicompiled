using System.Diagnostics;
using System.Security.Cryptography;
using WiiCompiled.Setup.Common;
using WiiCompiled.Setup.Linux;
using Xunit;

namespace WiiCompiled.Setup.Products.Tests;

/// <summary>the extracted disc of the linux setup, with a script that pretends to be nodtool.</summary>
public sealed class DiscExtractionTests : IDisposable
{
    private static readonly string[] Names = ["DATA", "main.dol", "StaticR.rel", ".disc-extracted"];
    private static readonly bool[] All = [true, true, true, true];
    private readonly string _root = Directory.CreateTempSubdirectory("wiicompiled-disc-").FullName;

    // where earlier setups kept the old files while they published a disc
    private string Publication => At(".disc-publication");

    public void Dispose() => Directory.Delete(_root, recursive: true);

    private string At(string name) => Path.Combine(_root, name);

    private static string Hash(ReadOnlySpan<byte> content) => Convert.ToHexString(SHA256.HashData(content)).ToLowerInvariant();

    private void Put(string name, string content) => FakeSdk.Write(At(name == "DATA" ? "DATA/files/course" : name), content);

    private void PutAll(string content)
    {
        foreach (var name in Names) Put(name, content);
    }

    private static void Move(string from, string to)
    {
        if (Directory.Exists(from)) Directory.Move(from, to);
        else File.Move(from, to);
    }

    private string[] Snapshot() => Directory.EnumerateFiles(_root, "*", SearchOption.AllDirectories)
        .Where(path => Path.GetFileName(path) is not (".disc-extraction.lock" or "nodtool" or "pids")).Order(StringComparer.Ordinal)
        .Select(path => Path.GetRelativePath(_root, path) + ":" + File.ReadAllText(path)).ToArray();

    private async Task ExtractAsync(string mode, CancellationToken ct = default)
    {
        var tool = FakeSdk.Write(At("nodtool"), """
            #!/bin/sh
            cd "$(dirname "$0")" || exit 1
            if [ "$1" = info ]; then echo 'Game ID: TEST01'; exit 0; fi
            case "$2" in hang|orphan)
                sleep 30 &
                echo "$$ $!" > pids.new && mv pids.new pids
                [ "$2" = orphan ] && exit 0
                wait ;;
            esac
            mkdir -p "$3/sys" "$3/files/rel"
            printf dol > "$3/sys/main.dol"
            printf rel > "$3/files/rel/StaticR.rel"
            case "$2" in
                exit) exit 7 ;;
                bad-dol) printf bad > "$3/sys/main.dol" ;;
                missing-rel) rm "$3/files/rel/StaticR.rel" ;;
            esac
            """.Replace("\r\n", "\n"));
        if (!OperatingSystem.IsWindows())
            File.SetUnixFileMode(tool, UnixFileMode.UserRead | UnixFileMode.UserWrite | UnixFileMode.UserExecute);
        var release = new ProjectManifest { GameId = "TEST01", Region = "test", DolSha256 = Hash("dol"u8), RelSha256 = Hash("rel"u8) };
        using var lease = DiscTool.OpenAssets(_root);
        using var disc = await DiscTool.ValidateAndExtractAsync(mode, [release], _root, _root, tool, new RecordingReporter(), ct);
        new InstallTransaction(At("setup")).Replace(DiscTool.Replace(_root, disc, keep: false), ct);
    }

    [Theory, InlineData("exit"), InlineData("bad-dol"), InlineData("missing-rel")]
    public async Task AFailedExtractionKeepsTheOldDisc(string mode)
    {
        if (OperatingSystem.IsWindows()) return;
        PutAll("old");
        var before = Snapshot();
        await Assert.ThrowsAnyAsync<Exception>(() => ExtractAsync(mode));
        Assert.Equal(before, Snapshot());

        await ExtractAsync("success");
        Assert.Equal(("dol", "rel"), (File.ReadAllText(At("main.dol")), File.ReadAllText(At("StaticR.rel"))));
        Assert.False(File.Exists(At("DATA/files/course")));
        var extracted = Snapshot();
        // the same disc is only extracted again when one of its files was damaged
        await ExtractAsync("exit");
        File.WriteAllText(At("DATA/sys/main.dol"), "bad");
        await Assert.ThrowsAnyAsync<Exception>(() => ExtractAsync("exit"));
        await ExtractAsync("success");
        Assert.Equal(extracted, Snapshot());
    }

    [Theory, InlineData("hang"), InlineData("orphan")]
    public async Task CancellingEndsNodtoolAndItsChild(string mode)
    {
        if (OperatingSystem.IsWindows()) return;
        PutAll("old");
        var before = Snapshot();
        using var stop = new CancellationTokenSource();
        var extraction = ExtractAsync(mode, stop.Token);
        while (!File.Exists(At("pids")) && !extraction.IsCompleted) await Task.Delay(20);
        stop.Cancel();
        await Assert.ThrowsAnyAsync<OperationCanceledException>(() => extraction.WaitAsync(TimeSpan.FromSeconds(10)));
        Assert.All(File.ReadAllText(At("pids")).Trim().Split(' '), pid => Assert.False(IsRunning(int.Parse(pid))));
        Assert.Equal(before, Snapshot());
    }

    private static bool IsRunning(int pid)
    {
        try
        {
            using var process = Process.GetProcessById(pid);
            // linux keeps a killed orphan as a zombie until its new parent notices
            var status = $"/proc/{pid}/status";
            return !process.HasExited && !(File.Exists(status) && File.ReadAllText(status).Contains("State:\tZ"));
        }
        catch (ArgumentException) { return false; }
    }

    [Fact]
    public async Task ALinkedDiscIsNotReplaced()
    {
        if (OperatingSystem.IsWindows()) return;
        PutAll("old");
        Move(At("DATA"), At("drive"));
        Directory.CreateSymbolicLink(At("DATA"), At("drive"));
        var error = await Assert.ThrowsAsync<IOException>(() => ExtractAsync("success"));
        Assert.Contains(At("DATA"), error.Message);
        Assert.Equal("old", File.ReadAllText(At("drive/files/course")));
    }

    [Fact]
    public async Task ASetupWaitsForTheOneBeforeIt()
    {
        var reporter = new RecordingReporter();
        Task<FileStream> waiting;
        using (DiscTool.OpenAssets(_root))
        {
            Assert.Throws<IOException>(() => DiscTool.OpenAssets(_root));
            waiting = DiscTool.WaitForAssetsAsync(_root, reporter, default);
            Assert.False(waiting.IsCompleted);
        }
        using var lease = await waiting;
        Assert.Single(reporter.Steps);
    }

    [Fact]
    public void OnlyAnAbandonedExtractionIsCleanedUp()
    {
        using var process = Process.GetCurrentProcess();
        var started = process.StartTime.ToUniversalTime().Ticks;
        var (alive, gone) = (new { Pid = process.Id, Started = started }, new { Pid = process.Id, Started = started - 1 });
        string Stage(object? owner)
        {
            var stage = Directory.CreateDirectory(At(".disc-stage-" + Guid.NewGuid().ToString("N"))).FullName;
            if (owner != null) JsonState.Write(Path.Combine(stage, "owner.json"), owner);
            return stage;
        }

        var abandoned = Stage(new { Parent = gone });
        string[] kept = [Stage(null), Stage(new { Parent = alive }), Stage(new { Parent = gone, Child = alive })];
        DiscTool.OpenAssets(_root).Dispose();
        Assert.False(Directory.Exists(abandoned));
        Assert.All(kept, stage => Assert.True(Directory.Exists(stage)));
    }

    /// <summary>what an earlier setup left behind when it was killed after this many moves.</summary>
    private void Interrupt(int moves, bool[] originals, bool committed = false)
    {
        JsonState.Write(Path.Combine(Publication, "journal.json"), new { Committed = committed, Originals = originals });
        for (var i = 0; i < Names.Length; i++)
        {
            if (moves > 2 * i && originals[i]) Move(At(Names[i]), Path.Combine(Publication, Names[i]));
            if (moves > 2 * i + 1) Put(Names[i], "new");
        }
    }

    [Fact]
    public void AnInterruptedPublicationIsUndoneFromEveryStep()
    {
        for (var mask = 0; mask < 16; mask++)
        for (var moves = 0; moves <= 8; moves++)
        {
            if (Directory.Exists(At("DATA"))) Directory.Delete(At("DATA"), recursive: true);
            foreach (var name in Names.Skip(1)) File.Delete(At(name));
            var originals = Names.Select((_, i) => (mask & (1 << i)) != 0).ToArray();
            foreach (var (name, _) in Names.Zip(originals).Where(entry => entry.Second)) Put(name, "old");
            var before = Snapshot();
            Interrupt(moves, originals);
            DiscTool.OpenAssets(_root).Dispose();
            Assert.Equal(before, Snapshot());
        }
    }

    [Fact]
    public void AFinishedPublicationOnlyLosesItsBackups()
    {
        PutAll("new");
        var published = Snapshot();
        PutAll("old");
        Interrupt(8, All, committed: true);
        DiscTool.OpenAssets(_root).Dispose();
        Assert.Equal(published, Snapshot());
    }

    [Fact]
    public void NothingIsMovedWhenAFileIsGone()
    {
        PutAll("old");
        Interrupt(8, All);
        Directory.Delete(At("DATA"), recursive: true);
        Directory.Delete(Path.Combine(Publication, "DATA"), recursive: true);
        var before = Snapshot();
        Assert.Throws<IOException>(() => DiscTool.OpenAssets(_root));
        Assert.Equal(before, Snapshot());
    }

    [Theory, InlineData("broken"), InlineData("""{"Originals":[true,true,true,true]}"""), InlineData("""{"Committed":false,"Originals":[true]}""")]
    public void AnUnreadableJournalChangesNothing(string journal)
    {
        PutAll("old");
        FakeSdk.Write(Path.Combine(Publication, "journal.json"), journal);
        var before = Snapshot();
        Assert.Throws<InvalidDataException>(() => DiscTool.OpenAssets(_root));
        Assert.Equal(before, Snapshot());
    }
}
