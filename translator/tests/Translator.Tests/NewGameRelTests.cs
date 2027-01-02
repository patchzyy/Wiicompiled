using System.Buffers.Binary;
using System.Text;
using Translator.Cli.Configuration;
using Xunit;

namespace Translator.Tests;

public sealed class NewGameRelTests
{
    [Fact]
    public void OrdersModulesAndSelectsCopiesBySlashSeparatedDiscPath()
    {
        using var workspace = StepProvenanceWorkspace.Create(prepare: false);
        var disc = PrepareDisc(workspace, "");
        var files = Path.Combine(disc, "files");
        var nested = Directory.CreateDirectory(Path.Combine(files, "a")).FullName;
        File.WriteAllBytes(Path.Combine(files, "a0.rel"), Module(2, 1));
        File.WriteAllBytes(Path.Combine(nested, "b.rel"), Module(3, 1));
        var copy = LoadableModule(1);
        File.WriteAllBytes(Path.Combine(files, "a0.bin"), copy);
        File.WriteAllBytes(Path.Combine(nested, "b.bin"), copy);

        workspace.RunChecked(["new-game", disc]);
        var directory = Path.Combine(workspace.Root, "projects", "test01");
        var project = TranslationProjectConfig.Load(Path.Combine(directory, "recomp.yml"));
        var assets = Path.Combine(directory, "Assets");
        Assert.Equal(["a/b.rel", "a0.rel", "a/b.bin"],
            project.Inputs.Rels.Select(rel => Path.GetRelativePath(assets, rel.Path).Replace('\\', '/')));
    }

    [Theory]
    [InlineData("/sys/mpls_movie/player.dol", true)]
    [InlineData("sys/mpls_movie/player.dol", false)]
    public void SeparatesPlayerModulesAndKeepsOneCopyOfEachMainModule(string player, bool hasMainModules)
    {
        using var workspace = StepProvenanceWorkspace.Create(prepare: false);
        var disc = PrepareDisc(workspace, player);
        var movie = Directory.CreateDirectory(Path.Combine(disc, "files", "sys", "mpls_movie", "rels"));
        File.WriteAllBytes(Path.Combine(movie.FullName, "boot.rel"), Module(1, 1));
        if (hasMainModules)
        {
            var files = Path.Combine(disc, "files");
            File.WriteAllBytes(Path.Combine(files, "boot.rel"), Module(1, 2));
            File.WriteAllBytes(Path.Combine(files, "rels.arc"), Archive(Module(1, 2), Module(2, 3)));
        }

        var run = workspace.RunChecked(["new-game", disc]);
        Assert.Contains("Skipping module for sys/mpls_movie/player.dol", run.Output);
        var project = TranslationProjectConfig.Load(Path.Combine(workspace.Root, "projects", "test01", "recomp.yml"));
        var modules = project.Inputs.Rels;
        if (!hasMainModules)
        {
            Assert.Empty(modules);
            return;
        }
        Assert.Contains("Skipping identical REL copy", run.Output);
        Assert.Equal(2, modules.Count);
        Assert.Equal(Module(1, 2), File.ReadAllBytes(modules[0].Path));
        Assert.Equal(Module(2, 3), File.ReadAllBytes(modules[1].Path));
    }

