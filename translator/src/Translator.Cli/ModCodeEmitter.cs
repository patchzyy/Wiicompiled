using Translator.Core.Build;
using Translator.Core.CodeGen;
using Translator.Core.Disassembly;
using Translator.Core.IO;
using Translator.Core.Loading;
using Translator.Core.Mods;
using Translator.Core.Mods.Mkwii;
using Translator.Core.Parsing.Kamek;
using Translator.Core.Translation;

/// <summary>Writes the C++ of a mod: the functions it patches, where its hooks return to, and its own module.</summary>
internal sealed class ModCodeEmitter
{
    private readonly GameInputs _game;
    private readonly CallTargetDiscovery _callTargets;

    public ModCodeEmitter(GameInputs game)
    {
        _game = game;
        _callTargets = new CallTargetDiscovery(new FunctionStartProbe(game));
    }

    public IReadOnlyList<string> EmitModCpp(
        string outDir,
        BaseManifest baseManifest,
        OverlayBuildResult overlayBuild,
        ContinuationPlan continuationPlan,
        IReadOnlyCollection<RetroWfcExecutableHookPlan>? retroWfcExecutableHooks,
        KamekPatchPlan patchPlan,
        IReadOnlyList<ModFunctionStart> kamekFunctionStarts,
        uint moduleLinkBase,
        uint moduleLinkedCodeSize,
        IReadOnlySet<uint> nonReturningCallTargets,
        int maxThreads,
        IReadOnlyDictionary<string, uint> modGqrInvariants,
        bool modSummaryOverflowClear,
        HashSet<uint> translatedInstructions)
    {
        var modImage = BuildSyntheticModProgramImage(outDir, overlayBuild);
        var inferredAbi = new InferredGuestFunctionAbiProvider(modImage);
        var abiProvider = _game.DeclaredNativeAbi.Value is { } nativeAbi
            ? new CompositeGuestFunctionAbiProvider(nativeAbi, inferredAbi)
            : new CompositeGuestFunctionAbiProvider(inferredAbi);
        var modTranslator = new FunctionTranslator(modImage, abiProvider, guardCode: true);
        var parallelOptions = new ParallelOptions { MaxDegreeOfParallelism = maxThreads };
        // Each wave drains its whole queue: a wave is a barrier that publishes newly discovered
        // entries, and draining everything makes the output independent of any wave size.
        Console.WriteLine($"  translating mod C++ with up to {maxThreads} worker thread(s)");

        var cppRoot = Path.Combine(outDir, "cpp");
        if (TrackedFs.DirectoryExists(cppRoot))
        {
            TrackedFs.DeleteDirectory(cppRoot, recursive: true);
        }
        TrackedFs.CreateDirectory(cppRoot);
        var bundledModSources = new Dictionary<string, TranslationSourceBundleEntry>(StringComparer.OrdinalIgnoreCase);

        var unresolved = new List<string>();
        var translated = 0;
        var baseFunctions = new BaseFunctionIndex(baseManifest.Functions);
        var knownFunctionEntryPoints = baseManifest.Functions
            .Select(f => f.Start)
            .Concat(kamekFunctionStarts.Select(s => s.Address))
            .ToHashSet();
        var queuedContinuationAddresses = continuationPlan.Entries.Select(e => e.Address).ToHashSet();
        var discoveredContinuationQueue = new Queue<ContinuationEntry>();
        var hookLrBases = new List<(uint TargetAddress, uint ContinuationAddress)>();
        if (retroWfcExecutableHooks is not null)
        {
            hookLrBases.AddRange(
                retroWfcExecutableHooks
                    .Where(h => h.TargetAddress.HasValue && RetroWfcHookSetsLinkRegister(h))
                    .Select(h => (h.TargetAddress!.Value, h.ContinuationAddress)));
        }
        var hookLrAnalysis = new Dictionary<uint, LrContinuationAnalysis>();
        var hookDiscoveryCache = new Dictionary<uint, IReadOnlyList<PpcInstruction>>();
        IReadOnlyList<PpcInstruction> DiscoverHookBody(uint target)
        {
            if (!hookDiscoveryCache.TryGetValue(target, out var instructions))
            {
                instructions = modTranslator.Discover(target,
                    new TranslationOptions(KnownFunctionEntryPoints: knownFunctionEntryPoints)).Instructions;
                hookDiscoveryCache.Add(target, instructions);
            }
            return instructions;
        }

        LrContinuationAnalysis AnalyzeHook(uint target)
        {
            if (!hookLrAnalysis.TryGetValue(target, out var analysis))
            {
                analysis = LrContinuationAnalysis.Analyze(target, DiscoverHookBody);
                hookLrAnalysis.Add(target, analysis);
            }
            return analysis;
        }

        foreach (var patch in patchPlan.ExecutablePatches.Where(p => p.CommandId == KamekCommandId.BranchLink && p.Arguments.Count > 0))
        {
            var target = KamekAddress.Resolve(patch.Arguments[0], patchPlan.ModuleGuestBase);
            if (!AnalyzeHook(target).MaySkipReturn)
            {
                continue;
            }

            hookLrBases.Add((target, checked(patch.CommandAddress + 4u)));
        }

        var linkedHookLrBasesByTarget = hookLrBases
            .GroupBy(h => h.TargetAddress)
            .ToDictionary(
                g => g.Key,
                g => g.Select(h => h.ContinuationAddress).Distinct().ToArray());
        var lrContinuationCallTargets = linkedHookLrBasesByTarget.Keys.ToHashSet();
        var linkedCallFallthroughLrOverrides = retroWfcExecutableHooks is null
            ? new Dictionary<uint, uint>()
            : retroWfcExecutableHooks
                .Where(h => h.TargetAddress.HasValue && RetroWfcHookSetsLinkRegister(h))
                .GroupBy(h => checked(h.Address + 4u))
                .ToDictionary(g => g.Key, g => g.First().ContinuationAddress);

        ModTranslationAttempt[] TranslateWave(IReadOnlyList<ModTranslationWork> wave)
        {
            // Some dynamically discovered module/continuation waves bypass
            // ProcessBoundedWaves. Prewarm every parallel emission boundary as a
            // final deterministic guard; phase-prewarmed entries are cheap hits.
            PhaseLog.ReportAbiPrewarm(inferredAbi.Prewarm(wave.Select(static work => work.Address), maxThreads));
            return ModTranslationWaveRunner.Translate(() => modTranslator, wave, parallelOptions);
        }

        void CommitWave(
            IReadOnlyList<ModTranslationAttempt> attempts,
            Action<FunctionTranslationResult, ModTranslationWork>? onSuccess = null)
        {
            foreach (var attempt in attempts)
            {
                if (attempt.Result is null)
                {
                    unresolved.Add(attempt.Error!);
                    continue;
                }

                var virtualPath = Path.GetRelativePath(cppRoot, attempt.Work.OutputPath).Replace('\\', '/');
                bundledModSources[virtualPath] = new TranslationSourceBundleEntry(
                    attempt.Work.Address,
                    virtualPath,
                    attempt.Result.CxxCode);
                translatedInstructions.UnionWith(attempt.Result.Instructions.Select(static instruction => instruction.Address));
                translated++;
                onSuccess?.Invoke(attempt.Result, attempt.Work);
            }
        }

        void ProcessBoundedWaves(
            IEnumerable<ModTranslationWork> source,
            Action<FunctionTranslationResult, ModTranslationWork>? onSuccess = null)
        {
            var ordered = source
                .OrderBy(work => work.Address)
                .ThenBy(work => work.OutputPath, StringComparer.Ordinal)
                .ToArray();
            // Populate the recursive ABI cache in a stable global order before any worker emits C++,
            // so shared closure reuse and cyclic call graphs never depend on thread count, wave size,
            // or worker order.
            PhaseLog.ReportAbiPrewarm(inferredAbi.Prewarm(ordered.Select(static work => work.Address), maxThreads));
            // Commit callbacks here only append to the discovered-continuation queue that a later
            // phase drains, so nothing in this phase reads back its own commits; wave barriers would
            // only cost idle workers, so it runs as one parallel batch and the runner re-sorts by the
            // same key, leaving commit order and the emitted bundle unchanged.
            CommitWave(TranslateWave(ordered), onSuccess);
        }

        void RecordDiscoveredBaseContinuations(FunctionTranslationResult result, string reason)
        {
            var targets = _callTargets.DiscoverTranslationTargets(result)
                .Concat(_callTargets.DiscoverCallbackTargets(result, CallTargetDiscovery.ArgumentRegisters, requireFunctionStart: false))
                .Distinct();

            foreach (var target in targets)
            {
                var section = baseManifest.Sections.FirstOrDefault(s => target >= s.GuestStart && target < s.GuestEnd);
                if (section is null || !section.Executable)
                {
                    continue;
                }

                var containing = baseFunctions.FindContaining(target);
                if (containing is null || containing.Start == target)
                {
                    continue;
                }

                if (!queuedContinuationAddresses.Add(target))
                {
                    continue;
                }

                discoveredContinuationQueue.Enqueue(new ContinuationEntry(
                    target,
                    containing.Start,
                    containing.End,
                    section.Name,
                    result.EntryPoint,
                    KamekCommandId.Write32,
                    reason));
            }
        }

        void RecordHookContinuations(uint hookTarget, IReadOnlyList<uint> lrBases)
        {
            var analysis = AnalyzeHook(hookTarget);
            foreach (var lrBase in lrBases)
            {
                // the link address is word aligned, so only the hook's offset can supply ignored bits.
                var targets = analysis.Offsets.Select(offset => unchecked(lrBase + (uint)(offset & ~3)));
                if (analysis.WasTruncated && baseFunctions.FindContaining(lrBase - 4u) is { } caller)
                {
                    // Unknown offsets can resume at any aligned instruction in this caller.
                    targets = targets.Concat(Enumerable.Range(0, checked((int)((caller.End - caller.Start) / 4)))
                        .Select(index => caller.Start + (uint)index * 4u));
                }
                foreach (var target in targets.Distinct())
                {
                    var section = baseManifest.Sections.FirstOrDefault(s => target >= s.GuestStart && target < s.GuestEnd);
                    if (section is null || !section.Executable || (target & 3u) != 0)
                        continue;
                    var containing = baseFunctions.FindContaining(target);
                    if (containing is null || containing.Start == target || !queuedContinuationAddresses.Add(target))
                        continue;

                    discoveredContinuationQueue.Enqueue(new ContinuationEntry(
                        target,
                        containing.Start,
                        containing.End,
                        section.Name,
                        hookTarget,
                        KamekCommandId.Branch,
                        $"LR-relative hook target 0x{hookTarget:X8}"));
                }
            }
        }

        foreach (var (target, lrBases) in linkedHookLrBasesByTarget)
            RecordHookContinuations(target, lrBases);

        ModTranslationWork CreateContinuationWork(ContinuationEntry continuation)
        {
            var name = $"rr_continue_{continuation.Address:X8}";
            var options = CodegenPolicy.WithProjectCodegenPolicy(
                new TranslationOptions(
                    PreferredName: name,
                    MaxInstructions: TranslationOptions.Default.MaxInstructions,
                    MaxBytes: checked((int)(continuation.ContainingFunctionEnd - continuation.Address)),
                    EmitModRegistration: true,
                    ModRegistrationPriority: TranslationOptions.Default.ModRegistrationPriority,
                    ModRegistrationModuleId: 1,
                    NonReturningCallTargets: nonReturningCallTargets,
                    LrContinuationCallTargets: lrContinuationCallTargets,
                    LinkedCallFallthroughLrOverrides: linkedCallFallthroughLrOverrides,
                    KnownFunctionEntryPoints: knownFunctionEntryPoints,
                    GqrInvariants: modGqrInvariants,
                    SummaryOverflowClear: modSummaryOverflowClear));
            return new ModTranslationWork(
                continuation.Address,
                options,
                Path.Combine(cppRoot, "continuations", $"{name}.cpp"));
        }

        var overlayWorks = overlayBuild.OverlayFunctions.Select(overlay =>
        {
            var name = $"rr_overlay_{overlay.Start:X8}";
            var maxBytes = checked((int)(overlay.End - overlay.Start));
            if (baseFunctions.FindContaining(overlay.Start) is { } baseFunction &&
                baseFunction.Start == overlay.Start &&
                overlay.End < baseFunction.End)
            {
                maxBytes = checked((int)(baseFunction.End - overlay.Start));
            }
            var options = CodegenPolicy.WithProjectCodegenPolicy(
                new TranslationOptions(
                    PreferredName: name,
                    MaxInstructions: TranslationOptions.Default.MaxInstructions,
                    MaxBytes: maxBytes,
                    EmitModRegistration: true,
                    ModRegistrationPriority: TranslationOptions.Default.ModRegistrationPriority,
                    ModRegistrationModuleId: 1,
                    NonReturningCallTargets: nonReturningCallTargets,
                    LrContinuationCallTargets: lrContinuationCallTargets,
                    LinkedCallFallthroughLrOverrides: linkedCallFallthroughLrOverrides,
                    KnownFunctionEntryPoints: knownFunctionEntryPoints,
                    GqrInvariants: modGqrInvariants,
                    SummaryOverflowClear: modSummaryOverflowClear));
            return new ModTranslationWork(
                overlay.Start,
                options,
                Path.Combine(cppRoot, "overlays", $"{name}.cpp"));
        });
        ProcessBoundedWaves(overlayWorks, (result, work) =>
            RecordDiscoveredBaseContinuations(result, $"base continuation discovered from overlay 0x{work.Address:X8}"));

        ProcessBoundedWaves(
            continuationPlan.Entries.Select(CreateContinuationWork),
            (result, work) => RecordDiscoveredBaseContinuations(
                result,
                $"base continuation discovered from continuation 0x{work.Address:X8}"));

        void DrainDiscoveredContinuations()
        {
            while (discoveredContinuationQueue.Count > 0)
            {
                var wave = QueueBatch.Dequeue(discoveredContinuationQueue, discoveredContinuationQueue.Count)
                    .Select(CreateContinuationWork)
                    .ToArray();
                CommitWave(TranslateWave(wave), (result, work) =>
                    RecordDiscoveredBaseContinuations(
                        result,
                        $"base continuation discovered from continuation 0x{work.Address:X8}"));
            }
        }

        DrainDiscoveredContinuations();

        var moduleImagePath = Path.Combine(outDir, "overlay_images", overlayBuild.ModuleImageFile);
        var moduleEnd = checked(overlayBuild.ModuleGuestBase + (uint)TrackedFs.FileLength(moduleImagePath));
        var moduleQueue = new Queue<ModFunctionStart>(kamekFunctionStarts.OrderBy(s => s.Address));
        var queuedModuleStarts = new HashSet<uint>(kamekFunctionStarts.Select(s => s.Address));
        var emittedModuleStarts = new HashSet<uint>();
        while (moduleQueue.Count > 0)
        {
            var wave = new List<ModTranslationWork>(moduleQueue.Count);
            foreach (var start in QueueBatch.Dequeue(
                         moduleQueue,
                         moduleQueue.Count,
                         start => !emittedModuleStarts.Add(start.Address)))
            {
                var name = ModuleFunctionName(start.Address);
                var options = CodegenPolicy.WithProjectCodegenPolicy(
                    new TranslationOptions(
                        PreferredName: name,
                        MaxInstructions: TranslationOptions.Default.MaxInstructions,
                        MaxBytes: 0x10000,
                        EmitModRegistration: true,
                        ModRegistrationPriority: TranslationOptions.Default.ModRegistrationPriority,
                        ModRegistrationModuleId: 1,
                        NonReturningCallTargets: nonReturningCallTargets,
                        LrContinuationCallTargets: lrContinuationCallTargets,
                        LinkedCallFallthroughLrOverrides: linkedCallFallthroughLrOverrides,
                        KnownFunctionEntryPoints: knownFunctionEntryPoints,
                        ModuleLinkBase: moduleLinkBase,
                        ModuleGuestBase: overlayBuild.ModuleGuestBase,
                        ModuleLinkedCodeSize: moduleLinkedCodeSize,
                        GqrInvariants: modGqrInvariants,
                        SummaryOverflowClear: modSummaryOverflowClear));
                wave.Add(new ModTranslationWork(
                    start.Address,
                    options,
                    Path.Combine(cppRoot, "module", $"{name}.cpp")));
            }

            if (wave.Count == 0)
            {
                continue;
            }

            var attempts = TranslateWave(wave);
            var discoveredModuleTargets = attempts
                .Where(attempt => attempt.Result is not null)
                .SelectMany(attempt => CallTargetDiscovery.DirectModuleTargets(
                        attempt.Result!, overlayBuild.ModuleGuestBase, moduleEnd)
                    .Select(target => (Target: target, Source: attempt.Work.Address)))
                .GroupBy(item => item.Target)
                .Select(group => (Target: group.Key, Source: group.Min(item => item.Source)))
                .OrderBy(item => item.Target)
                .ToArray();
            var newlyKnownModuleTargets = new HashSet<uint>();
            foreach (var (target, source) in discoveredModuleTargets)
            {
                if (queuedModuleStarts.Add(target))
                {
                    newlyKnownModuleTargets.Add(target);
                    knownFunctionEntryPoints.Add(target);
                    moduleQueue.Enqueue(new ModFunctionStart(target, $"direct call from 0x{source:X8}"));
                }
            }

            // A target discovered by one worker can be an interior entry swallowed by
            // another function translated in the same wave. Re-run just those affected
            // functions after publishing the new boundary, before any output is committed.
            if (newlyKnownModuleTargets.Count != 0)
            {
                var retry = attempts
                    .Where(attempt => attempt.Result is not null &&
                        attempt.Result.Instructions.Any(instruction =>
                            instruction.Address != attempt.Work.Address &&
                            newlyKnownModuleTargets.Contains(instruction.Address)))
                    .Select(attempt => attempt.Work)
                    .ToArray();
                if (retry.Length != 0)
                {
                    var replacements = TranslateWave(retry)
                        .ToDictionary(attempt => attempt.Work.Address);
                    attempts = attempts
                        .Select(attempt => replacements.TryGetValue(attempt.Work.Address, out var replacement)
                            ? replacement
                            : attempt)
                        .ToArray();
                }
            }

            CommitWave(attempts, (result, work) =>
                RecordDiscoveredBaseContinuations(result, $"base continuation discovered from module 0x{work.Address:X8}"));
        }

        DrainDiscoveredContinuations();


        TranslationSourceBundle.Write(
            Path.Combine(outDir, "translated_sources.bin"),
            bundledModSources.Values);

        Console.WriteLine($"  emitted C++ functions: {translated:N0}");
        Console.WriteLine($"  C++ translation failures: {unresolved.Count:N0}");
        return unresolved;
    }

