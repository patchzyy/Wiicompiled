using System.Buffers.Binary;
using System.Globalization;
using System.Text.Json;
using System.Text.Json.Serialization;
using Translator.Core.IO;
using Translator.Core.Loading;
using Translator.Core.Parsing.Dol;
using Translator.Core.Parsing.Rel;

namespace Translator.Core.NewGame;

public sealed record SdkSignature(
    string Name, int Length, string Hash,
    Dictionary<int, string> Calls, Dictionary<int, string> Data, Dictionary<int, string> Pointers,
    [property: JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)] string? Context = null,
    [property: JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)] string? Registers = null)
{
    public static (string[] Shared, HashSet<string> GameOnly) RuntimeNames(string source)
    {
        if (RuntimeNativeIndexBuilder.ReadSdkIndex(source) is { } packaged)
            return (packaged.GuestNames, []);
        var shared = new HashSet<string>();
        var games = new HashSet<string>();
        foreach (var file in NativeSourceParsing.ReadDirectory(source))
        {
            var names = file.GameFolder is null ? shared : games;
            names.UnionWith(RuntimeNativeIndexBuilder.GuestNamesIn(file.Content));
        }
        var index = new RuntimeNativeIndex([], [], [], shared.Order(StringComparer.Ordinal).ToArray());
        var runtime = index.WithNativeCallCatalog(source).GuestNames;
        return (runtime, games.Select(BaseName).Except(runtime.Select(BaseName)).ToHashSet());
    }

    private static string BaseName(string name) => name.Split("+0x", 2)[0];

    public static IEnumerable<SdkSignature> Read(string path) =>
        TrackedFs.ReadLines(path).Select(line => JsonSerializer.Deserialize<SdkSignature>(line)
            ?? throw new InvalidDataException($"Invalid signature in {path}."));

    public static void Merge(string path, IEnumerable<SdkSignature> signatures)
    {
        // a workspace holds just one region's disc at a time
        var entries = TrackedFs.FileExists(path) ? Read(path).Concat(signatures) : signatures;
        var known = entries.DistinctBy(entry => JsonSerializer.Serialize(entry)).ToLookup(s => (s.Name, s.Length, s.Hash));
        // the same function can be described with less detail. that copy only makes matches ambiguous
        var lines = known.SelectMany(group => group.Where(s => !group.Any(other => other != s && Covers(other, s))))
            .Select(entry => JsonSerializer.Serialize(entry)).Order(StringComparer.Ordinal);
        FileOutput.WriteTextIfChanged(path, string.Join("\r\n", lines) + "\r\n");
    }

    private static bool Covers(SdkSignature full, SdkSignature part) =>
        (part.Context ?? full.Context) == full.Context && (part.Registers ?? full.Registers) == full.Registers &&
        !part.Calls.Except(full.Calls).Any() && !part.Data.Except(full.Data).Any() && !part.Pointers.Except(full.Pointers).Any();

    public static IEnumerable<SdkSignature> Generate(
        DolFile dol, FunctionMap map, IEnumerable<string> runtimeNames,
        IReadOnlyList<RelImage> rels, IReadOnlySet<string>? gameOnly = null)
    {
        var layout = new SignatureLayout(dol, rels);
        var required = runtimeNames.Select(BaseName).ToHashSet();
        var libraries = required.Select(Library).ToHashSet();
        var repeated = map.Addresses.Select(map.NameOf).OfType<string>()
            .GroupBy(name => name).Where(group => group.Count() > 1).Select(group => group.Key).ToHashSet();
        var functions = new Dictionary<uint, SdkSignature>();
        var needed = new HashSet<uint>();
        var sections = CodeSections(dol, rels);
        foreach (var section in sections)
        {
            var start = section.VirtualAddress;
            var sectionWords = SignatureCode.Words(section.Data.Span);
            var end = section.Range.End;
            var starts = map.Addresses.Where(a => a >= start && a < end && (a & 3) == 0 &&
                !LocalLabel(map.NameOf(a))).Append(end).ToArray();
            for (var i = 0; i + 1 < starts.Length; i++)
            {
                var address = starts[i];
                if (map.NameOf(address) is not { } name || gameOnly?.Contains(name) == true) continue;
                var offset = (int)(address - start) / 4;
                var words = sectionWords.AsSpan(offset, (int)(starts[i + 1] - address) / 4);
                var length = words.Length;
                while (length > 0 && words[length - 1] == 0) length--;
                if (length == 0) continue;

                var code = new SignatureCode(words[..length], address, layout);
                var context = required.Contains(name) ? SignatureCode.Context(sectionWords, offset, length, section.VirtualAddress, layout) : null;
                var signature = new SdkSignature(name, length, code.Hash(length), [], [], [], context, code.Registers);
                functions.Add(address, signature);
                if (required.Contains(name) || IsThunk(name)) needed.Add(address);
                foreach (var (index, target) in code.References)
                {
                    if (target == address || map.NameOf(target) is not { } label || !CanName(label)) continue;
                    if (IsCode(target))
                    {
                        signature.Calls.Add(index, label);
                        if (required.Contains(name)) needed.Add(target);
                    }
                    else
                    {
                        if (required.Contains(label) && InLibrary(name)) needed.Add(address);
                        signature.Data.Add(index, label);
                        if (ReadPointer(dol, rels, target) is uint pointee && !IsCode(pointee) &&
                            map.NameOf(pointee) is { } dataName && CanName(dataName))
                        {
                            signature.Pointers.Add(index, dataName);
                            if (required.Contains(dataName) && InLibrary(name)) needed.Add(address);
                        }
                    }
                }
            }
        }

        // keep direct dependencies and global references, never the game's callers
        var devices = functions.Values.Where(s => s.Registers != null).ToLookup(s => s.Registers);
        var hashes = functions.Where(pair => needed.Contains(pair.Key)).Select(pair => pair.Value.Hash).ToHashSet();
        var entries = functions.Where(pair => needed.Contains(pair.Key) ||
            pair.Value.Length >= 5 && hashes.Contains(pair.Value.Hash) && InLibrary(pair.Value.Name))
            .Select(pair => pair.Value)
            // registers only tell functions apart when no other function here uses the same ones
            .Select(s => s.Registers != null && devices[s.Registers].Count() > 1 ? s with { Registers = null } : s).ToArray();
        var included = entries.Select(entry => entry.Name).ToHashSet();
        foreach (var entry in entries)
            foreach (var (index, label) in entry.Calls)
                if (!included.Contains(label)) entry.Calls.Remove(index);
        return entries;

        static string Library(string name) => name.Split("::", 2)[0].TrimStart('_');
        bool CanName(string name) => !LocalLabel(name) && !name.StartsWith("switchdataD_", StringComparison.Ordinal) &&
            !repeated.Contains(name) && gameOnly?.Contains(name) != true;
        bool InLibrary(string name) => !name.Contains("::") || libraries.Contains(Library(name));
        bool IsCode(uint address) => sections.Any(section => section.Range.Contains(address));
    }

    internal static IReadOnlyList<DolSection> CodeSections(DolFile dol, IReadOnlyList<RelImage> rels)
    {
        var sections = dol.ExecutableSections.ToList();
        foreach (var image in rels)
        {
            foreach (var range in image.ModuleCode)
            {
                var offset = range.Start - image.BaseAddress;
                sections.Add(new DolSection(sections.Count, image.Module.Name, SectionKind.Text, offset,
                    range.Start, range.Length, image.Data.AsMemory((int)offset, (int)range.Length)));
            }
        }
        return sections;
    }

    private static bool LocalLabel(string? name) => name is not null &&
        (name.EndsWith("_switch", StringComparison.Ordinal) || name.Contains("_caseD_", StringComparison.Ordinal));

    internal static bool IsThunk(string name)
    {
        var split = name.LastIndexOf('_');
        return split > 0 && name.AsSpan(0, split) is "_savegpr" or "_restgpr" or "_savefpr" or "_restfpr" &&
            uint.TryParse(name.AsSpan(split + 1), NumberStyles.None, CultureInfo.InvariantCulture, out var register) &&
            register < 32;
    }

    internal static uint? ReadPointer(DolFile dol, IReadOnlyList<RelImage> rels, uint address)
    {
        if ((address & 3) != 0) return null;
        foreach (var section in dol.Sections)
        {
            if (!section.HasData || section.IsExecutable || !section.Range.Contains(address) ||
                section.Range.End - address < 4) continue;
            return BinaryPrimitives.ReadUInt32BigEndian(section.Data.Span[(int)(address - section.VirtualAddress)..]);
        }
        foreach (var image in rels)
        {
            if (!image.Range.Contains(address)) continue;
            var offset = address - image.BaseAddress;
            if (image.Module.Sections.Any(s => !s.Executable && s.Range.Contains(offset) && s.Range.End - offset >= 4))
                return BinaryPrimitives.ReadUInt32BigEndian(image.Data.AsSpan((int)offset));
        }
        return null;
    }
}