    [Fact]
    public void GivesAnotherProgramItsOwnProjectAndModules()
    {
        using var workspace = StepProvenanceWorkspace.Create(prepare: false);
        var disc = PrepareDisc(workspace, "/sys/mpls_movie/player.dol");
        var files = Path.Combine(disc, "files");
        var movie = Path.Combine(files, "sys", "mpls_movie");
        Directory.CreateDirectory(Path.Combine(movie, "rels"));
        File.WriteAllBytes(Path.Combine(movie, "rels", "boot.rel"), Module(1, 1));
        File.WriteAllBytes(Path.Combine(files, "boot.rel"), Module(1, 2));
        var player = Dol("the player");
        File.WriteAllBytes(Path.Combine(movie, "player.dol"), player);
        File.WriteAllBytes(Path.Combine(files, "layer.dol"), Dol("suffix"));
        var debug = Directory.CreateDirectory(Path.Combine(files, "debug"));
        File.WriteAllBytes(Path.Combine(debug.FullName, "player.dol"), Dol("wrong player"));
        File.WriteAllBytes(Path.Combine(files, "debug.dol"), Dol("nothing starts this one"));

        workspace.RunChecked(["new-game", disc]);
        var projects = Path.Combine(workspace.Root, "projects");
        Assert.Equal(["test01", "test01-player"], Directory.GetDirectories(projects).Select(Path.GetFileName).Order());
        var main = TranslationProjectConfig.Load(Path.Combine(projects, "test01", "recomp.yml"));
        Assert.Equal(Module(1, 2), File.ReadAllBytes(Assert.Single(main.Inputs.Rels).Path));
        var other = TranslationProjectConfig.Load(Path.Combine(projects, "test01-player", "recomp.yml"));
        Assert.Equal(player, File.ReadAllBytes(other.Inputs.Dol.Path));
        Assert.Equal("TEST01", other.Identity.GameId);
        Assert.Equal(Module(1, 1), File.ReadAllBytes(Assert.Single(other.Inputs.Rels).Path));
    }

    [Fact]
    public void ListsTheProgramsItSkips()
    {
        using var workspace = StepProvenanceWorkspace.Create(prepare: false);
        var disc = PrepareDisc(workspace, "/broken.dol\0/player.dol");
        var files = Directory.CreateDirectory(Path.Combine(disc, "files")).FullName;
        File.WriteAllBytes(Path.Combine(files, "broken.dol"), new byte[0x10]);
        File.WriteAllBytes(Path.Combine(files, "player.dol"), Dol("the player"));

        workspace.RunChecked(["new-game", disc]);
        var list = Path.Combine(workspace.Root, "projects", "test01", "skipped-programs.txt");
        Assert.StartsWith("broken.dol: ", Assert.Single(File.ReadAllLines(list)));
        Assert.True(Directory.Exists(Path.Combine(workspace.Root, "projects", "test01-player")));

        // nothing stale may stay behind
        File.WriteAllBytes(Path.Combine(files, "broken.dol"), Dol("repaired"));
        workspace.RunChecked(["new-game", disc, "--refresh"]);
        Assert.False(File.Exists(list));
    }

    [Fact]
    public void ChecksForRsoModulesInEachProgramsFolder()
    {
        using var workspace = StepProvenanceWorkspace.Create(prepare: false);
        var disc = PrepareDisc(workspace, "/games/first.dol\0games/second.dol");
        var files = Path.Combine(disc, "files");
        var folder = Directory.CreateDirectory(Path.Combine(files, "games")).FullName;
        File.WriteAllBytes(Path.Combine(files, "unrelated.sel"), [42]);
        uint[] fields = [0x0C, 0x10, 0x30, 0x38, 0x40, 0x48, 0x4C, 0x54, 0x24, 0x28, 0x2C];
        foreach (var name in new[] { "first", "second" })
        {
            var program = SyntheticDolFactory.CreateBytes(0x80004000, sections:
            [
                SyntheticDolFactory.Text(0, 0x80004000, [0x3C208001, 0x3C408000, 0x3DA08000, 0x4E800020,
                    0x9421FFF0, 0x98030023, .. fields.SelectMany(field =>
                        new[] { 0x80030000 | field, 0x7C001A14u, 0x90030000 | field }), 0x4E800020]),
                SyntheticDolFactory.Data(1, 0x80006000, Encoding.ASCII.GetBytes(name + "\0shared.rso\0"))
            ]);
            File.WriteAllBytes(Path.Combine(folder, name + ".dol"), program);
        }
        File.WriteAllBytes(Path.Combine(folder, "shared.rso"), Rso());

        workspace.RunChecked(["new-game", disc]);
        TranslationProjectConfig Project(string name) =>
            TranslationProjectConfig.Load(Path.Combine(workspace.Root, "projects", name, "recomp.yml"));
        Assert.Empty(Project("test01").Inputs.Sels);
        Assert.Single(Project("test01-first").Inputs.Rsos);
        Assert.Single(Project("test01-second").Inputs.Rsos);
    }