    private static string ModuleFunctionName(uint address)
    {
        // Keep the emitted module filename and C++ symbol compact. Kamek map names
        // can contain complete C++ signatures, which makes MSVC object paths exceed
        // CMAKE_OBJECT_PATH_MAX. The guest address is already a stable, unique
        // identity for the translated function and remains useful when inspecting
        // generated output.
        return $"rr_kamek_{address:X8}";
    }

    private ProgramImage BuildSyntheticModProgramImage(string outDir, OverlayBuildResult overlayBuild)
    {
        var baseImage = _game.Image.Value;
        var memory = baseImage.Memory.ToArray();

        CopyFileToGuest(
            memory,
            baseImage.MemoryBase,
            overlayBuild.ModuleGuestBase,
            Path.Combine(outDir, "overlay_images", overlayBuild.ModuleImageFile));

        foreach (var overlay in overlayBuild.OverlayFunctions)
        {
            CopyFileToGuest(
                memory,
                baseImage.MemoryBase,
                overlay.Start,
                Path.Combine(outDir, "overlay_images", overlay.ImageFile));
        }

        return new ProgramImage(
            memory,
            baseImage.UsedRange,
            baseImage.DolRange,
            baseImage.RelRange,
            baseImage.Sha256 + "+mod",
            baseImage.MemoryBase);
    }

