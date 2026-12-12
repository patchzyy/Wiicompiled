using System.Collections.Generic;
using System.Text;
using Translator.Core.Analysis.Ssa;
using Translator.Core.Ir;
using Translator.Core.Representation;

namespace Translator.Core.CodeGen;

public sealed partial class CxxLinearCodeGenerator
{
    private sealed record FlagCopy(
        IrResolvedLoad Load, IrResolvedStore Store, string Accumulator, string Masks, string ExitLabel)
    {
        public string Condition(RepresentationEnvironment types) =>
            $"MemoryInline::TryCopy16WithFlags<{Masks}>(" +
            $"{Address(Load.OriginalAddress, types)}, {Address(Store.OriginalAddress, types)}, " +
            $"{ToDestination(Load.Destination, types)}, {ToDestination(Accumulator, types)})";
    }

    // Both arms rejoin at the next lane. The compare must be dead on both edges.
    private static bool IsFlagCopyBranch(
        IReadOnlyList<IrBasicBlock> blocks, int index, IrCfg cfg, FlagElisionPlan flags, string value)
    {
        var transfer = blocks[index];
        var test = blocks[index + 1];
        var set = blocks[index + 2];
        var next = blocks[index + 3];
        return test.Instructions is [IrTracePpc, IrBranch branch] &&
               branch.TrueLabel == next.Label && branch.FalseLabel == set.Label &&
               test.Label != cfg.Entry && set.Label != cfg.Entry && next.Label != cfg.Entry &&
               cfg.Predecessors(test.Label).Count == 1 && cfg.Predecessors(set.Label).Count == 1 &&
               cfg.Predecessors(next.Label).Count == 2 &&
               flags.SuppressedInstructions.Contains((transfer.Label, transfer.Instructions.Count - 2)) &&
               flags.FusedBranches.TryGetValue(test.Label, out var compare) &&
               compare is { IsFloat: false, Comparison: FusedComparison.Equal,
                   MaterializeOn: FusedCrMaterializeEdge.None, Right.Constant: 0 } &&
               compare.Left.RegisterName == value;
    }

    // Unrolled lhz / sth / cmpwi / beq / ori(s) runs. Keep the original slow path.
    private static Dictionary<int, FlagCopy>? FindFlagCopies(IrFunction function, IrCfg cfg, FlagElisionPlan flags)
    {
        const int minimum = 8;
        if (flags.FusedBranches.Count < minimum) return null;

        var blocks = function.Blocks;
        Dictionary<int, FlagCopy>? copies = null;
        for (var start = 0; start + minimum * 3 < blocks.Count; ++start)
        {
            var first = blocks[start].Instructions;
            if (first.Count < 6 || first[^6] is not IrResolvedLoad { SizeBytes: 2 } source ||
                first[^4] is not IrResolvedStore { SizeBytes: 2 } destination ||
                !TryParseGprRegisterIndex(source.OriginalAddress.Base, out var src) ||
                !TryParseGprRegisterIndex(destination.OriginalAddress.Base, out var dst) ||
                !TryParseGprRegisterIndex(source.Destination, out var value) || value == src || value == dst)
                continue;

            var count = 0;
            var masks = new StringBuilder();
            string? accumulator = null;
            for (; count < 32 && start + (count + 1) * 3 < blocks.Count; ++count)
            {
                var index = start + count * 3;
                var transfer = blocks[index].Instructions;
                if (transfer is not [.., IrResolvedLoad { SizeBytes: 2 } load, IrTracePpc,
                        IrResolvedStore { SizeBytes: 2 } store, IrTracePpc, IrSetCrField, IrTracePpc] ||
                    blocks[index + 2].Instructions is not [IrBinary { Op: "or", Left.RegisterName: { } prior,
                        Right.Constant: { } bits } merge, IrTracePpc] ||
                    !IsFlagCopyBranch(blocks, index, cfg, flags, load.Destination))
                    break;

                if (store.Source.RegisterName != load.Destination ||
                    GetRegisterBaseName(load.Destination) != GetRegisterBaseName(source.Destination) ||
                    !TryParseGprRegisterIndex(merge.Destination, out var mask) ||
                    mask == src || mask == dst || mask == value ||
                    GetRegisterBaseName(prior) != GetRegisterBaseName(merge.Destination) ||
                    accumulator is not null && GetRegisterBaseName(prior) != GetRegisterBaseName(accumulator))
                    break;

                if (load.Range != source.Range || store.Range != destination.Range ||
                    load.RangeOffset != source.RangeOffset + count * 2 ||
                    store.RangeOffset != destination.RangeOffset + count * 2 ||
                    load.OriginalAddress.Base != source.OriginalAddress.Base ||
                    store.OriginalAddress.Base != destination.OriginalAddress.Base ||
                    load.OriginalAddress.Offset != source.OriginalAddress.Offset + count * 2 ||
                    store.OriginalAddress.Offset != destination.OriginalAddress.Offset + count * 2)
                    break;

                var prefix = 0;
                while (prefix < transfer.Count - 6 && transfer[prefix] is IrPhi phi &&
                       GetRegisterBaseName(phi.Destination) == GetRegisterBaseName(prior))
                    ++prefix;
                if (prefix != transfer.Count - 6) break;
                accumulator ??= merge.Destination;
                if (count != 0) masks.Append(", ");
                masks.Append($"0x{unchecked((uint)bits):X}u");
            }
            if (count < minimum) continue;

            copies ??= new();
            copies[start] = new FlagCopy(source, destination, accumulator!, masks.ToString(),
                blocks[start + count * 3].Label);
            start += count * 3 - 1;
        }
        return copies;
    }
}
