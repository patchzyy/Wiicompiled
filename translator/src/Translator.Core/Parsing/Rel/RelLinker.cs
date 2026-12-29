using System.Buffers.Binary;
using Translator.Core.Loading;

namespace Translator.Core.Parsing.Rel;

/// <summary>
/// Gives every module one address for good and relocates them all against each other, so modules
/// can be translated like the dol. The runtime's OSLink copies a module there when the game loads it.
/// </summary>
public static class RelLinker
{
    private const uint HomeAlignment = 0x100;
    private const int BranchReach = 0x02000000;
    private readonly record struct Input(RelFile File, uint? Address, IEnumerable<RelRelocation> Relocations);

    /// <summary>Modules without an address get one after <see cref="MemoryLayout.RelHomes"/>, in the given order.</summary>
    public static IReadOnlyList<RelImage> Link(IEnumerable<(RelFile File, uint? Address)> rels) => Link(rels, []);

    internal static IReadOnlyList<RelImage> Link(IEnumerable<(RelFile File, uint? Address)> rels,
        IEnumerable<(RelFile File, IEnumerable<RelRelocation> Relocations)> rsos)
    {
        var images = new List<RelImage>();
        var identities = new Dictionary<(bool IsRso, string Identity), RelImage>();
        var inputs = rels.Select(r => new Input(r.File, r.Address, r.File.ReadRelocations()))
            .Concat(rsos.Select(r => new Input(r.File, null, r.Relocations))).ToArray();
        var slots = PlanBranches(inputs);
        var home = MemoryLayout.RelHomes;
        uint island = 0;
        foreach (var (input, address, _) in inputs)
        {
            var file = address is uint fixedAddress ? input.AtAddress(fixedAddress) : input;
            var previous = island;
            var alignment = Math.Max(HomeAlignment, file.Alignment);
            var start = address ?? RelFile.AlignUp(home, alignment);
            if (address is null && slots.Count != 0 && (island == 0 || (long)start + file.Size - island > BranchReach))
            {
                if (previous != 0 && home - previous > BranchReach)
                    throw new InvalidDataException($"The preceding REL is too large to reach the branch table for {file.Name}.");
                island = home;
                start = RelFile.AlignUp(checked(home + (uint)slots.Count * 4), alignment);
            }
            if (address is null && (long)start + file.Size > MemoryLayout.RelHomesEnd)
                throw new InvalidDataException($"{file.Name} exceeds the REL memory region before MEM2.");
            var image = new RelImage(file, start);
            if (island != previous)
                WriteIsland(image, slots, island, previous);
            if (address is null)
                home = RelFile.AlignUp(image.Range.End, HomeAlignment);
            var identity = (file.IsRso, file.Identity);
            if (!identities.TryAdd(identity, image))
                throw new InvalidDataException($"{file.Name} and {identities[identity].Module.Name} both have module id {file.Id} and the same header.");
            images.Add(image);
        }

        var ordered = images.OrderBy(image => image.LayoutStart).ToArray();
        foreach (var (first, second) in ordered.Zip(ordered.Skip(1)))
        {
            if (first.Range.End > second.LayoutStart)
                throw new InvalidDataException(
                    $"{first.Module.Name} and {second.Module.Name} overlap at 0x{second.LayoutStart:X8}. Leave out the address of modules the game does not always load at the same place.");
        }

        // rso content hashes and rel module ids are independent.
        var modules = images.ToLookup(image => (image.Module.IsRso, image.Module.Id));
        island = 0;
        for (var i = 0; i < images.Count; i++)
        {
            if (images[i].BranchIsland.Length != 0)
                island = images[i].IslandRange.Start;
            Relocate(images[i], inputs[i].Relocations, modules, slots, inputs[i].Address is null ? island : 0);
        }
        return images;
    }

