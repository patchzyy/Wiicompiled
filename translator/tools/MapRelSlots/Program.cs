using System.Buffers.Binary;
using System.Text;
using Translator.Core;
using Translator.Core.Loading;
using Translator.Core.Parsing.Rel;
using YamlDotNet.RepresentationModel;

// From the repository root: dotnet run --project translator/tools/MapRelSlots -- PAL.rel US.rel JP.rel
if (args.Length != 3)
    throw new ArgumentException("Expected clean PAL, US and Japanese StaticR.rel paths.");

var addresses = GuestAddressTable.Load(GuestAddressTable.DefaultPath("runtime/src"));
var pal = ReadSlots("mkwii", args[0]);
var output = new StringBuilder();
output.AppendLine("// Generated from clean StaticR.rel images by translator/tools/MapRelSlots.")
    .AppendLine("namespace Translator.Core.Mods.Mkwii;").AppendLine()
    .AppendLine("public static partial class PulsarRegionPatches").AppendLine("{");
Emit(GuestRegion.NtscU, ReadSlots("mkwii-ntsc-u", args[1]));
Emit(GuestRegion.NtscJ, ReadSlots("mkwii-ntsc-j", args[2]));
output.AppendLine("}");
File.WriteAllText("translator/src/Translator.Core/Mods/Mkwii/PulsarRegionPatches.Slots.g.cs", output.ToString());

static Dictionary<uint, uint> ReadSlots(string project, string path)
{
    using var config = File.OpenText($"projects/{project}/recomp.yml");
    var yaml = new YamlStream();
    yaml.Load(config);
    var input = yaml.Documents.Single().RootNode["inputs"]["rel"];
    if (ChecksumUtilities.Sha256HexOfFile(path) != input["sha256"].ToString())
        throw new InvalidDataException($"Expected the clean {project} StaticR.rel.");
    var load = Convert.ToUInt32(input["load_address"].ToString(), 16);
    var rel = RelFile.Load(path);
    var image = rel.BuildImage(load);
    var text = rel.Sections.Single(s => s.Executable && s.Size != 0);
    var data = rel.Sections[5];
    var slots = new Dictionary<uint, uint>();
    for (var offset = data.FileOffset; offset < data.Range.End; offset += 4)
    {
        var value = BinaryPrimitives.ReadUInt32BigEndian(image.Data.AsSpan((int)offset, 4));
        if ((value & 3) == 0 && text.Range.Contains(value - load))
            slots.Add(load + offset, value);
    }
    return slots;
}

void Emit(GuestRegion region, Dictionary<uint, uint> target)
{
    // A function referenced exactly once in both data sections anchors its table.
    var mapped = pal.ToDictionary(p => p.Key, p => addresses.TryMap(p.Value, region, out var value) ? value : 0);
    var sourceSlots = mapped.ToLookup(p => p.Value, p => p.Key);
    var targetSlots = target.ToLookup(p => p.Value, p => p.Key);
    var first = pal.Keys.Min();
    var last = pal.Keys.Max();
    var candidates = new HashSet<(uint Pal, uint Slot)>();
    foreach (var group in sourceSlots)
    {
        var matches = targetSlots[group.Key];
        if (group.Count() != 1 || matches.Count() != 1)
            continue;
        var source = group.Single();
        var dest = matches.Single();
        if (!candidates.Add((source, dest)))
            continue;
        Extend(source, dest, -4);
        Extend(source, dest, 4);
    }

    // Repeated functions are safe only where the surrounding pointer sequences agree.
    void Extend(uint source, uint dest, int step)
    {
        while (true)
        {
            source = (uint)(source + step);
            dest = (uint)(dest + step);
            if (!mapped.TryGetValue(source, out var expected))
            {
                if (target.ContainsKey(dest) || source < first || source > last)
                    return;
                continue;
            }
            if (!target.TryGetValue(dest, out var actual) || actual != expected || !candidates.Add((source, dest)))
                return;
        }
    }

    var bySource = candidates.ToLookup(c => c.Pal);
    var byTarget = candidates.ToLookup(c => c.Slot);
    var ranges = new List<(uint First, uint Last, uint Target)>();
    var count = 0;
    foreach (var address in pal.Keys.Order())
    {
        var options = bySource[address];
        if (options.Count() != 1 || byTarget[options.Single().Slot].Count() != 1)
            continue;
        var slot = options.Single().Slot;
        if (ranges.Count > 0 && ranges[^1].Target + (address - ranges[^1].First) == slot &&
            NoPointersBetween(ranges[^1].Last, address, slot))
            ranges[^1] = ranges[^1] with { Last = address };
        else
            ranges.Add((address, address, slot));
        count++;
    }

    bool NoPointersBetween(uint previous, uint address, uint slot)
    {
        for (var offset = 4u; offset < address - previous; offset += 4)
            if (pal.ContainsKey(address - offset) || target.ContainsKey(slot - offset))
                return false;
        return true;
    }

    Console.WriteLine($"{region}: {count} matched slots in {ranges.Count} ranges.");
    output.AppendLine($"    private static readonly SlotRange[] {region}Slots =").AppendLine("    [");
    foreach (var (start, end, dest) in ranges)
        output.AppendLine($"        new(0x{start:X8}, 0x{end:X8}, 0x{dest:X8}),");
    output.AppendLine("    ];");
}
