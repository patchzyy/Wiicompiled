using System.Globalization;
using Translator.Cli.Configuration;
using Translator.Core;
using Translator.Core.Analysis;
using Translator.Core.Build;
using Translator.Core.IO;
using Translator.Core.Loading;
using Translator.Core.Mods.Packs;

// All formats here (YAML, JSON, hex, hashes) are culture-invariant. Under Turkish locale, YamlDotNet's
// UnderscoredNamingConvention lowercased "Id" to dotless "ıd", breaking the "id" key match. Pin globally.
CultureInfo.CurrentCulture = CultureInfo.InvariantCulture;
CultureInfo.DefaultThreadCurrentCulture = CultureInfo.InvariantCulture;
CultureInfo.DefaultThreadCurrentUICulture = CultureInfo.InvariantCulture;
// the launchers read utf8, which isn't what a pipe gets on windows
if (Console.IsOutputRedirected) Console.SetOut(TrackedFs.RedirectedWriter(Console.OpenStandardOutput()));
if (Console.IsErrorRedirected) Console.SetError(TrackedFs.RedirectedWriter(Console.OpenStandardError()));

var command = args.Length > 0 ? args[0] : "info";
var (optionValues, enabledFlags, firstCommandArgument, helpRequested, unrecognizedOption) =
    CommandLineOptions.Parse(command, args);
if (command is "new-game" or "make-signatures") return helpRequested ? CommandHelp.ShowCommandHelp(command) : NewGameCommand.Run(args, CommandHelp.CommandUsage(command));
if (command is "mod-options" or "resolve-mod")
{
    if (helpRequested) return CommandHelp.ShowCommandHelp(command);
    if (unrecognizedOption is null) return ModCommands.Run(command, optionValues, CommandHelp.CommandUsage(command));
    Console.Error.WriteLine($"Unrecognized option '{unrecognizedOption}' for command '{command}'.");
    return 1;
}
// these queries also run in workspaces without disc inputs
if (command is "list-translation-inputs" or "project-info" or "native-index-hash")
    return ProjectQueries.Run(command, optionValues, helpRequested, unrecognizedOption);
// Opt-in skip gate. Started before the project is loaded, so the project file, function map
// and pinned inputs are read under the recorder like everything else the step touches.
StepProvenanceSession? provenanceSession = null;
if (!helpRequested && unrecognizedOption is null)
{
    var provenanceFile = optionValues.GetValueOrDefault("--provenance-file");
    var accessLog = StepProvenance.AccessLogPathFromEnvironment();
    if (provenanceFile is not null && string.IsNullOrWhiteSpace(provenanceFile))
    {
        Console.Error.WriteLine("--provenance-file requires a path.");
        return 2;
    }
    if (provenanceFile is not null || accessLog is not null)
    {
        provenanceSession = StepProvenanceSession.Start(
            provenanceFile,
            accessLog,
            StepInvocation.ForCurrentProcess(command, args, CommandLineOptions.EffectiveThreadCount(optionValues.GetValueOrDefault("--threads"))),
            Console.Error);
        if (provenanceSession is { IsCurrent: true })
        {
            Console.WriteLine($"MKWCBUILD: {command} is current; skipping");
            return 0;
        }
    }
}
var projectOption = optionValues.GetValueOrDefault("--project");
var profileOption = optionValues.GetValueOrDefault("--profile");
TranslationProjectConfig? project;
ProjectProfile? profile;
try
{
    // a setup is packaged without disc inputs
    project = string.IsNullOrWhiteSpace(projectOption) ? null
        : command == "emit-native-index" ? TranslationProjectConfig.Parse(projectOption)
        : TranslationProjectConfig.Load(projectOption);
    // the code of a mod needs the checks that come with it
    if (command != "emit-native-index" && !optionValues.ContainsKey("--mod")) project?.RequireOwnCode();
    profile = project?.GetProfile(profileOption);
}
catch (Exception ex) when (ex is InvalidDataException or PackException)
{
    Console.Error.WriteLine(ex.Message);
    var exitCode = ex is PackException ? PackException.ExitCode : 1;
    provenanceSession?.Finish(exitCode);
    return exitCode;
}
// The function map is the project's function-start oracle. Loading it here
// also publishes the CodeWarrior save/restore thunk ranges, which three static
// passes (guest ABI contracts, inline-thunk emission, inferred ABI) look up by
// symbol name instead of carrying the same four literal addresses each.
var functionMap = project?.FunctionMapPath is { } functionMapPath
    ? FunctionMap.Load(functionMapPath)
    : null;
