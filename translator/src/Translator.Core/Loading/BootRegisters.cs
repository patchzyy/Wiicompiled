using Translator.Core.Disassembly;
using Translator.Core.Parsing.Dol;

namespace Translator.Core.Loading;

/// <summary>
/// The registers a game's boot code sets up before anything else runs: the stack top (r1) and the
/// small data bases (r2 and r13). They are read from the DOL, so no project has to state them.
/// </summary>
public sealed record BootRegisters(uint StackTop, uint SdaBase, uint Sda2Base)
{
    private const int MaxInstructions = 256;

    public static BootRegisters Read(DolFile dol)
    {
        var calls = new List<uint>();
        if (ReadInitializer(dol, dol.EntryPoint, calls) is { } entry)
            return entry;

        foreach (var function in calls.Distinct())
        {
            if (ReadInitializer(dol, function) is { } registers)
                return registers;
        }

        throw new InvalidDataException(
            $"No function called from the entry point 0x{dol.EntryPoint:X8} loads r1, r2 and r13, so this DOL does not start like a Wii SDK program.");
    }

    private static BootRegisters? ReadInitializer(DolFile dol, uint address, List<uint>? calls = null)
    {
        var values = new uint?[32];
        uint? stackTop = null;
        for (var i = 0; i < MaxInstructions && dol.TryReadWord(address, out var word); i++)
        {
            var fields = new PpcWordFields(word);
            var first = fields.GprField0;
            var second = fields.GprField1;
            switch (fields.PrimaryOpcode)
            {
                case 14 or 15: // addi, addis
                    var addend = (uint)fields.SignedImmediate16 << (fields.PrimaryOpcode == 15 ? 16 : 0);
                    values[first] = (second == 0 ? 0u : values[second]) + addend;
                    break;
                case 24 or 25: // ori, oris
                    values[second] = values[first] | (fields.UnsignedImmediate16 << (fields.PrimaryOpcode == 25 ? 16 : 0));
                    break;
                case 31 when fields.ExtendedOpcode == 444: // or, mr
                    values[second] = values[first] | values[fields.GprField2];
                    break;
                case 31 when fields.ExtendedOpcode is 19 or 83 or 339 or 371 or 595 or 659:
                    // moves from special registers overwrite rt
                    values[first] = null;
                    break;
                case 16 or 18 or 19:
                    var branch = PpcDecoder.Decode(address, word);
                    if (branch.IsReturn && !branch.IsConditionalBranch)
                        return Registers();
                    if (branch.IsUnconditionalBranch)
                    {
                        address = branch.BranchTargets[0];
                        continue;
                    }
                    if (branch.IsCall)
                    {
                        if (branch.BranchTargets.Count == 1 && branch.BranchTargets[0] == address + 4)
                            break;
                        if (!branch.IsConditionalBranch && branch.BranchTargets.Count != 0)
                            calls?.Add(branch.BranchTargets[0]);
                        // volatile temporaries cannot carry constants across a call
                        values[0] = null;
                        Array.Clear(values, 3, 10);
                    }
                    break;
                case 37 when second == 1 && values[1].HasValue:
                    // the first stack frame moves r1, sometimes before r2 and r13 are loaded
                    stackTop ??= values[1];
                    if (Registers() is { } initial)
                        return initial;
                    values[1] = null;
                    break;
                // the shared x-form estimate also counts read-only operands as writes
                case not 31:
                    for (var reg = 0; reg < values.Length; reg++)
                    {
                        if (values[reg].HasValue && PpcRegisterEffects.MayWriteGpr(word, reg))
                            values[reg] = null;
                    }
                    break;
            }
            address += 4;
        }
        return Registers();

        BootRegisters? Registers() =>
            (stackTop ?? values[1]) is uint stack && values[2] is uint sda2 && values[13] is uint sda
                ? new BootRegisters(stack, sda, sda2)
                : null;
    }
}
