using Translator.Core.IO;
using Translator.Core.Mods;

internal static class ModAwarenessCommand
{
    /// <summary>
    /// May the workspace's completed base translation be reused for the Code.pul about to build?
    /// Exit 0 = yes, 3 = no, anything else = error (also treat as no). Answering wrong in the permissive
    /// direction bakes vanilla code into a modded product, so every uncertainty exits non-zero.
    /// </summary>
    public static int Run(CommandContext context)
    {
        var metadataPath = context.OptionValues.GetValueOrDefault("--translation-output-metadata")
            ?? Path.Combine(context.Root, "generated", "base_translation_output.json");
        var codePul = context.OptionValues.GetValueOrDefault("--code-pul") ?? context.Profile?.CodePul;
        if (string.IsNullOrWhiteSpace(codePul))
        {
            Console.Error.WriteLine("[translator] check-base-mod-awareness needs --code-pul or a profile that has one.");
            return 1;
        }
        if (context.Profile is null)
        {
            Console.Error.WriteLine("[translator] check-base-mod-awareness needs --profile.");
            return 1;
        }
        if (!TrackedFs.FileExists(codePul))
        {
            Console.Error.WriteLine($"[translator] Code.pul not found: {codePul}");
            return 1;
        }

        var awarenessPath = Path.Combine(
            Path.GetDirectoryName(Path.GetFullPath(metadataPath))!, BaseTranslationModAwareness.FileName);
        var awareness = BaseTranslationModAwarenessFile.TryRead(awarenessPath);
        if (awareness is null)
        {
            Console.WriteLine(
                $"[translator] No usable mod-patch awareness detail beside {metadataPath}; the base must retranslate.");
            return 3;
        }
        if (!awareness.CoversCodePul(context.Profile.Name, codePul, out var reason))
        {
            Console.WriteLine($"[translator] The base translation cannot be reused for this Code.pul: {reason}.");
            return 3;
        }
        Console.WriteLine(
            "[translator] This Code.pul patches exactly the translated functions the base translation was " +
            "built around; the completed base translation stays valid.");
        return 0;
    }
}
