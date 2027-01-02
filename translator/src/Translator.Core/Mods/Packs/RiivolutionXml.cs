using System.Globalization;
using System.Text.RegularExpressions;
using System.Xml;
using System.Xml.Linq;

namespace Translator.Core.Mods.Packs;

public sealed record RiivolutionFile(
    string Disc, string External, bool Resize, bool Create, uint Offset, uint FileOffset, uint Length);

public sealed record RiivolutionFolder(
    string Disc, string External, bool Resize, bool Create, bool Recursive, uint Length);

public sealed record RiivolutionSave(string External, bool CopiesOriginal);

public sealed record RiivolutionMemory(
    uint Offset, byte[] Value, string ValueFile, byte[] Original, bool Ocarina, bool Search, uint Align);

public sealed record RiivolutionPatch(
    string Id,
    string Root,
    IReadOnlyList<RiivolutionFile> Files,
    IReadOnlyList<RiivolutionFolder> Folders,
    IReadOnlyList<RiivolutionFile> SysFiles,
    IReadOnlyList<RiivolutionFolder> SysFolders,
    IReadOnlyList<RiivolutionSave> Saves,
    IReadOnlyList<RiivolutionMemory> Memory);

public sealed record RiivolutionPatchReference(string Id, IReadOnlyDictionary<string, string> Parameters);

public sealed record RiivolutionChoice(string Name, IReadOnlyList<RiivolutionPatchReference> Patches);

/// <param name="Selected">The choice that is on, counted from 1. Zero is off.</param>
public sealed record RiivolutionOption(
    string Section, string Id, string Name, uint Selected, IReadOnlyList<RiivolutionChoice> Choices)
{
    public bool IsOn => Selected != 0 && Selected <= Choices.Count;
}

/// <summary>
/// A Riivolution patch file. Follows RiivolutionParser.cpp of the Dolphin emulator
/// (Copyright 2021 Dolphin Emulator Project, GPL-2.0-or-later), except for macros: Dolphin reads
/// them without an effect, here each one adds the copy of an option it describes.
/// </summary>
public sealed partial class RiivolutionXml
{
    private readonly string? _game;
    private readonly string? _developer;
    private readonly int? _disc;
    private readonly int? _revision;
    private readonly string[] _regions;
    private readonly IReadOnlyList<RiivolutionPatch> _patches;

    public IReadOnlyList<string> Sections { get; }
    public List<RiivolutionOption> Options { get; }

    private RiivolutionXml(XElement root)
    {
        if (root.Element("id") is { } id)
        {
            _game = (string?)id.Attribute("game");
            _developer = (string?)id.Attribute("developer");
            _disc = id.Attribute("disc") is null ? null : Signed(id, "disc");
            _revision = id.Attribute("version") is null ? null : Signed(id, "version");
        }
        _regions = root.Element("id")?.Elements("region").Select(region => Text(region, "type")).ToArray() ?? [];
        (Sections, Options) = ReadOptions(root.Element("options"));
        var defaultRoot = Text(root, "root");
        _patches = root.Elements("patch").Select(patch => ReadPatch(patch, defaultRoot)).ToArray();
    }

    /// <exception cref="InvalidDataException">This is not a Riivolution patch file.</exception>
    public static RiivolutionXml Parse(string text)
    {
        var root = ReadRoot(text, "wiidisc");
        if (Signed(root, "version") != 1) throw new InvalidDataException("it needs a newer version of Riivolution");
        return new RiivolutionXml(root);
    }

    internal static XElement ReadRoot(string text, string name)
    {
        // hand written files often have these. dolphin's reader takes them as they are.
        text = BareAmpersand().Replace(Comment().Replace(text, ""), "&amp;").Trim();
        XElement? root;
        try { root = XDocument.Parse(text).Root; }
        catch (XmlException ex) { throw new InvalidDataException($"line {ex.LineNumber} is not valid xml", ex); }
        if (root is null || root.Name != name) throw new InvalidDataException($"it has no {name} element");
        return root;
    }

