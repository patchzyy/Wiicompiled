using Translator.Cli.Configuration;
using Translator.Core.IO;
using Translator.Core.Mods;
using Translator.Core.Mods.Packs;

/// <summary>Runs every step of the translation of a game in order.</summary>
internal sealed class TranslateCommand(CommandContext context, GameInputs game)
{
    // everything a game needs before the native build, with or without a mod
    public int Run()
    {
        if (!context.OptionValues.ContainsKey("--mod") && new[] { "--payload", "--program" }.FirstOrDefault(context.OptionValues.ContainsKey) is { } modOption)
        {
            Console.Error.WriteLine($"{modOption} needs --mod.");
            return 1;
        }
        var baseTranslation = new BaseTranslationCommand(context, game);
        var generated = context.RequireProject().Output.Root;
        var shards = Path.Combine(generated, "build_shards");
        // fastgen and the runtime leave out the same natives as this translation
        FileOutput.WriteTextIfChanged(Path.Combine(generated, "disabled_natives.txt"),
            string.Concat(game.DisabledNatives.Value.Order().Select(static address => $"0x{address:x8}\n")));
        context.OptionValues["--output-metadata"] = Path.Combine(generated, "base_translation_output.json");
        context.OptionValues["--production-source-bundle"] = Path.Combine(generated, "base_translation_sources.bin");
        // the shards of a mod with a module also need the translation of that
        if (game.Mod.Value?.Profile is null) context.OptionValues["--emit-build-shards"] = shards;
        context.EnabledFlags.UnionWith(["--no-function-files", "--prune-stale"]);
        // the shard manifest includes the dsp programs, even on a clean build.
        GameDataCommands.WriteDspPrograms(game.Dol.Value, game.Rels.Value, generated);
        var exitCode = baseTranslation.Run(null);
        if (exitCode != 0) return exitCode;
        if (game.Mod.Value is { Profile: { } own } withModule) exitCode = TranslateModule(withModule.Pack, own, baseTranslation);
        // after the shards, which remove the data of an earlier mod
        else game.Mod.Value?.CreateData(game.Rels.Value, baseTranslation.TranslatedCode).Write(Path.Combine(shards, ModData.FileName));
        return exitCode != 0 ? exitCode : GameDataCommands.GenerateDataInit(context, game, generateDsp: false);
    }

    // the translation of a kamek module and its patches, on top of the base that was made for them
    private int TranslateModule(PackDescription pack, ProjectProfile own, BaseTranslationCommand baseTranslation)
    {
        context.Profile = own;
        // the base is written by now, and the module needs the memory
        baseTranslation.Services.CanonicalIrStore.Clear();
        context.OptionValues["--translation-output-metadata"] = context.OptionValues["--output-metadata"];
        context.OptionValues["--base-manifest"] = context.RequireProject().Output.BaseManifest;
        context.OptionValues["--mod-name"] = pack.Name;
        context.EnabledFlags.Add("--emit-cpp");
        var exitCode = BaseManifestCommand.Run(context, game);
        if (exitCode == 0) exitCode = new TranslateModCommand(context, game).Run();
        if (exitCode == PackException.ExitCode)
            throw new PackException($"{pack.Name} changes the game in a way WiiCompiled can't translate yet.");
        if (exitCode != 0) return exitCode;
        context.OptionValues["--resolved-profile"] = Path.Combine(own.Output, "resolved_dispatch_profile.json");
        context.OptionValues["--retro-cpp-dir"] = Path.Combine(own.Output, "cpp");
        return BuildShardsCommand.Run(context, game);
    }
}
