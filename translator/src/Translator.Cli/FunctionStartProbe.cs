using System.Buffers.Binary;
using Translator.Core.Disassembly;
using Translator.Core.Loading;
using Translator.Core.Parsing.Dol;

/// <summary>Answers from the bytes of the game whether an address can be the start of a function.</summary>
internal sealed class FunctionStartProbe(GameInputs game)
{
    private List<AddressRange>? _executableRanges;
    // Callback discovery now runs on the discovery worker pool, so the range cache
    // must be built by exactly one thread and published only once it is complete.
    private readonly object _executableRangesGate = new();

    /// <summary>
    /// Function entry points stored as a data-section word (vtables, dispatch tables, callbacks). Not a
    /// discovery seeder; answers which mod-build winners must stay reachable via dispatch table, not a static call.
    /// </summary>
    public HashSet<uint> CollectDataSectionFunctionPointerTargets()
    {
        var executableRanges = game.BuildExecutableRanges();
        bool IsExecutable(uint addr) => executableRanges.Any(r => r.Contains(addr)) && (addr & 3) == 0;

        var candidates = new HashSet<uint>();

        // Scan DOL data sections for words that look like function pointers.
        foreach (var section in game.Dol.Value.Sections.Where(s => s.Kind == SectionKind.Data && s.HasData && s.Size >= 4))
        {
            var baseAddr = section.VirtualAddress;
            var span = section.Data.Span;
            for (var offset = 0; offset + 4 <= span.Length; offset += 4)
            {
                var value = BinaryPrimitives.ReadUInt32BigEndian(span.Slice(offset, 4));
                if (!IsExecutable(value))
                {
                    continue;
                }

                if (!LooksLikeFunctionStart(value))
                {
                    continue;
                }

                candidates.Add(value);
            }
        }

        // Scan REL data sections (non-executable) using the relocated image bytes.
        foreach (var rel in game.Rels.Value)
        foreach (var section in rel.Module.Sections.Where(s => !s.Executable && s.FileOffset != 0))
        {
            var span = rel.Data.AsSpan((int)section.FileOffset, (int)section.Size);
            for (var offset = 0; offset + 4 <= span.Length; offset += 4)
            {
                var value = BinaryPrimitives.ReadUInt32BigEndian(span.Slice(offset, 4));
                if (!IsExecutable(value))
                {
                    continue;
                }

                if (!LooksLikeFunctionStart(value))
                {
                    continue;
                }

                candidates.Add(value);
            }
        }

        return candidates;
    }

    public bool LooksExecutable(uint address)
    {
        // Build into a local and publish the finished list under a gate. The
        // previous shape assigned an empty list to the field and filled it in
        // afterwards, which a concurrent reader could observe half-populated.
        var ranges = Volatile.Read(ref _executableRanges);
        if (ranges == null)
        {
            lock (_executableRangesGate)
            {
                ranges = _executableRanges;
                if (ranges == null)
                {
                    ranges = new List<AddressRange>();
                    if (game.Dol.IsValueCreated)
                    {
                        foreach (var s in game.Dol.Value.Sections)
                        {
                            if (s.IsExecutable && s.Size > 0)
                            {
                                ranges.Add(AddressRange.FromStartAndSize(s.VirtualAddress, s.Size));
                            }
                        }
                    }

                    if (game.Rels.IsValueCreated)
                    {
                        ranges.AddRange(game.Rels.Value.SelectMany(rel => rel.ExecutableRanges));
                    }

                    Volatile.Write(ref _executableRanges, ranges);
                }
            }
        }

        return ranges.Any(r => r.Contains(address)) && (address & 3) == 0;
    }

    public bool LooksLikeFunctionStart(uint address)
    {
        var mem = game.Image.Value.Memory;
        if (!game.Image.Value.Contains(address, sizeof(uint)))
        {
            return false;
        }

        var offset = game.Image.Value.GetOffset(address, sizeof(uint));
        var firstWord = BinaryPrimitives.ReadUInt32BigEndian(mem.AsSpan(offset, 4));
        if (firstWord == 0 || firstWord == 0xFFFFFFFF)
        {
            return false;
        }

        // Decode the first instruction and reject if it's an unknown opcode.
        // This prevents treating string data (e.g., "Metrowerks...") as code.
        var firstIns = PpcDecoder.Decode(address, firstWord);
        if (firstIns.Mnemonic.StartsWith("unk", StringComparison.OrdinalIgnoreCase))
        {
            return false;
        }

        return true;
    }

    public bool SetsUpFrame(uint address) => ReadCode(address) is { } word && ((word & 0xFFFF8000) == 0x94218000 || word == 0x7C0802A6);

    public bool FollowsFunctionEnd(uint address)
    {
        var last = address - sizeof(uint);
        return ReadCode(last) is { } word && PpcControlFlow.EndsFunction(word);
    }

    public uint? ReadCode(uint address) => game.Image.Value.Contains(address, sizeof(uint))
        ? BinaryPrimitives.ReadUInt32BigEndian(game.Image.Value.Memory.AsSpan(game.Image.Value.GetOffset(address, sizeof(uint)), sizeof(uint)))
        : null;
}
