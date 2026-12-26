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

    /// <summary>Modules without an address get one after <see cref="MemoryLayout.RelHomes"/>, in the given order.</summary>
    public static IReadOnlyList<RelImage> Link(IEnumerable<(RelFile File, uint? Address)> rels)
    {
        var images = new List<RelImage>();
        var modules = new Dictionary<uint, RelImage>();
        var home = MemoryLayout.RelHomes;
        foreach (var (file, address) in rels)
        {
            var image = new RelImage(file, address ?? home);
            if (address is null)
                home = RelFile.AlignUp(image.Range.End, HomeAlignment);
            if (!modules.TryAdd(file.Id, image))
                throw new InvalidDataException($"{file.Name} and {modules[file.Id].Module.Name} both have module id {file.Id}.");
            images.Add(image);
        }

        var ordered = images.OrderBy(image => image.BaseAddress).ToArray();
        foreach (var (first, second) in ordered.Zip(ordered.Skip(1)))
        {
            if (first.Range.End > second.BaseAddress)
                throw new InvalidDataException(
                    $"{first.Module.Name} and {second.Module.Name} overlap at 0x{second.BaseAddress:X8}. Leave out the address of modules the game does not always load at the same place.");
        }

        foreach (var image in images)
            Relocate(image, modules);
        return images;
    }

    private static void Relocate(RelImage image, IReadOnlyDictionary<uint, RelImage> modules)
    {
        foreach (var relocation in image.Module.ReadRelocations())
        {
            var offset = image.Module.Sections[relocation.Section].FileOffset + relocation.Offset;
            var place = image.BaseAddress + offset;
            var word = image.Data.AsSpan(checked((int)offset));

            // module 0 is the dol, whose relocations carry the whole address
            var target = relocation.Addend;
            if (relocation.ModuleId != 0)
            {
                if (!modules.TryGetValue(relocation.ModuleId, out var module))
                    throw new InvalidDataException(
                        $"{image.Module.Name} needs module {relocation.ModuleId}, which is not one of the project's rels.");
                var section = module.Module.Sections[relocation.SymbolSection];
                if (section.FileOffset != 0)
                    target += module.BaseAddress + section.FileOffset;
            }

            switch (relocation.Type)
            {
                case RelocationType.R_PPC_ADDR32:
                    BinaryPrimitives.WriteUInt32BigEndian(word, target);
                    break;
                case RelocationType.R_PPC_ADDR16:
                case RelocationType.R_PPC_ADDR16_LO:
                    BinaryPrimitives.WriteUInt16BigEndian(word, (ushort)target);
                    break;
                case RelocationType.R_PPC_ADDR16_HI:
                    BinaryPrimitives.WriteUInt16BigEndian(word, (ushort)(target >> 16));
                    break;
                case RelocationType.R_PPC_ADDR16_HA:
                    BinaryPrimitives.WriteUInt16BigEndian(word, (ushort)((target + 0x8000) >> 16));
                    break;
                case RelocationType.R_PPC_ADDR24:
                    WriteField(word, 0x03FFFFFC, target);
                    break;
                case RelocationType.R_PPC_ADDR14:
                case RelocationType.R_PPC_ADDR14_BRTAKEN:
                case RelocationType.R_PPC_ADDR14_BRNTAKEN:
                    WriteField(word, 0x0000FFFC, target);
                    break;
                case RelocationType.R_PPC_REL24:
                    WriteField(word, 0x03FFFFFC, Displacement(0x02000000));
                    break;
                case RelocationType.R_PPC_REL14:
                case RelocationType.R_PPC_REL14_BRTAKEN:
                case RelocationType.R_PPC_REL14_BRNTAKEN:
                    WriteField(word, 0x0000FFFC, Displacement(0x8000));
                    break;
                default:
                    throw new NotSupportedException($"{image.Module.Name} has unknown relocation type {relocation.Type} at 0x{place:X8}.");
            }

            uint Displacement(int reach)
            {
                var distance = (int)(target - place);
                return distance >= -reach && distance < reach
                    ? (uint)distance
                    : throw new InvalidDataException(
                        $"{image.Module.Name}: the branch at 0x{place:X8} cannot reach 0x{target:X8}. The project's modules take up too much room.");
            }
        }
    }

    private static void WriteField(Span<byte> word, uint mask, uint value) => BinaryPrimitives.WriteUInt32BigEndian(
        word, BinaryPrimitives.ReadUInt32BigEndian(word) & ~mask | value & mask);
}