    public bool IsFor(string gameId, int disc, int revision) =>
        (_game is null || gameId.StartsWith(_game, StringComparison.Ordinal)) &&
        (_developer is null || gameId[4..] == _developer) &&
        (_disc is null || disc == _disc) &&
        (_revision is null || revision == _revision) &&
        (_regions.Length == 0 || _regions.Contains(gameId[3..4]));

    /// <summary>The patches of all options that are on, in the order they apply, with their parameters filled in.</summary>
    public IEnumerable<RiivolutionPatch> ActivePatches(string gameId)
    {
        foreach (var option in Options.Where(option => option.IsOn))
        {
            foreach (var reference in option.Choices[(int)option.Selected - 1].Patches)
            {
                if (_patches.FirstOrDefault(patch => patch.Id == reference.Id) is not { } patch) continue;
                // the ones about the game can't be replaced by a parameter of the same name
                var values = new Dictionary<string, string>(reference.Parameters)
                {
                    ["__gameid"] = gameId[..3],
                    ["__region"] = gameId[3..4],
                    ["__maker"] = gameId[4..]
                };
                string Fill(string text) => Variable().Replace(text, match =>
                    values.GetValueOrDefault(match.Groups["name"].Value, match.Value));

                yield return patch with
                {
                    Root = Fill(patch.Root),
                    Files = patch.Files.Select(file =>
                        file with { Disc = Fill(file.Disc), External = Fill(file.External) }).ToArray(),
                    Folders = patch.Folders.Select(folder =>
                        folder with { Disc = Fill(folder.Disc), External = Fill(folder.External) }).ToArray(),
                    Saves = patch.Saves.Select(save => save with { External = Fill(save.External) }).ToArray(),
                    Memory = patch.Memory.Select(memory => memory with { ValueFile = Fill(memory.ValueFile) }).ToArray()
                };
            }
        }
    }

    private static (string[] Sections, List<RiivolutionOption> Options) ReadOptions(XElement? element)
    {
        if (element is null) return ([], []);
        // an option is numbered within its section, which a macro's copy has to join at the end
        var sections = element.Elements("section").Select(section =>
        {
            var name = Text(section, "name");
            return (Name: name, Options: section.Elements("option").Select(option => ReadOption(name, option)).ToList());
        }).ToArray();
        foreach (var macro in element.Elements().Where(child => child.Name.LocalName is "macro" or "macros"))
        {
            var id = Text(macro, "id");
            foreach (var (_, options) in sections)
            {
                if (id.Length == 0 || options.Find(option => option.Id == id) is not { } original) continue;
                options.Add(original with
                {
                    Id = "",
                    Name = Text(macro, "name"),
                    Choices = original.Choices.Select(choice => choice with
                    {
                        Patches = choice.Patches.Select(patch => patch with
                        {
                            Parameters = ReadParameters(macro, patch.Parameters)
                        }).ToArray()
                    }).ToArray()
                });
            }
        }
        return (sections.Select(section => section.Name).ToArray(), sections.SelectMany(section => section.Options).ToList());
    }

    private static RiivolutionOption ReadOption(string section, XElement option)
    {
        var parameters = ReadParameters(option, new Dictionary<string, string>());
        return new RiivolutionOption(section, Text(option, "id"), Text(option, "name"), Number(option, "default"),
            option.Elements("choice").Select(choice =>
            {
                var own = ReadParameters(choice, parameters);
                return new RiivolutionChoice(Text(choice, "name"), choice.Elements("patch").Select(patch =>
                    new RiivolutionPatchReference(Text(patch, "id"), ReadParameters(patch, own))).ToArray());
            }).ToArray());
    }

    private static Dictionary<string, string> ReadParameters(XElement element, IReadOnlyDictionary<string, string> inherited)
    {
        var result = new Dictionary<string, string>(inherited);
        foreach (var parameter in element.Elements("param")) result[Text(parameter, "name")] = Text(parameter, "value");
        return result;
    }

