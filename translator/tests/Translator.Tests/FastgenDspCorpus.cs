using System.Buffers.Binary;
using System.Globalization;
using System.Numerics;
using System.Text.RegularExpressions;
using Translator.Core.CodeGen;
using Xunit;

namespace Translator.Tests;

internal static class FastgenDspCorpus
{
    private const int ImageWords = 4096;
    private const int FirstWord = 32;

    public static int Generate(string generated)
    {
        var empty = Path.Combine(Directory.CreateDirectory(Path.Combine(generated, "empty_dsp")).FullName, "dsp_programs.cpp");
        Assert.Equal(0, DspProgramGenerator.Generate(SyntheticDolFactory.Create(0), empty));
        Assert.Equal(0, DspProgramGenerator.ReadProgramCount(empty));
        Assert.Contains("unsigned RunCompiled(Core&, unsigned) { return 0; }", File.ReadAllText(empty));

        var images = Enumerable.Range(0, 4).Select(Image).ToArray();
        var sections = images.Select((data, index) =>
            SyntheticDolFactory.Data(index, 0x80008000u + (uint)(index * data.Length), data)).ToArray();
        var dol = SyntheticDolFactory.Create(0, sections: sections);
        var path = Path.Combine(generated, "dsp_programs.cpp");
        var count = DspProgramGenerator.Generate(dol, path);
        Assert.Equal(images.Length, count);
        Assert.Equal(count, DspProgramGenerator.ReadProgramCount(path));

        var source = File.ReadAllText(path).ReplaceLineEndings("\n");
        VerifyHandlers(source, images);
        VerifyDispatch(source, images);
        return count;
    }

    private static byte[] Image(int index)
    {
        var image = new byte[ImageWords * 2];
        void Write(int pc, int op) =>
            BinaryPrimitives.WriteUInt16BigEndian(image.AsSpan(pc * 2), checked((ushort)op));

        // ax vectors point at a halt. the scanner keeps the full upload, and the exam starts at every pc.
        for (var vector = 1; vector < 8; ++vector)
        {
            Write(2 * vector, 0x029f);
            Write(2 * vector + 1, 16);
        }
        Write(16, 0x0021);
        for (var pc = 17; pc < ImageWords; ++pc)
            Write(pc, 0x8000);

        if (index < 3)
        {
            // the banks differ at the same byte of each word. each 32-byte rotation repeats an even number of times.
            for (var pc = FirstWord; pc < ImageWords; ++pc)
                Write(pc, index * ImageWords + pc - FirstWord);
            return image;
        }

        // finish the three banks, then pair each move with a varying main instruction.
        var next = FirstWord;
        for (var bank = 1; bank <= 3; ++bank)
        for (var i = FirstWord; i > 0; --i)
            Write(next++, bank * ImageWords - i);
        for (var move = 0; move < 128; ++move)
            Write(next++, 0x3000 + (move % 32) * 128 + move);
        for (var move = 0; move < 256; ++move)
            Write(next++, 0x4000 + (move % 192) * 256 + move);
        Write(next, 0xffff);
        return image;
    }

    private static void VerifyHandlers(string source, byte[][] images)
    {
        var whole = new bool[12 * 1024];
        var moves = new bool[128 + 256];
        var mains = new bool[32 + 192];
        var words = 0;
        foreach (Match match in Regex.Matches(source, @"if \(c\.iram\[(\d+)\] != 0x([0-9a-f]{4})\) return executed;\n +RunOp<0x\2>\(c\);"))
        {
            var pc = words % ImageWords;
            var op = ushort.Parse(match.Groups[2].Value, NumberStyles.HexNumber, CultureInfo.InvariantCulture);
            Assert.Equal(pc, int.Parse(match.Groups[1].Value, CultureInfo.InvariantCulture));
            Assert.Equal(BinaryPrimitives.ReadUInt16BigEndian(images[words / ImageWords].AsSpan(pc * 2)), op);
            ++words;
            if (op < 0x3000)
                whole[op] = true;
            else if (op < 0x4000)
            {
                moves[op & 0x7f] = true;
                mains[(op - 0x3000) >> 7] = true;
            }
            else
            {
                moves[128 + (op & 0xff)] = true;
                mains[32 + ((op - 0x4000) >> 8)] = true;
            }
        }
        Assert.Equal(images.Length * ImageWords, words);
        Assert.DoesNotContain(false, whole);
        Assert.DoesNotContain(false, moves);
        Assert.DoesNotContain(false, mains);
    }

    private static void VerifyDispatch(string source, byte[][] images)
    {
        var ids = images.Select(image => image.Aggregate(0u, (id, b) => BitOperations.RotateLeft(id ^ b, 3))).ToArray();
        Assert.Equal(ids[0], ids[1]);
        Assert.Equal(ids[0], ids[2]);
        var groups = Enumerable.Range(0, images.Length).GroupBy(index => ids[index]).ToArray();
        Assert.Equal(groups.Length, Regex.Matches(source, @"case 0x[0-9a-f]{8}u:").Count);
        foreach (var group in groups)
        {
            var calls = string.Concat(group.Select(index => $"        if (auto n = Program{index}(c, budget)) return n;\n"));
            Assert.Contains($"    case 0x{group.Key:x8}u:\n{calls}        return 0;", source);
        }
    }
}
