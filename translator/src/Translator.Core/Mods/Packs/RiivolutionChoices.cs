namespace Translator.Core.Mods.Packs;

/// <summary>A choice for one option, which is named by its id or its name. An empty section is any section.</summary>
/// <param name="Xml">The path of the patch file as a description has it. Without it every file with the option is meant.</param>
public sealed record PackChoice(string Section, string Option, uint Choice, string? Xml = null)
{
    internal bool IsFor(string xml) => string.IsNullOrEmpty(Xml) || Xml.Equals(xml, StringComparison.OrdinalIgnoreCase);

    internal bool Names(string section, string id, string option) =>
        (Section.Length == 0 || Section == section) && (id.Length != 0 && id == Option || option == Option);
}

public static class RiivolutionChoices
{
    /// <summary>
    /// Applies what Riivolution remembered on the sd card. Options without an id of their own are
    /// stored under their section and name.
    /// </summary>
    public static void ApplySaved(RiivolutionXml xml, string config)
    {
        var root = RiivolutionXml.ReadRoot(config, "riivolution");
        if (RiivolutionXml.Number(root, "version") != 2) return;
        foreach (var saved in root.Elements("option"))
        {
            var id = RiivolutionXml.Text(saved, "id");
            var index = xml.Options.FindIndex(option => (option.Id.Length == 0 ? option.Section + option.Name : option.Id) == id);
            if (index >= 0)
                xml.Options[index] = xml.Options[index] with { Selected = RiivolutionXml.Number(saved, "default") };
        }
    }

    /// <returns>Whether the file has such an option with this choice.</returns>
    public static bool Apply(RiivolutionXml xml, PackChoice choice)
    {
        var found = false;
        for (var i = 0; i < xml.Options.Count; i++)
        {
            var option = xml.Options[i];
            if (choice.Choice > option.Choices.Count || !choice.Names(option.Section, option.Id, option.Name)) continue;
            xml.Options[i] = option with { Selected = choice.Choice };
            found = true;
        }
        return found;
    }
}
