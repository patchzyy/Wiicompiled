using System.Diagnostics;
using System.Text.RegularExpressions;
using Translator.Core;
using Translator.Core.Analysis;
using Translator.Core.Build;
using Translator.Core.IO;
using Translator.Core.Mods;

/// <summary>Where the base translation starts, what it writes and how many threads it can use.</summary>
internal sealed record BaseTranslationSettings(
    uint StartAddress,
    string OutDir,
    string? OutputMetadataPath,
    string? ProductionSourceBundlePath,
    bool EmitFunctionFiles,
    bool BoundedIr,
    bool PruneStale,
    int MaxThreads)
{
    public ParallelOptions ParallelOptions { get; } = new() { MaxDegreeOfParallelism = MaxThreads };
}

/// <summary>Translates the game itself, without the module of a mod.</summary>
internal sealed class BaseTranslationCommand
{
    private readonly CommandContext _context;
    private readonly GameInputs _game;
    private readonly FunctionStartProbe _probe;

    public BaseTranslationServices Services { get; }

    // the instructions of each function of the last base translation, as pairs of start and end
    public IReadOnlyDictionary<uint, uint[]> TranslatedCode { get; private set; } = new Dictionary<uint, uint[]>();

    public BaseTranslationCommand(CommandContext context, GameInputs game)
    {
        _context = context;
        _game = game;
        _probe = new FunctionStartProbe(game);
        Services = new BaseTranslationServices(context, game);
    }

