using System.Buffers.Binary;
using Translator.Core.Disassembly;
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
        var catalog = signatures.ToArray();
        var index = catalog.ToLookup(s => (s.Length, s.Hash));
        var lengths = index.Select(group => group.Key.Length).Distinct().Order().ToArray();
        var sections = SdkSignature.CodeSections(dol, rels);
        Func<uint, bool> isCode = address => (address & 3) == 0 && sections.Any(s =>
            s.Range.Contains(address) && s.Range.End - address >= 4 &&
            BinaryPrimitives.ReadUInt32BigEndian(s.Data.Span[(int)(address - s.VirtualAddress)..]) != 0);

        var starts = new HashSet<uint> { dol.EntryPoint };
        var pointers = new HashSet<uint>();
        var frames = new HashSet<uint>();
        var possible = new HashSet<uint>();
        var symbols = new Dictionary<uint, string>();
        foreach (var section in dol.Sections.Where(s => !s.IsExecutable && s.HasData))
        {
            var words = SignatureCode.Words(section.Data.Span);
            pointers.UnionWith(words.Where(isCode));
            if (section.Name == ".ctors" && words.Length > 0 && isCode(words[0]) &&
                words.SkipWhile(isCode).All(word => word == 0))
            {
                symbols[section.VirtualAddress] = "_ctors";
                symbols[section.Range.End] = "_ctors_end";
            }
        }

        foreach (var image in rels)
        {
            starts.UnionWith(image.EntryPoints.Where(isCode));
            foreach (var section in image.Module.Sections.Where(s => !s.Executable && s.FileOffset != 0 && s.Size != 0))
            {
                var bytes = image.Data.AsSpan((int)section.FileOffset, (int)section.Size);
                pointers.UnionWith(SignatureCode.Words(bytes).Where(isCode));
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
                    // bl .+4 followed by mflr reads the pc
                    var readsPc = target == pc + 4 && i + 1 < words.Length && (words[i + 1] & 0xFC1FFFFF) == 0x7C0802A6;
                    if (!readsPc && isCode(target)) starts.Add(target);
                }
                if ((word & 0xFFFF8000) == 0x94218000)
                    frames.Add(i > 0 && words[i - 1] == 0x7C0802A6 ? pc - 4 : pc);
                if (PpcControlFlow.EndsFunction(word) ||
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
        var unlocate = new List<uint>();
        var hasRso = rels.Any(image => image.Module.IsRso);
        foreach (var section in sections)
        {
            var scanLoader = hasRso && dol.Sections.Contains(section);
            var words = SignatureCode.Words(section.Data.Span);
            var end = words.Length;
            for (var i = words.Length - 1; i >= 0; i--)
            {
                var pc = section.VirtualAddress + (uint)i * 4;
                if (scanLoader && frames.Contains(pc) && starts.Contains(pc))
                {
                    var body = words.AsSpan(i, end - i);
                    if (IsRsoLocate(body)) locate.Add(pc);
                    else if (IsRsoLocate(body, undo: true)) unlocate.Add(pc);
                }
                if (words[i] != 0 && possible.Contains(pc) && lengths.Length != 0)
                {
                    // a standalone blr can also finish the preceding function
                    var limit = end < words.Length && PpcControlFlow.IsReturn(words[end]) ? end + 1 : end;
                    var size = Math.Min(limit - i, lengths[^1]);
                    var code = new SignatureCode(words.AsSpan(i, size), pc, layout);
                    foreach (var length in lengths)
                    {
                        if (length > size) break;
                        if (i + length < end && words[i + length] != 0 && !possible.Contains(pc + (uint)length * 4))
                            continue;
                        foreach (var signature in index[(length, code.Hash(length))])
                        {
                            if (Match(dol, rels, signature, code, words.AsSpan(i, length), pc, isCode) is not { } hit) continue;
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
            if (unlocate.Count == 1) symbols[unlocate[0]] = "RSOUnLocateObject";
        }

        foreach (var symbol in Resolve(candidates, Unambiguous(contextual)))
            symbols.TryAdd(symbol.Address, symbol.Name);
        // a new name can identify the functions around it
        var functions = ReadFunctions(sections, starts, layout, isCode);
        while (MatchBehaviour(functions, catalog, symbols) is { Count: > 0 } found)
            foreach (var symbol in found) symbols.Add(symbol.Address, symbol.Name);
        return starts.Concat(pointers).Concat(symbols.Keys).Distinct().Order()
            .Select(address => $"{address:x8} {symbols.GetValueOrDefault(address) ?? $"0x{address:x8}"}");
    }

    private sealed record Function(uint Address, string? Registers, uint[] Calls);

    private static List<Function> ReadFunctions(IReadOnlyList<DolSection> sections, HashSet<uint> starts,
        SignatureLayout layout, Func<uint, bool> isCode)
    {
        var functions = new List<Function>();
        foreach (var section in sections)
        {
            var words = SignatureCode.Words(section.Data.Span);
            var end = words.Length;
            for (var i = words.Length - 1; i >= 0; i--)
            {
                var pc = section.VirtualAddress + (uint)i * 4;
                if (!starts.Contains(pc)) continue;
                var code = new SignatureCode(words.AsSpan(i, end - i), pc, layout);
                var limit = section.VirtualAddress + (uint)end * 4;
                functions.Add(new Function(pc, code.Registers, code.References.OrderBy(pair => pair.Key).Select(pair => pair.Value)
                    .Where(target => isCode(target) && (target < pc || target >= limit)).ToArray()));
                end = i;
            }
        }
        return functions;
    }

    // another sdk release can compile a function differently. it still uses the same hardware registers and
    // calls the same functions in the same order. anything that fits twice stays unnamed.
    private static HashSet<Symbol> MatchBehaviour(IReadOnlyList<Function> functions,
        IReadOnlyList<SdkSignature> signatures, IReadOnlyDictionary<uint, string> known)
    {
        const int enoughCalls = 4;
        const int enoughRareCalls = 2;
        const int commonCallers = 40;
        // nearly everything saves registers and locks interrupts, so calling those says little
        var common = functions.SelectMany(f => f.Calls.Distinct()).GroupBy(call => call)
            .Where(group => group.Count() > commonCallers).Select(group => group.Key).ToHashSet();
        var addresses = known.ToLookup(pair => pair.Value, pair => pair.Key);
        var byRegisters = functions.Where(f => f.Registers != null).ToLookup(f => f.Registers);
        var byCalls = functions.Where(f => f.Calls.Length >= enoughCalls).ToLookup(f => f.Calls.Length);
        var matches = new HashSet<Symbol>();
        foreach (var signature in signatures)
        {
            if (signature.Registers != null && byRegisters[signature.Registers].ToArray() is [var driver])
            {
                var expected = signature.Calls.Values.Where(addresses.Contains).ToArray();
                // small getters can share one register. a call has to back that up
                if (expected.All(call => addresses[call].Any(driver.Calls.Contains)) &&
                    (expected.Length != 0 || signature.Registers.Contains(' ')))
                    matches.Add(new Symbol(signature.Name, driver.Address));
            }

            var calls = signature.Calls.OrderBy(pair => pair.Key).Select(pair => pair.Value).ToArray();
            foreach (var function in byCalls[calls.Length])
            {
                var pairs = calls.Zip(function.Calls, (name, address) => new Symbol(name, address)).ToArray();
                bool IsKnown(Symbol call) => known.TryGetValue(call.Address, out var name) && name == call.Name;
                var agreed = pairs.Where(IsKnown).Distinct().ToArray();
                if (agreed.Length < enoughCalls || agreed.Count(call => !common.Contains(call.Address)) < enoughRareCalls ||
                    pairs.Any(call => !IsKnown(call) && (known.ContainsKey(call.Address) || addresses.Contains(call.Name)))) continue;
                matches.Add(new Symbol(signature.Name, function.Address));
                matches.UnionWith(pairs);
            }
        }
        matches = Unambiguous(matches);
        matches.RemoveWhere(match => known.ContainsKey(match.Address) || addresses.Contains(match.Name));
        return matches;
    }

    // the sdk rebases eight tables and three entry points on the object in r3, or on a copy in unoptimized builds.
    // the similar sel initializer has no module entry points, and the unlink twin subtracts the object.
    internal static bool IsRsoLocate(ReadOnlySpan<uint> words, bool undo = false)
    {
        const uint tables = (1u << 3) | (1u << 4) | (1u << 12) | (1u << 14) |
            (1u << 16) | (1u << 18) | (1u << 19) | (1u << 21);
        const uint entries = (1u << 9) | (1u << 10) | (1u << 11);
        Span<uint> loads = stackalloc uint[32];
        Span<uint> stores = stackalloc uint[32];
        loads.Clear();
        stores.Clear();
        uint objects = 1u << 3, bss = 0, added = 0, subtracted = 0;
        foreach (var op in words[..Math.Min(words.Length, 160)])
        {
            if (op == 0x4E800020) break;
            var fields = new PpcWordFields(op);
            var source = fields.GprField1;
            if (PpcInstructionPatterns.TryGetOr(op, out var from, out var to, out var other))
            {
                // mr can copy the argument more than once before the loader uses it
                if (from == other && (objects & (1u << from)) != 0) objects |= 1u << to;
                else objects &= ~(1u << to);
                continue;
            }
            // older compilers copy with addi rD, rA, 0
            if ((op & 0xFC00FFFF) == 0x38000000 && source != 0)
            {
                if ((objects & (1u << source)) != 0) objects |= 1u << fields.GprField0;
                else objects &= ~(1u << fields.GprField0);
                continue;
            }
            if ((op & 0xFC0003FE) == 0x7C000214) added |= objects & ((1u << source) | (1u << fields.GprField2));
            if ((op & 0xFC0003FE) == 0x7C000050) subtracted |= objects & (1u << source);
            if (fields.PrimaryOpcode != 31)
            {
                if (PpcRegisterEffects.MayWriteGpr(op, fields.GprField0)) objects &= ~(1u << fields.GprField0);
                if (PpcRegisterEffects.MayWriteGpr(op, source)) objects &= ~(1u << source);
            }
            if (source == 0 || (objects & (1u << source)) == 0) continue;
            if ((op & 0xFC00FFFF) == 0x98000023) bss |= 1u << source;
            if ((op & 3) != 0 || (ushort)op > 0x54) continue;
            var bit = 1u << ((ushort)op / 4);
            if (op >> 26 == 32) loads[source] |= bit;
            if (op >> 26 == 36) stores[source] |= bit;
        }
        for (var i = 1; i < 32; i++)
        {
            var register = 1u << i;
            var rebased = undo
                ? (subtracted & register) != 0
                : (bss & ~subtracted & register) != 0 && (i == 3 || (added & register) != 0);
            if (rebased && (loads[i] & stores[i] & (tables | entries)) == (tables | entries)) return true;
        }
        return false;
    }

    private static Candidate? Match(DolFile dol, IReadOnlyList<RelImage> rels,
        SdkSignature signature, SignatureCode code, ReadOnlySpan<uint> body, uint pc, Func<uint, bool> isCode)
    {
        var calls = new List<Symbol>();
        var data = new List<Symbol>();
        foreach (var (index, name) in signature.Calls)
        {
            if (!code.References.TryGetValue(index, out var address) || !isCode(address) ||
                address >= pc && (address - pc) / 4 < signature.Length ||
                !AddReference(calls, new Symbol(name, address))) return null;
        }
        foreach (var (index, name) in signature.Data)
        {
            if (!code.References.TryGetValue(index, out var address) || !IsData(address) ||
                !AddReference(data, new Symbol(name, address))) return null;
            if (signature.Pointers.TryGetValue(index, out var label) &&
                SdkSignature.ReadPointer(dol, rels, address) is uint pointee && IsData(pointee) &&
                !AddReference(data, new Symbol(label, pointee))) return null;
        }

        // stw r4, offset(r3) and blr are shared by unrelated field setters
        var setter = body.Length == 2 && body[0] >> 16 == 0x9083 && PpcControlFlow.IsReturn(body[1]);
        var weak = body.Length < 5 && !SdkSignature.IsThunk(signature.Name) &&
            (body.Length == 1 || setter || code.HasRelocation(body.Length));
        return new Candidate(new Symbol(signature.Name, pc), weak, calls.ToArray(), data.ToArray());

        // relocation must preserve which references share a target
        static bool AddReference(List<Symbol> references, Symbol symbol)
        {
            foreach (var other in references)
                if (other.Name == symbol.Name || other.Address == symbol.Address) return other == symbol;
            references.Add(symbol);
            return true;
        }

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

            // discard contradictory callers before their targets can displace known functions
            var names = symbols.Select(s => s.Name).ToHashSet();
            var addresses = symbols.Select(s => s.Address).ToHashSet();
            bool Conflicts(Symbol s) => !symbols.Contains(s) && (names.Contains(s.Name) || addresses.Contains(s.Address));
            var rejected = matched.Where(c => c.Calls.Any(Conflicts)).ToHashSet();
            if (rejected.Count != 0)
            {
                candidates.RemoveAll(rejected.Contains);
                continue;
            }

            var calls = Unambiguous(matched.SelectMany(c => c.Calls));
            // a matched caller names its callee even when another sdk version compiled it differently
            if (known.SetEquals(symbols) && targets.SetEquals(calls))
                return symbols.Union(calls);
            known = symbols;
            targets = calls;

            Prefer(targets);
            candidates.RemoveAll(c => c.Calls.Any(Conflicts) || c.Data.Any(Conflicts));

            // only use an inferred name when a wrapper explicitly agrees on that target
            var supported = new HashSet<(uint Caller, uint Callee)>();
            foreach (var candidate in candidates)
                foreach (var call in candidate.Calls)
                    if (targets.Contains(call)) supported.Add((candidate.Function.Address, call.Address));
            candidates.RemoveAll(c => c.Calls.Any(s =>
                !targets.Contains(s) && supported.Contains((c.Function.Address, s.Address))));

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
