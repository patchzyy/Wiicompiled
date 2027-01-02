using System.Text;
using Translator.Core.Mods.Packs;

/// <summary>
/// One option carried by one command. <paramref name="Value"/> is the metavariable
/// printed after the option name, or null for a flag; <paramref name="Required"/>
/// only controls whether usage brackets it.
/// </summary>
internal readonly record struct CommandOption(string Name, string? Value = null, bool Required = false);

/// <summary>What each command accepts, and the usage text made from it.</summary>
internal static class CommandHelp
{
    public static int ShowHelp(string invalidCommand)
    {
        Console.Error.WriteLine($"Unrecognized command '{invalidCommand}'.");
        WriteUsage(Console.Error, KnownCommands());
        return 1;
    }

    public static int ShowGlobalHelp()
    {
        WriteUsage(Console.Out, KnownCommands());
        return 0;
    }

    public static int ShowCommandHelp(string command)
    {
        WriteUsage(Console.Out, new[] { command });
        return 0;
    }

    public static void WriteUsage(TextWriter writer, IReadOnlyList<string> commands)
    {
        writer.WriteLine("Usage:");
        foreach (var name in commands)
        {
            writer.WriteLine(CommandUsage(name));
        }
        writer.WriteLine("Every command also accepts [--project path] [--profile name] [--prefer-cached-inputs] [--help].");
    }

    private static string[] KnownCommands() => new[]
    {
        "info",
        "new-game",
        "mod-options",
        "resolve-mod",
        "translate",
        "generate-data-init",
        "generate-dsp",
        "translate-recursive",
        "translate-mod",
        "emit-base-manifest",
        "emit-build-shards",
        "emit-native-index",
        "check-base-mod-awareness",
        "validate-retro-wfc-payload",
        "make-signatures",
        "project-info",
        "list-translation-inputs",
        "native-index-hash"
    };

    /// <summary>
    /// Single source of truth for what each command accepts; usage text and the argument validator
    /// both derive from this so a flag can't exist in one but not the other, as happened with the
    /// hand-written usage strings this replaced.
    /// </summary>
    public static (string? Positional, CommandOption[] Options)? CommandSpec(string command) => command switch
    {
        "info" or "--info" or "--version" =>
            (null, Array.Empty<CommandOption>()),
        "generate-data-init" => (null, new CommandOption[]
        {
            new("--provenance-file", "path")
        }),
        "generate-dsp" => (null, new CommandOption[]
        {
            new("--dol", "path", Required: true),
            new("--outdir", "path", Required: true)
        }),
        "translate" => (null, new CommandOption[]
        {
            new("--guard-code"),
            new("--threads", "N"),
            new("--shards", "N"),
            new("--bounded-ir"),
            new("--mod", "pack.json"),
            new("--payload", "payload.bin"),
            new("--program", "name")
        }),
        "mod-options" => (null, new CommandOption[]
        {
            new("--disc", "extracted disc folder", Required: true),
            new("--pack", "mod folder", Required: true),
            new("--options", "choices.json")
        }),
        "resolve-mod" => (null, new CommandOption[]
        {
            new("--disc", "extracted disc folder", Required: true),
            new("--pack", "mod folder", Required: true),
            new("--out", "pack.json", Required: true),
            new("--options", "choices.json"),
            new("--name", "text"),
            new("--product", PackDescription.RetroRewind),
            new("--previous", "pack.json")
        }),
        "translate-recursive" => ("[<start_addr>]", new CommandOption[]
        {
            new("--guard-code"),
            new("--outdir", "path"),
            new("--output-metadata", "path"),
            new("--production-source-bundle", "path"),
            new("--threads", "N"),
            new("--no-function-files"),
            new("--hardware-report-only"),
            new("--bounded-ir"),
            new("--prune-stale"),
            new("--emit-build-shards", "generated/build_shards"),
            new("--native-source-dir", "path"),
            new("--native-index", "path")
        }),
        "translate-mod" => (null, new CommandOption[]
        {
            new("--code-pul", "path/to/Code.pul", Required: true),
            new("--base-manifest", "path", Required: true),
            new("--out", "path", Required: true),
            new("--mod-root", "path"),
            new("--mod-name", "name"),
            new("--base-translation-output-metadata", "path"),
            new("--region", "P"),
            new("--module-guest-base", "address"),
            new("--module-link-base", "address"),
            new("--threads", "N"),
            new("--retro-wfc-payload", "path-or-url"),
            new("--skip-retro-wfc"),
            new("--emit-cpp"),
            new("--provenance-file", "path")
        }),
        "check-base-mod-awareness" => (null, new CommandOption[]
        {
            new("--translation-output-metadata", "path"),
            new("--code-pul", "path")
        }),
        "validate-retro-wfc-payload" => (null, new CommandOption[]
        {
            new("--directory", "directory", Required: true),
            new("--game-id", "id", Required: true)
        }),
        "emit-base-manifest" => (null, new CommandOption[]
        {
            new("--out", "path"),
            new("--functions-dir", "generated/functions"),
            new("--translation-output-metadata", "path"),
            new("--region", "P")
        }),
        "emit-build-shards" => (null, new CommandOption[]
        {
            new("--base-metadata", "path"),
            new("--base-functions-dir", "path"),
            new("--native-source-dir", "path"),
            new("--native-index", "path"),
            new("--resolved-profile", "path"),
            new("--retro-cpp-dir", "path"),
            new("--out", "generated/build_shards"),
            new("--provenance-file", "path")
        }),
        "new-game" => ("<extracted disc folder>", new CommandOption[] { new("--name", "<folder name>"), new("--refresh"), new("--mod", "pack.json") }),
        "make-signatures" or "list-translation-inputs" or "project-info" => (null, new CommandOption[]
        {
            new("--project", "path/to/recomp.yml", Required: true)
        }),
        "native-index-hash" => (null, new CommandOption[]
        {
            new("--project", "path/to/recomp.yml", Required: true),
            new("--native-source-dir", "path")
        }),
        "emit-native-index" => (null, new CommandOption[]
        {
            new("--native-source-dir", "path"),
            new("--out", "path", Required: true)
        }),
        _ => null
    };

    public static string CommandUsage(string command)
    {
        if (CommandSpec(command) is not { } spec)
        {
            return $"  translator {command}";
        }

        var text = new StringBuilder("  translator ").Append(command);
        if (spec.Positional is { } positional)
        {
            text.Append(' ').Append(positional);
        }
        foreach (var option in spec.Options)
        {
            var body = option.Value is null ? option.Name : $"{option.Name} {option.Value}";
            text.Append(' ').Append(option.Required ? body : $"[{body}]");
        }
        return text.ToString();
    }
}
