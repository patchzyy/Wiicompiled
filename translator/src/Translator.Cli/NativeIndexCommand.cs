using Translator.Core;
using Translator.Core.IO;

/// <summary>Writes the index of the guest functions the runtime replaces.</summary>
internal static class NativeIndexCommand
{
    public static int Run(CommandContext context)
    {
        var output = context.OptionValues.GetValueOrDefault("--out");
        if (string.IsNullOrWhiteSpace(output))
        {
            Console.Error.WriteLine("[translator] emit-native-index needs --out.");
            return 1;
        }
        var nativeSourcePath = Path.GetFullPath(
            context.OptionValues.GetValueOrDefault("--native-source-dir") ?? context.RequireProject().Runtime.NativeRegistrationRoot);
        if (!TrackedFs.DirectoryExists(nativeSourcePath))
        {
            Console.Error.WriteLine($"[translator] native source directory not found: {nativeSourcePath}");
            return 1;
        }

        // Digest first: sources edited mid-scan leave a stale digest, which only forces a rescan.
        var gameId = context.RequireProject().Identity.GameId;
        var digest = RuntimeNativeIndexFile.ComputeSourceDigest(nativeSourcePath, gameId);
        var index = RuntimeNativeIndexBuilder.Build(nativeSourcePath, gameId);
        var outputPath = Path.GetFullPath(output);
        var changed = RuntimeNativeIndexFile.Write(outputPath, index, digest);
        Console.WriteLine($"[translator] native index {(changed ? "written" : "unchanged")}: {outputPath}");
        Console.WriteLine($"  registrations/void-stub ABIs/effects: {index.Registrations.Length:N0}/{index.VoidStubAbis.Length:N0}/{index.Effects.Length:N0}");
        Console.WriteLine($"  source digest: {digest}");
        return 0;
    }
}
