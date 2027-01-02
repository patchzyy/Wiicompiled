using System.Buffers.Binary;
using Translator.Core.Loading;
using Translator.Core.Mods.Mkwii;
using Translator.Core.Parsing.Dol;
using Translator.Core.Parsing.Kamek;

namespace Translator.Core.Mods.Packs;

/// <summary>The words of a game a pack replaces, whichever way it does that.</summary>
public sealed class CodeChanges
{
    private readonly Dictionary<uint, uint> _words = [];
    private readonly Dictionary<uint, uint> _originals = [];
    private readonly HashSet<uint> _returnPoints = [];

    /// <summary>The new word at every changed address.</summary>
    public IReadOnlyDictionary<uint, uint> Words => _words;

    /// <summary>What the game had at the addresses whose change is already in the program.</summary>
    public IReadOnlyDictionary<uint, uint> Originals => _originals;

    /// <summary>Where code of the pack goes back into the middle of the game's code.</summary>
    public IReadOnlySet<uint> ReturnPoints => _returnPoints;

    /// <summary>Adds what the files of the pack changed in the game's code. <paramref name="image"/> already has the new words.</summary>
    public void AddReplaced(ReplacedCode code, ProgramImage image)
    {
        foreach (var (address, original) in code.Originals)
        {
            _words[address] = Read(image, address);
            _originals.TryAdd(address, original);
        }
    }

    /// <summary>Adds what differs between two versions of a program, in the sections both have at the same place.</summary>
    public void AddProgram(DolFile before, DolFile after)
    {
        foreach (var section in after.Sections.Where(static section => section.HasData))
        {
            if (before.Sections.FirstOrDefault(other => other.HasData && other.Range == section.Range) is not { } original) continue;
            var old = original.Data.Span;
            var now = section.Data.Span;
            for (var offset = (int)(0u - section.VirtualAddress & 3); offset + 4 <= now.Length; offset += 4)
            {
                var word = BinaryPrimitives.ReadUInt32BigEndian(now[offset..]);
                var previous = BinaryPrimitives.ReadUInt32BigEndian(old[offset..]);
                if (word == previous) continue;
                var address = section.VirtualAddress + (uint)offset;
                _words[address] = word;
                _originals.TryAdd(address, previous);
            }
        }
    }

    /// <summary>Adds the patches of a Kamek module that is loaded at <paramref name="moduleBase"/>.</summary>
    public void AddKamek(KamekChunk chunk, uint moduleBase, ProgramImage image)
    {
        foreach (var command in chunk.Commands)
        {
            uint Target() => KamekAddress.Resolve(command.Arguments[0], moduleBase);
            if (command.AddressIsRelative)
            {
                if (command.Id == KamekCommandId.Rel24 && command.Arguments[0] >= MemoryLayout.RamBase) _returnPoints.Add(Target());
                continue;
            }
            var address = command.Address;
            uint Branch(uint word) => word | (Target() - address & 0x03FFFFFC);
            var (size, value) = command.Id switch
            {
                KamekCommandId.Branch => (4, Branch(0x48000000)),
                KamekCommandId.BranchLink => (4, Branch(0x48000001)),
                KamekCommandId.Rel24 => (4, Branch(Read(image, address) & 0xFC000003)),
                KamekCommandId.Addr32 or KamekCommandId.CondWritePointer => (4, Target()),
                KamekCommandId.Addr16Lo => (2, Target()),
                KamekCommandId.Addr16Hi => (2, Target() >> 16),
                KamekCommandId.Addr16Ha => (2, Target() + 0x8000 >> 16),
                KamekCommandId.Write16 or KamekCommandId.CondWrite16 => (2, command.Arguments[0]),
                KamekCommandId.Write8 or KamekCommandId.CondWrite8 => (1, command.Arguments[0]),
                _ => (4, command.Arguments[0])
            };
            Add(image, address, size, value);
        }
    }

    /// <summary>Adds the patches of a Retro WFC payload that is loaded at <paramref name="moduleBase"/>.</summary>
    public void AddPayload(ReadOnlySpan<byte> payload, uint moduleBase, ProgramImage image)
    {
        foreach (var patch in RetroWfcPayload.ReadGamePatches(payload, moduleBase))
        {
            for (var i = 0; i < patch.Bytes.Length; i++) Add(image, patch.Address + (uint)i, 1, patch.Bytes[i]);
            if (patch.ReturnPoint is { } point) _returnPoints.Add(point);
        }
    }

    private void Add(ProgramImage image, uint address, int size, uint value)
    {
        var word = address & ~3u;
        var shift = (4 - size - (int)(address & 3)) * 8;
        // no game has unaligned values, and the patch planner reports those
        if (shift < 0) return;
        var mask = uint.MaxValue >> 32 - size * 8 << shift;
        _words[word] = (_words.TryGetValue(word, out var changed) ? changed : Read(image, word)) & ~mask | value << shift & mask;
    }

    private static uint Read(ProgramImage image, uint address) => !image.Contains(address, 4) ? 0
        : BinaryPrimitives.ReadUInt32BigEndian(image.Memory.AsSpan(image.GetOffset(address, 4)));
}
