using System;
using System.Collections.Generic;
using System.Linq;
using Translator.Core.Analysis;
using Translator.Core.Ir;

namespace Translator.Core.Translation;

/// <summary>
/// The whole-program "XER.SO is always 0" fact. Integer compares copy SO into their CR field, which is
/// the only reason most functions read XER at all.
/// </summary>
public static class SummaryOverflowInvariant
{
    public const string CheckTarget = "PPC_CheckSummaryOverflow";

    /// <summary>
    /// True when <paramref name="function"/> can set SO on its own: overflow-form arithmetic, or a move
    /// to XER of a value it did not load. A loaded value is a saved XER coming back, which has SO clear
    /// as long as nothing else sets it, so <see cref="Apply"/> only checks it at run time.
    /// </summary>
    public static bool SetsSummaryOverflow(IrFunction function)
    {
        ArgumentNullException.ThrowIfNull(function);
        var moved = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        foreach (var instruction in function.Blocks.SelectMany(static block => block.Instructions))
        {
            if (instruction is IrCall call && GuestHelperEffectCatalog.CanSetSummaryOverflow(call)) return true;
            if (XerMoveSource(instruction) is not { } source) continue;
            if (source.RegisterName is { } register) moved.Add(register);
            else if (source.Constant is not { } constant || (constant & 0x80000000) != 0) return true;
        }
        if (moved.Count == 0) return false;

        foreach (var instruction in function.Blocks.SelectMany(static block => block.Instructions))
        {
            switch (instruction)
            {
                case IrLoad load:
                    moved.Remove(load.Destination);
                    break;
                case IrBinary { Op: "and", Left.RegisterName: { } left } copy when IsXer(left):
                    moved.Remove(copy.Destination);
                    break;
            }
        }
        return moved.Count != 0;
    }

    /// <summary>
    /// Drops the XER read from every compare and checks each value moved to XER before it lands.
    /// </summary>
    public static IrFunction Apply(IrFunction function)
    {
        ArgumentNullException.ThrowIfNull(function);
        if (!function.Blocks.Any(static block => block.Instructions.Any(static instruction =>
                instruction is IrSetCrField || XerMoveSource(instruction) is not null)))
            return function;

        var blocks = new List<IrBasicBlock>(function.Blocks.Count);
        foreach (var block in function.Blocks)
        {
            var instructions = new List<IrInstruction>(block.Instructions.Count);
            foreach (var instruction in block.Instructions)
            {
                if (XerMoveSource(instruction) is { } source)
                    instructions.Add(new IrCall(string.Empty, CheckTarget, [source]));
                instructions.Add(instruction is IrSetCrField compare
                    ? compare with { SummaryOverflowClear = true }
                    : instruction);
            }
            blocks.Add(new IrBasicBlock(block.Label, instructions));
        }
        return new IrFunction(function.Name, function.EntryLabel, blocks);
    }

    private static IrValue? XerMoveSource(IrInstruction instruction) => instruction switch
    {
        IrBinary binary when IsXer(binary.Destination) => binary.Left,
        IrAssign assign when IsXer(assign.Destination) => assign.Value,
        _ => null
    };

    private static bool IsXer(string register) =>
        RegisterNameUtils.HardwareBase(register.AsSpan()).Equals("xer", StringComparison.OrdinalIgnoreCase);
}
