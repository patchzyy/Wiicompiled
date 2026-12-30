using Translator.Core.Disassembly;
using Translator.Core.Loading;

namespace Translator.Core.Analysis;

public static class FunctionSeeds
{
    /// <summary>
    /// Where the walk through a game starts, ascending: its entry point, the code its map lists and
    /// the functions its data points to, which is how constructors and callbacks are reached.
    /// </summary>
    public static uint[] Collect(
        ProgramImage image,
        uint entryPoint,
        FunctionMap? map,
        IReadOnlyList<AddressRange> executableRanges,
        IEnumerable<uint> dataPointers)
    {
        uint Word(uint address) => PpcWordFields.ReadBigEndianWord(image.Memory, image.GetOffset(address, 4));

        // the map names data too, and text sections hold some
        bool IsCode(uint address)
        {
            if ((address & 3) != 0 || !image.Contains(address, 4) || !executableRanges.Any(range => range.Contains(address)))
                return false;
            var instruction = PpcDecoder.Decode(address, Word(address));
            return Word(address) != 0 &&
                   !instruction.Mnemonic.StartsWith("unk", StringComparison.Ordinal) &&
                   !instruction.Mnemonic.StartsWith("opc_", StringComparison.Ordinal);
        }

        // switch cases are addresses in data as well. a function follows the end of another one or
        // sets up a stack frame
        bool StartsFunction(uint address)
        {
            var previous = image.Contains(address - 4, 4) ? Word(address - 4) : 0;
            var first = Word(address);
            return previous == 0 || PpcControlFlow.IsReturn(previous) || PpcControlFlow.IsBctr(previous) ||
                   PpcControlFlow.IsRelativeUnlinkedBranch(previous) ||
                   executableRanges.Any(range => range.Start == address) ||
                   (first & 0xFFFF8000) == 0x94218000 || first == 0x7C0802A6; // stwu r1, mflr r0
        }

        // several paths can select a callback and branch to the same mtctr + bctrl.
        bool ReachesCtrCall(uint pc, int register, uint end)
        {
            for (var i = 0; i < 16 && pc < end && end - pc >= 8; i++)
            {
                var word = Word(pc);
                if (PpcInstructionPatterns.TryGetMtspr(word, 9, out var source))
                    return source == register && (Word(pc + 4) & ~1u) == 0x4E800420;
                if (PpcControlFlow.TryDecodeRelativeBranchTarget(pc, word, out var target))
                {
                    if (target <= pc) return false;
                    pc = target;
                    continue;
                }
                // only conditional guards can fall through with the same register
                if (word == 0 || PpcRegisterEffects.MayWriteGpr(word, register))
                    return false;
                if (PpcControlFlow.MayChangeControlFlow(word) &&
                    ((word & 1) != 0 || !PpcDecoder.Decode(pc, word).IsConditionalBranch))
                    return false;
                pc += 4;
            }
            return false;
        }

        IEnumerable<uint> ConstantCtrTargets()
        {
            foreach (var range in executableRanges)
            {
                var end = Math.Min(range.End, image.MemoryEnd);
                for (var pc = Math.Max(range.Start, image.MemoryBase); pc < end && end - pc >= 16; pc += 4)
                {
                    if (!PpcInstructionPatterns.TryGetLis(Word(pc), out var basis, out var high))
                        continue;

                    for (var next = pc + 4; next - pc <= 16 && end - next >= 12; next += 4)
                    {
                        var low = Word(next);
                        uint address;
                        if (basis != 0 && PpcInstructionPatterns.TryGetAddi(low, out var dst, out var src, out var offset) &&
                            src == basis)
                            address = unchecked((high << 16) + (uint)offset);
                        else if (PpcInstructionPatterns.TryGetOri(low, out src, out dst, out var bits) && src == basis)
                            address = (high << 16) | bits;
                        else
                        {
                            if (low == 0 || PpcControlFlow.MayChangeControlFlow(low) || PpcRegisterEffects.MayWriteGpr(low, basis))
                                break;
                            continue;
                        }
                        if (ReachesCtrCall(next + 4, dst, end)) yield return address;
                        if (dst == basis) break;
                    }
                }
            }
        }

        return dataPointers.Where(pointer => IsCode(pointer) && StartsFunction(pointer))
            .Concat(ConstantCtrTargets().Where(IsCode))
            .Concat((map?.Addresses ?? []).Where(IsCode))
            .Append(entryPoint)
            .Distinct()
            .Order()
            .ToArray();
    }
}
