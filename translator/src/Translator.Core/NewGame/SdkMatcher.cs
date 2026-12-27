using Translator.Core.Loading;
using Translator.Core.Parsing.Dol;
using Translator.Core.Parsing.Rel;

namespace Translator.Core.NewGame;

public static class SdkMatcher
{
    private readonly record struct Symbol(string Name, uint Address);
    private sealed record Candidate(Symbol Function, bool Weak, Symbol[] Calls, Symbol[] Data);

    public static IEnumerable<string> CreateMap(
        DolFile dol, IEnumerable<SdkSignature> signatures, IReadOnlyList<RelImage>? modules = null)
    {
        var rels = modules ?? [];
        var layout = new SignatureLayout(dol, rels);
        var index = signatures.ToLookup(s => (s.Length, s.Hash));
        var lengths = index.Select(group => group.Key.Length).Distinct().Order().ToArray();
        var sections = SdkSignature.CodeSections(dol, rels);
        bool IsCode(uint address) => (address & 3) == 0 && sections.Any(s => s.Range.Contains(address));

        var starts = new HashSet<uint> { dol.EntryPoint };
        var pointers = new HashSet<uint>();
        var frames = new HashSet<uint>();
        var possible = new HashSet<uint>();
        var symbols = new Dictionary<uint, string>();
        foreach (var section in dol.Sections.Where(s => !s.IsExecutable && s.HasData))
        {
            var words = SignatureCode.Words(section.Data.Span);
            pointers.UnionWith(words.Where(IsCode));
            if (section.Name == ".ctors" && words.Length > 0 && IsCode(words[0]) &&
                words.SkipWhile(IsCode).All(word => word == 0))
            {
                symbols[section.VirtualAddress] = "_ctors";
                symbols[section.Range.End] = "_ctors_end";
            }
        }

        foreach (var image in rels)
        {
            starts.UnionWith(image.EntryPoints.Where(IsCode));
            foreach (var section in image.Module.Sections.Where(s => !s.Executable && s.FileOffset != 0 && s.Size != 0))
            {
                var bytes = image.Data.AsSpan((int)section.FileOffset, (int)section.Size);
                pointers.UnionWith(SignatureCode.Words(bytes).Where(IsCode));
            }
        }

        foreach (var section in sections)
        {
            var words = SignatureCode.Words(section.Data.Span);
            starts.Add(section.VirtualAddress);
            for (var i = 0; i < words.Length; i++)
            {
                var pc = section.VirtualAddress + (uint)i * 4;
                var word = words[i];
                if ((word & 0xFC000001) == 0x48000001)
                {
                    var target = SignatureCode.BranchTarget(pc, word, layout.BranchTargets);
                    if (IsCode(target)) starts.Add(target);
                }
                if ((word & 0xFFFF8000) == 0x94218000)
                    frames.Add(i > 0 && words[i - 1] == 0x7C0802A6 ? pc - 4 : pc);
                if (word is 0 or 0x4E800020 or 0x4E800420 or 0x4C000064 || (word & 0xFC000001) == 0x48000000 ||
                    word == 0x60000000 && possible.Contains(pc))
                    possible.Add(pc + 4);
            }
        }

        // a leaf can adjust the stack after its first few instructions
        starts.UnionWith(frames.Where(possible.Contains));
        possible.UnionWith(frames);
        // jump tables point inside functions, so only calls and prologues force a boundary
        possible.UnionWith(pointers);
        possible.UnionWith(starts);
        var candidates = new List<Candidate>();
        var contextual = new HashSet<Symbol>();
        var locate = new List<uint>();
        var hasRso = rels.Any(image => image.Module.IsRso);
        foreach (var section in sections)
        {
            var words = SignatureCode.Words(section.Data.Span);
            var end = words.Length;
            for (var i = words.Length - 1; i >= 0; i--)
            {
                var pc = section.VirtualAddress + (uint)i * 4;
                if (hasRso && dol.MemoryRange.Contains(pc) && frames.Contains(pc) && starts.Contains(pc) &&
                    IsRsoLocate(words.AsSpan(i)))
                    locate.Add(pc);
                if (words[i] != 0 && possible.Contains(pc) && lengths.Length != 0)
                {
                    var size = Math.Min(end - i, lengths[^1]);
                    var code = new SignatureCode(words.AsSpan(i, size), pc, layout);
                    foreach (var length in lengths)
                    {
                        if (length > size) break;
                        if (i + length < end && words[i + length] != 0 && !possible.Contains(pc + (uint)length * 4))
                            continue;
                        foreach (var signature in index[(length, code.Hash(length))])
                        {
                            if (Match(dol, rels, signature, code.References, pc) is not { } hit) continue;
                            candidates.Add(hit);
                            if (signature.Context != null && signature.Context == SignatureCode.Context(words, i, length, section.VirtualAddress, layout))
                                contextual.Add(hit.Function);
                        }
                    }
                }
                if (starts.Contains(pc)) end = i;
            }
        }

        if (hasRso)
        {
            if (locate.Count != 1)
                throw new InvalidDataException($"Expected one RSO object loader in the DOL, found {locate.Count}.");
            symbols[locate[0]] = "RSOLocateObject";
        }

        foreach (var symbol in Resolve(candidates, Unambiguous(contextual)))
            symbols.TryAdd(symbol.Address, symbol.Name);
        return starts.Concat(pointers).Concat(symbols.Keys).Distinct().Order()
            .Select(address => $"{address:x8} {symbols.GetValueOrDefault(address) ?? $"0x{address:x8}"}");
    }