if (functionMap is not null)
{
    GuestSaveRestoreThunks.Current = GuestSaveRestoreThunks.FromFunctionMap(functionMap);
}
var root = project?.WorkspaceRoot ?? TrackedFs.GetCurrentDirectory();
if (helpRequested)
    return CommandHelp.ShowCommandHelp(command);
if (unrecognizedOption is not null)
{
    Console.Error.WriteLine($"Unrecognized option '{unrecognizedOption}' for command '{command}'.");
    CommandHelp.WriteUsage(Console.Error, new[] { command });
    return 2;
}
// smaller files mean less to compile again after a translator update. 576 builds and runs as fast as 72.
var baseShardCount = command == "translate" ? 576 : TranslatedBuildShardOptions.DefaultBaseShardCount;
if (optionValues.GetValueOrDefault("--shards") is { } shardsOption &&
    (!int.TryParse(shardsOption, out baseShardCount) || baseShardCount < 1))
{
    Console.Error.WriteLine("--shards requires a positive number.");
    return 2;
}
var context = new CommandContext
{
    Command = command,
    OptionValues = optionValues,
    EnabledFlags = enabledFlags,
    Project = project,
    Profile = profile,
    FunctionMap = functionMap,
    Root = root,
    BaseShardCount = baseShardCount
};
var game = new GameInputs(context);

// Anything but a normal zero return (a failure code or an exception) leaves no provenance record.
var commandExitCode = 1;
try
{
    commandExitCode = command switch
    {
        "help" or "--help" or "-h" or "-?" => CommandHelp.ShowGlobalHelp(),
        "info" or "--info" or "--version" => InfoCommand.Run(context, game),
        "generate-data-init" => GameDataCommands.GenerateDataInit(context, game),
        "generate-dsp" => GameDataCommands.GenerateDsp(context),
        "translate" => new TranslateCommand(context, game).Run(),
        "translate-recursive" => new BaseTranslationCommand(context, game).Run(firstCommandArgument),
        "translate-mod" => new TranslateModCommand(context, game).Run(),
        "emit-build-shards" => BuildShardsCommand.Run(context, game),
        "emit-native-index" => NativeIndexCommand.Run(context),
        "emit-base-manifest" => BaseManifestCommand.Run(context, game),
        "check-base-mod-awareness" => ModAwarenessCommand.Run(context),
        "validate-retro-wfc-payload" => RetroWfcPayloadCommand.Run(context),
        _ => CommandHelp.ShowHelp(command)
    };
    return commandExitCode;
}
catch (Exception ex) when (command is "translate" or "translate-recursive" && MemoryFailure.IsCauseOf(ex))
{
    Console.Error.WriteLine("Not enough memory for base translation.");
    return commandExitCode = 14;
}
catch (PackException ex)
{
    Console.Error.WriteLine(ex.Message);
    return commandExitCode = PackException.ExitCode;
}
catch (Exception ex) when (command is "translate")
{
    // the builder shows the last line to the player
    Console.Error.WriteLine(ex);
    Console.Error.WriteLine($"translate failed: {ex.Message.ReplaceLineEndings(" ")}");
    return commandExitCode;
}
finally
{
    provenanceSession?.Finish(commandExitCode);
}
