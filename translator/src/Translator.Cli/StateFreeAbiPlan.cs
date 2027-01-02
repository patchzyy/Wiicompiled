using System.Text;
using Translator.Core.Analysis;
using Translator.Core.CodeGen;
using Translator.Core.Ir;
using Translator.Core.Translation;

/// <summary>
/// Chooses the functions direct calls can reach without a CpuContext, with the registers each passes and returns,
/// and turns all facts about a function into the options it is emitted with.
/// </summary>
internal sealed class StateFreeAbiPlan(
    BaseTranslationServices services,
    BaseTranslationSettings settings,
    BaseFunctionDiscovery discovery,
    BaseRegisterFacts facts,
    BaseGuestAbi abi)
{
    private readonly Dictionary<uint, IReadOnlyDictionary<GuestStateFreeCallSiteKey, GuestStateFreeCallVariant>> _stateFreeCallSiteVariantsByCaller = [];
    private readonly Dictionary<uint, IReadOnlyList<GuestStateFreeCallVariant>> _stateFreeEntryVariantsByTarget = [];
    private HashSet<uint> _directlyCalledGuestFunctions = [];
    private HashSet<uint> _stateFreeAbiFunctions = [];
    private Dictionary<uint, string> _stateFreeCallSymbols = [];
    private Dictionary<uint, GuestAbiContract> _stateFreeAbiContracts = [];

    public void Build(PhaseLog phases)
    {
        _directlyCalledGuestFunctions = abi.LocalGuestAbiContracts.Values
            .SelectMany(static contract => contract.DirectCallTargets)
            .Where(abi.LocalGuestAbiContracts.ContainsKey)
            .ToHashSet();
        // Admit closed direct-call components as a unit. A region is
        // state-free only when all of its translated descendants can use
        // the same representation; external/native targets remain real
        // synchronization boundaries and exclude that component for now.
        var components = abi.StronglyConnectedComponents;
        var componentByAddress = components
            .SelectMany(static (component, index) => component.Select(address => (address, index)))
            .ToDictionary(static pair => pair.address, static pair => pair.index);
        var eligibleComponents = SelectEligibleComponents(components, componentByAddress);
        _stateFreeAbiFunctions = eligibleComponents
            .SelectMany(index => components[index])
            .Where(_directlyCalledGuestFunctions.Contains)
            .ToHashSet();
        Console.WriteLine(
            $"[translator] Automatic state-free region ABI: {_stateFreeAbiFunctions.Count:N0} directly called function(s) " +
            $"across {eligibleComponents.Count:N0} closed component(s).");
        _stateFreeCallSymbols = _stateFreeAbiFunctions.ToDictionary(
            address => address,
            address => CxxSymbolStem(discovery.BaseWork[address].Name) + "_statefree");

        // Populate the recursive ABI inference cache once, in stable global order, before
        // refinement and parallel emission, so cyclic call graphs don't depend on thread count.
        phases.Log("state-free selection + leaf residency");
        PhaseLog.ReportAbiPrewarm(services.InferredGuestAbi.Value.Prewarm(abi.EmissionAddresses, settings.MaxThreads));
        phases.Log("ABI prewarm");

        RefineContracts(components, componentByAddress, eligibleComponents);
        var compactVariantCount = CreateCallSiteVariants();

        if (_stateFreeAbiContracts.Count != 0)
            Console.WriteLine($"[translator] Derived {_stateFreeAbiContracts.Count:N0} state-free interfaces and " +
                              $"{compactVariantCount:N0} compact call-site specialization(s) from liveness.");
        phases.Log("state-free refinement");
    }

    private HashSet<int> SelectEligibleComponents(
        IReadOnlyList<IReadOnlyList<uint>> components, Dictionary<uint, int> componentByAddress)
    {
        var contextFreeFunctions = abi.EmissionAddresses.Where((_, index) => abi.ContextFreeByIndex[index]).ToHashSet();
        var eligibleComponents = components
            .Select((component, index) => new
            {
                index,
                eligible = component.All(address =>
                    contextFreeFunctions.Contains(address) &&
                    (!_directlyCalledGuestFunctions.Contains(address) ||
                     CxxLinearCodeGenerator.StateFreeFitsRegisterBudget(PlannedStateFreeContract(address))))
            })
            .Where(static item => item.eligible)
            .Select(static item => item.index)
            .ToHashSet();
        bool removedComponent;
        do
        {
            removedComponent = false;
            foreach (var componentIndex in eligibleComponents.ToArray())
            {
                var hasUnsafeDescendant = components[componentIndex]
                    .SelectMany(address => abi.LocalGuestAbiContracts[address].DirectCallTargets)
                    .Any(target => !componentByAddress.TryGetValue(target, out var targetComponent) ||
                                   !eligibleComponents.Contains(targetComponent));
                if (!hasUnsafeDescendant) continue;
                eligibleComponents.Remove(componentIndex);
                removedComponent = true;
            }
        } while (removedComponent);
        return eligibleComponents;
    }

    private GuestAbiContract PlannedStateFreeContract(uint address, GuestStateMask? selectedOutputs = null)
    {
        var publicContract = abi.GuestAbiContracts[address];
        var demandedOutputs = selectedOutputs ?? abi.DemandedStateFreeOutputs.GetValueOrDefault(address);
        var demandedGprOutputs = publicContract.GprPossibleWriteMask & demandedOutputs.Gpr;
        return publicContract with
        {
            // A may-write value is also an input unless every exit
            // overwrites it. On the no-write path the native result
            // must return the incoming architectural value.
            GprReadBeforeWriteMask = GuestStateLivenessAnalyzer.RequiredStateFreeGprInputs(
                publicContract, demandedOutputs.Gpr),
            GprPossibleWriteMask = demandedGprOutputs,
            FprPossibleWriteMask = publicContract.FprPossibleWriteMask & demandedOutputs.Fpr,
            CrPossibleWriteMask = (byte)(publicContract.CrPossibleWriteMask & demandedOutputs.Cr),
            MayWriteXer = publicContract.MayWriteXer && demandedOutputs.Xer,
            MayWriteCtr = publicContract.MayWriteCtr && demandedOutputs.Ctr,
            MayWriteLr = publicContract.MayWriteLr && demandedOutputs.Lr,
            MayWriteFpscr = publicContract.MayWriteFpscr && demandedOutputs.Fpscr,
            GqrPossibleWriteMask = (byte)(publicContract.GqrPossibleWriteMask & demandedOutputs.Gqr),
            HidPossibleWriteMask = (byte)(publicContract.HidPossibleWriteMask & demandedOutputs.Hid)
        };
    }

    // The two suffixes are appended to the same sanitized stem rather than
    // derived from each other: rewriting "_resident" into "_statefree"
    // with an unanchored Replace also rewrote any guest symbol whose own
    // name happened to contain that substring.
    private static string CxxSymbolStem(string name)
    {
        var builder = new StringBuilder(name.Length + 16);
        foreach (var ch in name.StartsWith("0x", StringComparison.OrdinalIgnoreCase) ? name[2..] : name)
            builder.Append(char.IsLetterOrDigit(ch) || ch == '_' ? ch : '_');
        if (builder.Length == 0 || !(char.IsLetter(builder[0]) || builder[0] == '_'))
            builder.Insert(0, "func_");
        return builder.ToString();
    }

    private Dictionary<string, uint> SelectGqrConstants(uint address, out bool useGuardedConstants)
    {
        var safeConstants = facts.GqrAnalysis.EntryConstants[address];
        var guardedConstants = facts.GuardedGqrAnalysis.EntryConstants[address];
        useGuardedConstants = guardedConstants.Count > safeConstants.Count;
        return new Dictionary<string, uint>(
            useGuardedConstants ? guardedConstants : safeConstants,
            StringComparer.OrdinalIgnoreCase);
    }

    public TranslationOptions BuildEmissionOptions(uint address)
    {
        var work = discovery.BaseWork[address];
        var selectedGqrConstants = SelectGqrConstants(address, out var useGuardedConstants);
        return CodegenPolicy.WithProjectCodegenPolicy(
            new TranslationOptions(
                work.Name,
                MaxInstructions: work.MaxInstructions,
                MaxBytes: work.MaxBytes,
                KnownFunctionEntryPoints: discovery.KnownBaseFunctionEntryPoints,
                GqrEntryConstants: selectedGqrConstants,
                GqrCalleeWriteMasks: facts.GqrAnalysis.WriteMasks,
                GqrConstantsRequireRuntimeGuard: useGuardedConstants && selectedGqrConstants.Count != 0,
                GqrInvariants: facts.GqrInvariants,
                GuestAbiContracts: abi.GuestAbiContracts,
                EmitStateFreeLeafVariant: _stateFreeAbiFunctions.Contains(address) ||
                                          _stateFreeEntryVariantsByTarget.ContainsKey(address),
                StateFreeAbiContracts: _stateFreeAbiContracts,
                StateFreeCallSymbols: _stateFreeCallSymbols,
                StateFreeCallSiteVariants: _stateFreeCallSiteVariantsByCaller.GetValueOrDefault(address),
                 StateFreeEntryVariants: _stateFreeEntryVariantsByTarget.GetValueOrDefault(address),
                 ModOverridableCallTargets: abi.ModOverridableCallTargets));
    }

    private void RefineContracts(
        IReadOnlyList<IReadOnlyList<uint>> components, Dictionary<uint, int> componentByAddress, HashSet<int> eligibleComponents)
    {
        // State-free entries use the transformed leaf's exact live-at-entry
        // interface rather than the public architectural contract. Generate
        // that signature first so direct callers never receive a state pointer
        // or unrelated register dependencies.
        _stateFreeAbiContracts = new Dictionary<uint, GuestAbiContract>(_stateFreeAbiFunctions.Count);
        var stateFreeInterfaceLeaves = _stateFreeAbiFunctions
            .OrderBy(static address => address)
            .ToArray();
        // Seed every admitted signature before lowering any body. A caller
        // must never fall back to CpuContext merely because its callee has a
        // numerically higher address and has not reached the prepass yet.
        foreach (var address in stateFreeInterfaceLeaves)
            _stateFreeAbiContracts[address] = PlannedStateFreeContract(address);

        // Refine callees before callers. Recursive SCC members are solved
        // together to a stable signature; the component graph itself is a
        // DAG, so every ordinary component needs only one lowering pass.
        var eligibleComponentEdges = eligibleComponents.ToDictionary(
            componentIndex => componentIndex,
            componentIndex => components[componentIndex]
                .SelectMany(address => abi.LocalGuestAbiContracts[address].DirectCallTargets)
                .Where(componentByAddress.ContainsKey)
                .Select(target => componentByAddress[target])
                .Where(targetComponent => targetComponent != componentIndex && eligibleComponents.Contains(targetComponent))
                .Distinct()
                .ToArray());
        var callersByComponent = eligibleComponents.ToDictionary(
            componentIndex => componentIndex,
            static _ => new List<int>());
        foreach (var (callerComponent, calleeComponents) in eligibleComponentEdges)
            foreach (var calleeComponent in calleeComponents)
                callersByComponent[calleeComponent].Add(callerComponent);
        var pendingCallees = eligibleComponentEdges.ToDictionary(
            static pair => pair.Key,
            static pair => pair.Value.Length);
        var readyComponents = new SortedSet<int>(pendingCallees
            .Where(static pair => pair.Value == 0)
            .Select(static pair => pair.Key));
        var processedComponents = 0;
        while (readyComponents.Count != 0)
        {
            var componentIndex = readyComponents.Min;
            readyComponents.Remove(componentIndex);
            ++processedComponents;
            var members = components[componentIndex]
                .Where(_stateFreeAbiFunctions.Contains)
                .OrderBy(static address => address)
                .ToArray();
            var changed = true;
            var refinementPass = 0;
            while (changed)
            {
                if (++refinementPass > 64)
                    throw new InvalidOperationException($"State-free ABI signatures did not converge for component {componentIndex}.");
                changed = false;
                foreach (var address in members.Where(_stateFreeAbiFunctions.Contains))
                {
                    try
                    {
                        var refined = RefineStateFreeContract(address);
                        if (_stateFreeAbiContracts[address] == refined) continue;
                        _stateFreeAbiContracts[address] = refined;
                    }
                    catch (StateFreeContextException)
                    {
                        // its callers have not been refined yet, so they still get the ordinary call.
                        _stateFreeAbiFunctions.Remove(address);
                        _stateFreeAbiContracts.Remove(address);
                        _stateFreeCallSymbols.Remove(address);
                    }
                    changed = true;
                }
            }

            foreach (var callerComponent in callersByComponent[componentIndex])
                if (--pendingCallees[callerComponent] == 0)
                    readyComponents.Add(callerComponent);
        }
        if (processedComponents != eligibleComponents.Count)
            throw new InvalidOperationException("State-free component graph was not acyclic after SCC condensation.");
    }

    private GuestAbiContract RefineStateFreeContract(uint address)
    {
        if (!services.CanonicalIrStore.TryGet(address, out var canonicalSsa))
            throw new InvalidOperationException($"Missing canonical SSA for state-free ABI prepass at 0x{address:X8}.");
        var analyzed = services.Translator.Value.LowerCanonical(
            address,
            canonicalSsa,
            BuildEmissionOptions(address));
        // The emitter reports the refined interface directly now. The RECOMP_STATE_FREE_ABI
        // comment it still emits is only for cross-run consumers that parse source files.
        var emitted = analyzed.Emission?.StateFree;
        if (emitted is null || emitted.EntryPoint != address)
            throw new InvalidOperationException($"Missing state-free ABI metadata for 0x{address:X8}.");
        var plannedContract = PlannedStateFreeContract(address);
        return plannedContract with
        {
            GprReadBeforeWriteMask = emitted.GprInputMask,
            GprPossibleWriteMask = emitted.Contract.GprPossibleWriteMask & plannedContract.GprPossibleWriteMask,
            FprReadBeforeWriteMask = emitted.Contract.FprReadBeforeWriteMask,
            FprPossibleWriteMask = emitted.Contract.FprPossibleWriteMask & plannedContract.FprPossibleWriteMask,
            CrReadBeforeWriteMask = emitted.Contract.CrReadBeforeWriteMask,
            GqrReadBeforeWriteMask = emitted.Contract.GqrReadBeforeWriteMask,
            HidReadBeforeWriteMask = emitted.Contract.HidReadBeforeWriteMask,
            HidPossibleWriteMask = (byte)(emitted.Contract.HidPossibleWriteMask & plannedContract.HidPossibleWriteMask),
            ReadsXerBeforeWrite = emitted.Contract.ReadsXerBeforeWrite,
            ReadsCtrBeforeWrite = emitted.Contract.ReadsCtrBeforeWrite,
            ReadsLrBeforeWrite = emitted.Contract.ReadsLrBeforeWrite
        };
    }

    // A single union signature recreates CpuContext traffic as Win x64 stack args/hidden
    // struct-return. Materialize compact variants instead; the four-input/two-output cap
    // fits the native ABI, larger regions need inlining/fusion, not another oversized signature.
    private int CreateCallSiteVariants()
    {
        var nativeGuestEffects = services.NativeGuestEffects.Value;
        var residentTranslationExclusions = services.BaseTranslationExclusions.Value;

        var stateFreeLivenessContracts = new Dictionary<uint, GuestAbiContract>(abi.GuestAbiContracts);
        foreach (var (address, contract) in _stateFreeAbiContracts)
            stateFreeLivenessContracts[address] = contract;
        // These leaves get only exact call-site variants. No general symbol is published.
        var specializedLeaves = _directlyCalledGuestFunctions.Where(address =>
                !_stateFreeAbiFunctions.Contains(address) && !abi.ModOverridableCallTargets.Contains(address) &&
                !residentTranslationExclusions.Contains(address) && !nativeGuestEffects.Contracts.ContainsKey(address) &&
                abi.IrInstructionCounts[address] <= 96 &&
                CxxLinearCodeGenerator.CanSpecializeLeafAtCallSites(
                    abi.CanonicalGuestFunctions[address], abi.GuestAbiContracts[address]))
            .ToHashSet();
        var callsByTarget = abi.EmissionAddresses
            .SelectMany((address, index) => abi.DirectCallsByIndex[index].Select(call => (Caller: address, Call: call)))
            .Where(item => _stateFreeAbiFunctions.Contains(item.Call.Target) ||
                           specializedLeaves.Contains(item.Call.Target))
            .GroupBy(static item => item.Call.Target)
            .OrderBy(static group => group.Key);
        var mutableCallSiteVariants = new Dictionary<
            uint, Dictionary<GuestStateFreeCallSiteKey, GuestStateFreeCallVariant>>();
        var compactVariantCount = 0;
        foreach (var targetGroup in callsByTarget)
        {
            var target = targetGroup.Key;
            var variantsByOutput = new Dictionary<GuestStateMask, GuestStateFreeCallVariant>();
            var rankedOutputs = targetGroup
                .GroupBy(static item => item.Call.Outputs)
                .OrderByDescending(static group => group.Count())
                .ThenBy(group => StateMaskSortKey(group.Key), StringComparer.Ordinal)
                .Take(4)
                .ToArray();
            var variantIndex = 0;
            var targetFunction = abi.CanonicalGuestFunctions[target];
            var publicContract = abi.GuestAbiContracts[target];
            var specializedOnly = specializedLeaves.Contains(target);
            var symbol = _stateFreeCallSymbols.GetValueOrDefault(target) ??
                         CxxSymbolStem(discovery.BaseWork[target].Name) + "_statefree";
            foreach (var outputGroup in rankedOutputs)
            {
                var output = outputGroup.Key;
                var entryLive = specializedOnly ? default : GuestStateLivenessAnalyzer.Analyze(
                    targetFunction, stateFreeLivenessContracts, output).BlockLiveIn[targetFunction.EntryLabel];
                var specializedContract = specializedOnly
                    ? PlannedStateFreeContract(target, output with { Gpr = output.Gpr & ~publicContract.RestoredGprMask })
                    : publicContract with
                {
                    GprReadBeforeWriteMask = entryLive.Gpr,
                    FprReadBeforeWriteMask = entryLive.Fpr,
                    CrReadBeforeWriteMask = entryLive.Cr,
                    ReadsXerBeforeWrite = entryLive.Xer,
                    ReadsCtrBeforeWrite = entryLive.Ctr,
                    ReadsLrBeforeWrite = entryLive.Lr ||
                        targetFunction.Blocks.SelectMany(static block => block.Instructions)
                            .OfType<IrCall>()
                            .Any(static call => string.IsNullOrWhiteSpace(call.Destination)),
                    ReadsFpscrBeforeWrite = entryLive.Fpscr,
                    // The state-free refinement pass also discovers GQR
                    // reads hidden inside templated PSQ helpers.  Preserve
                    // those body-derived inputs in every narrower variant;
                    // otherwise its definition and caller prototype disagree.
                    GqrReadBeforeWriteMask = (byte)(entryLive.Gqr |
                        _stateFreeAbiContracts[target].GqrReadBeforeWriteMask),
                    HidReadBeforeWriteMask = entryLive.Hid,
                    GprPossibleWriteMask = publicContract.GprPossibleWriteMask & output.Gpr,
                    FprPossibleWriteMask = publicContract.FprPossibleWriteMask & output.Fpr,
                    CrPossibleWriteMask = (byte)(publicContract.CrPossibleWriteMask & output.Cr),
                    MayWriteXer = publicContract.MayWriteXer && output.Xer,
                    MayWriteCtr = publicContract.MayWriteCtr && output.Ctr,
                    MayWriteLr = publicContract.MayWriteLr && output.Lr,
                    MayWriteFpscr = publicContract.MayWriteFpscr && output.Fpscr,
                    GqrPossibleWriteMask = (byte)(publicContract.GqrPossibleWriteMask & output.Gqr),
                    HidPossibleWriteMask = (byte)(publicContract.HidPossibleWriteMask & output.Hid)
                };
                if (!CxxLinearCodeGenerator.StateFreeFitsRegisterBudget(specializedContract) ||
                    abi.IrInstructionCounts[target] > 96 ||
                    specializedContract == _stateFreeAbiContracts.GetValueOrDefault(target))
                    continue;
                var variant = new GuestStateFreeCallVariant(
                    target,
                    $"{symbol}_v{variantIndex++}",
                    specializedContract);
                variantsByOutput[output] = variant;
                ++compactVariantCount;
            }
            if (variantsByOutput.Count == 0) continue;
            _stateFreeEntryVariantsByTarget[target] = variantsByOutput.Values
                .OrderBy(static variant => variant.Symbol, StringComparer.Ordinal)
                .ToArray();
            foreach (var item in targetGroup)
            {
                if (!variantsByOutput.TryGetValue(item.Call.Outputs, out var variant)) continue;
                if (!mutableCallSiteVariants.TryGetValue(item.Caller, out var callerVariants))
                {
                    callerVariants = new Dictionary<GuestStateFreeCallSiteKey, GuestStateFreeCallVariant>();
                    mutableCallSiteVariants[item.Caller] = callerVariants;
                }
                callerVariants[new GuestStateFreeCallSiteKey(
                    item.Call.BlockLabel, item.Call.Target, item.Call.CallOrdinal)] = variant;
            }
        }
        foreach (var (caller, variants) in mutableCallSiteVariants)
            _stateFreeCallSiteVariantsByCaller[caller] = variants;
        return compactVariantCount;
    }

    private static string StateMaskSortKey(GuestStateMask mask) =>
        $"{mask.Gpr:X8}:{mask.Fpr:X8}:{mask.Cr:X2}:{(mask.Xer ? 1 : 0)}:{(mask.Ctr ? 1 : 0)}:" +
        $"{(mask.Lr ? 1 : 0)}:{(mask.Fpscr ? 1 : 0)}:{mask.Gqr:X2}:{mask.Hid:X2}";
}
