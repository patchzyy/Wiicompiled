using System;
using System.Buffers.Binary;
using System.Collections.Generic;
using System.Linq;
using Translator.Core.Loading;
using Translator.Core.NewGame;

namespace Translator.Core.Analysis;

/// <summary>
/// The guest's setjmp and longjmp, named by the function map. A game with its own scheduler uses
/// OSSaveContext the same way. A module can also reach them through a chain of branch islands, so
/// lookups follow every plain branch.
/// </summary>
public sealed class GuestJumps(
    IEnumerable<uint> saves, IEnumerable<uint> restores, IEnumerable<uint> contextSaves, ProgramImage? image = null)
{
    public static GuestJumps None { get; } = new([], [], []);

    /// <summary>Set once with the loaded image. <see cref="None"/> for a map without these names.</summary>
    public static GuestJumps Current { get; set; } = None;

    private readonly HashSet<uint> _contextSaves = contextSaves.ToHashSet();
    private readonly HashSet<uint> _saves = [.. saves, .. contextSaves];
    private readonly HashSet<uint> _restores = restores.ToHashSet();

    public static GuestJumps FromImage(FunctionMap map, ProgramImage image) =>
        new(map.AddressesOf("__setjmp"), map.AddressesOf("longjmp"), map.AddressesOf("OSSaveContext"), image);

    public bool IsEmpty => _saves.Count == 0 && _restores.Count == 0;

    public bool Contains(uint address) => _saves.Contains(address) || _restores.Contains(address);

    public bool TryGetSave(uint address, out uint target) => TryFind(_saves, address, out target);

    /// <summary>True for a save that fills an OSContext instead of a jmp_buf.</summary>
    public bool SavesContext(uint save) => _contextSaves.Contains(save);

    public bool TryGetRestore(uint address, out uint target) => TryFind(_restores, address, out target);

    private bool TryFind(HashSet<uint> targets, uint address, out uint target)
    {
        target = address;
        if (targets.Count == 0) return false;
        HashSet<uint>? seen = null;
        while (!targets.Contains(target))
        {
            if (image is null || !image.Contains(target, 4)) return false;
            var word = BinaryPrimitives.ReadUInt32BigEndian(image.Memory.AsSpan(image.GetOffset(target, 4), 4));
            // branches can also loop
            if ((word & 0xFC000003) != 0x48000000 || !(seen ??= []).Add(target)) return false;
            target = SignatureCode.BranchTarget(target, word);
        }
        return true;
    }
}
