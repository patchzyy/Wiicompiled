using Translator.Core.Analysis;
using Translator.Core.CodeGen;
using Translator.Core.Ir;
using Translator.Core.Loading;
using Translator.Core.Translation;

/// <summary>
/// Which guest registers every function of the game reads and writes, and which of those its callers use.
/// The methods are the stages of that, in the order they have to run.
/// </summary>
internal sealed class BaseGuestAbi
{
    private readonly BaseTranslationServices _services;
    private readonly BaseTranslationSettings _settings;
    private readonly Dictionary<uint, IrFunction>? _bufferedGuestFunctions;

    /// <summary>Ascending. What is indexed by function follows this order.</summary>
    public uint[] EmissionAddresses { get; }

    public IReadOnlyDictionary<uint, IrFunction> CanonicalGuestFunctions { get; }
    public Dictionary<uint, GuestAbiContract> LocalGuestAbiContracts { get; }
    public Dictionary<uint, int> IrInstructionCounts { get; }

    public Dictionary<uint, GuestAbiContract> GuestAbiContracts { get; private set; } = [];
    public IReadOnlyList<IReadOnlyList<uint>> StronglyConnectedComponents { get; private set; } = [];

    // Determine the state that is actually consumed after each direct
    // call. Public CpuContext wrappers retain the complete architectural
    // behavior; native internal entries return only this union of
    // call-site-live values.
    public Dictionary<uint, GuestStateMask> DemandedStateFreeOutputs { get; } = [];

    public IReadOnlyList<GuestCallSiteStateContract>[] DirectCallsByIndex { get; private set; } = [];
    public bool[] ContextFreeByIndex { get; private set; } = [];
    public IReadOnlySet<uint> ModOverridableCallTargets { get; private set; } = new HashSet<uint>();

    public BaseGuestAbi(BaseTranslationServices services, BaseTranslationSettings settings, uint[] emissionAddresses)
    {
        _services = services;
        _settings = settings;
        EmissionAddresses = emissionAddresses;
        LocalGuestAbiContracts = new Dictionary<uint, GuestAbiContract>(emissionAddresses.Length);
        _bufferedGuestFunctions = settings.BoundedIr ? null : new Dictionary<uint, IrFunction>(emissionAddresses.Length);
        CanonicalGuestFunctions = _bufferedGuestFunctions is not null
            ? _bufferedGuestFunctions
            : new CanonicalIrDictionary(services.CanonicalIrStore, emissionAddresses);
        IrInstructionCounts = new Dictionary<uint, int>(emissionAddresses.Length);
    }