    public int Run(string? firstCommandArgument)
    {
        var startAddr = firstCommandArgument is null ? _game.Dol.Value.EntryPoint : CommandLineOptions.ParseAddress(firstCommandArgument);
        var outDir = _context.OptionValues.GetValueOrDefault("--outdir") ?? _context.RequireProject().Output.Functions;
        var outputMetadataPath = _context.OptionValues.GetValueOrDefault("--output-metadata");
        var productionSourceBundlePath = _context.OptionValues.GetValueOrDefault("--production-source-bundle");
        var emitFunctionFiles = !_context.EnabledFlags.Contains("--no-function-files");
        var boundedIr = _context.EnabledFlags.Contains("--bounded-ir");
        if (!emitFunctionFiles && string.IsNullOrWhiteSpace(productionSourceBundlePath))
            throw new ArgumentException("--no-function-files requires --production-source-bundle.");
        // Runs emit-build-shards in this process once the metadata and bundle are written. Only the base graph: a mod's shards need translate-mod's
        // output, which can only exist after this step, so those builds keep the separate command.
        var buildShardsOutput = _context.OptionValues.GetValueOrDefault("--emit-build-shards");
        if (buildShardsOutput is not null)
        {
            if (string.IsNullOrWhiteSpace(buildShardsOutput))
                throw new ArgumentException("--emit-build-shards requires a path.");
            if (string.IsNullOrWhiteSpace(outputMetadataPath))
                throw new ArgumentException("--emit-build-shards requires --output-metadata.");
        }
        BaseTranslationOutputMetadata? previousOutputMetadata = null;
        var pruneStale = _context.EnabledFlags.Contains("--prune-stale");
        if (pruneStale &&
            outputMetadataPath is not null &&
            TrackedFs.FileExists(outputMetadataPath))
        {
            try
            {
                previousOutputMetadata = BaseTranslationOutputMetadataFile.Read(outputMetadataPath);
            }
            catch (Exception ex)
            {
                Console.Error.WriteLine(
                    $"[translator] Warning: existing output metadata could not be read; stale pruning will use one-time tree migration: {ex.Message}");
            }
        }
        var threadsOption = _context.OptionValues.GetValueOrDefault("--threads");
        var maxThreads = threadsOption != null ? Math.Max(1, CommandLineOptions.ParseInt(threadsOption)) : Math.Max(1, Environment.ProcessorCount);
        Console.WriteLine($"[translator] Using up to {maxThreads} worker thread(s).");

        // Log start time
        var startTime = DateTime.Now;
        Console.WriteLine($"[translator] Starting translation at {startTime:HH:mm:ss}");

        try
        {
            TrackedFs.CreateDirectory(outDir);

            // the map, the modules' entry points and code pointers in data give most function starts before
            // the first decode; the walk finds the rest.
            var knownStarts = FunctionSeeds.Collect(
                    _game.Image.Value, startAddr, _context.FunctionMap, _game.BuildExecutableRanges(), _probe.CollectDataSectionFunctionPointerTargets())
                .Concat(_game.Rels.Value.SelectMany(static rel => rel.EntryPoints)).Distinct().ToArray();
            var knownBaseFunctionEntryPoints = BuildKnownBaseFunctionEntryPoints(
                outDir,
                knownStarts,
                includeGeneratedHistory: false);
            Console.WriteLine($"[translator] Loaded {knownBaseFunctionEntryPoints.Count:N0} known base function start(s) for tail-call boundary detection.");
            if (_context.FunctionMap is not null)
            {
                Console.WriteLine(
                    $"[translator] Function map: {_context.FunctionMap.Addresses.Count:N0} entry point(s), " +
                    $"{_context.FunctionMap.NamedCount:N0} named ({_context.FunctionMap.SourcePath}).");
            }

            var nativeGuestEffects = Services.NativeGuestEffects.Value;
            Console.WriteLine($"[translator] Native guest-effect contracts: {nativeGuestEffects.Contracts.Count:N0} total, " +
                              $"{nativeGuestEffects.PreciseContracts.Count:N0} precise, " +
                              $"{nativeGuestEffects.ConservativeContracts.Count:N0} full-context.");
            Console.WriteLine(
                $"[translator] Leaf inlining: {Services.LeafInliningBlockedTargets.Value.Count:N0} address(es) are not " +
                "inlinable (native, excluded from translation, or mod-patched).");

            var settings = new BaseTranslationSettings(startAddr, outDir, outputMetadataPath, productionSourceBundlePath,
                emitFunctionFiles, boundedIr, pruneStale, maxThreads);
            var discovery = new BaseFunctionDiscovery(Services, _probe, settings, knownStarts, knownBaseFunctionEntryPoints);
            discovery.Run();

            var emitter = new BaseCodeEmitter(Services, settings);
            if (discovery.BaseSummaries.Count > 0 &&
                TranslateProgram(settings, discovery, emitter, startTime) is { } stopped)
                return stopped;

            TranslatedCode = discovery.TranslatedFlowCoverage;
            Console.WriteLine($"Recursively translated {discovery.Count} functions.");
            var unsupportedInstructionCount = discovery.Totals.Sum(item => item.UnsupportedInstructionCount);
            if (unsupportedInstructionCount > 0)
            {
                Console.WriteLine(
                    $"[translator] {unsupportedInstructionCount:N0} unsupported instruction(s) aren't Wii instructions and became traps that stop the game when reached.");
            }
            if (pruneStale && emitter.EmittedPaths is not null)
            {
                var removed = PruneStaleGeneratedFiles(outDir, emitter.EmittedPaths, previousOutputMetadata);
                Console.WriteLine($"[translator] Pruned {removed} stale generated file(s).");
            }
            if (emitter.CompletedOutputMetadata is not null)
            {
                var updated = BaseTranslationOutputMetadataFile.WriteIfChangedAtomic(
                    outputMetadataPath!,
                    emitter.CompletedOutputMetadata);
                Console.WriteLine(updated
                    ? $"[translator] Updated base translation metadata: {outputMetadataPath}"
                    : $"[translator] Base translation metadata unchanged: {outputMetadataPath}");
            }
            if (emitter.CompletedModAwareness is not null)
            {
                var awarenessPath = Path.Combine(
                    Path.GetDirectoryName(Path.GetFullPath(outputMetadataPath!))!,
                    BaseTranslationModAwareness.FileName);
                BaseTranslationModAwarenessFile.WriteIfChangedAtomic(awarenessPath, emitter.CompletedModAwareness);
                Console.WriteLine($"[translator] Recorded mod-patch awareness detail: {awarenessPath}");
            }
            Console.WriteLine($"[translator] File writes: {emitter.FilesUpdated} updated, {emitter.FilesUnchanged} unchanged.");
            if (buildShardsOutput is not null)
            {
                // After the metadata and bundle are on disk, so every file a standalone
                // emit-build-shards would read already holds what is handed over here.
                if (emitter.CompletedOutputMetadata is null)
                    throw new InvalidOperationException("--emit-build-shards needs at least one translated function.");
                var shardStart = Stopwatch.StartNew();
                try
                {
                    var (nativeSourcePath, nativeIndex) = BuildShardsCommand.ResolveShardNativeIndex(_context, _game);
                    using var sources = emitter.BundledSources is null
                        ? null
                        : new TranslationSourceReader(productionSourceBundlePath!, emitter.BundledSources);
                    var shardResult = TranslatedBuildShardEmitter.Emit(
                        new TranslatedBuildShardOptions(
                            Path.GetFullPath(outputMetadataPath!),
                            Path.GetFullPath(outDir),
                            Path.GetFullPath(buildShardsOutput),
                            nativeSourcePath,
                            BaseShardCount: _context.BaseShardCount,
                            NativeIndex: nativeIndex,
                            MaxDegreeOfParallelism: maxThreads),
                        emitter.CompletedOutputMetadata,
                        sources);
                    BuildShardsCommand.ReportBuildShards(shardResult);
                }
                catch (Exception ex) when (ex is IOException or InvalidDataException or ArgumentException)
                {
                    Console.Error.WriteLine($"emit-build-shards failed: {ex.Message}");
                    return 1;
                }
                Console.WriteLine($"[translator] phase 'build shards': {shardStart.Elapsed.TotalSeconds:F1}s");
            }
        }
        catch (Exception ex)
        {
            // Log end time and total duration even if there's an exception
            var endTime = DateTime.Now;
            var totalDuration = endTime - startTime;
            Console.WriteLine($"[translator] Translation failed at {endTime:HH:mm:ss}, total time: {totalDuration.TotalSeconds:F2} seconds");
            Console.WriteLine($"[translator] Error: {ex.Message}");
            throw; // Re-throw the exception to maintain original behavior
        }

        // Log end time and total duration
        var endTime2 = DateTime.Now;
        var totalDuration2 = endTime2 - startTime;
        Console.WriteLine($"[translator] Translation completed at {endTime2:HH:mm:ss}, total time: {totalDuration2.TotalSeconds:F2} seconds");

        return 0;
    }

