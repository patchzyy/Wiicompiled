using System.Buffers.Binary;
using System.Text.Json;
using Translator.Cli.Configuration;
using Translator.Core.Mods;
using Translator.Core.Mods.Mkwii;
using Translator.Core.Parsing.Kamek;
using Xunit;

namespace Translator.Tests;

public class KamekPulFileTests
{
    [Fact]
    public void TranslateModWithExplicitInputsWorksWithoutProject()
    {
        var root = Directory.CreateTempSubdirectory();
        try
        {
            var pulPath = Path.Combine(root.FullName, "Code.pul");
            var manifestPath = Path.Combine(root.FullName, "base.json");
            var output = Path.Combine(root.FullName, "mod");
            byte[] code = [0x4E, 0x80, 0x00, 0x20];
            File.WriteAllBytes(pulPath, BuildChunk(0, code, []));
            var manifest = new BaseManifest("synthetic", 1, "TEST01", "P", "", 0, [], [], "ranges.json");
            File.WriteAllText(manifestPath, JsonSerializer.Serialize(manifest));

            string[] args = ["translate-mod", "--code-pul", pulPath, "--base-manifest", manifestPath,
                "--base-translation-output-metadata", Path.Combine(root.FullName, "metadata.json"), "--out", output];
            var entryPoint = typeof(TranslationProjectConfig).Assembly.EntryPoint!;
            Assert.Equal(0, Assert.IsType<int>(entryPoint.Invoke(null, [args])));
            var module = Assert.Single(Directory.GetFiles(Path.Combine(output, "overlay_images"), "*.bin"));
            Assert.Equal(code, File.ReadAllBytes(module));
            Assert.True(File.Exists(Path.Combine(output, "cpp", ModData.FileName)));
        }
        finally
        {
            root.Delete(recursive: true);
        }
    }

    [Fact]
    public void ParsesCombinedChunksAndSelectsRegion()
    {
        var p = BuildChunk(0x10, [0x4E, 0x80, 0x00, 0x20], [BuildCommand(KamekCommandId.Branch, true, 0x8053369C, [0x100])]);
        var e = BuildChunk(0x20, [0x60, 0x00, 0x00, 0x00], [BuildCommand(KamekCommandId.Write8, false, 0x10, [0x7F])]);
        var combined = new byte[0x10 + p.Length + e.Length];
        WriteU32(combined, 0, (uint)p.Length);
        WriteU32(combined, 4, (uint)e.Length);
        p.CopyTo(combined, 0x10);
        e.CopyTo(combined, 0x10 + p.Length);

        var pul = KamekPulFile.Parse(combined);

        Assert.True(pul.IsCombined);
        Assert.Equal(2, pul.Chunks.Count);
        Assert.Equal(0x10u, pul.SelectRegion("P").BssSize);
        Assert.Equal(0x20u, pul.SelectRegion("E").BssSize);
    }

    [Fact]
    public void ParsesKamekV2CombinedChunks()
    {
        var p = BuildChunk(0x10, [0x4E, 0x80, 0x00, 0x20],
            [BuildCommand(KamekCommandId.Branch, true, 0x8053369C, [0x100])], KamekChunk.Magic1V2);
        var combined = new byte[0x10 + p.Length];
        WriteU32(combined, 0, (uint)p.Length);
        p.CopyTo(combined, 0x10);

        var pul = KamekPulFile.Parse(combined);

        Assert.True(pul.IsCombined);
        Assert.Equal(0x10u, pul.SelectRegion("P").BssSize);
        Assert.Equal(KamekCommandId.Branch, pul.SelectRegion("P").Commands.Single().Id);

        var raw = KamekPulFile.Parse(p);

        Assert.False(raw.IsCombined);
        Assert.Equal((uint)p.Length, raw.Chunks.Single().ChunkSize);
    }

    private static byte[] BuildChunk(uint bssSize, byte[] code, byte[][] commands,
        uint magic1 = KamekChunk.Magic1)
    {
        var commandSize = commands.Sum(c => c.Length);
        var chunkSize = KamekChunk.HeaderSize + code.Length + commandSize;
        var data = new byte[chunkSize];
        WriteU32(data, 0x00, KamekChunk.Magic0);
        WriteU32(data, 0x04, magic1);
        WriteU32(data, 0x08, bssSize);
        WriteU32(data, 0x0C, (uint)code.Length);
        WriteU32(data, 0x10, 0);
        WriteU32(data, 0x14, 0);
        WriteU32(data, 0x18, magic1 == KamekChunk.Magic1V2 ? 0u : (uint)chunkSize);
        code.CopyTo(data, KamekChunk.HeaderSize);

        var offset = KamekChunk.HeaderSize + code.Length;
        foreach (var command in commands)
        {
            command.CopyTo(data, offset);
            offset += command.Length;
        }

        return data;
    }

    private static byte[] BuildCommand(KamekCommandId id, bool absolute, uint address, uint[] args)
    {
        var size = 4 + (absolute ? 4 : 0) + args.Length * 4;
        var data = new byte[size];
        var commandWord = ((uint)(byte)id << 24) | (absolute ? 0x00FFFFFEu : address);
        WriteU32(data, 0, commandWord);
        var offset = 4;
        if (absolute)
        {
            WriteU32(data, offset, address);
            offset += 4;
        }
        foreach (var arg in args)
        {
            WriteU32(data, offset, arg);
            offset += 4;
        }
        return data;
    }

    private static void WriteU32(byte[] data, int offset, uint value) =>
        BinaryPrimitives.WriteUInt32BigEndian(data.AsSpan(offset, 4), value);
}

internal static class ProjectPathsForTests
{
    public static string FindRepositoryRoot()
    {
        var dir = new DirectoryInfo(AppContext.BaseDirectory);
        while (dir is not null)
        {
            if (File.Exists(Path.Combine(dir.FullName, "translator", "Translator.sln")) &&
                File.Exists(Path.Combine(dir.FullName, "projects", "mkwii", "recomp.yml")))
            {
                return dir.FullName;
            }
            dir = dir.Parent;
        }

        throw new DirectoryNotFoundException("Could not find repository root.");
    }
}
