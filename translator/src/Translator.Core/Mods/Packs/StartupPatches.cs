using System.Buffers.Binary;
using Translator.Core.Disassembly;
using Translator.Core.Loading;
using Translator.Core.Parsing.Dol;

namespace Translator.Core.Mods.Packs;

/// <summary>A program with a pack's memory patches in it.</summary>
/// <param name="Dol">What is translated. Code the pack adds outside the program has sections of its own.</param>
/// <param name="Startup">Data outside the program, which only has to be in memory when the game starts.</param>
/// <param name="AddedCode">The parts of <paramref name="Dol"/> that the original program doesn't have.</param>
/// <param name="Skipped">Patches without an effect, because the game doesn't have the bytes they look for.</param>
public sealed record PatchedProgram(
    DolFile Dol,
    IReadOnlyList<DolSection> Startup,
    IReadOnlyList<AddressRange> AddedCode,
    IReadOnlyList<PackMemory> Skipped)
{
    /// <summary>The program with everything that has to be in memory when it starts.</summary>
    public DolFile WithStartup() => Startup.Count == 0 ? Dol : Dol.WithSections([.. Dol.Sections, .. Startup]);
}

/// <summary>
/// Applies the memory patches of a pack to the main program before it is translated. They take
/// effect in the order of RiivolutionPatcher.cpp of the Dolphin emulator (Copyright 2021 Dolphin
/// Emulator Project, GPL-2.0-or-later): searches run on each section as the console loads it, all
/// others once the program is complete.
/// </summary>
public static class StartupPatches
{
    private const uint RamEnd = MemoryLayout.RamBase + MemoryLayout.RamSize;
    private const uint ExtraStart = 0x90000000, ExtraEnd = 0x94000000;
    // the system keeps its own values below the game, and its loader was in the last part
    private const uint GameStart = 0x80003400, LoaderStart = 0x81200000;
    // where a program can put things of its own below the game
    private const uint FreeStart = 0x80001800, FreeEnd = 0x80003000;

    [Flags]
    private enum Owner : byte { Nothing = 0, Program = 1, Pack = 2 }

    private sealed class Ram
    {
        public readonly byte[] Bytes = new byte[MemoryLayout.RamSize];
        public readonly Owner[] Owners = new Owner[MemoryLayout.RamSize];

        /// <summary>Whether a console has the same bytes here. Values of the system are only known to a running one.</summary>
        public bool IsKnown(uint address) =>
            address is >= GameStart and < LoaderStart || Owners[address - MemoryLayout.RamBase] != Owner.Nothing;

        public void Write(uint address, ReadOnlySpan<byte> value)
        {
            var offset = (int)(address - MemoryLayout.RamBase);
            value.CopyTo(Bytes.AsSpan(offset));
            foreach (ref var owner in Owners.AsSpan(offset, value.Length)) owner |= Owner.Pack;
        }

        public uint Word(uint address) =>
            BinaryPrimitives.ReadUInt32BigEndian(Bytes.AsSpan((int)(address - MemoryLayout.RamBase)));
    }

    /// <exception cref="PackException">A patch can't be resolved before the game runs.</exception>
    public static PatchedProgram Apply(DolFile dol, IReadOnlyList<PackMemory> patches)
    {
        if (patches.Count == 0) return new PatchedProgram(dol, [], [], []);
        var ram = new Ram();
        var extra = new List<DolSection>();
        var applied = new HashSet<int>();

        foreach (var section in dol.Sections.Where(static section => section.HasData))
        {
            if (section.VirtualAddress < MemoryLayout.RamBase || section.Range.End > RamEnd)
                throw new InvalidDataException($"The program's section {section.Name} is outside of memory.");
            var offset = (int)(section.VirtualAddress - MemoryLayout.RamBase);
            section.Data.Span.CopyTo(ram.Bytes.AsSpan(offset));
            ram.Owners.AsSpan(offset, section.Data.Length).Fill(Owner.Program);
            foreach (var (patch, i) in patches.Select(static (patch, i) => (patch, i)))
                if (patch.Kind != PackMemory.Write &&
                    Search(ram, patch, section.VirtualAddress, section.Data.Length)) applied.Add(i);
        }
        foreach (var (patch, i) in patches.Select(static (patch, i) => (patch, i)))
        {
            if (patch.Kind == PackMemory.Search && Search(ram, patch, MemoryLayout.RamBase, MemoryLayout.RamSize) ||
                patch.Kind == PackMemory.Write && Write(ram, extra, patch)) applied.Add(i);
        }

        return Build(dol, ram, extra, patches.Where((_, i) => !applied.Contains(i)).ToArray());
    }

