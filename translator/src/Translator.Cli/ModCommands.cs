using System.Text.Json;
using Translator.Core.IO;
using Translator.Core.Mods.Packs;

/// <summary>What both launchers ask about a mod, before anything is built.</summary>
internal static class ModCommands
{
    private const int Failed = 1;

    // other programs write this one
    private static readonly JsonSerializerOptions ChoicesJson = new(JsonSerializerDefaults.Web);

    public static int Run(string command, IReadOnlyDictionary<string, string> options, string usage)
    {
        if (options.GetValueOrDefault("--disc") is not { } disc || options.GetValueOrDefault("--pack") is not { } pack ||
            command == "resolve-mod" && !options.ContainsKey("--out") ||
            options.GetValueOrDefault("--product", PackDescription.RetroRewind) != PackDescription.RetroRewind)
        {
            Console.Error.WriteLine(usage);
            return Failed;
        }
        try
        {
            var choices = ReadChoices(options.GetValueOrDefault("--options"));
            if (command == "mod-options") WriteOptions(new PackResolver(disc, pack), choices);
            else
                PackResolver.Resolve(new PackRequest(disc, pack, choices, options.GetValueOrDefault("--name"),
                    options.GetValueOrDefault("--product"), ReadPrevious(options.GetValueOrDefault("--previous")))).Write(options["--out"]);
            return 0;
        }
        catch (PackException ex)
        {
            Console.Error.WriteLine(ex.Message);
            return PackException.ExitCode;
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException or InvalidDataException or ArgumentException or JsonException)
        {
            Console.Error.WriteLine($"{command} failed: {ex.Message}");
            return Failed;
        }
    }

    private static PackChoice[] ReadChoices(string? path)
    {
        if (path is null) return [];
        var choices = JsonSerializer.Deserialize<PackChoice?[]>(TrackedFs.ReadAllBytes(path), ChoicesJson) ?? [];
        return choices.Select(choice => choice is { Option.Length: > 0 }
            ? choice with { Section = choice.Section ?? "", Xml = choice.Xml?.Replace('\\', '/').TrimStart('/') }
            : throw new InvalidDataException($"a choice in {path} has no option.")).ToArray();
    }

    // it only saves time, so a damaged one is the same as none
    private static PackDescription? ReadPrevious(string? path)
    {
        if (path is null || !TrackedFs.FileExists(path)) return null;
        try { return PackDescription.Read(path); }
        catch (PackException) { return null; }
    }

    private static void WriteOptions(PackResolver pack, PackChoice[] choices)
    {
        // a choice an update of the mod took away doesn't matter here, the player can pick again
        foreach (var choice in choices) pack.Apply(choice);
        Console.WriteLine(JsonSerializer.Serialize(new
        {
            pack.Name,
            Files = pack.Xmls.Select(static file => new
            {
                Xml = file.Path,
                file.Valid,
                file.Reason,
                Sections = (file.Xml?.Sections ?? []).Distinct().Select(section => new
                {
                    Name = section,
                    Options = file.Xml!.Options.Where(option => option.Section == section).Select(static option => new
                    {
                        option.Id,
                        option.Name,
                        Selected = option.IsOn ? option.Selected : 0,
                        Choices = option.Choices.Select(static choice => choice.Name)
                    })
                })
            })
        }, JsonOutput.CompactCamelCase));
    }
}
