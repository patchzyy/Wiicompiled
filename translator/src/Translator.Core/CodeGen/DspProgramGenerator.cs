using System.Buffers.Binary;
using System.Globalization;
using System.Numerics;
using System.Text;
using Translator.Core.IO;
using Translator.Core.Parsing.Dol;
using Translator.Core.Parsing.Rel;

namespace Translator.Core.CodeGen;

public static class DspProgramGenerator
{
    private const int ImageWords = 4096;
    private const int ImageBytes = ImageWords * sizeof(ushort);
    private const int BlockWords = 64;
    private const int VectorBytes = 32;
    // uploads start and end on a cache line.
    private const int UploadAlignment = 32;
    // what the runtime fills the rest of the instruction ram with.
    private const ushort Halt = 0x0021;

    private sealed record Program(int Index, IReadOnlyList<uint> Ids, ReadOnlyMemory<byte> Bytes);

    public static int Generate(DolFile dol, string outputPath) => Generate(dol, [], outputPath);

    public static int Generate(DolFile dol, IReadOnlyList<RelImage> modules, string outputPath)
    {
        var programs = Scan(DataSections(dol, modules));
        var source = new StringBuilder();
        source.AppendLine("#include \"dsp/execute.h\"");
        source.AppendLine("namespace WiiDsp {");
        if (programs.Count == 0)
        {
            source.AppendLine("unsigned RunCompiled(Core&, unsigned) { return 0; }");
        }
        else
        {
            source.AppendLine("namespace {");
            // share each specialized instruction across all blocks and images.
            source.AppendLine("template<u16 op> [[gnu::noinline]] void RunOp(Core& c) { ExecuteFixed<op>(c); }");
            foreach (var program in programs)
                EmitProgram(source, program);
            source.AppendLine("}");
            EmitDispatch(source, programs);
        }
        source.AppendLine("}");
        FileOutput.WriteTextIfChanged(outputPath, source.ToString());
        FileOutput.WriteTextIfChanged(outputPath + ".count", programs.Count.ToString(CultureInfo.InvariantCulture));
        return programs.Count;
    }

    internal static int ReadProgramCount(string outputPath)
    {
        if (!TrackedFs.FileExists(outputPath)) return 0;
        var path = outputPath + ".count";
        // each program emits at least one case per word. reject impossible counts before allocating the manifest.
        if (!int.TryParse(TrackedFs.ReadAllText(path), NumberStyles.None, CultureInfo.InvariantCulture, out var count) ||
            count > TrackedFs.FileLength(outputPath) / ImageWords)
            throw new InvalidDataException($"Invalid DSP program count in '{path}'.");
        return count;
    }

    private static IEnumerable<ReadOnlyMemory<byte>> DataSections(DolFile dol, IReadOnlyList<RelImage> modules)
    {
        foreach (var section in dol.Sections)
            if (section.Kind == SectionKind.Data)
                yield return section.Data;

        foreach (var image in modules)
        foreach (var section in image.Module.Sections)
            if (!section.Executable && section.FileOffset < image.Module.BssOffset && section.Size >= VectorBytes)
                yield return image.Data.AsMemory((int)section.FileOffset, (int)section.Size);
    }

    private static List<Program> Scan(IEnumerable<ReadOnlyMemory<byte>> sections)
    {
        var programs = new List<Program>();
        foreach (var section in sections)
        for (var offset = 0; offset <= section.Length - VectorBytes; offset++)
        {
            // every vector table starts with a zero, halt, jump or return.
            if (section.Span[offset] is not (0 or 2))
                continue;
            var data = section.Slice(offset, Math.Min(ImageBytes, section.Length - offset));
            var shortest = ShortestUpload(data.Span, offset);
            if (shortest == 0)
                continue;

            var image = Pad(data);
            if (!programs.Any(p => image.AsSpan().SequenceEqual(p.Bytes.Span)))
                programs.Add(new Program(programs.Count, ImageIds(data, shortest), image));
        }
        return programs;
    }

    // 0 when there is no program here.
    private static int ShortestUpload(ReadOnlySpan<byte> data, int offset)
    {
        var ax = HasAxVectors(data);
        if (!ax && (offset % UploadAlignment != 0 || !HasVectors(data)))
            return 0;
        var end = CodeEnd(data);
        var shortest = Math.Min((int)RelFile.AlignUp((uint)end * sizeof(ushort), UploadAlignment), data.Length);
        // AX uploads a full image, others with its vectors may not.
        if (ax)
            return end == 0 ? ImageBytes : shortest;
        // the sdk's start-up stub fits in one block, and isn't worth compiling.
        return end <= BlockWords ? 0 : shortest;
    }

    // a reserved vector followed by seven absolute jumps into instruction ram.
    private static bool HasAxVectors(ReadOnlySpan<byte> data)
    {
        if (data.Length < ImageBytes || Word(data, 0) != 0 || Word(data, 1) != 0)
            return false;
        for (var pc = 2; pc < 16; pc += 2)
        {
            if (Word(data, pc) != 0x029f || Word(data, pc + 1) >= ImageWords)
                return false;
        }
        return true;
    }

    // other programs also leave vectors empty, or return from them right away.
    private static bool HasVectors(ReadOnlySpan<byte> data)
    {
        var used = false;
        for (var pc = 0; pc < 16; pc += 2)
        {
            var op = Word(data, pc);
            if (op is not (0 or Halt or 0x02ff) && (op != 0x029f || Word(data, pc + 1) >= ImageWords))
                return false;
            used |= op != 0;
        }
        return used;
    }

