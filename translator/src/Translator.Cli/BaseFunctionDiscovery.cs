using Translator.Core.Ir;
using Translator.Core.Translation;

/// <summary>One translated function of the game, and where its source goes.</summary>
internal readonly record struct BaseFunctionWork(string Name, string Path, int MaxInstructions, int MaxBytes);

/// <summary>
/// Finds and decodes the functions of the game: the calls from its entry point first, then the known starts
/// nothing called. Keeps what the whole-program stages need of each.
/// </summary>
internal sealed class BaseFunctionDiscovery(
    BaseTranslationServices services,
    FunctionStartProbe probe,
    BaseTranslationSettings settings,
    uint[] knownStarts,
    HashSet<uint> knownBaseFunctionEntryPoints)
{
    private readonly CallTargetDiscovery _callTargets = new(probe);
    private readonly HashSet<uint> _visited = [];
    private readonly HashSet<uint> _translated = [];
    private readonly Queue<(uint addr, int depth)> _queue = new();

    // Map entries the call-graph walk never reaches. They are translated, but
    // on a decode or lift failure they are skipped with a count instead of
    // failing the run: unlike a walked call target, nothing proves the map
    // entry is really code, and one noisy line must not block a release.
    private readonly SpeculativeStarts _speculativeStarts = new();
    private readonly HashSet<int> _printedDepths = [];
    private readonly HashSet<string> _baseOutputPaths = new(StringComparer.OrdinalIgnoreCase);
    private int _switchCases;

    public uint[] KnownStarts { get; } = knownStarts;
    public HashSet<uint> KnownBaseFunctionEntryPoints { get; } = knownBaseFunctionEntryPoints;

    // Per translated function: sorted, coalesced [start, endExclusive) pairs of
    // the instruction addresses its own control flow executes (leaf-inlined
    // callees are decoded separately and never appear here). Feeds the
    // fall-through interior-entry detection for the base manifest.
    public Dictionary<uint, uint[]> TranslatedFlowCoverage { get; } = [];
    public Dictionary<uint, uint> TranslatedFunctionEnds { get; } = [];
    public Dictionary<uint, IReadOnlyList<IrUndefined>> MissingInstructions { get; } = [];
    public Dictionary<uint, GqrFunctionSummary> BaseSummaries { get; } = [];
    public Dictionary<uint, BaseFunctionWork> BaseWork { get; } = [];
    public List<TranslationMetrics> Totals { get; } = [];
    public int Count { get; private set; }

    /// <summary>The functions that calls from the entry point reach.</summary>
    public HashSet<uint> WalkTranslated { get; private set; } = [];

    public void Run()
    {
        _queue.Enqueue((settings.StartAddress, 0));
        _visited.Add(settings.StartAddress);

        // The call-graph walk from the entry point, then everything the configured map
        // knows about that the walk never reached. Those two sources replace the
        // constructor, vtable, function-pointer and adjacent-prologue scans, which
        // guessed at exactly this set - and the hand-maintained force-translate
        // list that existed to paper over the addresses they still missed.
        ProcessQueue();
        var walkReachable = Count;
        WalkTranslated = _translated.ToHashSet();
        ProcessSpeculativeSeeds();
        Console.WriteLine(
            $"[translator] Function starts: {walkReachable:N0} reached by the call-graph walk, " +
            $"{Count - walkReachable:N0} added from the map and code pointers, " +
            $"{_switchCases:N0} switch case(s) left in their function.");
        var speculativeSkips = _speculativeStarts.Skipped;
        if (speculativeSkips.Count != 0)
        {
            foreach (var (address, reason) in speculativeSkips.Take(20))
            {
                Console.WriteLine($"[translator]   skipped 0x{address:X8}: {reason}");
            }
            Console.WriteLine($"[translator] Skipped {speculativeSkips.Count:N0} start(s) that did not translate; no call reaches them.");
        }
    }

    private void ProcessQueue(bool speculative = false)
    {
        // Each round decodes the whole frontier: the output depends only on the final
        // boundary set (boundary repair re-decodes stale owners), never on batching.
        while (_queue.Count > 0)
        {
            var batch = new List<(uint Address, int Depth, string Name)>(_queue.Count);
            var batchAddresses = new HashSet<uint>();
            var candidates = QueueBatch.Dequeue(
                _queue,
                _queue.Count,
                next => ShouldSkip(next) || !batchAddresses.Add(next.addr));
            foreach (var next in candidates)
            {
                var fallbackName = $"func_{next.addr:X8}";
                var name = ResolveFunctionName(next.addr, preferred: null, fallbackName);
                // Every queued item is a translator-discovered function start.
                // Register the whole wave before decoding so peer boundaries
                // are deterministic and cannot be swallowed by batch order.
                KnownBaseFunctionEntryPoints.Add(next.addr);
                batch.Add((next.addr, next.depth, name));
            }

            if (batch.Count == 0)
            {
                continue;
            }

            foreach (var depth in batch.Select(b => b.Depth).Distinct().OrderBy(d => d))
            {
                LogDepth(depth);
            }

            TranslateBatch(batch, speculative);
        }
    }

    // Everything here is speculative, so a "call" decoded from an unreached map entry
    // isn't proven code; treat failures as soft, not fatal.
    private void ProcessSpeculativeSeeds()
    {
        // starts that set up a frame go first, so the owner of a switch is known before its cases
        foreach (var seeds in KnownStarts.ToLookup(address => !probe.SetsUpFrame(address)).OrderBy(static group => group.Key))
        {
            var batch = seeds
                .Where(address => !_translated.Contains(address) && _visited.Add(address))
                .Select(address => (address, 0, ResolveFunctionName(address, preferred: null, $"func_{address:X8}")))
                .ToList();
            if (batch.Count == 0)
            {
                continue;
            }

            TranslateBatch(batch, speculative: true, dropSwitchCases: seeds.Key);
            ProcessQueue(speculative: true);
        }
    }

    private void LogDepth(int depth)
    {
        if (_printedDepths.Add(depth))
        {
            Console.WriteLine($"Translating functions on depth {depth}...");
        }
    }

    private bool ShouldSkip((uint addr, int depth) item)
    {
        if (_translated.Contains(item.addr))
        {
            return true;
        }

        return false;
    }

    // `speculative` selects the failure policy for the whole batch: a walked
    // call target that will not decode is a translator bug and stops the run,
    // while an address the configured map claims - directly, or through the calls
    // decoded out of one - is dropped with a counted warning.
    private void TranslateBatch(
        List<(uint Address, int Depth, string Name)> batch, bool speculative = false, bool dropSwitchCases = false)
    {
        var metrics = new TranslationMetrics?[batch.Count];
        var entryPoints = new uint[batch.Count];
        var discoveryTargets = new uint[batch.Count][];
        var swallowedSiblingEntries = new uint[batch.Count][];
        var summaries = new GqrFunctionSummary[batch.Count];
        var functionEnds = new uint[batch.Count];
        var flowCoverage = new uint[batch.Count][];
        var backwardExits = new uint[batch.Count][];

        // Everything kept from a decode is derived in the decode's own pass, so the full
        // result is never retained; the few results a newly revealed boundary invalidates
        // are simply decoded again. Commits stay serial and in batch order.
        void Decode(int i, bool findSwallowedSiblings)
        {
            var result = Attempt(batch[i], speculative);
            metrics[i] = result?.Metrics;
            if (result is null)
            {
                services.CanonicalIrStore.Remove(batch[i].Address);
                return;
            }
            entryPoints[i] = result.EntryPoint;
            if (findSwallowedSiblings)
                swallowedSiblingEntries[i] = DiscoverSwallowedSiblingEntries(result).ToArray();
            discoveryTargets[i] = _callTargets.DiscoverDiscoveryTranslationTargets(result).ToArray();
            summaries[i] = GqrFunctionSummary.Create(result.Ssa.Function);
            services.CanonicalIrStore.Put(batch[i].Address, result.Ssa.Function);
            functionEnds[i] = GetFunctionInstructionEnd(result);
            flowCoverage[i] = CoalesceInstructionRanges(result);
            backwardExits[i] = result.Instructions.Where(static ins => !ins.IsCall)
                .SelectMany(static ins => ins.BranchTargets).Where(target => target < result.EntryPoint).ToArray();
        }

        IndexedParallel.For(batch.Count, settings.ParallelOptions, i => Decode(i, findSwallowedSiblings: true));

        if (dropSwitchCases)
        {
            // a case that jumps back into the function holding its switch would split that function there
            var targeted = discoveryTargets.Where(static targets => targets is not null).SelectMany(static targets => targets).ToHashSet();
            var exits = Enumerable.Range(0, batch.Count).Where(i => metrics[i] is not null && !targeted.Contains(batch[i].Address))
                .Select(i => (Index: i, batch[i].Address,
                    Targets: backwardExits[i].Where(target => !KnownBaseFunctionEntryPoints.Contains(target)).ToArray()))
                .Where(static exit => exit.Targets.Length != 0)
                .ToArray();
            var owners = new CoverageOwners(
                TranslatedFlowCoverage.Values.Concat(flowCoverage.Where(static ranges => ranges is not null)),
                exits.SelectMany(static exit => exit.Targets.Append(exit.Address)));
            var cases = exits.Where(exit => exit.Targets.Any(target => owners.Share(target, exit.Address)))
                .Select(static exit => exit.Index).ToArray();
            foreach (var i in cases)
            {
                metrics[i] = null;
                services.CanonicalIrStore.Remove(batch[i].Address);
                KnownBaseFunctionEntryPoints.Remove(batch[i].Address);
                _visited.Remove(batch[i].Address);
            }
            _switchCases += cases.Length;
        }

        // Re-run only translations that swallowed a newly revealed sibling entry, or direct
        // branches could bypass a mod overlay registered there. The dedup filter keeps first sighting.
        var newlyKnownEntries = Enumerable.Range(0, batch.Count)
            .Where(i => metrics[i] is not null)
            .SelectMany(i => discoveryTargets[i].Concat(swallowedSiblingEntries[i]))
            .Where(KnownBaseFunctionEntryPoints.Add)
            .ToHashSet();
        if (newlyKnownEntries.Count != 0)
        {
            // The boundary set is final for this batch once the filter above has run,
            // so the affected re-translations are independent of one another.
            var sortedNewEntries = newlyKnownEntries.Order().ToArray();
            var affected = Enumerable.Range(0, batch.Count)
                .Where(i => metrics[i] is not null &&
                    CoversInteriorInstruction(flowCoverage[i], entryPoints[i], sortedNewEntries))
                .ToArray();
            IndexedParallel.For(affected.Length, settings.ParallelOptions, k => Decode(affected[k], findSwallowedSiblings: false));
        }

        for (var i = 0; i < batch.Count; i++)
        {
            if (metrics[i] is not { } functionMetrics) continue;
            CommitResult(batch[i], functionMetrics, discoveryTargets[i], summaries[i], functionEnds[i], flowCoverage[i]);
        }
    }

    // True when an instruction of the coalesced [start, end) coverage, other than the
    // entry, starts at one of the sorted addresses.
    private static bool CoversInteriorInstruction(uint[] coverage, uint entry, uint[] sortedAddresses)
    {
        for (var r = 0; r < coverage.Length; r += 2)
        {
            var index = Array.BinarySearch(sortedAddresses, coverage[r]);
            for (index = index >= 0 ? index : ~index;
                 index < sortedAddresses.Length && sortedAddresses[index] < coverage[r + 1];
                 index++)
            {
                var address = sortedAddresses[index];
                if (address != entry && (address & 3u) == 0) return true;
            }
        }
        return false;
    }

    private FunctionDiscoveryResult? Attempt((uint Address, int Depth, string Name) work, bool speculative)
    {
        if (!speculative)
        {
            try
            {
                return TranslateWork(work);
            }
            catch (InvalidOperationException ex)
            {
                throw new InvalidOperationException($"0x{work.Address:X8} {work.Name}: {ex.Message}", ex);
            }
        }

        return _speculativeStarts.Attempt(work.Address, () => TranslateWork(work));
    }

    private static IEnumerable<uint> DiscoverSwallowedSiblingEntries(FunctionDiscoveryResult result)
    {
        var instructionsByAddress = result.Instructions.ToDictionary(instruction => instruction.Address);
        foreach (var branch in result.Instructions.Where(instruction => instruction.IsUnconditionalBranch))
        {
            foreach (var target in branch.BranchTargets ?? Array.Empty<uint>())
            {
                if (target == result.EntryPoint ||
                    !instructionsByAddress.TryGetValue(target, out var targetInstruction))
                {
                    continue;
                }

                if (targetInstruction.Mnemonic.Equals("stwu", StringComparison.OrdinalIgnoreCase) &&
                    targetInstruction.OperandText.StartsWith("r1,", StringComparison.OrdinalIgnoreCase))
                {
                    yield return target;
                }
            }
        }
    }

    private FunctionDiscoveryResult TranslateWork((uint Address, int Depth, string Name) work)
    {
        var options = services.WithProjectFrontEndPolicy(new TranslationOptions(
            work.Name,
            KnownFunctionEntryPoints: KnownBaseFunctionEntryPoints));
        return services.Translator.Value.Discover(work.Address, options);
    }

    private void CommitResult(
        (uint Address, int Depth, string Name) work,
        TranslationMetrics functionMetrics,
        IReadOnlyList<uint> discoveryTargets,
        GqrFunctionSummary summary,
        uint functionEnd,
        uint[] flowCoverage)
    {
        // File writing moved to parallel section above
        Totals.Add(functionMetrics);
        Count++;
        _translated.Add(work.Address);
        TranslatedFunctionEnds[work.Address] = functionEnd;
        MissingInstructions[work.Address] = functionMetrics.MissingInstructions;
        TranslatedFlowCoverage[work.Address] = flowCoverage;

        foreach (var target in discoveryTargets)
        {
            KnownBaseFunctionEntryPoints.Add(target);
            if (_visited.Add(target))
            {
                _queue.Enqueue((target, work.Depth + 1));
            }
        }

        // Discovery needs decoded PPC instructions and SSA temporarily. The
        // whole-program pass only needs its compact GQR projection; release
        // the full graph here and rebuild it once, with final facts, during
        // the emission wave.
        var outputPath = Path.Combine(settings.OutDir, $"{work.Name}.cpp");
        if (!_baseOutputPaths.Add(Path.GetFullPath(outputPath)))
        {
            throw new InvalidOperationException(
                $"Translator output path collision for '{outputPath}' while retaining function 0x{work.Address:X8}.");
        }
        // Both the projection and the canonical encoding were produced by the
        // parallel stage above; this only records them.
        BaseSummaries[work.Address] = summary;
        BaseWork[work.Address] = new BaseFunctionWork(
            work.Name,
            outputPath,
            TranslationOptions.Default.MaxInstructions,
            TranslationOptions.Default.MaxBytes);
    }

    // Function starts are discovered from the current inputs, not from a
    // previous generated tree. If a later discovery source identified a
    // boundary inside an earlier decode, rebuild only that owner's compact
    // summary with the final deterministic boundary set.
    public void RepairBoundaries()
    {
        var finalBoundaries = KnownBaseFunctionEntryPoints.OrderBy(address => address).ToArray();
        var boundaryRepairAddresses = TranslatedFunctionEnds
            .Where(pair => ContainsInteriorBoundary(pair.Key, pair.Value, finalBoundaries))
            .Select(pair => pair.Key)
            .OrderBy(address => address)
            .ToArray();
        if (boundaryRepairAddresses.Length != 0)
        {
            Console.WriteLine($"[translator] Reanalyzing {boundaryRepairAddresses.Length:N0} function(s) affected by later-discovered boundaries...");
            var repairedSummaries = new GqrFunctionSummary[boundaryRepairAddresses.Length];
            var repairedEnds = new uint[boundaryRepairAddresses.Length];
            var repairedCoverage = new uint[boundaryRepairAddresses.Length][];
            var repairedMissing = new IReadOnlyList<IrUndefined>[boundaryRepairAddresses.Length];
            IndexedParallel.For(boundaryRepairAddresses.Length, settings.ParallelOptions, i =>
            {
                var address = boundaryRepairAddresses[i];
                var work = BaseWork[address];
                var repaired = services.Translator.Value.Discover(address, services.WithProjectFrontEndPolicy(new TranslationOptions(
                    work.Name,
                    MaxInstructions: work.MaxInstructions,
                    MaxBytes: work.MaxBytes,
                    KnownFunctionEntryPoints: KnownBaseFunctionEntryPoints)));
                repairedSummaries[i] = GqrFunctionSummary.Create(repaired.Ssa.Function);
                services.CanonicalIrStore.Put(address, repaired.Ssa.Function);
                repairedEnds[i] = GetFunctionInstructionEnd(repaired);
                repairedCoverage[i] = CoalesceInstructionRanges(repaired);
                repairedMissing[i] = repaired.Metrics.MissingInstructions;
            });
            for (var i = 0; i < boundaryRepairAddresses.Length; i++)
            {
                var address = boundaryRepairAddresses[i];
                BaseSummaries[address] = repairedSummaries[i];
                TranslatedFunctionEnds[address] = repairedEnds[i];
                TranslatedFlowCoverage[address] = repairedCoverage[i];
                MissingInstructions[address] = repairedMissing[i];
            }
        }
    }

    private static bool ContainsInteriorBoundary(uint start, uint end, uint[] boundaries)
    {
        var index = Array.BinarySearch(boundaries, start);
        index = index >= 0 ? index + 1 : ~index;
        return index < boundaries.Length && boundaries[index] < end;
    }

    private static uint GetFunctionInstructionEnd(FunctionDiscoveryResult result)
    {
        return result.Instructions.Count == 0
            ? result.EntryPoint
            : result.Instructions.Max(i => i.EndAddress);
    }

    // Sorted, coalesced [start, endExclusive) pairs of the instruction addresses the
    // function's own control flow executes. Discovery decodes leaf-inlined callees
    // separately, so their addresses never appear in result.Instructions.
    private static uint[] CoalesceInstructionRanges(FunctionDiscoveryResult result)
    {
        var addresses = result.Instructions
            .Select(instruction => instruction.Address)
            .Distinct()
            .ToArray();
        Array.Sort(addresses);
        var ranges = new List<uint>();
        foreach (var address in addresses)
        {
            if (ranges.Count != 0 && ranges[^1] == address)
            {
                ranges[^1] = address + 4;
                continue;
            }
            ranges.Add(address);
            ranges.Add(address + 4);
        }
        return ranges.ToArray();
    }

    // Entry points that lie strictly inside another translation's executed flow: the
    // owner decodes and runs the instruction at that address as part of its own body.
    public static HashSet<uint> ComputeInteriorEntryPoints(IReadOnlyDictionary<uint, uint[]> flowCoverage)
    {
        var entries = flowCoverage.Keys.ToArray();
        Array.Sort(entries);
        var interior = new HashSet<uint>();
        foreach (var (owner, ranges) in flowCoverage)
        {
            for (var i = 0; i < ranges.Length; i += 2)
            {
                var index = Array.BinarySearch(entries, ranges[i]);
                if (index < 0) index = ~index;
                for (; index < entries.Length && entries[index] < ranges[i + 1]; index++)
                {
                    if (entries[index] != owner)
                    {
                        interior.Add(entries[index]);
                    }
                }
            }
        }
        return interior;
    }

    private static string ResolveFunctionName(uint entry, string? preferred = null, string? fallback = null)
    {
        var candidate = !string.IsNullOrWhiteSpace(preferred)
            ? preferred!
            : !string.IsNullOrWhiteSpace(fallback)
                ? fallback!
                : $"func_{entry:X8}";

        var entryToken = entry.ToString("X8");
        return NameContainsAddressToken(candidate, entryToken)
            ? candidate
            : $"{candidate}_{entryToken}";
    }

    private static bool NameContainsAddressToken(string text, string addressToken)
    {
        if (string.IsNullOrEmpty(text) || string.IsNullOrEmpty(addressToken))
        {
            return false;
        }

        return text.IndexOf(addressToken, StringComparison.OrdinalIgnoreCase) >= 0;
    }
}
