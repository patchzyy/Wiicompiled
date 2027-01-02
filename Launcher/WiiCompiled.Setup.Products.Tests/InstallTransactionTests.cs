using System.Text.Json.Nodes;
using WiiCompiled.Setup.Common;
using WiiCompiled.Setup.Linux;
using Xunit;

namespace WiiCompiled.Setup.Products.Tests;

public sealed class InstallTransactionTests : IDisposable
{
    private const string Id = "0123456789abcdef0123456789abcdef";
    private readonly string _root = Directory.CreateTempSubdirectory("wiicompiled-transaction-").FullName;

    private string Data => Path.Combine(_root, "data");
    private string Journal => Path.Combine(Data, "install-transaction.json");
    private string Previous => Path.Combine(Data, "previous-install.json");

    // every command of the setup makes a new one
    private InstallTransaction Transaction => new(Data);

    public void Dispose() => Directory.Delete(_root, recursive: true);

    private string At(string name) => Path.Combine(_root, name);
    private string Sibling(string name, string kind, string id = Id) => At($".{name}.{id}.{kind}");

    private string Write(string folder, string text)
    {
        FakeSdk.Write(Path.Combine(folder, "game"), text);
        return folder;
    }

    private string Game(string name) => File.ReadAllText(Path.Combine(At(name), "game"));

    private Replacement Update(string name, string text, bool keep = true) => new(At(name), Write(At("build-" + name), text), keep);

    private string[] Snapshot() => Directory.EnumerateFiles(_root, "*", SearchOption.AllDirectories).Order(StringComparer.Ordinal)
        .Select(path => Path.GetRelativePath(_root, path) + ": " + File.ReadAllText(path)).ToArray();

    private static void Move(string from, string to)
    {
        if (Directory.Exists(from)) Directory.Move(from, to);
        else File.Move(from, to);
    }

    private static object Entry(string live, bool existed, bool replaced) => new { Live = live, Existed = existed, Replaced = replaced, Keep = true };

    [Fact]
    public void AnInterruptedOneIsUndoneFromEveryStep()
    {
        for (var moves = -1; moves <= 6; moves++)
        {
            Write(At("base"), "old base");
            Write(At("moved"), "old folder");
            FakeSdk.Write(At("state.json"), "old state");
            var before = Snapshot();

            JsonState.Write(Journal, new
            {
                Id, Publishing = moves >= 0, Restoring = false,
                Entries = new[]
                {
                    Entry(At("base"), true, true), Entry(At("retro"), false, true), Entry(At("moved"), true, false), Entry(At("state.json"), true, true)
                }
            });
            Write(Sibling("base", "new"), "new base");
            // killed while the files were still copied
            if (moves >= 0)
            {
                Write(Sibling("retro", "new"), "new retro");
                FakeSdk.Write(Sibling("state.json", "new"), "new state");
            }
            (string From, string To)[] steps =
            [
                (At("base"), Sibling("base", "old")), (Sibling("base", "new"), At("base")), (Sibling("retro", "new"), At("retro")),
                (At("moved"), Sibling("moved", "old")), (At("state.json"), Sibling("state.json", "old")), (Sibling("state.json", "new"), At("state.json"))
            ];
            foreach (var (from, to) in steps.Take(Math.Max(moves, 0))) Move(from, to);

            Assert.True(Transaction.IsPending);
            Transaction.Recover();
            Assert.Equal(before, Snapshot());
            Assert.False(Directory.Exists(At("retro")));
        }
    }

    [Fact]
    public void AnInterruptedRollbackCanBeDoneAgain()
    {
        Write(At("base"), "1");
        Transaction.Replace([Update("base", "2")], default);
        for (var moves = 0; moves <= 3; moves++)
        {
            var before = Snapshot();
            var older = JsonNode.Parse(File.ReadAllText(Previous))!;
            var kept = Sibling("base", "old", (string)older["Id"]!);
            JsonState.Write(Journal, new
            {
                Id, Publishing = moves > 0, Restoring = true, Entries = new[] { Entry(At("base"), true, true) }, Older = older
            });
            (string From, string To)[] steps = [(kept, Sibling("base", "new")), (At("base"), Sibling("base", "old")), (Sibling("base", "new"), At("base"))];
            foreach (var (from, to) in steps.Take(moves)) Move(from, to);
            Transaction.Recover();
            Assert.Equal(before, Snapshot());
        }
        Transaction.RollBack();
        Assert.Equal("1", Game("base"));
    }

