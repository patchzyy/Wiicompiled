using System.Buffers.Binary;
using Translator.Core.Loading;
using Translator.Core.Parsing.Kamek;

namespace Translator.Core.Mods.Mkwii;

public static partial class PulsarRegionPatches
{
    private static readonly AddressRange PalData = new(0x808B2BD0, 0x808DD3D4);
    private readonly record struct SlotRange(uint First, uint Last, uint Target);

    public static KamekChunk CorrectUnportedHooks(KamekChunk chunk, KamekChunk palChunk, GuestRegion region,
        ProgramImage image, FunctionMap? functions)
    {
        var ranges = region switch
        {
            GuestRegion.NtscU => NtscUSlots,
            GuestRegion.NtscJ => NtscJSlots,
            _ => null
        };
        if (ranges is null)
            return chunk;

        // Match absolute writes, independent of order or extra regional commands.
        var palWrites = palChunk.Commands.Where(c => c.AddressIsAbsolute && PalData.Contains(c.Address))
            .ToLookup(c => c.Address);
        var ported = FindPortedHooks(chunk, palWrites, ranges);
        KamekCommand[]? commands = null;
        var destinations = new HashSet<uint>();
        for (var i = 0; i < chunk.Commands.Count; i++)
        {
            var command = chunk.Commands[i];
            if (!command.AddressIsAbsolute || !palWrites.Contains(command.Address))
                continue;
            var writes = palWrites[command.Address];
            if (command.Id != KamekCommandId.Addr32)
            {
                if (writes.Any(p => p.Id == command.Id && p.Arguments.SequenceEqual(command.Arguments)))
                    throw new InvalidDataException($"Unsupported shared Pulsar write at PAL address 0x{command.Address:X8}.");
                continue;
            }

            var offset = HookOffset(command);
            if (ported.Contains((command.Address, offset)))
                continue;
            var slot = MapSlot(ranges, command.Address);
            var sources = writes.Where(p => p.Id == KamekCommandId.Addr32 &&
                !ported.Contains((slot, HookOffset(p)))).ToArray();
            if (sources.Length == 0)
                continue;
            if (sources.Length != 1 || HookOffset(sources[0]) != offset ||
                ((command.Address | offset) & 3) != 0 || offset >= chunk.CodeSize || offset >= palChunk.CodeSize)
                throw new InvalidDataException($"Ambiguous Pulsar hook at PAL address 0x{command.Address:X8}.");
            if (slot == 0 || !image.RelRange.Contains(slot) || !image.Contains(slot, 4))
                throw new InvalidDataException($"No verified {region} slot for Pulsar hook at PAL address 0x{command.Address:X8}.");

            // Ranges can span padding between tables. Only replace an actual function pointer.
            var target = BinaryPrimitives.ReadUInt32BigEndian(image.Memory.AsSpan(image.GetOffset(slot), 4));
            if (!image.RelRange.Contains(target) || functions is null || !functions.Contains(target))
                throw new InvalidDataException($"Pulsar hook at 0x{command.Address:X8} maps to an invalid {region} slot 0x{slot:X8}.");

            commands ??= chunk.Commands.ToArray();
            commands[i] = command with { Address = slot };
            destinations.Add(slot);
        }

        if (commands is null)
            return chunk;
        foreach (var slot in destinations)
            if (commands.Count(c => c.AddressIsAbsolute && c.Address < slot + 4 && (ulong)c.Address + WriteSize(c.Id) > slot) != 1)
                throw new InvalidDataException($"Conflicting Pulsar hooks at 0x{slot:X8}.");
        return new KamekChunk(chunk.Index, chunk.FileOffset, chunk.BssSize, chunk.CodeSize,
            chunk.CtorStart, chunk.CtorEnd, chunk.ChunkSize, chunk.CodeBlob, commands);
    }

    private static uint MapSlot(SlotRange[] ranges, uint address)
    {
        var range = Array.Find(ranges, r => r.First <= address && address <= r.Last);
        return range.Target == 0 ? 0 : range.Target + (address - range.First);
    }

    private static HashSet<(uint Address, uint Offset)> FindPortedHooks(KamekChunk chunk,
        ILookup<uint, KamekCommand> palWrites, SlotRange[] ranges)
    {
        var selected = chunk.Commands.Where(c => c.AddressIsAbsolute && c.Id == KamekCommandId.Addr32)
            .Select(c => (c.Address, Offset: HookOffset(c))).ToHashSet();

        // A regional destination can itself be another PAL source. Remove already ported
        // writes first, following chains even when multiple slots use the same callback.
        var hooks = palWrites.SelectMany(g => g).Where(c => c.Id == KamekCommandId.Addr32)
            .Select(c => (c.Address, Slot: MapSlot(ranges, c.Address), Offset: HookOffset(c))).ToArray();
        var ported = new HashSet<(uint Address, uint Offset)>();
        bool changed;
        do
        {
            changed = false;
            foreach (var (address, slot, offset) in hooks)
            {
                if (slot != 0 && !selected.Contains((address, offset)) && selected.Remove((slot, offset)))
                {
                    ported.Add((slot, offset));
                    changed = true;
                }
            }
        } while (changed);
        return ported;
    }

    private static uint HookOffset(KamekCommand command) => command.Arguments is [var offset] ? offset :
        throw new InvalidDataException($"Malformed Pulsar hook at 0x{command.Address:X8}.");

    private static uint WriteSize(KamekCommandId id) => id switch
    {
        KamekCommandId.Write8 or KamekCommandId.CondWrite8 => 1,
        KamekCommandId.Write16 or KamekCommandId.CondWrite16 or KamekCommandId.Addr16Lo or
            KamekCommandId.Addr16Hi or KamekCommandId.Addr16Ha => 2,
        _ => 4
    };
}