    [Fact]
    public void DropsSymbolTablesWhenTheLinkRetryDropsTheLastModule()
    {
        using var workspace = StepProvenanceWorkspace.Create(prepare: false);
        var disc = PrepareDisc(workspace, "");
        var files = Path.Combine(disc, "files");
        var old = Directory.CreateDirectory(Path.Combine(files, "old")).FullName;
        // the two tables disagree on the one address the module needs
        byte[] sel = [.. new byte[0x68], .. "_SDA_BASE_\0"u8];
        (sel[0x43], sel[0x47], sel[0x4B], sel[0x5C], sel[0x62], sel[0x63]) = (0x58, 16, 0x68, 0x80, 0xFF, 0xF1);
        File.WriteAllBytes(Path.Combine(files, "main.sel"), sel);
        sel[0x5D] = 1;
        File.WriteAllBytes(Path.Combine(old, "old.sel"), sel);
        byte[] module = [.. Rso(), .. new byte[24], .. "_SDA_BASE_\0"u8];
        (module[0x3B], module[0x3F], module[0x6F], module[0x73]) = (0x6C, 12, 0x68, 1);
        (module[0x4F], module[0x53], module[0x57]) = (0x78, 12, 0x84);
        File.WriteAllBytes(Path.Combine(old, "old.rso"), module);

        workspace.RunChecked(["new-game", disc]);
        var project = TranslationProjectConfig.Load(Path.Combine(workspace.Root, "projects", "test01", "recomp.yml"));
        Assert.Empty(project.Inputs.Rsos);
        Assert.Empty(project.Inputs.Sels);
    }

    private static byte[] Rso()
    {
        var module = new byte[0x6C];
        (module[11], module[15], module[0x20], module[0x63], module[0x67]) = (2, 0x58, 1, 0x68, 4);
        BinaryPrimitives.WriteUInt32BigEndian(module.AsSpan(0x68), 0x4E800020);
        return module;
    }

    [Fact]
    public void FindsModulesWithAnotherExtensionByTheirHeader()
    {
        using var workspace = StepProvenanceWorkspace.Create(prepare: false);
        var disc = PrepareDisc(workspace, "game.bin");
        var files = Directory.CreateDirectory(Path.Combine(disc, "files", "rel")).FullName;
        var module = LoadableModule(1);
        // a game can ship its module lz compressed and next to a debug build
        File.WriteAllBytes(Path.Combine(files, "game.bin"), Literals(module));
        File.WriteAllBytes(Path.Combine(files, "gameD.bin"), LoadableModule(2));
        File.WriteAllBytes(Path.Combine(files, "empty.bin"), []);
        File.WriteAllBytes(Path.Combine(files, "short.bin"), [0x10, 1]);
        File.WriteAllBytes(Path.Combine(files, "linked.bin"), [.. module.Take(4), 0x80, .. module.Skip(5)]);
        File.WriteAllBytes(Path.Combine(files, "zero.bin"), new byte[0x100]);
        var data = new byte[0x100];
        (data[3], data[0x0F]) = (1, 2);
        File.WriteAllBytes(Path.Combine(files, "data.bin"), data);
        // the dol doesn't have to name every module
        var level = LoadableModule(1);
        level[3] = 2;
        File.WriteAllBytes(Path.Combine(files, "level.bin"), level);

        var run = workspace.RunChecked(["new-game", disc]);
        Assert.Contains("gameD.bin", run.Output);
        var project = TranslationProjectConfig.Load(Path.Combine(workspace.Root, "projects", "test01", "recomp.yml"));
        Assert.Equal(["game.bin", "level.bin"], project.Inputs.Rels.Select(r => Path.GetFileName(r.Path)));
        Assert.Equal(module, File.ReadAllBytes(project.Inputs.Rels[0].Path));
    }

