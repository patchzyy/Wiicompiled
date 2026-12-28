using System.Collections.Generic;
using Translator.Core.Disassembly;

namespace Translator.Core.Analysis;

// track high address halves spilled to the stack within a straight-line block
public sealed class SpilledConstants
{
    private readonly HashSet<uint> _boundaries = [];
    private readonly Dictionary<int, uint> _halves = [];
    private readonly Dictionary<int, uint> _slots = [];
    private readonly HashSet<int> _loaded = [];

    public SpilledConstants(IReadOnlyList<PpcInstruction> instructions)
    {
        for (var i = 0; i < instructions.Count; ++i)
        {
            var ins = instructions[i];
            if (ins.BranchTargets.Count != 0) _boundaries.UnionWith(ins.BranchTargets);
            if (i + 1 < instructions.Count && ins.EndAddress != instructions[i + 1].Address)
                _boundaries.Add(ins.EndAddress);
        }
    }

    public void Track(PpcInstruction ins, IDictionary<string, uint> registers)
    {
        foreach (var half in _halves.Keys)
            if (PpcRegisterEffects.MayWriteGpr(ins.Word, half)) _halves.Remove(half);
        if (PpcInstructionPatterns.TryGetLis(ins.Word, out var destination, out var high)) _halves[destination] = high << 16;

        var fields = new PpcWordFields(ins.Word);
        if (PpcInstructionPatterns.TryGetOr(ins.Word, out var source, out var copy, out var other) && source == other)
        {
            if (_loaded.Contains(source)) _loaded.Add(copy);
            else _loaded.Remove(copy);
        }
        else
        {
            foreach (var loaded in _loaded)
            {
                if (!PpcRegisterEffects.MayWriteGpr(ins.Word, loaded)) continue;
                _loaded.Remove(loaded);
                // keep new constants computed by the caller, discard implicit writes such as base updates
                if (fields.PrimaryOpcode is not (14 or 15 or 24 or 25)) registers.Remove($"r{loaded}");
            }
        }

        var register = fields.GprField0;
        var offset = fields.SignedImmediate16;
        var isSlot = fields.GprField1 == 1 && offset >= 0 && (offset & 3) == 0;
        if (PpcRegisterEffects.MayWriteGpr(ins.Word, 1) || !KeepsSlots(fields, isSlot))
        {
            _slots.Clear();
        }
        else if (isSlot && fields.PrimaryOpcode == 36) // stw
        {
            if (_halves.TryGetValue(register, out var stored)) _slots[offset] = stored;
            else _slots.Remove(offset);
        }
        else if (isSlot && fields.PrimaryOpcode == 32 && _slots.TryGetValue(offset, out var value)) // lwz
        {
            registers[$"r{register}"] = value;
            _loaded.Add(register);
        }

        if (PpcControlFlow.MayChangeControlFlow(ins.Word) || _boundaries.Contains(ins.EndAddress)) Forget(registers);
    }

    private void Forget(IDictionary<string, uint> registers)
    {
        foreach (var register in _loaded) registers.Remove($"r{register}");
        _loaded.Clear();
        _halves.Clear();
        _slots.Clear();
    }

    // a store through another register could alias any slot
    private static bool KeepsSlots(PpcWordFields fields, bool isSlot) =>
        fields.PrimaryOpcode is (>= 10 and <= 15) or (>= 20 and <= 29) or (>= 32 and <= 35) or
            (>= 40 and <= 43) or (>= 48 and <= 51) ||
        (fields.PrimaryOpcode == 36 && isSlot) ||
        (fields.PrimaryOpcode == 31 && fields.ExtendedOpcode == 444);
}