    private static void WriteIsland(RelImage image, Dictionary<uint, uint> slots, uint island, uint previous)
    {
        image.IslandStart = island;
        image.BranchIsland = new byte[slots.Count * 4];
        image.BranchTargets = new uint[slots.Count];
        foreach (var (target, offset) in slots)
        {
            // chain matching slots with b, never bl. only the original instruction owns lr.
            var next = previous == 0 ? target : previous + offset;
            var displacement = Displacement("REL branch island", island + offset, next, BranchReach);
            BinaryPrimitives.WriteUInt32BigEndian(image.BranchIsland.AsSpan((int)offset), 0x48000000 | (displacement & 0x03FFFFFC));
            image.BranchTargets[offset / 4] = target;
        }
    }

    private static Dictionary<uint, uint> PlanBranches(Input[] inputs)
    {
        var floating = inputs.Where(input => input.Address is null).ToArray();
        var maxAlignment = floating.Aggregate(HomeAlignment, (max, input) => Math.Max(max, input.File.Alignment));
        if (maxAlignment == HomeAlignment &&
            MemoryLayout.RelHomes + floating.Sum(input => (long)RelFile.AlignUp(input.File.Size, HomeAlignment))
            <= MemoryLayout.RamBase + BranchReach)
            return [];

        var distances = new Dictionary<uint, uint>();
        var home = MemoryLayout.RelHomes;
        foreach (var (file, _, relocations) in floating)
        {
            home = RelFile.AlignUp(home, Math.Max(HomeAlignment, file.Alignment));
            foreach (var r in relocations)
            {
                if (!r.IsDol || r.Type != RelocationType.R_PPC_REL24) continue;
                var offset = r.ImageOffset(file);
                if (offset >= file.BssOffset) continue;
                var pc = checked(home + offset);
                if (pc > r.Addend)
                    distances[r.Addend] = Math.Max(distances.GetValueOrDefault(r.Addend), pc - r.Addend);
            }
            home = RelFile.AlignUp(checked(home + file.Size), HomeAlignment);
        }

        // each table shifts the following calls. reserve a common slot for every destination
        // when the modules span multiple tables and their boundaries can move.
        var slots = new Dictionary<uint, uint>();
        foreach (var (target, distance) in distances.OrderByDescending(pair => pair.Value))
        {
            var size = (uint)slots.Count * 4;
            var shift = RelFile.AlignUp(size, maxAlignment);
            if ((long)distance + shift <= BranchReach && (size == 0 || (long)home + shift - MemoryLayout.RelHomes <= BranchReach))
                break;
            slots.Add(target, size);
        }
        return slots;
    }

    private static void Relocate(RelImage image, IEnumerable<RelRelocation> relocations,
        ILookup<(bool IsRso, uint Id), RelImage> modules, IReadOnlyDictionary<uint, uint> slots, uint island)
    {
        foreach (var relocation in relocations)
        {
            var offset = relocation.ImageOffset(image.Module);

            // dol relocations carry the whole address
            var target = relocation.Addend;
            if (!relocation.IsDol)
            {
                // oslink resolves a module against itself last, so its own id never means another module that shares it
                var matches = modules[(relocation.IsRsoTarget, relocation.ModuleId)];
                var module = relocation.ModuleId == image.Module.Id ? image : matches.FirstOrDefault() ??
                    throw new InvalidDataException(
                        $"{image.Module.Name} needs module {relocation.ModuleId}, which is not one of the project's rels.");
                if (module != image && matches.Count() > 1)
                    throw new InvalidDataException(
                        $"{image.Module.Name} needs module {relocation.ModuleId}, but {string.Join(", ", matches.Select(m => m.Module.Name))} all have that id.");
                if (relocation.SymbolSection >= module.Module.Sections.Count)
                    throw new InvalidDataException(
                        $"{image.Module.Name} references missing section {relocation.SymbolSection} in {module.Module.Name}.");
                var section = module.Module.Sections[relocation.SymbolSection];
                if (section.FileOffset != 0)
                    target += module.BaseAddress + section.FileOffset;
            }
            else if (relocation.Type == RelocationType.R_PPC_REL24 && island != 0 &&
                     (long)image.BaseAddress + offset - target > BranchReach && slots.TryGetValue(target, out var slot))
            {
                target = island + slot;
            }
            Patch(image, offset, relocation, target);
        }
    }

