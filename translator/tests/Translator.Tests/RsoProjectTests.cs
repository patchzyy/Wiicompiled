using System.Buffers.Binary;
using System.Text.Json;
using Translator.Cli.Configuration;
using Translator.Core.Loading;
using Translator.Core.Parsing.Dol;

namespace Translator.Tests;

public sealed class RsoProjectTests
{
    [Fact]
    public void NewGamePinsOriginalModulesAndLinksThemInTheSameOrderOnReload()
    {
        using var workspace = StepProvenanceWorkspace.Create(prepare: false);
        workspace.RunChecked(["make-signatures", "--project", workspace.Project]);
        var disc = Path.Combine(workspace.Root, "disc");
        var sys = Directory.CreateDirectory(Path.Combine(disc, "sys")).FullName;
        File.WriteAllBytes(Path.Combine(sys, "boot.bin"), [.. "TEST01"u8, .. new byte[90]]);
        File.WriteAllBytes(Path.Combine(sys, "main.dol"), SyntheticDolFactory.CreateBytes(0x80004000, 0, 0,
            SyntheticDolFactory.Text(0, 0x80004000, Loader(0x8000))));
        var files = Directory.CreateDirectory(Path.Combine(disc, "files", "modules")).FullName;
        var module = Module(0x60000000);
        byte[] lz = [0x10, (byte)module.Length, 0, 0, .. module.Chunk(8).SelectMany(group => group.Prepend((byte)0))];
        byte[] yaz = [.. "Yaz0"u8, 0, 0, 0, 0x58, .. new byte[8],
            .. new byte[0x58].Chunk(8).SelectMany(group => group.Prepend((byte)0xff))];
        module = Module(0x38600001);
        File.WriteAllBytes(Path.Combine(files, "b.RSO"), module);
        File.WriteAllBytes(Path.Combine(files, "a.rso.LZ"), lz);
        File.WriteAllBytes(Path.Combine(files, "c.rso"), module);
        File.WriteAllBytes(Path.Combine(files, "exports.sel.szs"), yaz);

        workspace.RunChecked(["new-game", disc]);
        var path = Path.Combine(workspace.Root, "projects", "test01", "recomp.yml");
        var project = TranslationProjectConfig.Load(path);
        Assert.Empty(project.Inputs.Rels);
        Assert.Contains("80004010 RSOLocateObject", File.ReadAllText(project.FunctionMapPath));
        Assert.Equal(new[] { "a.rso.LZ", "b.RSO" }, project.Inputs.Rsos.Select(m => Path.GetFileName(m.Path)));
        var first = project.Inputs.Rsos[0];
        var sel = Assert.Single(project.Inputs.Sels);
        Assert.Equal(lz, File.ReadAllBytes(first.Path));
        Assert.Equal(yaz, File.ReadAllBytes(sel.Path));
        var linked = project.Inputs.Link(DolFile.Load(project.Inputs.Dol.Path));
        Assert.Equal(new[] { "a", "b" }, linked.Select(m => m.Module.Name));
        Assert.All(linked, m => Assert.True(m.Module.IsRso));
        var run = workspace.RunChecked(["info", "--project", path]);
        Assert.DoesNotContain("does not name Link", run.Error);
        Assert.Contains(first.Path, run.Output);
        Assert.Contains(sel.Path, run.Output);

        File.WriteAllText(project.FunctionMapPath, "80004010 unknown_loader\n");
        var missing = workspace.Run(["translate", "--project", path]);
        Assert.NotEqual(0, missing.ExitCode);
        Assert.Contains("RSOLocateObject", missing.Error);

        File.WriteAllBytes(sel.Path, [42]);
        Assert.Contains("SEL SHA-256", Assert.Throws<InvalidDataException>(() => TranslationProjectConfig.Load(path)).Message);
        File.WriteAllBytes(first.Path, [42]);
        Assert.Contains("RSO SHA-256", Assert.Throws<InvalidDataException>(() => TranslationProjectConfig.Load(path)).Message);
        File.Delete(first.Path);
        Assert.Throws<FileNotFoundException>(() => TranslationProjectConfig.Load(path));
        using var info = JsonDocument.Parse(TranslationProjectConfig.Parse(path).ProjectInfoJson());
        var rsos = info.RootElement.GetProperty("rsos");
        Assert.Equal(first.Path, rsos[0].GetProperty("path").GetString());
        Assert.Equal(ChecksumUtilities.Sha256Hex(lz), rsos[0].GetProperty("sha256").GetString());
        Assert.False(rsos[0].TryGetProperty("address", out _));
        Assert.Equal(ChecksumUtilities.Sha256Hex(yaz), info.RootElement.GetProperty("sels")[0].GetProperty("sha256").GetString());
    }