    private static RiivolutionPatch ReadPatch(XElement patch, string defaultRoot)
    {
        RiivolutionFile[] Files(string name) => patch.Elements(name).Select(file => new RiivolutionFile(
            Text(file, "disc"), Text(file, "external"), Flag(file, "resize", true), Flag(file, "create", false),
            Number(file, "offset"), Number(file, "fileoffset"), Number(file, "length"))).ToArray();
        RiivolutionFolder[] Folders(string name) => patch.Elements(name).Select(folder => new RiivolutionFolder(
            Text(folder, "disc"), Text(folder, "external"), Flag(folder, "resize", true), Flag(folder, "create", false),
            Flag(folder, "recursive", true), Number(folder, "length"))).ToArray();

        var root = Text(patch, "root");
        return new RiivolutionPatch(
            Text(patch, "id"),
            root.Length == 0 ? defaultRoot : root,
            Files("file"),
            Folders("folder"),
            Files("dolphin_sys_file"),
            Folders("dolphin_sys_folder"),
            patch.Elements("savegame").Select(save =>
                new RiivolutionSave(Text(save, "external"), Flag(save, "clone", true))).ToArray(),
            patch.Elements("memory").Select(memory => new RiivolutionMemory(
                Number(memory, "offset"), Bytes(memory, "value"), Text(memory, "valuefile"), Bytes(memory, "original"),
                Flag(memory, "ocarina", false), Flag(memory, "search", false), Number(memory, "align", 1))).ToArray());
    }

    internal static string Text(XElement element, string name) => (string?)element.Attribute(name) ?? "";

    private static bool Flag(XElement element, string name, bool missing) =>
        element.Attribute(name) is { } value ? value.Value is ['1' or 't' or 'T' or 'y' or 'Y', ..] : missing;

    internal static uint Number(XElement element, string name, uint missing = 0)
    {
        if (element.Attribute(name) is not { } attribute) return missing;
        var (magnitude, negative) = ReadNumber(attribute.Value);
        return negative ? 0 : (uint)Math.Min(magnitude, uint.MaxValue);
    }

    private static int Signed(XElement element, string name)
    {
        if (element.Attribute(name) is not { } attribute) return -1;
        var (magnitude, negative) = ReadNumber(attribute.Value);
        return negative ? (int)-(long)Math.Min(magnitude, 0x80000000) : (int)Math.Min(magnitude, int.MaxValue);
    }

    // decimal or 0x, up to the first character that doesn't belong to the number. too large ones stay at the limit.
    private static (ulong Magnitude, bool Negative) ReadNumber(string text)
    {
        var match = NumberText().Match(text);
        var hex = match.Groups["hex"];
        var digits = (hex.Success ? hex : match.Groups["digits"]).Value.TrimStart('0');
        var style = hex.Success ? NumberStyles.AllowHexSpecifier : NumberStyles.None;
        var magnitude = digits.Length == 0 ? 0
            : ulong.TryParse(digits, style, CultureInfo.InvariantCulture, out var value) ? value : ulong.MaxValue;
        return (magnitude, match.Groups["sign"].Value == "-");
    }

    // anything that isn't a whole number of bytes counts as empty
    private static byte[] Bytes(XElement element, string name)
    {
        var text = Text(element, name);
        if (text.Length % 2 != 0) return [];
        if (text.StartsWith("0x", StringComparison.OrdinalIgnoreCase)) text = text[2..];
        return text.All(char.IsAsciiHexDigit) ? Convert.FromHexString(text) : [];
    }

    [GeneratedRegex("<!--.*?-->", RegexOptions.Singleline | RegexOptions.CultureInvariant)]
    private static partial Regex Comment();

    [GeneratedRegex("&(?!(?:#[0-9]+|#x[0-9a-fA-F]+|[a-zA-Z]+);)", RegexOptions.CultureInvariant)]
    private static partial Regex BareAmpersand();

    [GeneratedRegex(@"\{\$(?<name>[^{}]*)\}", RegexOptions.CultureInvariant)]
    private static partial Regex Variable();

    [GeneratedRegex(@"^\s*(?<sign>[+-]?)(?:0[xX](?<hex>[0-9a-fA-F]*)|(?<digits>[0-9]*))", RegexOptions.CultureInvariant)]
    private static partial Regex NumberText();
}
