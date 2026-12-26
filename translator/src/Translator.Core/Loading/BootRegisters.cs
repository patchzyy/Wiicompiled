using System.Buffers.Binary;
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
        // __start calls __init_registers first, which loads each register with a lis and an ori or addi
        foreach (var function in CallsFrom(dol, dol.EntryPoint).Prepend(dol.EntryPoint))
        {
            var registers = ConstantsLoadedBy(dol, function);
            if (registers.TryGetValue(1, out var stack) && registers.TryGetValue(2, out var sda2) &&
                registers.TryGetValue(13, out var sda))
            {
                return new BootRegisters(stack, sda, sda2);
            }
        }

        throw new InvalidDataException(
            $"No function called from the entry point 0x{dol.EntryPoint:X8} loads r1, r2 and r13, so this DOL does not start like a Wii SDK program.");
    }

    private static IEnumerable<uint> CallsFrom(DolFile dol, uint start) => CodeAt(dol, start)
        .Where(static code => (code.Word & 0xFC000003) == 0x48000001)
        .Select(static code => code.Address + (uint)((int)(code.Word << 6) >> 6 & ~3));

    private static Dictionary<uint, uint> ConstantsLoadedBy(DolFile dol, uint start)
    {
        var values = new Dictionary<uint, uint>();
        foreach (var (_, word) in CodeAt(dol, start))
        {
            var first = word >> 21 & 31;
            var second = word >> 16 & 31;
            var immediate = word & 0xFFFF;
            switch (word >> 26)
            {
                case 15 when second == 0: // lis
                    values[first] = immediate << 16;
                    break;
                case 24 when values.TryGetValue(first, out var high): // ori
                    values[second] = high | immediate;
                    break;
                case 14 when values.TryGetValue(second, out var high): // addi
                    values[first] = high + (uint)(short)immediate;
                    break;
            }
        }
        return values;
    }

    // straight through until the first blr; the boot code has no branches that matter here
    private static IEnumerable<(uint Address, uint Word)> CodeAt(DolFile dol, uint start)
    {
        var section = dol.Sections.FirstOrDefault(section => section.HasData && section.Range.Contains(start));
        if (section is null) yield break;
        for (var address = start; address < start + MaxInstructions * 4 && section.Range.Contains(address); address += 4)
        {
            var word = BinaryPrimitives.ReadUInt32BigEndian(section.Data.Span[(int)(address - section.VirtualAddress)..]);
            if (word == 0x4E800020) yield break;
            yield return (address, word);
        }
    }
}
