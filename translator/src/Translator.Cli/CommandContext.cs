using Translator.Cli.Configuration;
using Translator.Core.Loading;

/// <summary>What a command was started with: its options and the project they name.</summary>
internal sealed class CommandContext
{
    public required string Command { get; init; }

    // translate fills in the options of the commands it runs
    public required Dictionary<string, string> OptionValues { get; init; }
    public required HashSet<string> EnabledFlags { get; init; }

    public required TranslationProjectConfig? Project { get; init; }

    /// <summary>The profile of --profile, or that of the mod once translate gets to its module.</summary>
    public required ProjectProfile? Profile { get; set; }

    public required FunctionMap? FunctionMap { get; init; }
    public required string Root { get; init; }
    public required int BaseShardCount { get; init; }

    public TranslationProjectConfig RequireProject() => Project ?? throw new InvalidOperationException(
        "This command requires --project <path>. See projects/mkwii/recomp.yml for an example.");
}
