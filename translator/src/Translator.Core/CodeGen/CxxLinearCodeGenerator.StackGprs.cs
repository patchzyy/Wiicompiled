using System;
using System.Collections.Generic;
using System.Text;
using Translator.Core.Ir;
using Translator.Core.Representation;

namespace Translator.Core.CodeGen;

public sealed partial class CxxLinearCodeGenerator
{
    internal static bool IsNonvolatileGprQuad(string? a, string? b, string? c, string? d) =>
        a is not null && b is not null && c is not null && d is not null &&
        TryParseGprRegisterIndex(a, out var first) && first >= 14 &&
        TryParseGprRegisterIndex(b, out var second) && second == first + 1 &&
        TryParseGprRegisterIndex(c, out var third) && third == first + 2 &&
        TryParseGprRegisterIndex(d, out var fourth) && fourth == first + 3;

    private static HashSet<string>? FindStackRanges(IrFunction function, bool allowFrameCopies, bool allowStackFprs)
    {
        HashSet<string>? ranges = null;
        foreach (var block in function.Blocks)
        {
            IrInstruction? previous = null, penultimate = null;
            foreach (var instruction in block.Instructions)
            {
                if (instruction is IrTracePpc or IrComment) continue;
                var definition = previous;
                // The last lfd may be scheduled between the r11 setup and the GPR restore.
                if (allowStackFprs && instruction is IrResolveGuestMemoryRange
                        { NeedsReadAccess: true, NeedsWriteAccess: false, Base.RegisterName: { } restoreBase } &&
                    GetRegisterBaseName(restoreBase) == "r11" &&
                    previous is IrResolvedLoad load && IsStackFprRestore(load, ranges))
                    definition = penultimate;
                penultimate = previous;
                previous = instruction;
                if (instruction is IrResolveGuestMemoryRange { Length: > 0 } range &&
                    range.Base.RegisterName is { } name)
                {
                    // Save/restore thunks set up r11 from the frame.
                    long offset = range.MinOffset;
                    if (GetRegisterBaseName(name) != "r1")
                    {
                        if (!allowFrameCopies || definition is not IrBinary { Op: "add", Left.RegisterName: { } source,
                                Right.Constant: { } displacement } copy ||
                            copy.Destination != name || GetRegisterBaseName(source) != "r1" ||
                            displacement is < short.MinValue or > short.MaxValue)
                            continue;
                        offset += displacement;
                    }
                    if (offset >= short.MinValue && offset + range.Length - 1 <= short.MaxValue)
                        (ranges ??= new(StringComparer.Ordinal)).Add(range.Destination);
                }
            }
        }
        return ranges;
    }

    // Keep the original pairs on the checked-memory path.
    private static int BeginStackGprGroup(
        IReadOnlyList<IrInstruction> instructions, int index, HashSet<string> stackRanges,
        StringBuilder body, RepresentationEnvironment types)
    {
        var load = instructions[index] is IrResolvedLoadPair;
        string? range = null;
        int offset = 0, first = 0, count = 0;
        Span<int> indices = stackalloc int[4];
        for (var i = index; i < instructions.Count && count < 4; i++)
        {
            if (instructions[i] is IrTracePpc) continue;
            var pair = instructions[i] switch
            {
                IrResolvedLoadPair { ElementSizeBytes: 4, Descending: false } p when load =>
                    (p.Range, p.RangeOffset, A: p.FirstDestination, B: p.SecondDestination),
                IrResolvedStorePair { ElementSizeBytes: 4, Descending: false } p when !load =>
                    (p.Range, p.RangeOffset, A: p.FirstSource.RegisterName, B: p.SecondSource.RegisterName),
                _ => default
            };
            if (pair.A is null || pair.B is null ||
                !TryParseGprRegisterIndex(pair.A, out var a) || a < 14 ||
                !TryParseGprRegisterIndex(pair.B, out var b) || b != a + 1)
                break;
            if (count == 0)
            {
                if (pair.Range is null || !stackRanges.Contains(pair.Range)) return -1;
                (range, offset, first) = (pair.Range, pair.RangeOffset, a);
            }
            else if (pair.Range != range || pair.RangeOffset != offset + count * 8 || a != first + count * 2)
                break;
            indices[count++] = i;
        }
        if (count < 2) return -1;
        if (count == 3) count = 2;
        var width = count == 4 ? "<8>" : "";
        body.AppendLine($"    if ({range}) [[likely]] {{");
        if (load)
        {
            body.AppendLine($"        const auto saved = MemoryInline::ReadStackGprs{width}({range} + {offset}u);");
            for (int j = 0; j < count; ++j)
            {
                var p = (IrResolvedLoadPair)instructions[indices[j]];
                body.AppendLine($"        {ToDestination(p.FirstDestination, types)} = saved.words[{2 * j}];");
                body.AppendLine($"        {ToDestination(p.SecondDestination, types)} = saved.words[{2 * j + 1}];");
            }
        }
        else
        {
            string Value(IrValue value) => $"static_cast<uint32_t>({ToExpression(value, types)})";
            body.Append($"        MemoryInline::WriteStackGprs{width}({range} + {offset}u, {{{{");
            for (int j = 0; j < count; ++j)
            {
                var p = (IrResolvedStorePair)instructions[indices[j]];
                if (j != 0) body.Append(", ");
                body.Append($"{Value(p.FirstSource)}, {Value(p.SecondSource)}");
            }
            body.AppendLine("}});");
        }
        body.AppendLine("    } else {");
        return indices[count - 1];
    }
}