    // version 3 with an empty first section and one data section
    private static byte[] LoadableModule(byte variant)
    {
        var module = new byte[0x60];
        (module[3], module[0x0F], module[0x13], module[0x1F]) = (1, 2, 0x4C, 3);
        (module[0x57], module[0x5B], module[0x5F]) = (0x5C, 4, variant);
        return module;
    }

    private static byte[] Literals(byte[] data) =>
        [0x10, (byte)data.Length, 0, 0, .. data.Chunk(8).SelectMany(static chunk => chunk.Prepend((byte)0))];

    [Theory]
    [InlineData("a.rel")]
    [InlineData("main.dol")]
    public void RejectsAssetParentConflictsBeforeCreatingTheProject(string parent)
    {
        using var workspace = StepProvenanceWorkspace.Create(prepare: false);
        var disc = PrepareDisc(workspace, "");
        var files = Path.Combine(disc, "files");
        var nested = Directory.CreateDirectory(Path.Combine(files, parent));
        File.WriteAllBytes(Path.Combine(nested.FullName, "b.rel"), Module(2, 3));
        File.WriteAllBytes(Path.Combine(files, "a.rel.lz"), Module(1, 2));

        var run = workspace.Run(["new-game", disc]);
        Assert.NotEqual(0, run.ExitCode);
        Assert.Contains("Asset path conflict", run.Error);
        Assert.False(Directory.Exists(Path.Combine(workspace.Root, "projects", "test01")));
    }

    [Fact]
    public void ConflictingIdsOutsideAReferencedPlayerRemainAnError()
    {
        using var workspace = StepProvenanceWorkspace.Create(prepare: false);
        var disc = PrepareDisc(workspace, "sys/mpls_movie/player.dol.bak");
        var movie = Directory.CreateDirectory(Path.Combine(disc, "files", "sys", "mpls_movie", "rels"));
        File.WriteAllBytes(Path.Combine(movie.FullName, "boot.rel"), Module(1, 1));
        File.WriteAllBytes(Path.Combine(disc, "files", "boot.rel"), Module(1, 2));
        var run = workspace.Run(["new-game", disc]);
        Assert.NotEqual(0, run.ExitCode);
        Assert.Contains("both have module id 1", run.Error);
        Assert.Contains("mpls_movie", run.Error);
    }

    internal static string PrepareDisc(StepProvenanceWorkspace workspace, string player)
    {
        workspace.RunChecked(["make-signatures", "--project", workspace.Project]);
        var disc = Path.Combine(workspace.Root, "disc");
        var sys = Directory.CreateDirectory(Path.Combine(disc, "sys")).FullName;
        File.WriteAllBytes(Path.Combine(sys, "boot.bin"), [.. "TEST01"u8, .. new byte[90]]);
        File.WriteAllBytes(Path.Combine(sys, "main.dol"), Dol(player));
        return disc;
    }

    internal static byte[] Dol(string text) => SyntheticDolFactory.CreateBytes(0x80004000, sections:
    [
        SyntheticDolFactory.Text(0, 0x80004000, 0x3C208001, 0x3C408000, 0x3DA08000, 0x4E800020),
        SyntheticDolFactory.Data(1, 0x80006000, Encoding.ASCII.GetBytes(text + "\0"))
    ]);

    private static byte[] Module(byte id, byte variant) =>
        [0, 0, 0, id, .. new byte[12], 0, 0, 0, 0x48, .. new byte[51], variant];

    private static byte[] Archive(byte[] first, byte[] second)
    {
        byte[] bytes = [.. new byte[96], .. first, .. second];
        var names = "\0boot.rel\0game.rel\0"u8;
        int[] words =
        [
            0x55AA382D, 32, 36 + names.Length, 96, 0, 0, 0, 0,
            0x01000000, 0, 3, 1, 96, first.Length, 10, 96 + first.Length, second.Length
        ];
        for (var i = 0; i < words.Length; i++)
            BinaryPrimitives.WriteInt32BigEndian(bytes.AsSpan(i * 4), words[i]);
        names.CopyTo(bytes.AsSpan(68));
        return bytes;
    }
}
