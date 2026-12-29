using Translator.Core.Parsing.Dol;

namespace Translator.Core.Parsing.Rel;

public static class RsoLinker
{
    private readonly record struct Target(RelFile? Module, int Section, uint Value, uint? SdaBase = null)
    {
        public uint Offset => Module is null ? Value : Module.Sections[Section].FileOffset + Value;
    }

    public static IReadOnlyList<RelImage> Link(DolFile dol, IEnumerable<(RelFile File, uint? Address)> rels,
        IEnumerable<(string Path, byte[] Data)> rsos, IEnumerable<(string Path, byte[] Data)> sels)
    {
        var files = rsos.Select(input => RsoFile.Parse(input.Path, input.Data, sel: false))
            .Select(file => (File: file, Module: new RelFile(file, ModuleId(file)))).ToArray();
        if (files.Length == 0) return RelLinker.Link(rels);

        // bind names before placing modules so distant dol calls can share the rel branch tables.
        var bases = SelSections.Resolve(dol);
        var symbols = new Dictionary<string, Target?>(StringComparer.Ordinal);
        var ambiguousSda = new HashSet<string>(StringComparer.Ordinal);
        void ExportSymbols(RsoFile file, RelFile? module)
        {
            uint? Base(string name) => file.Exports.Where(s => s.Name == name).Select(s => (uint?)s.Value).FirstOrDefault();
            var sda = Base("_SDA_BASE_");
            var sda2 = Base("_SDA2_BASE_");
            foreach (var symbol in file.Exports)
            {
                var section = symbol.Section;
                Target target;
                if (module != null) target = Section(module, section, symbol.Value);
                else if (section is 0xfff1 or 10 or 13) target = new(null, (int)section, symbol.Value);
                else if (bases.TryGetValue(section, out var address))
                    target = new(null, (int)section, checked(address + symbol.Value));
                else continue;
                target = target with { SdaBase = section switch { 8 or 11 => sda, 9 or 12 => sda2, _ => 0u } };
                if (symbols.TryAdd(symbol.Name, target) || symbols[symbol.Name] is not Target prior) continue;
                if (prior.Module != target.Module || prior.Offset != target.Offset)
                    symbols[symbol.Name] = null;
                else if (prior.Section != target.Section || prior.SdaBase != target.SdaBase)
                    ambiguousSda.Add(symbol.Name);
            }
        }
        foreach (var (path, data) in sels)
            ExportSymbols(RsoFile.Parse(path, data, sel: true), null);
        foreach (var (file, module) in files)
            ExportSymbols(file, module);

        IEnumerable<RelRelocation> Resolve(RsoFile file, RelFile module)
        {
            // the sdk links imports in table order, applying sda21 before each import's ordinary patches.
            var internalPatches = file.Relocations.TakeWhile(p => !p.External);
            var externalPatches = file.Relocations.SkipWhile(p => !p.External)
                .OrderBy(p => p.Index).ThenByDescending(p => p.Type == RelocationType.R_PPC_EMB_SDA21);
            foreach (var patch in internalPatches.Concat(externalPatches))
            {
                Target target;
                if (patch.External)
                {
                    var name = file.Imports[(int)patch.Index].Name;
                    if (!symbols.TryGetValue(name, out var address))
                        throw new InvalidDataException($"{file.Path}: missing RSO import '{name}'. Check the SEL and other modules.");
                    if (address is not Target match || patch.Type == RelocationType.R_PPC_EMB_SDA21 && ambiguousSda.Contains(name))
                        throw new InvalidDataException($"{file.Path}: ambiguous RSO import '{name}'.");
                    target = match;
                }
                else
                    target = Section(module, patch.Index, 0);
                yield return new(target.Module?.Id ?? 0, patch.Type, 0, patch.Offset, target.Section,
                    unchecked(target.Value + patch.Addend)) { SdaBase = target.SdaBase, IsRsoTarget = target.Module != null };
            }
        }
        return RelLinker.Link(rels, files.Select(x => (x.Module, Resolve(x.File, x.Module))));
    }

    private static Target Section(RelFile module, uint index, uint value) =>
        index == 0xfff1 || module.Sections[(int)index].FileOffset == 0
            ? new(null, (int)index, value) : new(module, (int)index, value);

    private static uint ModuleId(RsoFile file)
    {
        // same-layout modules need a stable discriminator before the guest links them.
        uint id = 2166136261;
        foreach (var value in file.Raw.AsSpan(8)) id = unchecked((id ^ value) * 16777619);
        return id;
    }
}
