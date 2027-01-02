using Translator.Core.CodeGen;
using Translator.Core.IO;
using Translator.Core.Loading;
using Translator.Core.Parsing.Dol;
using Translator.Core.Parsing.Rel;

/// <summary>Writes what the native build needs of a game next to its code: the data file and the DSP programs.</summary>
internal static class GameDataCommands
{
    public static int GenerateDsp(CommandContext context)
    {
        var dol = context.OptionValues.GetValueOrDefault("--dol");
        var outputDir = context.OptionValues.GetValueOrDefault("--outdir");
        if (string.IsNullOrWhiteSpace(dol) || string.IsNullOrWhiteSpace(outputDir))
        {
            Console.Error.WriteLine(CommandHelp.CommandUsage("generate-dsp"));
            return 2;
        }

        try
        {
            WriteDspPrograms(DolFile.Load(dol), [], outputDir);
            return 0;
        }
        catch (Exception ex) when (ex is IOException or InvalidDataException or UnauthorizedAccessException)
        {
            Console.Error.WriteLine($"generate-dsp failed: {ex.Message}");
            return 1;
        }
    }

    public static void WriteDspPrograms(DolFile dol, IReadOnlyList<RelImage> modules, string outputDir)
    {
        var path = Path.Combine(outputDir, "dsp_programs.cpp");
        var count = DspProgramGenerator.Generate(dol, modules, path);
        Console.WriteLine($"[translator] DSP programs: {count} -> {path}");
    }

    public static int GenerateDataInit(CommandContext context, GameInputs game, bool generateDsp = true)
    {
        var loadedProject = context.RequireProject();
        var output = loadedProject.Output.DataInitializer;
        var dol = game.Dol.Value;
        var symbols = game.WriteRuntimeConfig(dol);

        var outputDir = Path.GetDirectoryName(output)!;
        TrackedFs.CreateDirectory(outputDir);
        GameDataFile.Write(output, new GameDataInputs(
            loadedProject.Identity.GameId,
            BootRegisters.Read(dol),
            game.Mod.Value?.Patched.WithStartup() ?? dol,
            game.Rels.Value,
            symbols,
            context.FunctionMap,
            ReadDisabledNatives(Path.Combine(outputDir, "disabled_natives.txt"))));
        if (generateDsp) WriteDspPrograms(dol, game.Rels.Value, outputDir);

        // Calculate total size
        var dolDataSize = dol.Sections.Where(s => s.HasData).Sum(s => s.Size);
        var relDataSize = game.Rels.Value.Sum(rel => rel.Data.Length);
        var totalSize = dolDataSize + relDataSize;

        Console.WriteLine($"[translator] Generated game data: {output}");
        Console.WriteLine($"[translator] DOL sections: {dolDataSize:N0} bytes");
        Console.WriteLine($"[translator] REL data: {relDataSize:N0} bytes");
        Console.WriteLine($"[translator] Total embedded: {totalSize:N0} bytes ({totalSize / 1024.0 / 1024.0:F2} MB)");

        return 0;
    }

    // the natives a resolved pack took out of play, one address per line.
    private static IReadOnlyCollection<uint> ReadDisabledNatives(string path) => !TrackedFs.FileExists(path)
        ? []
        : TrackedFs.ReadLines(path).Where(static line => line.Length != 0).Select(CommandLineOptions.ParseAddress).ToArray();
}
