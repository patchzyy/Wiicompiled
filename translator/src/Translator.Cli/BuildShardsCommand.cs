using Translator.Core;
using Translator.Core.Build;
using Translator.Core.IO;

/// <summary>Packs the translated functions into the source files the native build compiles.</summary>
internal static class BuildShardsCommand
{
    public static int Run(CommandContext context, GameInputs game)
    {
        // the project's map decides where the natives are.
        if (context.Project is null)
        {
            Console.Error.WriteLine("emit-build-shards requires --project <path>.");
            return 1;
        }
        var baseMetadata = context.OptionValues.GetValueOrDefault("--base-metadata") ?? Path.Combine(context.Root, "generated", "base_translation_output.json");
        var baseFunctions = context.OptionValues.GetValueOrDefault("--base-functions-dir") ?? Path.Combine(context.Root, "generated", "functions");
        var output = context.OptionValues.GetValueOrDefault("--out") ?? Path.Combine(context.Root, "generated", "build_shards");
        var resolvedProfile = context.OptionValues.GetValueOrDefault("--resolved-profile");
        var retroCpp = context.OptionValues.GetValueOrDefault("--retro-cpp-dir");

        try
        {
            var (nativeSourcePath, nativeIndex) = ResolveShardNativeIndex(context, game);
            var result = TranslatedBuildShardEmitter.Emit(new TranslatedBuildShardOptions(
                Path.GetFullPath(baseMetadata),
                Path.GetFullPath(baseFunctions),
                Path.GetFullPath(output),
                nativeSourcePath,
                string.IsNullOrWhiteSpace(resolvedProfile) ? null : Path.GetFullPath(resolvedProfile),
                string.IsNullOrWhiteSpace(retroCpp) ? null : Path.GetFullPath(retroCpp),
                BaseShardCount: context.BaseShardCount,
                NativeIndex: nativeIndex,
                MaxDegreeOfParallelism: CommandLineOptions.EffectiveThreadCount(context.OptionValues.GetValueOrDefault("--threads"))));
            ReportBuildShards(result);
            return 0;
        }
        catch (Exception ex) when (ex is IOException or InvalidDataException or ArgumentException)
        {
            Console.Error.WriteLine($"emit-build-shards failed: {ex.Message}");
            return 1;
        }
    }

    // The native registrations the build graph is emitted against: --native-source-dir (default
    // <workspace>/runtime/src) and the index beside it, or --native-index. Shared by emit-build-shards
    // and translate-recursive --emit-build-shards so both resolve exactly the same index; when that is
    // the project's own registration root and index, the instance translation already loaded is reused.
    public static (string NativeSourcePath, RuntimeNativeIndex Index) ResolveShardNativeIndex(
        CommandContext context, GameInputs game)
    {
        var nativeSources = context.OptionValues.GetValueOrDefault("--native-source-dir") ?? Path.Combine(context.Root, "runtime", "src");
        var nativeIndexOption = context.OptionValues.GetValueOrDefault("--native-index");
        var nativeSourcePath = Path.GetFullPath(nativeSources);
        var nativeIndexPath = string.IsNullOrWhiteSpace(nativeIndexOption)
            ? Path.Combine(
                Path.GetDirectoryName(Path.TrimEndingDirectorySeparator(nativeSourcePath))!,
                RuntimeNativeIndexFile.DefaultFileName)
            : Path.GetFullPath(nativeIndexOption);
        if (!TrackedFs.DirectoryExists(nativeSourcePath) && !TrackedFs.FileExists(nativeIndexPath))
            throw new DirectoryNotFoundException(nativeSourcePath);
        if (game.NativeIndex.IsValueCreated &&
            PathsEqual(nativeSourcePath, context.RequireProject().Runtime.NativeRegistrationRoot) &&
            PathsEqual(nativeIndexPath, context.RequireProject().Runtime.NativeIndex))
        {
            return (nativeSourcePath, game.NativeIndex.Value);
        }
        return (nativeSourcePath, game.ResolveNativeIndex(nativeSourcePath, nativeIndexPath));

        static bool PathsEqual(string left, string right) => string.Equals(
            Path.TrimEndingDirectorySeparator(Path.GetFullPath(left)),
            Path.TrimEndingDirectorySeparator(Path.GetFullPath(right)),
            OperatingSystem.IsWindows() ? StringComparison.OrdinalIgnoreCase : StringComparison.Ordinal);
    }

    public static void ReportBuildShards(TranslatedBuildShardResult result)
    {
        Console.WriteLine("[translator] emitted stable translated build graph");
        Console.WriteLine($"  base functions: {result.BaseFunctionCount:N0}");
        Console.WriteLine($"  shared base functions: {result.SharedBaseFunctionCount:N0}");
        Console.WriteLine($"  profile-sensitive targets/callers: {result.ProfileSensitiveTargetCount:N0}/{result.ProfileSensitiveCallerCount:N0}");
        Console.WriteLine($"  mod functions: {result.ModFunctionCount:N0}");
        Console.WriteLine($"  base/mod shards: {result.BaseShardCount:N0}/{result.ModShardCount:N0}");
        if (result.BaseCommonShardMapPath is { } shardMapPath)
        {
            Console.WriteLine(result.BaseCommonBoundariesReused
                ? $"  base_common boundaries: reused frozen table {shardMapPath}"
                : $"  base_common boundaries: packed and recorded {shardMapPath}");
        }
        if (result.BaseCommonBalance is { } balance)
        {
            // Frozen membership drifts as new functions are translated into
            // existing ranges. Surfacing the spread is what makes that visible
            // before it starts costing build throughput.
            Console.WriteLine(
                $"  base_common weight spread: {balance.ShardCount:N0} shards, " +
                $"min {balance.MinCompileCostWeight:N0}, mean {balance.MeanCompileCostWeight:N0}, " +
                $"max {balance.MaxCompileCostWeight:N0} (max/min {balance.SpreadRatio:F2}x)");
        }
        Console.WriteLine($"  manifest: {result.ManifestPath}");
    }
}
