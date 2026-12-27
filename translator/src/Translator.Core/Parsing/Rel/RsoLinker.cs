using Translator.Core.Parsing.Dol;

namespace Translator.Core.Parsing.Rel;

public static class RsoLinker
{
    public static IReadOnlyList<RelImage> Link(DolFile dol, IEnumerable<(RelFile File, uint? Address)> rels,
        IEnumerable<(string Path, byte[] Data)> rsos, IEnumerable<(string Path, byte[] Data)> sels)
    {
        var modules = rels.ToList();
        var files = rsos.Select(input => RsoFile.Parse(input.Path, input.Data, sel: false)).ToArray();
        if (files.Length == 0) return RelLinker.Link(modules);

        foreach (var file in files)
        {
            // same-layout modules need a stable discriminator before the guest links them.
            uint id = 2166136261;
            foreach (var value in file.Raw.AsSpan(8)) id = unchecked((id ^ value) * 16777619);
            modules.Add((new RelFile(file, id), null));
        }
        var images = RelLinker.Link(modules);
        var pairs = files.Zip(images.Skip(images.Count - files.Length)).ToArray();
        var bases = SelSections.Resolve(dol);
        var symbols = new Dictionary<string, uint?>(StringComparer.Ordinal);
        void Export(string name, uint value)
        {
            if (!symbols.TryAdd(name, value) && symbols[name] != value)
                symbols[name] = null;
        }

        foreach (var (path, data) in sels)
        {
            foreach (var symbol in RsoFile.Parse(path, data, sel: true).Exports)
            {
                if (symbol.Section == 0xfff1) Export(symbol.Name, symbol.Value);
                else if (bases.TryGetValue(symbol.Section, out var address))
                    Export(symbol.Name, checked(address + symbol.Value));
            }
        }
        foreach (var (file, image) in pairs)
            foreach (var symbol in file.Exports)
                Export(symbol.Name, checked(Section(image, symbol.Section) + symbol.Value));

        foreach (var (file, image) in pairs)
        {
            foreach (var patch in file.Relocations)
            {
                uint target;
                if (patch.External)
                {
                    var name = file.Imports[(int)patch.Index].Name;
                    if (!symbols.TryGetValue(name, out var address))
                        throw new InvalidDataException($"{file.Path}: missing RSO import '{name}'. Check the SEL and other modules.");
                    target = address ?? throw new InvalidDataException($"{file.Path}: ambiguous RSO import '{name}'.");
                }
                else
                    target = Section(image, patch.Index);
                RelLinker.Patch(image, patch.Offset, patch.Type, unchecked(target + patch.Addend));
            }
        }
        return images;
    }

    private static uint Section(RelImage image, uint index)
    {
        if (index == 0xfff1) return 0;
        var section = image.Module.Sections[(int)index];
        return section.FileOffset == 0 ? 0 : image.BaseAddress + section.FileOffset;
    }
}