    internal static uint PatchWidth(RelocationType type) =>
        type is RelocationType.R_PPC_ADDR16 or RelocationType.R_PPC_ADDR16_LO
            or RelocationType.R_PPC_ADDR16_HI or RelocationType.R_PPC_ADDR16_HA ? 2u : 4u;

    private static void Patch(RelImage image, uint offset, RelRelocation relocation, uint target)
    {
        var type = relocation.Type;
        // oslink clears bss after linking. later links apply their own patches at runtime.
        if (offset >= image.Module.BssOffset && (byte)type <= (byte)RelocationType.R_PPC_REL14_BRNTAKEN)
            return;
        var place = image.BaseAddress + offset;
        var word = image.Data.AsSpan(checked((int)offset));
        switch (type)
        {
            case RelocationType.R_PPC_ADDR32:
                BinaryPrimitives.WriteUInt32BigEndian(word, target);
                break;
            case RelocationType.R_PPC_ADDR16:
            case RelocationType.R_PPC_ADDR16_LO:
                BinaryPrimitives.WriteUInt16BigEndian(word, (ushort)target);
                break;
            case RelocationType.R_PPC_ADDR16_HI:
            case RelocationType.R_PPC_ADDR16_HA:
                var high = (target + (type == RelocationType.R_PPC_ADDR16_HA ? 0x8000u : 0u)) >> 16;
                BinaryPrimitives.WriteUInt16BigEndian(word, (ushort)high);
                if (high > 0x8200 && target < 0x90000000)
                    image.FarAddressHighHalves.Add(place);
                break;
            case RelocationType.R_PPC_ADDR24:
                WriteField(word, 0x03FFFFFC, target);
                break;
            case RelocationType.R_PPC_EMB_SDA21 when image.Module.IsRso:
                var register = relocation.SymbolSection switch
                {
                    8 or 11 => 13u,
                    9 or 12 => 2u,
                    10 or 13 => 0u,
                    _ => throw new InvalidDataException($"{image.Module.Name}: invalid SDA21 section {relocation.SymbolSection}.")
                };
                // without the exporter's base the sdk changes only the register.
                WriteField(word, 0x001F0000, register << 16);
                if (relocation.SdaBase is uint origin)
                    BinaryPrimitives.WriteUInt16BigEndian(word[2..], unchecked((ushort)(target - origin)));
                break;
            case RelocationType.R_PPC_ADDR14:
            case RelocationType.R_PPC_ADDR14_BRTAKEN:
            case RelocationType.R_PPC_ADDR14_BRNTAKEN:
                WriteField(word, 0x0000FFFC, target);
                break;
            case RelocationType.R_PPC_REL24:
                WriteField(word, 0x03FFFFFC, Displacement(image.Module.Name, place, target, BranchReach));
                break;
            case RelocationType.R_PPC_REL14:
            case RelocationType.R_PPC_REL14_BRTAKEN:
            case RelocationType.R_PPC_REL14_BRNTAKEN:
                WriteField(word, 0x0000FFFC, Displacement(image.Module.Name, place, target, 0x8000));
                break;
            default:
                throw new NotSupportedException($"{image.Module.Name} has unknown relocation type {type} at 0x{place:X8}.");
        }
    }

    private static uint Displacement(string name, uint place, uint target, int reach)
    {
        var distance = (int)(target - place);
        return (distance & 3) == 0 && distance >= -reach && distance < reach
            ? (uint)distance
            : throw new InvalidDataException($"{name}: the branch at 0x{place:X8} cannot reach 0x{target:X8}.");
    }

    private static void WriteField(Span<byte> word, uint mask, uint value) => BinaryPrimitives.WriteUInt32BigEndian(
        word, BinaryPrimitives.ReadUInt32BigEndian(word) & ~mask | value & mask);
}
