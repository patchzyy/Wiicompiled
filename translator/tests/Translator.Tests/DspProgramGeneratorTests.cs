using System.Buffers.Binary;
using System.Numerics;
using Translator.Core.CodeGen;
using Translator.Core.Loading;
using Translator.Core.Parsing.Rel;
using Xunit;

namespace Translator.Tests;

public sealed class DspProgramGeneratorTests
{
    private static byte[] Image()
    {
        var bytes = new byte[8192];
        for (var vector = 1; vector < 8; vector++)
            BinaryPrimitives.WriteUInt32BigEndian(bytes.AsSpan(vector * 4), 0x029f0020);
        return bytes;
    }

    // a program of 99 words that mails the cpu, with the entry point after its vectors.
    private static byte[] ShortProgram(params ushort[] vectors)
    {
        var words = new ushort[128];
        vectors.CopyTo(words, 0);
        words[0x10] = 0x1205;
        new ushort[] { 0x16fc, 0xdcd1, 0x02df }.CopyTo(words, 0x60);
        return Bytes(words);
    }

    private static byte[] Bytes(params ushort[] words)
    {
        var bytes = new byte[words.Length * 2];
        for (var i = 0; i < words.Length; i++)
            BinaryPrimitives.WriteUInt16BigEndian(bytes.AsSpan(i * 2), words[i]);
        return bytes;
    }

    // what the runtime makes of its instruction ram after this upload.
    private static uint UploadId(ReadOnlySpan<byte> upload)
    {
        uint id = 0;
        for (var i = 0; i < 8192; i++)
            id = BitOperations.RotateLeft(id ^ (i < upload.Length ? upload[i] : i % 2 == 0 ? 0u : 0x21u), 3);
        return id;
    }

    private static string Generate(int expectedPrograms, params byte[] data)
    {
        using var workspace = StepProvenanceWorkspace.Create(prepare: false);
        var path = Path.Combine(workspace.Root, "dsp_programs.cpp");
        var dol = SyntheticDolFactory.Create(0, sections: [SyntheticDolFactory.Data(0, 0x80008000, data)]);
        Assert.Equal(expectedPrograms, DspProgramGenerator.Generate(dol, path));
        Assert.Equal(expectedPrograms, DspProgramGenerator.ReadProgramCount(path));
        return File.ReadAllText(path);
    }

    [Theory]
    [InlineData(new ushort[] { 0, 0, 0x029f, 0x0012, 0x029f, 0x0012, 0x029f, 0x0012, 0x029f, 0x0012, 0x029f, 0x0012, 0x029f, 0x0012, 0x029f, 0x0012 })]
    [InlineData(new ushort[] { 0x029f, 0x0012, 0, 0, 0x02ff, 0, 0x02ff, 0, 0x02ff, 0, 0x02ff, 0, 0x02ff, 0, 0x029f, 0x0012 })]
    [InlineData(new ushort[] { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x0021, 0x02ff, 0x0021 })]
    [InlineData(new ushort[] { 0x0021, 0, 0x0021, 0, 0x0021, 0, 0x0021, 0, 0x0021, 0, 0x0021, 0, 0x0021, 0, 0x0021, 0 })]
    public void CompilesProgramsWithOtherVectorsForEveryUploadLength(ushort[] vectors)
    {
        // what the runtime's Core::ImageId gives with halts after the upload.
        Assert.Equal(0x51d2000bu, UploadId(Bytes(0x16cb, 2, 0x0008, 0x0021)));

        var program = ShortProgram(vectors);
        // regular bytes cancel out in the id, but every upload length needs its own.
        var data = new byte[program.Length + 128];
        new Random(1).NextBytes(data);
        program.CopyTo(data, 0);
        var cpp = Generate(1, [.. Enumerable.Repeat((byte)1, 32), .. data]);
        for (var length = 0xe0; length <= data.Length; length += 32)
            Assert.Contains($"case 0x{UploadId(data.AsSpan(0, length)):x8}u:", cpp);
        Assert.Equal(6, cpp.Split("    case 0x").Length - 1);
        Assert.Contains("RunOp<0x16fc>(c);", cpp);
        Assert.Contains("if (c.iram[4095] != 0x0021) return executed;", cpp);
    }

    [Fact]
    public void CompilesShortUploadsWithAxVectorsInsideLargerSections()
    {
        var image = Image();
        Bytes(0x16fc, 0xdcd1, 0x02df).CopyTo(image, 0x60 * 2);
        new Random(2).NextBytes(image.AsSpan(0xe0));
        var cpp = Generate(1, image);
        var dispatch = cpp[cpp.IndexOf("switch (c.imageId)", StringComparison.Ordinal)..];
        for (var length = 0xe0; length <= image.Length; length += 32)
            Assert.Contains($"case 0x{UploadId(image.AsSpan(0, length)):x8}u:", dispatch);
    }

    [Fact]
    public void CopiesOfAProgramShareTheirImageIds()
    {
        var program = ShortProgram(0x0021);
        var cpp = Generate(2, [.. program, .. new byte[8192], .. program, .. Enumerable.Repeat((byte)0x55, 8192)]);
        Assert.Equal(1, cpp.Split($"case 0x{UploadId(program):x8}u:").Length - 1);
    }

