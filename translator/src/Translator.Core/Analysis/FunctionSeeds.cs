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

        return dataPointers.Where(pointer => IsCode(pointer) && StartsFunction(pointer))
            .Concat((map?.Addresses ?? []).Where(IsCode))
            .Append(entryPoint)
            .Distinct()
            .Order()
            .ToArray();
    }
}