    [Fact]
    public void GivesEachProgramTheModulesLinkedForIt()
    {
        using var workspace = StepProvenanceWorkspace.Create(prepare: false);
        workspace.RunChecked(["make-signatures", "--project", workspace.Project]);
        var disc = Path.Combine(workspace.Root, "disc");
        var sys = Directory.CreateDirectory(Path.Combine(disc, "sys")).FullName;
        File.WriteAllBytes(Path.Combine(sys, "boot.bin"), [.. "TEST01"u8, .. new byte[90]]);
        static byte[] Dol(uint sda, string next) => SyntheticDolFactory.CreateBytes(0x80004000, 0, 0,
            SyntheticDolFactory.Text(0, 0x80004000, Loader(sda)),
            SyntheticDolFactory.Data(1, 0x80006000, System.Text.Encoding.ASCII.GetBytes(next + "\0")));
        var menu = Dol(0x8000, "/second.dol");
        var second = Dol(0x8001, "/menu.dol");
        var files = Path.Combine(disc, "files");
        foreach (var (folder, sda, code) in new[] { ("a", 0x80000000u, 0x38600001u), ("b", 0x80010000u, 0x38600002u), ("old", 0x80020000u, 0x38600003u) })
        {
            var modules = Directory.CreateDirectory(Path.Combine(files, folder, "RSO")).FullName;
            File.WriteAllBytes(Path.Combine(modules, "game.rso"), Module(code));
            File.WriteAllBytes(Path.Combine(modules, "selfile.sel"), Sel(sda));
        }
        File.WriteAllBytes(Path.Combine(sys, "main.dol"), menu);
        File.WriteAllBytes(Path.Combine(files, "menu.dol"), menu);
        File.WriteAllBytes(Path.Combine(files, "second.dol"), second);

        workspace.RunChecked(["new-game", disc]);
        var projects = Path.Combine(workspace.Root, "projects");
        Assert.Equal(["test01", "test01-second"], Directory.GetDirectories(projects).Select(Path.GetFileName).Order());
        foreach (var (name, dol, code, sda) in new[] { ("test01", menu, 0x38600001u, 0x80000000u), ("test01-second", second, 0x38600002u, 0x80010000u) })
        {
            var project = TranslationProjectConfig.Load(Path.Combine(projects, name, "recomp.yml"));
            Assert.Equal(dol, File.ReadAllBytes(project.Inputs.Dol.Path));
            Assert.Equal(Module(code), File.ReadAllBytes(Assert.Single(project.Inputs.Rsos).Path));
            Assert.Equal(Sel(sda), File.ReadAllBytes(Assert.Single(project.Inputs.Sels).Path));
        }
    }

    // startup code that sets the small data base, then the sdk's module loader
    private static uint[] Loader(uint sda)
    {
        uint[] fields = [0x0c, 0x10, 0x30, 0x38, 0x40, 0x48, 0x4c, 0x54, 0x24, 0x28, 0x2c];
        return [0x3c208001, 0x3c408000, 0x3da00000 | sda, 0x4e800020, 0x9421fff0, 0x98030023, .. fields.SelectMany(field =>
            new[] { 0x80030000 | field, 0x90030000 | field }), 0x4e800020];
    }

    private static byte[] Module(uint firstInstruction)
    {
        var module = new byte[0x70];
        void Word(int offset, uint value) => BinaryPrimitives.WriteUInt32BigEndian(module.AsSpan(offset), value);
        Word(8, 2);
        Word(0xc, 0x58);
        module[0x20] = 1;
        Word(0x60, 0x68);
        Word(0x64, 8);
        Word(0x68, firstInstruction);
        Word(0x6c, 0x4e800020);
        return module;
    }

    // one absolute export
    private static byte[] Sel(uint sda)
    {
        byte[] sel = [.. new byte[0x68], .. "_SDA_BASE_\0"u8];
        void Word(int offset, uint value) => BinaryPrimitives.WriteUInt32BigEndian(sel.AsSpan(offset), value);
        Word(0x40, 0x58);
        Word(0x44, 0x10);
        Word(0x48, 0x68);
        Word(0x5c, sda);
        Word(0x60, 0xfff1);
        return sel;
    }

    [Theory]
    [InlineData("rsos: [null]")]
    [InlineData("rsos: {path: a.rso, sha256: HASH}")]
    [InlineData("rsos: [{path: a.rso, address: 0x1234, sha256: HASH}]")]
    [InlineData("rsos: [{path: a.rso, path: b.rso, sha256: HASH}]")]
    [InlineData("rsos: [{path: a.rso, sha256: nope}]")]
    [InlineData("rsos: [{path: a.rso, sha256: HASH}, {path: ./a.rso.LZ, sha256: HASH}]")]
    [InlineData("sels: [{path: exports.sel, sha256: HASH}]")]
    [InlineData("rsos: [{path: a.rso, sha256: HASH}]\nsels: [{sha256: HASH}]")]
    [InlineData("rsos: [{path: a.rso, sha256: HASH}]\nsels: [{path: a.rso, sha256: HASH}]")]
    public void RejectsMalformedOrAmbiguousPins(string extra)
    {
        var folder = Directory.CreateTempSubdirectory("rso-project-");
        try
        {
            var path = Path.Combine(folder.FullName, "recomp.yml");
            File.WriteAllText(path, $"game_id: TEST01\ndol_sha256: HASH\n{extra}\n".Replace("HASH", new string('a', 64)));
            Assert.Throws<InvalidDataException>(() => TranslationProjectConfig.Parse(path));
        }
        finally
        {
            folder.Delete(recursive: true);
        }
    }
}