    private static bool Write(Ram ram, List<DolSection> extra, PackMemory patch)
    {
        // the uncached addresses are the same memory
        var address = patch.Target | 0x80000000;
        if ((address & 0x40000000) != 0) address -= 0x40000000;
        var value = patch.ValueBytes;
        var original = patch.OriginalBytes;
        if (value.Length == 0 || patch.Target == 0) return false;
        bool IsInside(uint start, uint end, int size) => address >= start && address < end && size <= end - address;

        if (IsInside(MemoryLayout.RamBase, RamEnd, Math.Max(value.Length, original.Length)))
        {
            if (Enumerable.Range(0, original.Length).Any(i => !ram.IsKnown(address + (uint)i)))
                throw Unknown(address);
            if (!ram.Bytes.AsSpan((int)(address - MemoryLayout.RamBase), original.Length).SequenceEqual(original)) return false;
            ram.Write(address, value);
            return true;
        }
        if (!IsInside(ExtraStart, ExtraEnd, value.Length))
            throw new PackException($"The mod writes to 0x{address:X8}, where a Wii has no memory for it.");
        if (original.Length != 0) throw Unknown(address);
        if (HasReturn(value, address))
            throw new PackException($"The mod puts code at 0x{address:X8}, where WiiCompiled can't translate it.");
        extra.Add(Section(extra.Count, address, value, SectionKind.Data));
        return true;
    }

    private static PackException Unknown(uint address) =>
        new($"The mod only changes 0x{address:X8} when a console has a certain value there, which can't be known before the game runs.");

    private static bool Search(Ram ram, PackMemory patch, uint start, int length)
    {
        var ocarina = patch.Kind == PackMemory.Ocarina;
        var value = patch.ValueBytes;
        var pattern = ocarina ? value : patch.OriginalBytes;
        var stride = ocarina ? 4 : (int)Math.Min(patch.Align, int.MaxValue);
        if (pattern.Length == 0 || stride == 0 || ocarina && patch.Target == 0) return false;
        // the first free memory of a console isn't known
        if (!pattern.AsSpan().ContainsAnyExcept((byte)0))
            throw new PackException("The mod searches the game for empty memory, which can't be done before the game runs.");

        var first = (int)(start - MemoryLayout.RamBase);
        for (var at = first; ; at++)
        {
            // a match may end behind this part
            var next = ram.Bytes.AsSpan(at).IndexOf(pattern);
            if (next < 0) return false;
            at += next;
            if (at - first + (ocarina ? 1 : stride) > length) return false;
            if ((at - first) % stride == 0) { first = at; break; }
        }
        var found = MemoryLayout.RamBase + (uint)first;
        if (!ocarina)
        {
            if (value.Length > ram.Bytes.Length - first) throw new PackException("The mod writes past the end of memory.");
            ram.Write(found, value);
            return value.Length != 0;
        }
        // the next return after the pattern becomes a jump to the mod's code
        for (var address = found; address < start + (uint)length && address <= RamEnd - 4; address += 4)
        {
            if (!PpcControlFlow.IsReturn(ram.Word(address))) continue;
            var jump = new byte[4];
            BinaryPrimitives.WriteUInt32BigEndian(jump, (patch.Target | 0x80000000) - address & 0x03FFFFFC | 0x48000000);
            ram.Write(address, jump);
            return true;
        }
        return false;
    }

