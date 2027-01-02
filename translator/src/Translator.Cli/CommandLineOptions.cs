using System.Globalization;
using Translator.Core;

/// <summary>The command line of one command, checked against what <see cref="CommandHelp"/> says it accepts.</summary>
internal sealed record CommandLineOptions(
    Dictionary<string, string> Values,
    HashSet<string> Flags,
    string? FirstCommandArgument,
    bool HelpRequested,
    string? UnrecognizedOption)
{
    public static CommandLineOptions Parse(string command, string[] args)
    {
        var spec = CommandHelp.CommandSpec(command);
        var valueNames = new HashSet<string>(StringComparer.Ordinal) { "--project", "--profile" };
        var flagNames = new HashSet<string>(StringComparer.Ordinal) { "--prefer-cached-inputs" };
        foreach (var option in spec?.Options ?? Array.Empty<CommandOption>())
        {
            (option.Value is null ? flagNames : valueNames).Add(option.Name);
        }

        var values = new Dictionary<string, string>(StringComparer.Ordinal);
        var flags = new HashSet<string>(StringComparer.Ordinal);
        string? firstCommandArgument = null;
        string? unrecognizedOption = null;
        var helpRequested = false;

        for (var index = 1; index < args.Length; index++)
        {
            var token = args[index];
            // The first --project and --profile pairs can precede the command's positional argument.
            var firstGlobalValue = (token is "--project" or "--profile") && !values.ContainsKey(token);
            if (valueNames.Contains(token))
            {
                if (index + 1 == args.Length)
                {
                    if (firstGlobalValue) throw new ArgumentException($"{token} requires a value.");
                    continue;
                }

                var value = args[++index];
                values.TryAdd(token, value);
                // Help historically takes precedence over command arguments, including value operands.
                helpRequested |= !firstGlobalValue && IsHelpOption(value);
                continue;
            }
            if (flagNames.Contains(token))
            {
                flags.Add(token);
                continue;
            }
            if (IsHelpOption(token))
                helpRequested = true;
            else if (token.StartsWith('-'))
                unrecognizedOption ??= token;
            else
                firstCommandArgument ??= token;
        }

        return new CommandLineOptions(values, flags, firstCommandArgument, spec is not null && helpRequested,
            spec is not null ? unrecognizedOption : null);

        static bool IsHelpOption(string token) => token is "--help" or "-h" or "-?";
    }

    public static int? EffectiveThreadCount(string? threadsText)
    {
        if (threadsText is null) return Math.Max(1, Environment.ProcessorCount);
        try
        {
            return Math.Max(1, ParseInt(threadsText));
        }
        catch (Exception ex) when (ex is FormatException or OverflowException or ArgumentException)
        {
            return null;
        }
    }

    public static uint ParseAddress(string text) => GuestTargetParser.ParseHexAddress(text);

    public static int ParseInt(string text) =>
        text.StartsWith("0x", StringComparison.OrdinalIgnoreCase)
            ? int.Parse(text[2..], NumberStyles.HexNumber, CultureInfo.InvariantCulture)
            : int.Parse(text, CultureInfo.InvariantCulture);
}
