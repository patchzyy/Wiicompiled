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
        var canReadInitialData = address == dol.EntryPoint;
        var canCallSetup = false;
        for (var i = 0; i < MaxInstructions && dol.TryReadWord(address, out var word); i++)
        {
            var fields = new PpcWordFields(word);
            var first = fields.GprField0;
            var second = fields.GprField1;
            if (canReadInitialData)
            {
                if (fields.PrimaryOpcode == 32 && first == 1 && second == 13 && // lwz r1,d(r13)
                    values[13] is uint sda && values[2] is uint sda2 &&
                    ReadInitialStack(dol, address, sda, fields.SignedImmediate16) is uint stack)
                    return new BootRegisters(stack, sda, sda2);

                // libogc skips its "_arg" block and calls hardware setup once before loading the bases.
                // an arbitrary call could rewrite the stack slot before the load.
                var skipsArguments = i == 0 && word == 0x48000024 &&
                                     dol.TryReadWord(address + 4, out var magic) && magic == 0x5F617267;
                canReadInitialData = fields.PrimaryOpcode switch
                {
                    18 => skipsArguments || (canCallSetup && PpcControlFlow.IsRelativeLinkedBranch(word)),
                    14 or 15 => first is 2 or 13 && (second == 0 || second == first),
                    24 or 25 => first is 2 or 13 && second == first,
                    _ => false
                };
                canCallSetup = skipsArguments;
            }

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

    private static uint? ReadInitialStack(DolFile dol, uint address, uint sda, short displacement)
    {
        // the first call uses the adjusted stack. later startup code rewrites the slot and switches stacks.
        if (!dol.ExecutableSections.Any(s => s.Range.Contains(address) && s.Range.End - address >= 12) ||
            !dol.TryReadWord(address + 4, out var adjust) || adjust != 0x3821FFF8 || // addi r1,r1,-8
            !dol.TryReadWord(address + 8, out var next) ||
            !(PpcControlFlow.IsReturn(next) || (PpcControlFlow.IsRelativeLinkedBranch(next) && next != 0x48000005)))
            return null;

        const uint ramEnd = MemoryLayout.RamBase + MemoryLayout.RamSize;
        var slot = (long)sda + displacement;
        if (slot < MemoryLayout.RamBase || slot > ramEnd - sizeof(uint) ||
            !dol.Sections.Any(s => s.Kind == SectionKind.Data && slot >= s.VirtualAddress && slot + sizeof(uint) <= s.Range.End) ||
            !dol.TryReadWord((uint)slot, out var top))
            return null;

        if ((top & 7) != 0 || top <= MemoryLayout.RamBase + 8 || top > ramEnd)
            return null;

        return top - 8;
    }
}