    private static PatchedProgram Build(DolFile dol, Ram ram, List<DolSection> extra, IReadOnlyList<PackMemory> skipped)
    {
        var sections = dol.Sections.Select(section => section.HasData
            ? new DolSection(section.Index, section.Name, section.Kind, section.FileOffset, section.VirtualAddress, section.Size,
                Bytes(ram, section.Range))
            : section).ToList();

        // the game clears its own empty memory first, so only code can't be there
        var cleared = dol.Sections.Where(static section => section.Kind == SectionKind.Bss).Select(static section => section.Range).ToArray();
        bool IsCleared(AddressRange range) => cleared.Any(bss => range.Start < bss.End && bss.Start < range.End);
        var added = AddedRanges(ram).ToArray();
        var code = FindCode(dol, ram, added);
        if (code.FirstOrDefault(IsCleared) is { Length: > 0 } lost)
            throw new PackException($"The mod puts code at 0x{lost.Start:X8}, which the game clears when it starts.");
        foreach (var range in added)
        {
            var isCode = code.Contains(range);
            var section = Section(sections.Count, range.Start, Bytes(ram, range), isCode ? SectionKind.Text : SectionKind.Data);
            // code can read the data next to it, so the translator has to see that as well
            if (isCode || range.Start is >= FreeStart and < FreeEnd or >= GameStart && !IsCleared(range))
                sections.Add(section);
            else extra.Add(section);
        }
        return new PatchedProgram(dol.WithSections(sections), extra, code.Order(AddressOrder).ToArray(), skipped);
    }

    private static readonly Comparer<AddressRange> AddressOrder = Comparer<AddressRange>.Create(static (a, b) => a.Start.CompareTo(b.Start));

    /// <summary>What the pack wrote outside the program.</summary>
    private static IEnumerable<AddressRange> AddedRanges(Ram ram)
    {
        for (var at = 0; ; )
        {
            var start = Array.IndexOf(ram.Owners, Owner.Pack, at);
            if (start < 0) yield break;
            for (at = start; at < ram.Owners.Length && ram.Owners[at] == Owner.Pack; at++) { }
            yield return new AddressRange(MemoryLayout.RamBase + (uint)start, MemoryLayout.RamBase + (uint)at);
        }
    }

    /// <summary>The added parts the game can run: what code jumps to, and everything that returns or jumps back.</summary>
    private static HashSet<AddressRange> FindCode(DolFile dol, Ram ram, AddressRange[] added)
    {
        if (added.Length == 0) return [];
        var program = dol.ExecutableSections.Select(static section => section.Range).ToArray();
        var code = new HashSet<AddressRange>();
        var queue = new Queue<AddressRange>();
        void Add(AddressRange range)
        {
            if (code.Add(range)) queue.Enqueue(range);
        }
        foreach (var range in added)
            if (JumpTargets(ram, range).Any(target => program.Any(section => section.Contains(target))) ||
                HasReturn(Bytes(ram, range), range.Start)) Add(range);
        foreach (var section in program) queue.Enqueue(section);
        while (queue.TryDequeue(out var range))
            foreach (var target in JumpTargets(ram, range))
            {
                var index = Array.FindIndex(added, other => other.Contains(target));
                if (index >= 0) Add(added[index]);
            }
        return code;
    }

    private static IEnumerable<uint> JumpTargets(Ram ram, AddressRange range)
    {
        for (var address = range.Start + 3 & ~3u; address + 4 <= range.End; address += 4)
        {
            var word = ram.Word(address);
            if (PpcControlFlow.TryDecodeRelativeBranchTarget(address, word, out var target) ||
                PpcControlFlow.TryDecodeRelativeBranchLinkTarget(address, word, out target))
                yield return target;
        }
    }

    private static bool HasReturn(ReadOnlySpan<byte> bytes, uint address)
    {
        for (var i = (int)(-address & 3); i + 4 <= bytes.Length; i += 4)
        {
            var word = BinaryPrimitives.ReadUInt32BigEndian(bytes[i..]);
            if (PpcControlFlow.IsReturn(word) || PpcControlFlow.IsBctr(word)) return true;
        }
        return false;
    }

    private static byte[] Bytes(Ram ram, AddressRange range) =>
        ram.Bytes.AsSpan((int)(range.Start - MemoryLayout.RamBase), (int)range.Length).ToArray();

    private static DolSection Section(int index, uint address, byte[] data, SectionKind kind) =>
        new(index, $"mod_{address:X8}", kind, 0, address, (uint)data.Length, data);
}