    /// <summary>The stages that need the whole program, up to its code. An exit code when the translation ends there.</summary>
    private int? TranslateProgram(
        BaseTranslationSettings settings, BaseFunctionDiscovery discovery, BaseCodeEmitter emitter, DateTime startTime)
    {
        // Wall-clock accounting for the serial whole-program section; prints
        // per-phase elapsed time so regressions are visible in build logs.
        var phases = new PhaseLog("phase", startTime);
        phases.Log("discovery");
        discovery.RepairBoundaries();

        phases.Log("boundary repair");

        if (MissingInstructionReport.Print(discovery.MissingInstructions.Values.SelectMany(static missing => missing), Console.Error))
            return 1;

        // Entries another translation's own flow executes through. Branch
        // targets surface as block labels and are excluded downstream by the
        // manifest builder's label rule; this catches the label-less
        // fall-through case (e.g. a function map's split-switch artifact),
        // which must not split the patch-homing base function ranges.
        var interiorEntryPoints = BaseFunctionDiscovery.ComputeInteriorEntryPoints(discovery.TranslatedFlowCoverage);

        {
            var inlinedSites = discovery.Totals.Sum(static metrics => metrics.InlinedCallSites);
            var inlinedFunctions = discovery.Totals.Count(static metrics => metrics.InlinedCallSites > 0);
            var inlinedGuestInstructions = discovery.Totals.Sum(static metrics => metrics.InlinedGuestInstructions);
            Console.WriteLine(
                $"[translator] Leaf inlining: {inlinedSites:N0} direct call site(s) spliced across " +
                $"{inlinedFunctions:N0} function(s), {inlinedGuestInstructions:N0} guest instruction(s) duplicated.");
        }

        var facts = BaseRegisterFacts.Analyze(discovery, settings, phases);

        var emissionAddresses = discovery.BaseSummaries.Keys.OrderBy(address => address).ToArray();
        // the facts are taken from these by now, and they can use a gigabyte
        discovery.BaseSummaries.Clear();

        var abi = new BaseGuestAbi(Services, settings, emissionAddresses);
        abi.AnalyzeContracts(facts.SummaryOverflowClear, phases);
        phases.Log("interprocedural guest ABI");

        var hardwareReport = HardwareReport.Write(
            _game, _context.FunctionMap, _probe,
            abi.CanonicalGuestFunctions, abi.GuestAbiContracts, settings.StartAddress,
            Path.Combine(Path.GetDirectoryName(Path.GetFullPath(settings.OutDir))!, "hardware_report.json"), settings.MaxThreads);
        if (_context.EnabledFlags.Contains("--hardware-report-only")) return hardwareReport == 0 ? 0 : 1;
        phases.Log("hardware report");

        abi.AddPollLoops(_context.FunctionMap);
        phases.Log("poll loops");

        abi.AnalyzeLiveness(discovery.TranslatedFunctionEnds, phases);

        var stateFree = new StateFreeAbiPlan(Services, settings, discovery, facts, abi);
        stateFree.Build(phases);
        abi.ReleaseBodies();

        emitter.Emit(discovery, interiorEntryPoints, facts, abi, stateFree, phases);
        return null;
    }

    private static int PruneStaleGeneratedFiles(
        string baseOutDir,
        HashSet<string> emittedPaths,
        BaseTranslationOutputMetadata? previousOutputMetadata = null)
    {
        var result = GeneratedOutputPruner.Prune(baseOutDir, emittedPaths, previousOutputMetadata);
        foreach (var warning in result.Warnings)
        {
            Console.Error.WriteLine($"[translator] Warning: {warning}");
        }
        return result.RemovedFiles;
    }

    private static HashSet<uint> BuildKnownBaseFunctionEntryPoints(
        string generatedFunctionsDir,
        IEnumerable<uint> seeds,
        bool includeGeneratedHistory = true)
    {
        var starts = new HashSet<uint>(seeds);
        if (includeGeneratedHistory)
        {
            foreach (var start in DiscoverFunctionStartAddressesFromFileNames(generatedFunctionsDir))
            {
                starts.Add(start);
            }
        }

        return starts;
    }

    private static IEnumerable<uint> DiscoverFunctionStartAddressesFromFileNames(string generatedFunctionsDir)
    {
        if (!TrackedFs.DirectoryExists(generatedFunctionsDir))
        {
            yield break;
        }

        var addressRegex = new Regex("([0-9A-Fa-f]{8})", RegexOptions.CultureInvariant);
        foreach (var path in TrackedFs.EnumerateFiles(generatedFunctionsDir, "*.cpp", SearchOption.AllDirectories))
        {
            var match = addressRegex.Match(Path.GetFileNameWithoutExtension(path));
            if (match.Success &&
                GuestTargetParser.TryParseHexAddress(match.Groups[1].Value, out var value))
            {
                yield return value;
            }
        }
    }
}
