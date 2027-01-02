using Translator.Core.Loading;
using Translator.Core.Mods;

/// <summary>Writes the manifest of the translated game that the translation of a mod builds on.</summary>
internal static class BaseManifestCommand
{
    public static int Run(CommandContext context, GameInputs game)
    {
        var loadedProject = context.RequireProject();
        var outDir = context.OptionValues.GetValueOrDefault("--out") ?? Path.GetDirectoryName(loadedProject.Output.BaseManifest)!;
        var functionsDir = context.OptionValues.GetValueOrDefault("--functions-dir") ?? loadedProject.Output.Functions;
        var outputMetadataPath = context.OptionValues.GetValueOrDefault("--translation-output-metadata");
        var outputMetadata = outputMetadataPath is null
            ? null
            : BaseTranslationOutputMetadataFile.Read(outputMetadataPath);
        outputMetadata?.RequireReleaseEligible(outputMetadataPath!);
        var region = context.OptionValues.GetValueOrDefault("--region") ?? loadedProject.Identity.Region;

        if (loadedProject.Inputs.Rels is not [{ LoadAddress: not null, Path: var relPath }] || game.Rels.Value is not [var rel])
            throw new InvalidOperationException("Base mod manifest generation requires one REL with a fixed address.");
        var baseImage = new ProgramImageBuilder().Build(game.Dol.Value, game.Rels.Value, loadedProject.Memory.Base, loadedProject.Memory.Size);
        var result = BaseManifestBuilder.BuildAndWrite(
            game.Dol.Value,
            rel.Module,
            rel,
            baseImage,
            functionsDir,
            outDir,
            "recomp-base-manifest",
            loadedProject.Identity.GameId,
            region,
            loadedProject.Identity.BaseManifestStem,
            loadedProject.Memory.Base,
            // not the code a mod puts below the program
            (game.Mod.Value?.Program ?? game.Dol.Value).MemoryRange.Start,
            Path.GetFileName(loadedProject.Inputs.Dol.Path),
            Path.GetFileName(relPath),
            outputMetadata);

        Console.WriteLine($"[translator] Wrote base manifest: {result.ManifestPath}");
        Console.WriteLine($"[translator] Wrote function ranges: {result.FunctionRangesPath}");
        Console.WriteLine($"[translator] Sections: {result.Manifest.Sections.Count}");
        Console.WriteLine($"[translator] Function ranges: {result.Manifest.Functions.Count}");
        return 0;
    }
}