    [Fact]
    public void IgnoresDataThatIsNoBootableProgram()
    {
        var noVectors = ShortProgram();
        var otherOpcode = ShortProgram(0x0021, 0, 0x1234);
        var silent = ShortProgram(0x0021);
        silent[0x60 * 2 + 1] = 0xfb;
        var intoOperand = ShortProgram(0x029f, 0x0061);
        var endless = ShortProgram(0x0021);
        endless[0x62 * 2] = 0;
        endless[0x62 * 2 + 1] = 0;
        // the sdk's start-up stub mails the cpu too.
        var stub = Bytes(0x029f, 0x0010, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x16fc, 0x8054, 0x0021);
        foreach (var data in new[] { noVectors, otherOpcode, silent, intoOperand, endless, stub })
            Generate(0, data);
        Generate(0, [0, 1, .. ShortProgram(0x0021)]);
    }

    [Fact]
    public void CompilesEveryWordWithGuardsAndFallsThroughWithinBlocks()
    {
        using var workspace = StepProvenanceWorkspace.Create(prepare: false);
        var image = Image();
        BinaryPrimitives.WriteUInt16BigEndian(image.AsSpan(30), 0x0fff);
        BinaryPrimitives.WriteUInt16BigEndian(image.AsSpan(64), 0x1234);
        BinaryPrimitives.WriteUInt16BigEndian(image.AsSpan(8190), 0xabcd);
        File.WriteAllBytes(workspace.Dol, SyntheticDolFactory.CreateBytes(0, sections:
        [
            SyntheticDolFactory.Data(3, 0x80008000, [1, 2, 3, .. image]),
            SyntheticDolFactory.Data(7, 0x80010000, image)
        ]));

        var output = Path.Combine(workspace.Root, "generated");
        workspace.RunChecked(["generate-dsp", "--dol", workspace.Dol, "--outdir", output]);
        var cpp = File.ReadAllText(Path.Combine(output, "dsp_programs.cpp")).ReplaceLineEndings("\n");
        Assert.Contains("#include \"dsp/execute.h\"", cpp);
        Assert.Contains("if (!budget) return 0;", cpp);
        Assert.Contains("ExecuteFixed<op>(c);", cpp);
        Assert.Equal(4096, cpp.Split("if (c.iram[").Length - 1);
        Assert.Equal(4096 - 64, cpp.Split("[[fallthrough]];").Length - 1);
        Assert.Contains("""
                case 32:
                    if (c.iram[32] != 0x1234) return executed;
                    RunOp<0x1234>(c);
                    ++executed;
                    if (executed == budget || c.pc != 33 || c.exceptions || c.irq || (c.control & 4)) return executed;
                    [[fallthrough]];
                case 33:
            """.ReplaceLineEndings("\n"), cpp);
        Assert.Contains("if (c.iram[4095] != 0xabcd) return executed;", cpp);
        Assert.Contains("case 63: return Program0Block63(c, budget);", cpp);
    }

    [Fact]
    public void DataInitScansLinkedRelAndRsoDataAndDeduplicatesAcrossImages()
    {
        using var workspace = StepProvenanceWorkspace.Create(prepare: false);
        var image = Image();
        File.WriteAllBytes(workspace.Dol, SyntheticDolFactory.CreateBytes(0x80004000, sections:
        [
            SyntheticDolFactory.Text(0, 0x80004000, 0x3c208001, 0x3c408000, 0x3da08000, 0x4e800020),
            SyntheticDolFactory.Data(0, 0x80006000, image)
        ]));

        // the rel copy only becomes distinct after linking.
        var rel = SyntheticRelFactory.CreateBytes(1, [0x4e800020], new uint[image.Length / 4], 0,
            new RelRelocation(0, RelocationType.R_PPC_ADDR32, SyntheticRelFactory.Data, 64, 0, 0x80123456));
        image.CopyTo(rel, (int)SyntheticRelFactory.CodeOffset + 4);
        File.WriteAllBytes(workspace.Rel, rel);

        // the first image is in text, the second duplicates the dol, and the third is unique.
        byte[] rso = [.. new byte[0x70], .. image, .. image, .. image];
        void Word(int offset, uint value) => BinaryPrimitives.WriteUInt32BigEndian(rso.AsSpan(offset), value);
        Word(8, 3);
        Word(0xc, 0x58);
        Word(0x60, 0x70);
        Word(0x64, (uint)image.Length);
        Word(0x68, 0x70 + (uint)image.Length);
        Word(0x6c, 2 * (uint)image.Length);
        Word(0x70 + 64, 0xdeadbeef);
        Word(rso.Length - 4, 0x56789abc);
        File.WriteAllBytes(Path.Combine(workspace.Root, "Assets", "audio.rso"), rso);
        File.WriteAllText(workspace.Project, $"""
            game_id: TESP01
            dol_sha256: {ChecksumUtilities.Sha256HexOfFile(workspace.Dol)}
            rels:
              - path: empty.rel
                sha256: {ChecksumUtilities.Sha256Hex(rel)}
                address: 0x80008000
            rsos:
              - path: audio.rso
                sha256: {ChecksumUtilities.Sha256Hex(rso)}
            """);

        var run = workspace.RunChecked(["generate-data-init", "--project", workspace.Project]);
        Assert.Contains("DSP programs: 3 ->", run.Output);
        var cpp = File.ReadAllText(Path.Combine(workspace.Root, "generated", "dsp_programs.cpp"));
        Assert.Contains("if (c.iram[32] != 0x8012)", cpp);
        Assert.Contains("if (c.iram[4095] != 0x9abc)", cpp);
        Assert.DoesNotContain("RunOp<0xdead>", cpp);
    }

