using System.Buffers.Binary;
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

    private sealed record Program(int Index, uint Id, ReadOnlyMemory<byte> Bytes);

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
        return programs.Count;
    }

    private static IEnumerable<ReadOnlyMemory<byte>> DataSections(DolFile dol, IReadOnlyList<RelImage> modules)
    {
        foreach (var section in dol.Sections)
            if (section.Kind == SectionKind.Data)
                yield return section.Data;

        foreach (var image in modules)
        foreach (var section in image.Module.Sections)
            if (!section.Executable && section.FileOffset < image.Module.BssOffset && section.Size >= ImageBytes)
                yield return image.Data.AsMemory((int)section.FileOffset, (int)section.Size);
    }

    private static List<Program> Scan(IEnumerable<ReadOnlyMemory<byte>> sections)
    {
        var programs = new List<Program>();
        // reserved vector followed by seven absolute jumps into instruction ram.
        ReadOnlySpan<byte> prefix = [0, 0, 0, 0, 0x02, 0x9f];
        foreach (var section in sections)
        {
            var remaining = section;
            while (remaining.Length >= ImageBytes)
            {
                var offset = remaining.Span.IndexOf(prefix);
                if (offset < 0 || offset > remaining.Length - ImageBytes)
                    break;
                var image = remaining.Slice(offset, ImageBytes);
                remaining = remaining[(offset + 1)..];
                if (!HasVectors(image.Span))
                    continue;

                uint id = 0;
                foreach (var value in image.Span)
                    id = BitOperations.RotateLeft(id ^ value, 3);

                if (!programs.Any(p => p.Id == id && image.Span.SequenceEqual(p.Bytes.Span)))
                    programs.Add(new Program(programs.Count, id, image));
            }
        }
        return programs;
    }

    private static bool HasVectors(ReadOnlySpan<byte> image)
    {
        for (var pc = 2; pc < 16; pc += 2)
        {
            if (Word(image, pc) != 0x029f || Word(image, pc + 1) >= ImageWords)
                return false;
        }
        return true;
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
        foreach (var group in programs.GroupBy(p => p.Id))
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
