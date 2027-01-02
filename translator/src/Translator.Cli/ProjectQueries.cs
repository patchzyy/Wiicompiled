using System.Text;
using Translator.Cli.Configuration;
using Translator.Core;
using Translator.Core.IO;

/// <summary>The questions about a project that also work without the files of its disc.</summary>
internal static class ProjectQueries
{
    public static int Run(string command, IReadOnlyDictionary<string, string> options, bool helpRequested, string? unrecognizedOption)
    {
        var projectPath = options.GetValueOrDefault("--project");
        if (helpRequested) return CommandHelp.ShowCommandHelp(command);
        if (unrecognizedOption is not null)
        {
            Console.Error.WriteLine($"Unrecognized option '{unrecognizedOption}' for command '{command}'.");
            CommandHelp.WriteUsage(Console.Error, new[] { command });
            return 2;
        }
        if (string.IsNullOrWhiteSpace(projectPath))
        {
            Console.Error.WriteLine($"{command} requires --project <recomp.yml>.");
            return 2;
        }
        try
        {
            var config = TranslationProjectConfig.Parse(projectPath);
            if (command == "project-info")
                Console.WriteLine(config.ProjectInfoJson());
            else if (command == "native-index-hash")
            {
                var sources = Path.GetFullPath(options.GetValueOrDefault("--native-source-dir") ?? config.Runtime.NativeRegistrationRoot);
                if (!TrackedFs.DirectoryExists(sources))
                    throw new DirectoryNotFoundException($"native source directory not found: {sources}");
                Console.WriteLine(RuntimeNativeIndexFile.ComputeContentHash(
                    RuntimeNativeIndexBuilder.Build(sources, config.Identity.GameId)));
            }
            else
            {
                var output = new StringBuilder();
                foreach (var input in config.ListTranslationInputs()) output.Append(input).Append('\n');
                Console.Write(output);
            }
            return 0;
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"{command} failed: {ex.Message}");
            return 1;
        }
    }
}
