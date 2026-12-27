using System.Buffers.Binary;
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
        var cpp = File.ReadAllText(path);
        Assert.Contains("switch (c.imageId)", cpp);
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
        Assert.Equal(0, DspProgramGenerator.Generate(dol, path));
        var cpp = File.ReadAllText(path);
        Assert.Contains("unsigned RunCompiled(Core&, unsigned) { return 0; }", cpp);
        Assert.DoesNotContain("stale", cpp);
    }
}
