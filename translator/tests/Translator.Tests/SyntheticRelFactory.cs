using System.Buffers.Binary;
using Translator.Core.Parsing.Rel;

namespace Translator.Tests;

/// <summary>Modules whose section 1 is code, 2 is data and 3 is bss. The prolog is the first instruction.</summary>
internal static class SyntheticRelFactory
{
    public const int Code = 1, Data = 2, Bss = 3;
    public const uint CodeOffset = 0x80;
    private const uint SectionTable = 0x4C;

    public static RelFile Load(uint id, uint[] code, uint[] data, uint bssSize = 0, bool floating = true,
        string? name = null, params RelRelocation[] relocations)
    {
        var directory = Directory.CreateTempSubdirectory();
        try
        {
            var path = Path.Combine(directory.FullName, $"{name ?? $"module{id}"}.rel");
            File.WriteAllBytes(path, CreateBytes(id, code, data, bssSize, relocations));
            return RelFile.Load(path, floating);
        }
        finally
        {
            directory.Delete(recursive: true);
        }
    }

    public static byte[] CreateBytes(uint id, uint[] code, uint[] data, uint bssSize = 0, params RelRelocation[] relocations)
    {
        var dataOffset = CodeOffset + (uint)code.Length * 4;
        var imports = relocations.GroupBy(relocation => relocation.ModuleId).ToArray();
        var importTable = dataOffset + (uint)data.Length * 4;
        var bytes = new List<byte>();
        void Word(uint value)
        {
            Span<byte> word = stackalloc byte[4];
            BinaryPrimitives.WriteUInt32BigEndian(word, value);
            bytes.AddRange(word.ToArray());
        }
        void Entry(uint delta, RelocationType type, int section, uint addend)
        {
            Word(delta << 16 | (uint)type << 8 | (uint)section);
            Word(addend);
        }

        uint[] header =
        [
            id, 0, 0, 4, SectionTable, 0, 0, 3, bssSize, importTable, importTable, (uint)imports.Length * 8,
            0x01000000, 0, 0, 0, 0x20, 0x20, 0,
            0, 0, CodeOffset | 1, (uint)code.Length * 4, dataOffset, (uint)data.Length * 4, 0, bssSize
        ];
        foreach (var word in header) Word(word);
        while (bytes.Count < CodeOffset) bytes.Add(0);
        foreach (var word in code.Concat(data)) Word(word);

        var relocationList = importTable + (uint)imports.Length * 8;
        foreach (var import in imports)
        {
            Word(import.Key);
            Word(relocationList);
            relocationList += ((uint)import.Count() + (uint)import.Select(r => r.Section).Distinct().Count() + 1) * 8;
        }
        foreach (var import in imports)
        {
            foreach (var section in import.GroupBy(relocation => relocation.Section))
            {
                Entry(0, RelocationType.R_RVL_SECT, section.Key, 0);
                var last = 0u;
                foreach (var relocation in section.OrderBy(relocation => relocation.Offset))
                {
                    Entry(relocation.Offset - last, relocation.Type, relocation.SymbolSection, relocation.Addend);
                    last = relocation.Offset;
                }
            }
            Entry(0, RelocationType.R_RVL_STOP, 0, 0);
        }
        return bytes.ToArray();
    }
}