    // the sdk rebases eight tables and three entry points on the object in r3.
    // the similar sel initializer has no module entry points.
    internal static bool IsRsoLocate(ReadOnlySpan<uint> words)
    {
        const uint tables = (1u << 3) | (1u << 4) | (1u << 12) | (1u << 14) |
            (1u << 16) | (1u << 18) | (1u << 19) | (1u << 21);
        const uint entries = (1u << 9) | (1u << 10) | (1u << 11);
        uint loads = 0, stores = 0;
        var bss = false;
        foreach (var op in words[..Math.Min(words.Length, 128)])
        {
            if (op == 0x4E800020) break;
            if ((op & 0xFC1FFFFF) == 0x98030023) bss = true;
            if ((op & 0x001F0003) != 0x00030000 || (ushort)op > 0x54) continue;
            var bit = 1u << ((ushort)op / 4);
            if (op >> 26 == 32) loads |= bit;
            if (op >> 26 == 36) stores |= bit;
        }
        return bss && (loads & stores & (tables | entries)) == (tables | entries);
    }

    private static Candidate? Match(DolFile dol, IReadOnlyList<RelImage> rels,
        SdkSignature signature, Dictionary<int, uint> references, uint pc)
    {
        var calls = new List<Symbol>();
        var data = new List<Symbol>();
        foreach (var (index, name) in signature.Calls)
        {
            if (!references.TryGetValue(index, out var address)) return null;
            calls.Add(new Symbol(name, address));
        }
        foreach (var (index, name) in signature.Data)
        {
            if (!references.TryGetValue(index, out var address) || !IsData(address)) return null;
            data.Add(new Symbol(name, address));
            if (signature.Pointers.TryGetValue(index, out var label) &&
                SdkSignature.ReadPointer(dol, address) is uint pointee && IsData(pointee))
                data.Add(new Symbol(label, pointee));
        }

        var weak = signature.Length < 5 && !SdkSignature.IsThunk(signature.Name) &&
            (signature.Length == 1 || references.Keys.Any(i => i < signature.Length));
        return new Candidate(new Symbol(signature.Name, pc), weak, calls.ToArray(), data.ToArray());

        bool IsData(uint address) => dol.Sections.Any(s => !s.IsExecutable && s.Range.Contains(address)) ||
            rels.Any(image => image.Range.Contains(address) && image.Module.Sections.Any(section =>
                !section.Executable && section.Range.Contains(address - image.BaseAddress)));
    }

    private static IEnumerable<Symbol> Resolve(List<Candidate> candidates, HashSet<Symbol> confirmed)
    {
        var known = new HashSet<Symbol>();
        var targets = new HashSet<Symbol>();
        Prefer(confirmed);

        void Prefer(HashSet<Symbol> evidence)
        {
            var names = evidence.Select(s => s.Name).ToHashSet();
            var addresses = evidence.Select(s => s.Address).ToHashSet();
            candidates.RemoveAll(c => !evidence.Contains(c.Function) &&
                (names.Contains(c.Function.Name) || addresses.Contains(c.Function.Address)));
        }

        while (true)
        {
            var unique = Unambiguous(candidates.Select(c => c.Function));
            foreach (var c in candidates)
            {
                if (unique.Contains(c.Function) && (!c.Weak || targets.Contains(c.Function) ||
                    c.Calls.Any(known.Contains) || c.Data.Any(known.Contains)))
                    confirmed.Add(c.Function);
            }
            var matched = candidates.Where(c => confirmed.Contains(c.Function)).ToArray();
            var symbols = Unambiguous(matched.Select(c => c.Function).Concat(matched.SelectMany(c => c.Data)));
            var calls = Unambiguous(matched.SelectMany(c => c.Calls));
            // a matched caller names its callee even when another sdk version compiled it differently
            if (known.SetEquals(symbols) && targets.SetEquals(calls))
                return symbols.Concat(calls.Where(call => !symbols.Any(s => s.Name == call.Name || s.Address == call.Address)));
            known = symbols;
            targets = calls;

            // a known caller constrains its callee, and known callees and globals constrain callers
            var names = known.Select(s => s.Name).ToHashSet();
            var addresses = known.Select(s => s.Address).ToHashSet();
            Prefer(targets);
            bool Conflicts(Symbol s) => !known.Contains(s) && (names.Contains(s.Name) || addresses.Contains(s.Address));
            candidates.RemoveAll(c => c.Calls.Any(Conflicts) || c.Data.Any(Conflicts));

            // a known global distinguishes otherwise identical getters and callback setters
            Prefer(Unambiguous(candidates.Where(c => c.Data.Any(known.Contains)).Select(c => c.Function)));
        }
    }

    private static HashSet<Symbol> Unambiguous(IEnumerable<Symbol> symbols)
    {
        var pairs = symbols.ToHashSet();
        var names = pairs.GroupBy(s => s.Name).Where(g => g.Count() > 1).Select(g => g.Key).ToHashSet();
        var addresses = pairs.GroupBy(s => s.Address).Where(g => g.Count() > 1).Select(g => g.Key).ToHashSet();
        pairs.RemoveWhere(s => names.Contains(s.Name) || addresses.Contains(s.Address));
        return pairs;
    }
}