    public void AnalyzeContracts(bool summaryOverflowClear, PhaseLog phases)
    {
        var nativeGuestEffects = _services.NativeGuestEffects.Value;
        Console.WriteLine($"[translator] Canonical IR mode: {(_bufferedGuestFunctions is null ? "bounded" : "buffered")}.");
        var directGuestCallees = new Dictionary<uint, uint[]>(EmissionAddresses.Length);
        // Each slot is an independent pure decode plus contract analysis, so
        // compute them in parallel into position-indexed arrays and fill the
        // dictionaries afterwards in the original ascending order. Dictionary
        // insertion order is preserved, so every downstream enumeration of
        // these maps is byte-for-byte the same as the serial version.
        var canonicalByIndex = _settings.BoundedIr ? null : new IrFunction[EmissionAddresses.Length];
        var localContractByIndex = new GuestAbiContract[EmissionAddresses.Length];
        var directCalleesByIndex = new uint[EmissionAddresses.Length][];
        var irInstructionCountByIndex = new int[EmissionAddresses.Length];
        IndexedParallel.For(EmissionAddresses.Length, _settings.ParallelOptions, i =>
        {
            var address = EmissionAddresses[i];
            if (!_services.CanonicalIrStore.TryGet(address, out var canonicalSsa))
                throw new InvalidOperationException($"Missing canonical SSA while building ABI contract for 0x{address:X8}.");
            if (summaryOverflowClear)
            {
                canonicalSsa = SummaryOverflowInvariant.Apply(canonicalSsa);
                _services.CanonicalIrStore.Put(address, canonicalSsa);
            }
            if (canonicalByIndex is not null) canonicalByIndex[i] = canonicalSsa;
            localContractByIndex[i] = GuestAbiContractAnalyzer.Analyze(canonicalSsa);
            directCalleesByIndex[i] = GuestAbiInterproceduralAnalyzer.DirectCallees(canonicalSsa);
            irInstructionCountByIndex[i] = canonicalSsa.Blocks.Sum(block => block.Instructions.Count);
        });
        for (var i = 0; i < EmissionAddresses.Length; i++)
        {
            var address = EmissionAddresses[i];
            if (_bufferedGuestFunctions is not null) _bufferedGuestFunctions[address] = canonicalByIndex![i];
            LocalGuestAbiContracts[address] = localContractByIndex[i];
            IrInstructionCounts[address] = irInstructionCountByIndex[i];
            directGuestCallees[address] = directCalleesByIndex[i];
        }
        canonicalByIndex = null;

        phases.Log("canonical decode + local contracts");

        // Compose guest calls in execution order. This preserves a callee
        // input only when it is still read-before-write at the caller entry,
        // rather than retaining every descendant dependency forever.
        // The local contracts and callees were just derived from these exact bodies, so the
        // analyzer starts from them in both IR modes instead of re-analyzing every function.
        var interproceduralGuestAbi = GuestAbiInterproceduralAnalyzer.Analyze(
            CanonicalGuestFunctions,
            nativeGuestEffects.Contracts,
            retainBodies: !_settings.BoundedIr,
            maxDegreeOfParallelism: _settings.MaxThreads,
            localContracts: LocalGuestAbiContracts,
            directCallees: directGuestCallees);
        GuestAbiContracts = interproceduralGuestAbi.Contracts
            .ToDictionary(static pair => pair.Key, static pair => pair.Value);
        var recursiveComponents = interproceduralGuestAbi.StronglyConnectedComponents
            .Count(component => component.Count > 1 ||
                GuestAbiContracts[component[0]].DirectCallTargets.Contains(component[0]));
        StronglyConnectedComponents = interproceduralGuestAbi.StronglyConnectedComponents;
        Console.WriteLine(
            $"[translator] SSA guest-state call graph: " +
            $"{interproceduralGuestAbi.StronglyConnectedComponents.Count:N0} component(s), " +
            $"{recursiveComponents:N0} recursive.");
    }

    public void AddPollLoops(FunctionMap? map)
    {
        var nativeGuestEffects = _services.NativeGuestEffects.Value;
        var residentTranslationExclusions = _services.BaseTranslationExclusions.Value;

        // Calls to a registered native observe the native implementation's
        // contract, not the excluded PPC body that happens to share its address.
        foreach (var pair in nativeGuestEffects.Contracts)
            GuestAbiContracts[pair.Key] = pair.Value;

        var pollLoops = new PollLoops(
            CanonicalGuestFunctions,
            address => residentTranslationExclusions.Contains(address) ||
                       nativeGuestEffects.Contracts.ContainsKey(address),
            name => map?.AddressesOf(name) ?? []);
        var pollingByIndex = new IrFunction?[EmissionAddresses.Length];
        var pollLoopCounts = new int[EmissionAddresses.Length];
        IndexedParallel.For(EmissionAddresses.Length, _settings.ParallelOptions, i =>
            pollingByIndex[i] = pollLoops.AddServiceCalls(EmissionAddresses[i], out pollLoopCounts[i]));
        var pollingFunctions = new HashSet<uint>();
        for (var i = 0; i < EmissionAddresses.Length; i++)
        {
            if (pollingByIndex[i] is not { } polling) continue;
            var address = EmissionAddresses[i];
            _services.CanonicalIrStore.Put(address, polling);
            if (_bufferedGuestFunctions is not null) _bufferedGuestFunctions[address] = polling;
            pollingFunctions.Add(address);
        }
        // the service call can run guest callbacks and other threads, below whatever called the loop.
        foreach (var address in GuestAbiInterproceduralAnalyzer.WithTransitiveCallers(GuestAbiContracts, pollingFunctions))
        {
            var contract = GuestAbiContracts[address];
            GuestAbiContracts[address] = contract with
            {
                GprReadBeforeWriteMask = contract.GprReadBeforeWriteMask | (1u << 1),
                BoundaryFlags = contract.BoundaryFlags |
                                GuestCallBoundaryFlags.InvokesGuestCode | GuestCallBoundaryFlags.CanSwitchThreads
            };
        }
        Console.WriteLine(
            $"[translator] Poll loops: {pollLoopCounts.Sum():N0} in {pollingFunctions.Count:N0} function(s)" +
            string.Concat(pollingFunctions.Order().Select((address, index) =>
                $"{(index == 0 ? ": " : ", ")}0x{address:X8} {map?.NameOf(address)}".TrimEnd())) + ".");
    }

