using System.Collections.Generic;
using System.Text;
using Translator.Core.Analysis;
using Translator.Core.Ir;
using Translator.Core.Representation;

namespace Translator.Core.CodeGen;

public sealed partial class CxxLinearCodeGenerator
{
    private static int NextStackOperation(IReadOnlyList<IrInstruction> instructions, int index)
    {
        while (++index < instructions.Count && instructions[index] is IrTracePpc or IrComment) { }
        return index;
    }

    private readonly record struct StackFprSave(
        int Fpr, IrValue Source, IrBinary PairAddress, int Displacement, string? Range, int RangeOffset, int End);

    private static bool TryStackFprSave(
        IReadOnlyList<IrInstruction> instructions, int index, IReadOnlySet<string>? stackRanges,
        IReadOnlyDictionary<string, bool> localPaired, StackAddressFacts stackFacts,
        RepresentationEnvironment types, out StackFprSave save)
    {
        save = default;
        if (index >= instructions.Count) return false;
        IrAddress address;
        IrValue source;
        string? range = null;
        var rangeOffset = 0;
        switch (instructions[index])
        {
            case IrResolvedStore { SizeBytes: 8, RangeOffset: >= 0 and <= ushort.MaxValue - 7 } store
                when stackRanges?.Contains(store.Range) == true:
                address = store.OriginalAddress;
                source = store.Source;
                range = store.Range;
                rangeOffset = store.RangeOffset;
                break;
            case IrStore { SizeBytes: 8 } store:
                address = store.Address;
                source = store.Source;
                break;
            default:
                return false;
        }

        var fpr = KnownSingleFprBit(source.RegisterName);
        if (fpr < 14 || source.Kind != "register" || IsPairedFloatValue(source, localPaired) || HasSeparatePs1(source) ||
            _nativeFprs?.ReadPending(fpr) is not null || GetRegisterBaseName(address.Base) != "r1" ||
            address.Offset is < FlatMinDisplacement or > FlatMaxDisplacement - 15)
            return false;

        var add = NextStackOperation(instructions, index);
        if (add >= instructions.Count || instructions[add] is not IrBinary
            { Op: "add", Left.Kind: "register", Right.Kind: "const" } pair ||
            pair.Left.RegisterName != address.Base || pair.Right.Constant != address.Offset + 8 ||
            IsCpuRegister(pair.Destination) || types.Get(pair.Destination).IsFloat)
            return false;

        var end = NextStackOperation(instructions, add);
        if (end >= instructions.Count || instructions[end] is not IrCall
            {
                Destination: "", Target: "PPC_PsqStKnown_00000000",
                Arguments: [var pointer, var value, { Kind: "const", Constant: 0 }, { Kind: "const", Constant: 0 }]
            } || value != source || pointer.RegisterName != pair.Destination ||
            !stackFacts.TryResolve(pointer, out var displacement) || displacement != address.Offset + 8)
            return false;

        save = new StackFprSave(fpr, source, pair, displacement, range, rangeOffset, end);
        return true;
    }

    private static int BeginStackFprSave(
        IReadOnlyList<IrInstruction> instructions, int index, IReadOnlySet<string>? stackRanges,
        IReadOnlyDictionary<string, bool> localPaired, StackAddressFacts stackFacts,
        StringBuilder body, RepresentationEnvironment types)
    {
        if (!TryStackFprSave(instructions, index, stackRanges, localPaired, stackFacts, types, out var first)) return -1;
        var slots = new StackFprSave[4];
        slots[0] = first;
        var count = 1;
        while (count < slots.Length &&
               TryStackFprSave(instructions, NextStackOperation(instructions, slots[count - 1].End),
                   stackRanges, localPaired, stackFacts, types, out var next) &&
               next.Fpr == first.Fpr - count && next.Displacement == first.Displacement - 16 * count &&
               next.PairAddress.Left == first.PairAddress.Left && next.Range == first.Range &&
               (next.Range is null || next.RangeOffset == first.RangeOffset - 16 * count))
            slots[count++] = next;
        if (count < 2) return -1;

        // ResolvePsqPairHostD checks the entire D-form window. Keep both
        // original pointers and the original instructions on any miss.
        var low = slots[count - 1];
        var doubles = low.Range is null ? "stack_pairs - 8" : $"{low.Range} + {low.RangeOffset}u";
        var rangeCheck = low.Range is null ? "" : $" && {low.Range}";
        var arguments = new string[count];
        for (var i = 0; i < count; ++i)
        {
            var pair = slots[i].PairAddress;
            var address = BinaryExpressionWithOperands(pair, ToExpression(pair.Left, types), ToExpression(pair.Right, types));
            body.AppendLine($"    {pair.Destination} = {address};");
            arguments[count - 1 - i] = ToExpression(slots[i].Source, types);
        }
        body.AppendLine($"    if (auto* stack_pairs = MemoryInline::ResolvePsqPairHostD<{low.Displacement}>({low.PairAddress.Destination}); stack_pairs{rangeCheck}) [[likely]] {{");
        body.AppendLine($"        PpcSaveStackFprsInline({doubles}, stack_pairs, {{{string.Join(", ", arguments)}}});");
        body.AppendLine("    } else {");
        return low.End;
    }

    private static bool IsStackFprRestore(IrResolvedLoad load, IReadOnlySet<string>? stackRanges) =>
        load is { SizeBytes: 8, RangeOffset: >= 0 and <= ushort.MaxValue - 7 } &&
        stackRanges?.Contains(load.Range) == true && GetRegisterBaseName(load.OriginalAddress.Base) == "r1" &&
        load.OriginalAddress.Offset is >= FlatMinDisplacement and <= FlatMaxDisplacement - 7 &&
        KnownSingleFprBit(load.Destination) >= 14;

    private static int BeginStackFprRestore(
        IReadOnlyList<IrInstruction> instructions, int index, IReadOnlySet<string> stackRanges,
        StringBuilder body, RepresentationEnvironment types)
    {
        if (instructions[index] is not IrResolvedLoad high || !IsStackFprRestore(high, stackRanges))
            return -1;
        var next = NextStackOperation(instructions, index);
        var first = KnownSingleFprBit(high.Destination);
        var end = index;
        body.AppendLine($"    if ({high.Range}) [[likely]] {{");
        if (next < instructions.Count && instructions[next] is IrResolvedLoad { SizeBytes: 8, RangeOffset: >= 0 } low &&
            low.Range == high.Range && low.RangeOffset == high.RangeOffset - 16 &&
            low.OriginalAddress.Base == high.OriginalAddress.Base &&
            low.OriginalAddress.Offset == high.OriginalAddress.Offset - 16 &&
            low.OriginalAddress.Offset >= FlatMinDisplacement &&
            first >= 15 && KnownSingleFprBit(low.Destination) == first - 1)
        {
            body.AppendLine($"        PpcRestoreStackFprsInline({low.Range} + {low.RangeOffset}u, " +
                $"{ToDestination(low.Destination, types)}, {ToDestination(high.Destination, types)});");
            end = next;
        }
        else
        {
            // An unpaired lfd must still fault in order with the surrounding restores.
            body.AppendLine($"        {ToDestination(high.Destination, types)} = PpcRestoreStackFprInline({high.Range} + {high.RangeOffset}u);");
        }
        body.AppendLine("    } else {");
        return end;
    }
}