    private static void CopyFileToGuest(byte[] memory, uint memoryBase, uint guestAddress, string path)
    {
        var bytes = TrackedFs.ReadAllBytes(path);
        if (guestAddress < memoryBase)
        {
            throw new InvalidDataException($"Mod image '{path}' at 0x{guestAddress:X8} precedes configured memory base 0x{memoryBase:X8}.");
        }
        var offset = checked((int)(guestAddress - memoryBase));
        if (offset < 0 || offset + bytes.Length > memory.Length)
        {
            throw new InvalidDataException($"Mod image '{path}' at 0x{guestAddress:X8} exceeds translator RAM image.");
        }
        bytes.CopyTo(memory.AsSpan(offset, bytes.Length));
    }

    public static IReadOnlySet<uint> FindNonReturningModuleCallTargets(
        ContinuationPlan continuationPlan,
        IReadOnlyList<ModFunctionStart> moduleFunctionStarts,
        uint moduleStart,
        uint moduleEnd)
    {
        if (moduleFunctionStarts.Count == 0)
        {
            return new HashSet<uint>();
        }

        var sortedStarts = moduleFunctionStarts
            .Where(start => start.Address >= moduleStart && start.Address < moduleEnd)
            .GroupBy(start => start.Address)
            .Select(group => group.First())
            .OrderBy(start => start.Address)
            .ToArray();
        if (sortedStarts.Length == 0)
        {
            return new HashSet<uint>();
        }

        var result = new HashSet<uint>();
        foreach (var continuation in continuationPlan.Entries)
        {
            if (continuation.SourceCommandId != KamekCommandId.Branch ||
                continuation.SourceCommandAddress < moduleStart ||
                continuation.SourceCommandAddress >= moduleEnd)
            {
                continue;
            }

            var sortedAddresses = sortedStarts.Select(start => start.Address).ToArray();
            var index = Array.BinarySearch(sortedAddresses, continuation.SourceCommandAddress);
            if (index < 0)
            {
                index = ~index - 1;
            }

            if (index >= 0)
            {
                result.Add(sortedStarts[index].Address);
                for (var i = index - 1; i >= 0; --i)
                {
                    var candidate = sortedStarts[i];
                    if (continuation.SourceCommandAddress - candidate.Address > 0x80u)
                    {
                        break;
                    }
                    if (!candidate.Reason.Contains("scan", StringComparison.OrdinalIgnoreCase))
                    {
                        result.Add(candidate.Address);
                        break;
                    }
                }
            }
        }

        return result;
    }

    private static bool RetroWfcHookSetsLinkRegister(RetroWfcExecutableHookPlan hook) =>
        hook.TypeName is "call" or "branchCtrLink" ||
        hook.Intent.Contains("Call", StringComparison.Ordinal);
}
