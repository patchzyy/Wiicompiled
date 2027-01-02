using Translator.Core.Translation;

/// <summary>What holds for the GQRs and XER in the whole program.</summary>
internal sealed record BaseRegisterFacts(
    GqrInterproceduralResult GqrAnalysis,
    GqrInterproceduralResult GuardedGqrAnalysis,
    IReadOnlyDictionary<string, uint>? GqrInvariants,
    bool SummaryOverflowClear)
{
    public static BaseRegisterFacts Analyze(BaseFunctionDiscovery discovery, BaseTranslationSettings settings, PhaseLog phases)
    {
        Console.WriteLine("[translator] Computing interprocedural GQR constants and callee write summaries...");
        // Map entries the walk never reached have an unconstrained entry GQR state unless some
        // translated function calls them directly.
        var gqrUnknownEntryRoots = GqrInterproceduralAnalysis.SelectUnknownEntryRoots(
            discovery.BaseSummaries,
            [settings.StartAddress],
            discovery.KnownStarts.Where(address => !discovery.WalkTranslated.Contains(address)));
        var gqrAnalysis = GqrInterproceduralAnalysis.Analyze(
            discovery.BaseSummaries,
            gqrUnknownEntryRoots,
            settings.MaxThreads);
        var directGqrTargets = discovery.BaseSummaries.Values
            .SelectMany(summary => summary.DirectGuestTargets)
            .Where(discovery.BaseSummaries.ContainsKey)
            .ToHashSet();
        var guardedRoots = discovery.BaseSummaries.Keys.Where(address => !directGqrTargets.Contains(address)).ToHashSet();
        guardedRoots.Add(settings.StartAddress);
        var guardedGqrAnalysis = GqrInterproceduralAnalysis.Analyze(
            discovery.BaseSummaries,
            guardedRoots,
            settings.MaxThreads);
        var gqrSpecializedFunctions = gqrAnalysis.EntryConstants.Count(pair => pair.Value.Count != 0);
        var gqrSpecializedRegisters = gqrAnalysis.EntryConstants.Sum(pair => pair.Value.Count);
        var guardedGqrFunctions = guardedGqrAnalysis.EntryConstants.Count(pair =>
            pair.Value.Count > gqrAnalysis.EntryConstants[pair.Key].Count);
        Console.WriteLine($"[translator] Proven GQR entry constants: {gqrSpecializedRegisters:N0} across {gqrSpecializedFunctions:N0} function(s); reachable functions: {gqrAnalysis.ReachableFunctions.Count:N0}.");
        Console.WriteLine($"[translator] Runtime-guarded direct-call GQR contexts: {guardedGqrFunctions:N0} function(s).");
        phases.Log("GQR interprocedural x2");

        // Whole-program GQR0 == 0. Every CpuContext starts zeroed, the runtime only ever stores 0
        // into GQR0 (OSLoadContext's HLE leaves GQR0 out of the saved context and clears it), and
        // GQR1-7 stay out of scope because that same restore loads them from guest memory. So the
        // invariant holds iff every translated GQR0 write stores 0. Writes judged under the
        // invariant itself (an mfspr/mtspr save-restore proves itself) that store a provably
        // different constant disable it; writes the analysis cannot pin down keep it and get a
        // runtime check that stops the program before a non-zero value lands. Mod translations
        // read the decision from the output metadata and enforce it on their own code.
        var gqr0ViolatingFunctions = discovery.BaseSummaries
            .Where(static pair => pair.Value.Gqr0Writes == GqrInvariantWriteKind.Violated)
            .Select(static pair => pair.Key)
            .OrderBy(static address => address)
            .ToArray();
        IReadOnlyDictionary<string, uint>? gqrInvariants = gqr0ViolatingFunctions.Length == 0
            ? new Dictionary<string, uint>(StringComparer.OrdinalIgnoreCase) { ["gqr0"] = 0u }
            : null;
        {
            var provenWriters = discovery.BaseSummaries.Count(static pair => pair.Value.Gqr0Writes == GqrInvariantWriteKind.ProvenInvariant);
            var checkedWriters = discovery.BaseSummaries
                .Where(static pair => pair.Value.Gqr0Writes == GqrInvariantWriteKind.Unproven)
                .Select(static pair => $"0x{pair.Key:X8}")
                .OrderBy(static name => name, StringComparer.Ordinal)
                .ToArray();
            Console.WriteLine(gqrInvariants is not null
                ? $"[translator] GQR0 == 0 invariant: on; {provenWriters:N0} function(s) provably write 0, " +
                  $"{checkedWriters.Length:N0} carry a runtime check ({string.Join(", ", checkedWriters)})."
                : $"[translator] GQR0 == 0 invariant: off; non-zero GQR0 write in " +
                  string.Join(", ", gqr0ViolatingFunctions.Select(static address => $"0x{address:X8}")) + ".");
        }

        // Whole-program XER.SO == 0, by the same argument: contexts start zeroed, a saved XER has SO
        // clear as long as nothing sets it, and reloads are checked at run time.
        var summaryOverflowWriters = discovery.BaseSummaries
            .Where(static pair => pair.Value.SetsSummaryOverflow)
            .Select(static pair => $"0x{pair.Key:X8}")
            .OrderBy(static name => name, StringComparer.Ordinal)
            .ToArray();
        var summaryOverflowClear = summaryOverflowWriters.Length == 0;
        Console.WriteLine(summaryOverflowClear
            ? "[translator] XER.SO == 0 invariant: on."
            : $"[translator] XER.SO == 0 invariant: off; set in {string.Join(", ", summaryOverflowWriters)}.");
        return new BaseRegisterFacts(gqrAnalysis, guardedGqrAnalysis, gqrInvariants, summaryOverflowClear);
    }
}