    public void AnalyzeLiveness(IReadOnlyDictionary<uint, uint> translatedFunctionEnds, PhaseLog phases)
    {
        var nativeGuestEffects = _services.NativeGuestEffects.Value;
        var residentTranslationExclusions = _services.BaseTranslationExclusions.Value;

        // The per-function liveness solve is pure; only the demanded-output
        // union is order sensitive, so that stays sequential in ascending
        // address order below. Only the call sites are kept, the live sets of every
        // block in the game are far larger.
        DirectCallsByIndex = new IReadOnlyList<GuestCallSiteStateContract>[EmissionAddresses.Length];
        ContextFreeByIndex = new bool[EmissionAddresses.Length];
        var callContractsByIndex = new GuestAbiContract[EmissionAddresses.Length];
        IndexedParallel.For(EmissionAddresses.Length, _settings.ParallelOptions, i =>
        {
            var address = EmissionAddresses[i];
            var contract = GuestAbiContracts[address];
            var function = CanonicalGuestFunctions[address];
            callContractsByIndex[i] = residentTranslationExclusions.Contains(address) ||
                                      nativeGuestEffects.Contracts.ContainsKey(address)
                ? contract
                : CxxLinearCodeGenerator.WithLeafCallFacts(function, contract);
            // Start from the public CpuContext wrapper, not the ABI return masks alone: masks-only
            // let compact descendant variants drop live volatile GPR/FPR/CR/LR effects (e.g. f2-f4
            // through 0x8022F80C -> 0x80085040) that aren't source-language return values.
            var exitLive = GuestStateLivenessAnalyzer.MaterializedContextExit(contract);
            DirectCallsByIndex[i] = GuestStateLivenessAnalyzer.Analyze(
                function, GuestAbiContracts, exitLive).DirectCalls;
            // needs the body too, so it is answered here instead of decoding it again
            ContextFreeByIndex[i] = !residentTranslationExclusions.Contains(address) &&
                                    !LocalGuestAbiContracts[address].HasFullSynchronizationFence &&
                                    GuestStateLivenessAnalyzer.CanDeconstructWithoutContext(function);
        });
        for (var i = 0; i < EmissionAddresses.Length; i++)
        {
            var address = EmissionAddresses[i];
            GuestAbiContracts[address] = callContractsByIndex[i];
            foreach (var call in DirectCallsByIndex[i])
            {
                DemandedStateFreeOutputs[call.Target] = DemandedStateFreeOutputs
                    .GetValueOrDefault(call.Target)
                    .Union(call.Outputs);
            }
        }

        phases.Log("guest state liveness");

        // A Kamek write into a translated function makes a mod overlay its runtime winner, with
        // effects this liveness pass never computed, so callers need the full residency fence.
        // Every function that reaches one through direct calls has a contract built from the base
        // body, so calls into those keep the fence too.
        // Only raw patch addresses are needed here since the base manifest doesn't exist yet.
        var modPatchedCallTargets = ModPatchSet.BuildModOverridableCallTargets(
            _services.ModPatches.Addresses.Value, translatedFunctionEnds);
        ModOverridableCallTargets = GuestAbiInterproceduralAnalyzer.WithTransitiveCallers(
            GuestAbiContracts, modPatchedCallTargets);
        if (ModOverridableCallTargets.Count != 0)
        {
            Console.WriteLine(
                $"[translator] Mod-overridable direct-call targets: {modPatchedCallTargets.Count:N0} " +
                $"patched function(s) and {ModOverridableCallTargets.Count - modPatchedCallTargets.Count:N0} " +
                "caller(s) reaching them keep the full residency boundary.");
        }
    }

    // emission takes every body from the store
    public void ReleaseBodies() => _bufferedGuestFunctions?.Clear();
}