    // follows the code from the vectors and the sdk's entry point after them, up to the last word it reaches.
    // 0 when the code makes no sense or never mails the cpu, which every program has to.
    private static int CodeEnd(ReadOnlySpan<byte> data)
    {
        var words = data.Length / sizeof(ushort);
        var opcodes = new HashSet<int>();
        var operands = new HashSet<int>();
        var pending = new Stack<int>(Enumerable.Range(0, 9).Select(vector => vector * 2));
        var end = 0;
        var mails = false;
        while (pending.TryPop(out var pc))
        {
            var skippable = false;
            while (opcodes.Add(pc))
            {
                if (pc >= words || operands.Contains(pc))
                    return 0;
                var op = Word(data, pc++);
                ushort operand = 0;
                if (HasOperand(op))
                {
                    if (pc >= words || opcodes.Contains(pc))
                        return 0;
                    operands.Add(pc);
                    operand = Word(data, pc++);
                }
                end = Math.Max(end, pc);

                // si, sr and srs to the mailbox at 0xfffc
                mails |= op == 0x16fc || ((op & 0xffe0) == 0x00e0 && operand == 0xfffc) || (op & 0xfcff) == 0x2cfc;
                // jcc and callcc. higher targets are in the boot rom.
                if ((op & 0xffd0) == 0x0290 && operand < ImageWords)
                    pending.Push(operand);
                if (!skippable && (op is Halt or 0x029f or 0x02df or 0x02ff || (op & 0xff1f) == 0x170f))
                    break;
                skippable = (op & 0xfff0) == 0x0270;
            }
        }
        return mails ? end : 0;
    }

    // matches InstructionSize in the runtime's dsp/branch.h.
    private static bool HasOperand(ushort op) =>
        (op & 0xffe0) is 0x0060 or 0x0080 or 0x00c0 or 0x00e0 ||
        (op & 0xff00) is 0x1100 or 0x1600 ||
        (op & 0xffd0) == 0x0290 ||
        (op & 0xfeff) is 0x0200 or 0x0220 or 0x0240 or 0x0260 or 0x0280 or 0x02a0 or 0x02c0;

    // only the game's code knows how much it uploads, so list the image of every length it can be.
    private static List<uint> ImageIds(ReadOnlyMemory<byte> data, int shortest)
    {
        var padded = Pad(data[..shortest]);
        uint id = 0;
        foreach (var value in padded)
            id = BitOperations.RotateLeft(id ^ value, 3);
        var ids = new List<uint> { id };
        // each 32-byte line rotates the id by 96 bits, so only the bytes replacing halts change it.
        for (var length = shortest + UploadAlignment; length <= data.Length; length += UploadAlignment)
        {
            for (var i = length - UploadAlignment; i < length; i++)
                id = BitOperations.RotateLeft(id ^ padded[i] ^ data.Span[i], 3);
            ids.Add(id);
        }
        return ids;
    }

    private static byte[] Pad(ReadOnlyMemory<byte> data)
    {
        var image = new byte[ImageBytes];
        var length = data.Length & ~1;
        data.Span[..length].CopyTo(image);
        for (; length < ImageBytes; length += sizeof(ushort))
            BinaryPrimitives.WriteUInt16BigEndian(image.AsSpan(length), Halt);
        return image;
    }

    private static ushort Word(ReadOnlySpan<byte> image, int pc) =>
        BinaryPrimitives.ReadUInt16BigEndian(image[(pc * sizeof(ushort))..]);

    private static void EmitProgram(StringBuilder source, Program program)
    {
        var name = $"Program{program.Index}";
        for (var start = 0; start < ImageWords; start += BlockWords)
        {
            source.AppendLine($"unsigned {name}Block{start / BlockWords}(Core& c, unsigned budget) {{");
            source.AppendLine("    unsigned executed = 0;");
            source.AppendLine("    switch (c.pc) {");
            for (var pc = start; pc < start + BlockWords; pc++)
            {
                var op = Word(program.Bytes.Span, pc);
                source.AppendLine($"    case {pc}:");
                source.AppendLine($"        if (c.iram[{pc}] != 0x{op:x4}) return executed;");
                source.AppendLine($"        RunOp<0x{op:x4}>(c);");
                source.AppendLine("        ++executed;");
                if (pc + 1 < start + BlockWords)
                {
                    // return to dispatch for branches, loops and two-word instructions.
                    source.AppendLine($"        if (executed == budget || c.pc != {pc + 1} || c.exceptions || c.irq || (c.control & 4)) return executed;");
                    source.AppendLine("        [[fallthrough]];");
                }
            }
            source.AppendLine("    }");
            source.AppendLine("    return executed;");
            source.AppendLine("}");
        }

        source.AppendLine($"unsigned {name}(Core& c, unsigned budget) {{");
        source.AppendLine($"    switch (c.pc / {BlockWords}) {{");
        for (var block = 0; block < ImageWords / BlockWords; block++)
            source.AppendLine($"    case {block}: return {name}Block{block}(c, budget);");
        source.AppendLine("    default: return 0;");
        source.AppendLine("    }");
        source.AppendLine("}");
    }

    private static void EmitDispatch(StringBuilder source, List<Program> programs)
    {
        source.AppendLine("unsigned RunCompiled(Core& c, unsigned budget) {");
        source.AppendLine("    if (!budget) return 0;");
        source.AppendLine("    switch (c.imageId) {");
        foreach (var group in programs
                     .SelectMany(p => p.Ids.Distinct(), (program, id) => (program, id))
                     .GroupBy(entry => entry.id, entry => entry.program))
        {
            source.AppendLine($"    case 0x{group.Key:x8}u:");
            // a hash collision can only select a block while its live opcodes match.
            foreach (var program in group)
                source.AppendLine($"        if (auto n = Program{program.Index}(c, budget)) return n;");
            source.AppendLine("        return 0;");
        }
        source.AppendLine("    default: return 0;");
        source.AppendLine("    }");
        source.AppendLine("}");
    }
}
