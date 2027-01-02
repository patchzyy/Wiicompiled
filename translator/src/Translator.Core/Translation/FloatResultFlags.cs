using System;
using System.Collections.Generic;
using System.Linq;
using Translator.Core.Analysis.Ssa;
using Translator.Core.Ir;

namespace Translator.Core.Translation;

/// <summary>
/// Sets the FPSCR result flags (FPRF) after the float operations whose flags an mcrfs or mffs in the
/// same function can still see. Every other function comes back unchanged.
/// </summary>
public static class FloatResultFlags
{
    public const string ResultTarget = "PPC_SetResultFlags";
    public const string PairedResultTarget = "PPC_PsSetResultFlags";
    public const string CompareTarget = "PPC_SetCompareFlags";

    // a compare only writes the condition part, arithmetic writes both
    [Flags]
    private enum Fprf { None = 0, Class = 0x10, Condition = 0x0F, All = Class | Condition }

    public static IrFunction Apply(IrFunction function)
    {
        ArgumentNullException.ThrowIfNull(function);
        if (!function.Blocks.Any(static block => block.Instructions.Any(static i => ReadBy(i) != Fprf.None)))
            return function;

        var cfg = IrCfg.Build(function);
        var neededAtEntry = new Dictionary<string, Fprf>(StringComparer.OrdinalIgnoreCase);
        Fprf NeededAtExit(IrBasicBlock block) => cfg.Successors(block.Label)
            .Aggregate(Fprf.None, (flags, next) => flags | neededAtEntry.GetValueOrDefault(next));

        bool changed;
        do
        {
            changed = false;
            foreach (var block in function.Blocks.Reverse())
            {
                var needed = Walk(block, NeededAtExit(block), null);
                changed |= needed != neededAtEntry.GetValueOrDefault(block.Label);
                neededAtEntry[block.Label] = needed;
            }
        } while (changed);

        var blocks = function.Blocks.Select(block =>
        {
            var reversed = new List<IrInstruction>(block.Instructions.Count + 1);
            Walk(block, NeededAtExit(block), reversed);
            reversed.Reverse();
            return new IrBasicBlock(block.Label, reversed);
        }).ToList();
        return new IrFunction(function.Name, function.EntryLabel, blocks);
    }

    /// <summary>Walks a block backwards and returns the flags needed at its start.</summary>
    private static Fprf Walk(IrBasicBlock block, Fprf needed, List<IrInstruction>? reversed)
    {
        for (var i = block.Instructions.Count - 1; i >= 0; i--)
        {
            var instruction = block.Instructions[i];
            var written = WrittenBy(instruction);
            if ((written & needed) != Fprf.None && Setter(instruction) is { } setter) reversed?.Add(setter);
            reversed?.Add(instruction);
            needed = needed & ~written | ReadBy(instruction);
        }
        return needed;
    }

    private static Fprf ReadBy(IrInstruction instruction) => instruction switch
    {
        IrCall { Target: "PPC_Mffs" } => Fprf.All,
        IrCall { Target: "PPC_Mcrfs" } move => Field(move.Arguments[1].Constant),
        _ => Fprf.None
    };

    private static Fprf WrittenBy(IrInstruction instruction) => instruction switch
    {
        // the flags do not survive a guest call
        IrIndirectCall => Fprf.All,
        IrCall { Target: "memset_zero_32" or "PpcValidateCacheLine" } => Fprf.None,
        IrCall call when !call.Target.StartsWith("PPC_", StringComparison.Ordinal) => Fprf.All,
        IrCall { Target: "PPC_Mtfsfi" } move => Field(move.Arguments[0].Constant),
        // fpscr bits 15 through 19 are the five result flags, most significant first
        IrCall { Target: "PPC_Mtfsb0" or "PPC_Mtfsb1", Arguments: [{ Constant: long bit }] }
            when bit is >= 15 and <= 19 => (Fprf)(1 << (19 - (int)bit)),
        // the mask has field 7 in its lowest bit
        IrCall { Target: "PPC_Mtfsf" } move =>
            ((move.Arguments[0].Constant & 0x10) != 0 ? Fprf.Class : Fprf.None) |
            ((move.Arguments[0].Constant & 0x08) != 0 ? Fprf.Condition : Fprf.None),
        _ => Setter(instruction) switch
        {
            null => Fprf.None,
            { Target: CompareTarget } => Fprf.Condition,
            _ => Fprf.All
        }
    };

    private static Fprf Field(long? field) => field switch
    {
        3 => Fprf.Class,
        4 => Fprf.Condition,
        _ => Fprf.None
    };

    private static IrCall? Setter(IrInstruction instruction) => instruction switch
    {
        IrBinary { Op: "add" or "sub" or "mul" or "fdiv" } binary when IsFpr(binary.Destination) =>
            Result(ResultTarget, 0, binary.Destination),
        IrBinary { Op: "frsp" } binary => Result(ResultTarget, 1, binary.Destination),
        IrSetCrField compare when IsFpr(compare.Left.RegisterName) => Compare(compare.FieldIndex),
        IrCall call => call.Target switch
        {
            "PPC_Fmadd" or "PPC_Fmsub" or "PPC_Fnmadd" or "PPC_Fnmsub" or "PPC_Frsqrte" =>
                Result(ResultTarget, 0, call.Destination),
            "PPC_Fadds" or "PPC_Fsubs" or "PPC_Fmuls" or "PPC_Fdivs" or "PPC_Fres" or
                "PPC_Fmadds" or "PPC_Fmsubs" or "PPC_Fnmadds" or "PPC_Fnmsubs" =>
                Result(ResultTarget, 1, call.Destination),
            "PPC_PsAdd" or "PPC_PsSub" or "PPC_PsMul" or "PPC_PsDiv" or
                "PPC_PsMadd" or "PPC_PsMsub" or "PPC_PsNmadd" or "PPC_PsNmsub" or
                "PPC_PsMadds0" or "PPC_PsMadds1" or "PPC_PsMuls0" or "PPC_PsMuls1" or
                "PPC_PsSum0" or "PPC_PsRes" or "PPC_PsRsqrte" => Result(PairedResultTarget, 0, call.Destination),
            "PPC_PsSum1" => Result(PairedResultTarget, 1, call.Destination),
            "PPC_PsCmpo0" or "PPC_PsCmpu0" or "PPC_PsCmpo1" or "PPC_PsCmpu1" =>
                Compare(call.Arguments[0].Constant ?? 0),
            _ => null
        },
        _ => null
    };

    /// <param name="selector">1 for a single result, or the lane of a paired one.</param>
    private static IrCall Result(string target, long selector, string register) =>
        new(string.Empty, target, [IrValue.Imm(selector), IrValue.Register(register)]);

    private static IrCall Compare(long field) =>
        new(string.Empty, CompareTarget, [IrValue.Imm(field), IrValue.Register("cr")]);

    private static bool IsFpr(string? register) => register is ['f', >= '0' and <= '9', ..];
}
