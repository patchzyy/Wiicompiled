using System.Buffers.Binary;
using System.Text;
using Translator.Cli.Configuration;
using Xunit;

namespace Translator.Tests;

public sealed class NewGameRelTests
{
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

    private static string PrepareDisc(StepProvenanceWorkspace workspace, string player)
    {
        workspace.RunChecked(["make-signatures", "--project", workspace.Project]);
        var disc = Path.Combine(workspace.Root, "disc");
        var sys = Directory.CreateDirectory(Path.Combine(disc, "sys")).FullName;
        File.WriteAllBytes(Path.Combine(sys, "boot.bin"), [.. "TEST01"u8, .. new byte[90]]);
        File.WriteAllBytes(Path.Combine(sys, "main.dol"), SyntheticDolFactory.CreateBytes(0x80004000, sections:
        [
            SyntheticDolFactory.Text(0, 0x80004000, 0x3C208001, 0x3C408000, 0x3DA08000, 0x4E800020),
            SyntheticDolFactory.Data(1, 0x80006000, Encoding.ASCII.GetBytes(player + "\0"))
        ]));
        return disc;
    }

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