    [Fact]
    public void OnlyTheLastVersionIsKept()
    {
        Write(At("base"), "1");
        Transaction.Replace([Update("base", "2")], default);
        Transaction.Replace([Update("base", "3"), Update("retro", "3")], default);
        Assert.Equal(["2"], Kept());

        Transaction.RollBack();
        Assert.Equal("2", Game("base"));
        Assert.False(Directory.Exists(At("retro")));
        Transaction.RollBack();
        Assert.Equal(("3", "3"), (Game("base"), Game("retro")));
        Assert.Equal(["2"], Kept());

        Transaction.Discard();
        Assert.Empty(Kept());
        Assert.Throws<InvalidOperationException>(() => Transaction.RollBack());
        Assert.Equal(("3", "3"), (Game("base"), Game("retro")));

        string[] Kept() => Directory.EnumerateDirectories(_root, ".*").Select(folder => File.ReadAllText(Path.Combine(folder, "game"))).ToArray();
    }

    [Fact]
    public void ASmallChangeKeepsThePreviousVersion()
    {
        Write(At("base"), "1");
        Write(At("config"), "1");
        Transaction.Replace([Update("base", "2"), Update("config", "2", keep: false)], default);
        Transaction.Replace([Update("config", "3", keep: false)], default);
        Assert.Single(Directory.EnumerateDirectories(_root, ".*"));
        Transaction.RollBack();
        Assert.Equal(("1", "3"), (Game("base"), Game("config")));
    }

    [Fact]
    public void ABrokenVersionOnlyAddsToTheKeptOne()
    {
        foreach (var name in new[] { "base", "retro", "disc" }) Write(At(name), "1");
        Transaction.Replace([Update("retro", "2")], default);
        // the kept version never had another base or disc than this one
        Transaction.Replace([Update("base", "2"), Update("retro", "3"), Update("disc", "2"), Update("added", "1")], default, isVersion: false);
        Assert.Equal(["1", "1", "1"], Directory.EnumerateDirectories(_root, ".*").Select(folder => File.ReadAllText(Path.Combine(folder, "game"))));

        Transaction.RollBack();
        Assert.Equal(("1", "1", "1"), (Game("base"), Game("retro"), Game("disc")));
        Assert.False(Directory.Exists(At("added")));
        Transaction.RollBack();
        Assert.Equal(("2", "3", "2", "1"), (Game("base"), Game("retro"), Game("disc"), Game("added")));
        Assert.Equal(3, Directory.EnumerateDirectories(_root, ".*").Count());
    }

    [Fact]
    public void ABrokenVersionAloneIsNotKept()
    {
        Write(At("base"), "1");
        Transaction.Replace([Update("base", "2")], default, isVersion: false);
        Assert.Equal("2", Game("base"));
        Assert.Empty(Directory.EnumerateDirectories(_root, ".*"));
        Assert.Throws<InvalidOperationException>(() => Transaction.RollBack());
    }

    [Fact]
    public void AnAdditionSurvivesInterruptions()
    {
        const string older = "fedcba9876543210fedcba9876543210", next = "00112233445566778899aabbccddeeff";
        Write(At("base"), "2");
        Write(At("retro"), "3");
        Write(Sibling("base", "old"), "1");
        // the broken one was already deleted when the cleanup was killed
        Write(Sibling("retro", "old", older), "1");
        JsonState.Write(Previous, new
        {
            Id, Publishing = true, Adds = true, Entries = new[] { Entry(At("base"), true, true), Entry(At("retro"), true, true) },
            Older = new { Id = older, Publishing = true, Entries = new[] { Entry(At("retro"), true, true) } }
        });
        Transaction.Recover();
        var before = Snapshot();
        Transaction.Recover();
        Assert.Equal(before, Snapshot());

        // a rollback that was killed puts every file back under the name it was kept with
        var kept = JsonNode.Parse(File.ReadAllText(Previous))!;
        JsonState.Write(Journal, new
        {
            Id = next, Restoring = true, Entries = new[] { Entry(At("retro"), true, true), Entry(At("base"), true, true) }, Older = kept
        });
        Move(Sibling("retro", "old", older), Sibling("retro", "new", next));
        Move(Sibling("base", "old"), Sibling("base", "new", next));
        Transaction.Recover();
        Assert.Equal(before, Snapshot());
        Transaction.RollBack();
        Assert.Equal(("1", "1"), (Game("base"), Game("retro")));
    }

    [Fact]
    public void CleaningUpIsFinishedLater()
    {
        Write(At("base"), "2");
        Write(Sibling("base", "old"), "1");
        const string older = "fedcba9876543210fedcba9876543210";
        Write(Sibling("base", "old", older), "0");
        JsonState.Write(Previous, new
        {
            Id, Publishing = true, Entries = new[] { Entry(At("base"), true, true) },
            Older = new { Id = older, Publishing = true, Entries = new[] { Entry(At("base"), true, true) } }
        });
        Transaction.Recover();
        Assert.False(Directory.Exists(Sibling("base", "old", older)));
        Transaction.RollBack();
        Assert.Equal("1", Game("base"));
    }

