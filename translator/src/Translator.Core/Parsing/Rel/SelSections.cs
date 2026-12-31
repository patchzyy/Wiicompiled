using System.Buffers.Binary;
using Translator.Core.Parsing.Dol;

namespace Translator.Core.Parsing.Rel;

public static class SelSections
{
    internal const uint ExtabIndex = 0xf1;

    public static IReadOnlyDictionary<uint, uint> Resolve(DolFile dol)
    {
        var sections = ResolveSdkSections(dol);
        // this special export id is outside the sdk's section switch.
        if (dol.Sections.FirstOrDefault(s => s.Name == "extabindex") is { } index)
            sections[ExtabIndex] = index.VirtualAddress;
        return sections;
    }

    private static Dictionary<uint, uint> ResolveSdkSections(DolFile dol)
    {
        foreach (var text in dol.ExecutableSections)
        {
            for (var i = 32; i <= text.Data.Length - 4; i += 4)
            {
                if (Word(text, i) == 0x4E800420 && ReadSwitch(dol, text, i) is { } sections)
                    return sections;
            }
        }

        // standard sdk layout. the dol header alone doesn't identify the separate small bss ranges.
        var result = new Dictionary<uint, uint>();
        foreach (var section in dol.Sections)
        {
            uint id = section.Name switch
            {
                ".init" => 1, ".text" => 2, ".rodata" => 5, ".data" => 6,
                ".bss" => 7, ".sdata" => 8, ".sdata2" => 9, _ => 0
            };
            if (id != 0)
                result[id] = section.VirtualAddress;
        }
        return result;
    }

    // the sel's section table is empty on disk. the sdk fills it with a switch on the section id.
    private static Dictionary<uint, uint>? ReadSwitch(DolFile dol, DolSection text, int end)
    {
        var mtctr = Word(text, end - 4);
        var load = Word(text, end - 8);
        if ((mtctr & 0xFC1FFFFF) != 0x7C0903A6 || (load & 0xFC0007FF) != 0x7C00002E ||
            D(mtctr) != D(load))
            return null;

        // unoptimized builds load the table address after the bgt
        var branch = end - 16;
        while (branch >= end - 24 && Word(text, branch) >> 16 != 0x4181) branch -= 4;
        if (branch < end - 24)
            return null;

        // allow a scheduled instruction between cmplwi and bgt
        var compare = Word(text, branch - 4);
        if (compare >> 26 != 10)
            compare = Word(text, branch - 8);
        uint last = (ushort)compare;
        if (compare >> 26 != 10 || last is < 2 or > 255)
            return null;

        var registers = new uint?[32];
        var headerStores = new int[32];
        for (var i = Math.Max(0, end - 0x100); i < end - 8; i += 4)
        {
            var op = Word(text, i);
            int dest = D(op), source = A(op);
            if (LoadsConstant(op, registers)) continue;
            switch (op >> 26)
            {
                case 36: // the section, export and import name pointers are relocated together
                    headerStores[source] |= (ushort)op switch { 0x0C => 1, 0x40 => 2, 0x54 => 4, _ => 0 };
                    break;
                case 21: // rlwinm writes ra when scaling the index
                    registers[source] = null;
                    break;
                case 32 or 31:
                    registers[dest] = null;
                    break;
            }
        }
        if (!headerStores.Contains(7) || registers[A(load)] is not uint table || (table & 3) != 0)
            return null;
        var data = dol.Sections.FirstOrDefault(s => s.HasData && s.Range.Contains(table) &&
            s.Range.End - table >= (last + 1) * 4);
        if (data is null)
            return null;

        var result = new Dictionary<uint, uint>();
        int? destination = null;
        var unread = false;
        for (uint id = 1; id <= last; id++)
        {
            var target = Word(data, (int)(table - data.VirtualAddress + id * 4));
            if (!text.Range.Contains(target) || (target & 3) != 0 || text.Range.End - target < 4)
            {
                unread = true;
                continue;
            }
            var offset = (int)(target - text.VirtualAddress);
            var store = Word(text, offset);
            if (store >> 26 == 32) // skip diagnostic cases
                continue;
            // unoptimized builds load each address in its own case
            var values = registers.ToArray();
            values[D(load)] = target;
            while (LoadsConstant(store, values) && offset + 8 <= text.Data.Length)
                store = Word(text, offset += 4);
            var isStore = (store & 0xFC00FFFF) == 0x90000000;
            if (isStore) destination ??= A(store);
            if (!isStore || A(store) != destination || values[D(store)] is not uint address ||
                address != 0 && !dol.Sections.Any(s => s.VirtualAddress == address || s.Kind == SectionKind.Bss && s.Range.Contains(address)))
                unread = true;
            else if (address != 0)
                result[id] = address;
        }
        // unrelated switches never store the start of a section
        if (unread && result.Count > 0)
            throw new InvalidDataException($"The RSO section switch at 0x{text.VirtualAddress + (uint)end:X8} has cases that can't be read, so SEL addresses would be wrong.");
        return result.Count >= 2 ? result : null;
    }

    private static bool LoadsConstant(uint op, uint?[] registers)
    {
        var source = A(op);
        if (op >> 26 == 15 && source == 0) // lis
            registers[D(op)] = op << 16;
        else if (op >> 26 == 14) // addi
            registers[D(op)] = (source == 0 ? 0u : registers[source]) + unchecked((uint)(short)op);
        else
            return false;
        return true;
    }

    private static int D(uint op) => (int)(op >> 21 & 31);
    private static int A(uint op) => (int)(op >> 16 & 31);
    private static uint Word(DolSection section, int offset) =>
        BinaryPrimitives.ReadUInt32BigEndian(section.Data.Span[offset..]);
}