    [Fact]
    public void CleanTranslationInventoriesEachDistinctDspImageBeforePublishingShards()
    {
        using var workspace = StepProvenanceWorkspace.Create(prepare: false);
        var disc = NewGameRelTests.PrepareDisc(workspace, "");
        var second = Image();
        second[^1] = 1;
        File.WriteAllBytes(Path.Combine(disc, "sys", "main.dol"), SyntheticDolFactory.CreateBytes(0x80004000, sections:
        [
            SyntheticDolFactory.Text(0, 0x80004000, 0x3C208001, 0x3C408000, 0x3DA08000, 0x4E800020),
            SyntheticDolFactory.Data(1, 0x80006000, [.. Image(), .. second, .. Image()])
        ]));
        workspace.RunChecked(["new-game", disc]);
        var project = Path.Combine(workspace.Root, "projects", "test01", "recomp.yml");
        workspace.RunChecked(["translate", "--project", project, "--threads", "1"]);

        var rows = File.ReadAllLines(Path.Combine(workspace.Root, "generated", "build_shards", "fastgen.tsv"));
        Assert.Equal(new[] { "shared\tdsp\tdsp_programs.cpp\t0", "shared\tdsp\tdsp_programs.cpp\t1" },
            rows.Where(line => line.Contains("\tdsp\t", StringComparison.Ordinal)));
    }

    [Fact]
    public void DispatchesByFullBigEndianHashAndRetainsCollidingPrograms()
    {
        using var workspace = StepProvenanceWorkspace.Create(prepare: false);
        var first = Image();
        var second = Image();
        second[^1] = 1;
        var collision = Image();
        // the two bit changes cancel after 32 byte rotations.
        collision[64] = collision[96] = 1;
        var dol = SyntheticDolFactory.Create(0, sections:
        [
            SyntheticDolFactory.Data(0, 0x80008000, [.. first, .. second, .. first, .. collision])
        ]);
        var path = Path.Combine(workspace.Root, "dsp_programs.cpp");
        Assert.Equal(3, DspProgramGenerator.Generate(dol, path));
        Assert.Equal(3, DspProgramGenerator.ReadProgramCount(path));
        var cpp = File.ReadAllText(path);
        Assert.Contains("switch (c.imageId)", cpp);
        // AX images are only known by their full size.
        Assert.Equal(2, cpp.Split("    case 0x").Length - 1);
        Assert.Equal(1, cpp.Split("case 0x0fffffeeu:").Length - 1);
        Assert.Contains("case 0x0fffffe6u:", cpp);
        Assert.Contains("if (auto n = Program2(c, budget)) return n;", cpp);
    }

    [Fact]
    public void IgnoresTextTruncationAndInvalidVectorsAndReplacesStaleOutput()
    {
        using var workspace = StepProvenanceWorkspace.Create(prepare: false);
        var badJump = Image();
        badJump[29] = 0x9e;
        var badTarget = Image();
        badTarget[30] = 0x10;
        var littleEndian = Image();
        for (var i = 0; i < 32; i += 2)
            (littleEndian[i], littleEndian[i + 1]) = (littleEndian[i + 1], littleEndian[i]);
        var dol = SyntheticDolFactory.Create(0, sections:
        [
            new(true, 0, 0x80004000, Image()),
            SyntheticDolFactory.Data(0, 0x80008000, badJump),
            SyntheticDolFactory.Data(1, 0x8000a000, badTarget),
            SyntheticDolFactory.Data(2, 0x8000c000, littleEndian),
            SyntheticDolFactory.Data(3, 0x8000e000, Image()[..^1]),
            SyntheticDolFactory.Data(4, 0x80010000, 0)
        ]);
        var path = Path.Combine(workspace.Root, "dsp_programs.cpp");
        File.WriteAllText(path, "stale");
        File.WriteAllText(path + ".count", "-1");
        Assert.Throws<InvalidDataException>(() => DspProgramGenerator.ReadProgramCount(path));
        Assert.Equal(0, DspProgramGenerator.Generate(dol, path));
        Assert.Equal(0, DspProgramGenerator.ReadProgramCount(path));
        var cpp = File.ReadAllText(path);
        Assert.Contains("unsigned RunCompiled(Core&, unsigned) { return 0; }", cpp);
        Assert.DoesNotContain("stale", cpp);
    }
}