    [Fact]
    public void FoldersOfTheUserAreLeftAlone()
    {
        string[] mine = ["base.new", "base.previous", "base.old", ".base.old", ".base.mine.old"];
        foreach (var name in mine) Write(At(name), "mine");
        Transaction.Recover();
        Write(At("base"), "1");
        Transaction.Replace([Update("base", "2")], default);
        Transaction.Replace([Update("base", "3")], default);
        Transaction.RollBack();
        Transaction.Recover();
        Transaction.Discard();
        Assert.All(mine, name => Assert.Equal("mine", Game(name)));
    }

    [Theory, InlineData(false), InlineData(true)]
    public void AFailedOrCancelledOneChangesNothing(bool cancelled)
    {
        Write(At("base"), "1");
        Write(At("retro"), "1");
        var before = Snapshot();
        Replacement[] replacements = [Update("base", "2"), cancelled ? Update("retro", "2") : new Replacement(At("retro"), At("nothing"), true)];
        Assert.ThrowsAny<Exception>(() => Transaction.Replace(replacements, new CancellationToken(cancelled)));
        foreach (var build in Directory.EnumerateDirectories(_root, "build-*").ToList()) Directory.Delete(build, recursive: true);
        Assert.Equal(before, Snapshot());
        Assert.False(Transaction.IsPending);
    }

    [Fact]
    public void AFileInUseLeavesNoMixture()
    {
        // only windows refuses to move a folder with an open file
        if (!OperatingSystem.IsWindows()) return;
        Write(At("base"), "1");
        Write(At("retro"), "1");
        using (File.Open(Path.Combine(At("retro"), "game"), FileMode.Open, FileAccess.Read, FileShare.Read))
            Assert.ThrowsAny<Exception>(() => Transaction.Replace([Update("base", "2"), Update("retro", "2")], default));
        Assert.Equal(("1", "1"), (Game("base"), Game("retro")));
        Assert.Empty(Directory.EnumerateDirectories(_root, ".*"));
        Assert.False(Transaction.IsPending);
    }

    [Theory, InlineData("broken"), InlineData("{}"), InlineData("""{"Id":"../x","Entries":[{"Live":"/x"}]}""")]
    [InlineData("""{"Id":"0123456789abcdef0123456789abcdef","Entries":[{"Live":"/x","KeptBy":"../x"}]}""")]
    public void AnUnreadableJournalStopsEverything(string journal)
    {
        Write(At("base"), "1");
        Write(Sibling("base", "old"), "0");
        FakeSdk.Write(Journal, journal);
        var before = Snapshot();
        Assert.Throws<InvalidDataException>(() => Transaction.Recover());
        Assert.Equal(before, Snapshot());
    }

    [Fact]
    public void NothingIsMovedWhenTheFilesWereChangedSince()
    {
        Write(At("base"), "somebody else's");
        Write(Sibling("base", "old"), "old");
        Write(Sibling("base", "new"), "new");
        Write(Sibling("retro", "old"), "old");
        JsonState.Write(Journal, new { Id, Publishing = true, Entries = new[] { Entry(At("base"), true, true), Entry(At("retro"), true, true) } });
        var before = Snapshot();
        Assert.Throws<IOException>(() => Transaction.Recover());
        Assert.Equal(before, Snapshot());
    }

    [Fact]
    public void AnIncompletePreviousVersionIsNotUsed()
    {
        Write(At("base"), "1");
        Write(At("retro"), "1");
        Transaction.Replace([Update("base", "2"), Update("retro", "2")], default);
        Directory.Delete(Directory.EnumerateDirectories(_root, ".retro.*").Single(), recursive: true);
        Assert.Throws<InvalidOperationException>(() => Transaction.RollBack());
        Assert.Equal(("2", "2"), (Game("base"), Game("retro")));
    }

    [Fact]
    public void AGameBehindALinkStaysThere()
    {
        if (OperatingSystem.IsWindows()) return;
        Write(At("drive"), "1");
        Directory.CreateSymbolicLink(At("base"), At("drive"));
        Transaction.Replace([Update("base", "2")], default);
        Assert.Equal("2", Game("drive"));
        Assert.NotNull(new DirectoryInfo(At("base")).LinkTarget);
        Transaction.RollBack();
        Assert.Equal("1", Game("drive"));
        Assert.NotNull(new DirectoryInfo(At("base")).LinkTarget);
    }
}
