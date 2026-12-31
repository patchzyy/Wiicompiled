using System;
using System.Collections.Generic;
using System.Linq;
using System.Text;
using Translator.Core.Analysis.Ssa;
using Translator.Core.Analysis;
using Translator.Core.Ir;
using Translator.Core.Lifting;
using Translator.Core.Analysis.Representation;
using Translator.Core.Representation;
using Translator.Core.Translation;

namespace Translator.Core.CodeGen;

/// <summary>
/// Conservative C++ emitter that writes guest registers directly through CpuContext.
/// Non-register temporaries still use ordinary local variables.
/// </summary>
public sealed partial class CxxLinearCodeGenerator
{
    /// <summary>
    /// <c>MKW_RESTRICT</c> tells the host compiler guest memory via <c>Memory::</c> cannot alias ctx, so
    /// resident locals stay in host registers. Restrict isn't part of the type, so forward decls use plain <c>CpuContext* ctx</c>.
    /// </summary>
    internal const string CpuContextDefinitionParameter = "CpuContext* MKW_RESTRICT ctx";

    /// <summary>
    /// Every translated body is defined under <c>MKW_TRANSLATED_BODY(name)</c> with
    /// <c>MKW_TRANSLATED_BODY_CALL</c> (System V on Windows x64, the plain public symbol elsewhere),
    /// so direct translated-to-translated calls skip the Win64 XMM6-XMM15/RSI/RDI saves.
    /// </summary>
    internal static string FunctionDefinitionSignature(string name) =>
        $"extern \"C\" void MKW_TRANSLATED_BODY_CALL MKW_TRANSLATED_BODY({name})({CpuContextDefinitionParameter})";

    /// <summary>A Win64-compatible public definition (the registry, host code and indirect callers enter here).</summary>
    internal static string PublicFunctionDefinitionSignature(string name) =>
        $"extern \"C\" void {name}({CpuContextDefinitionParameter})";

    /// <summary>Defines the public symbol entering the body; expands to nothing where the body is the public symbol.</summary>
    internal static string TranslatedEntryDefinition(string name) => $"MKW_TRANSLATED_ENTRY({name})";

    private readonly IGuestFunctionAbiProvider _guestAbiProvider;

    /// <summary>
    /// Reused scratch buffer for <c>EmitFunctionBody</c>, which emits a body up to three times
    /// (discovery, public entry, state-free fallback); checked out while in use so nested emission allocates its own.
    /// </summary>
    [ThreadStatic]
    private static StringBuilder? _reusableFunctionBodyBuilder;

    private const int FunctionBodyBuilderCapacity = 16 * 1024;

    public CxxLinearCodeGenerator(IGuestFunctionAbiProvider? guestAbiProvider = null)
    {
        _guestAbiProvider = guestAbiProvider ?? EmptyGuestFunctionAbiProvider.Instance;
    }

    /// <summary>
    /// Direct-call boundaries materialized by the body currently being emitted. The emitter is
    /// the authority here, replacing scanning emitted text for <c>InvokeDirectCpu</c>; recording
    /// is idempotent since a body can emit more than once (discovery, public entry, state-free fallback).
    /// </summary>
    [ThreadStatic]
    private static SortedSet<uint>? _emittedDirectCallTargets;

    private static void RecordEmittedDirectCallTarget(uint target) =>
        _emittedDirectCallTargets?.Add(target);

    /// <summary>
    /// Guest addresses appearing as an emitted <c>loc_XXXXXXXX</c> label (definition or goto
    /// target) in the body currently being emitted; replaces scanning emitted text to find a
    /// translated function's interior resume points.
    /// </summary>
    [ThreadStatic]
    private static SortedSet<uint>? _emittedLocalLabelAddresses;

    private static void RecordEmittedLocalLabel(string cxxLabel)
    {
        if (_emittedLocalLabelAddresses is null) return;
        const string prefix = "loc_";
        if (!cxxLabel.StartsWith(prefix, StringComparison.Ordinal)) return;
        if (uint.TryParse(
                cxxLabel.AsSpan(prefix.Length),
                System.Globalization.NumberStyles.HexNumber,
                System.Globalization.CultureInfo.InvariantCulture,
                out var address))
        {
            _emittedLocalLabelAddresses.Add(address);
        }
    }


    public CxxEmissionResult EmitWithFacts(uint entryPoint,
        SsaResult ssa,
        FunctionAbiClassification signature,
        RepresentationEnvironment types,
        bool emitModRegistration = false,
        uint modRegistrationPriority = 100,
        ulong modRegistrationModuleId = 1,
        IReadOnlySet<uint>? nonReturningCallTargets = null,
        IReadOnlySet<uint>? lrContinuationCallTargets = null,
        IReadOnlyDictionary<uint, GuestAbiContract>? guestAbiContracts = null,
        bool emitStateFreeLeafVariant = false,
        IReadOnlyDictionary<uint, GuestAbiContract>? stateFreeAbiContracts = null,
        IReadOnlyDictionary<uint, string>? stateFreeCallSymbols = null,
        IReadOnlyDictionary<GuestStateFreeCallSiteKey, GuestStateFreeCallVariant>? stateFreeCallSiteVariants = null,
        IReadOnlyList<GuestStateFreeCallVariant>? stateFreeEntryVariants = null,
        uint? moduleLinkBase = null,
        uint? moduleGuestBase = null,
        uint moduleLinkedCodeSize = 0,
        IReadOnlyDictionary<string, uint>? gqrEntryConstants = null,
        IReadOnlyDictionary<uint, byte>? gqrCalleeWriteMasks = null,
        bool gqrConstantsRequireRuntimeGuard = false,
        bool enableLeafAbiSpillElision = false,
        IReadOnlySet<uint>? modOverridableCallTargets = null,
        bool enableGpuFifoBurstCoalescing = true,
        IReadOnlyDictionary<string, uint>? gqrInvariants = null)
    {
        modOverridableCallTargets ??= new HashSet<uint>();
        nonReturningCallTargets ??= new HashSet<uint>();
        lrContinuationCallTargets ??= new HashSet<uint>();
        guestAbiContracts ??= new Dictionary<uint, GuestAbiContract>();
        stateFreeAbiContracts ??= new Dictionary<uint, GuestAbiContract>();
        stateFreeCallSymbols ??= new Dictionary<uint, string>();
        stateFreeCallSiteVariants ??= new Dictionary<GuestStateFreeCallSiteKey, GuestStateFreeCallVariant>();
        stateFreeEntryVariants ??= Array.Empty<GuestStateFreeCallVariant>();
        // Register-class selection is not a proof that guest ABI stack traffic
        // can be removed. Keep that semantic transform independently gated.
        var elideLeafAbiSpills = enableLeafAbiSpillElision;
        // GPR spill elision is not enabled in the C++ backend. Public indirect
        // entry can flow into resident/state-free bodies, so locally owning a
        // cached register is insufficient to prove that the complete public
        // call boundary preserves the PPC nonvolatile value.
        var leafGprStackFunction = ssa.Function;
        var leafStackFunction = elideLeafAbiSpills
            ? ElideLeafStackFprSaveRestore(leafGprStackFunction, types)
            : leafGprStackFunction;
        // A body that a callee can resume at any instruction label is entered on
        // paths the static CFG does not see. Facts carried from one guest
        // instruction to a later one do not hold on those paths, so the passes
        // that forward them stay off for it. Removing an overwritten psq stack
        // load also rests on a stack proof a resume can skip, and the load's
        // memory access is still observable then.
        var resumableBody = HasOutOfBandLocalEntry(leafStackFunction, nonReturningCallTargets, lrContinuationCallTargets);
        var func = ElideDeadPureLocalTemps(resumableBody
            ? leafStackFunction
            : ForwardStackWordsToFprLoads(
                ElideFctiwStackLowWordLoads(ElideOverwrittenPsqStackLoads(leafStackFunction), types), types));
        var isGuestCallFree = FunctionEligibleForLeafRegisterCache(func);
        var hasProvenKernelEntry = isGuestCallFree && gqrEntryConstants is { Count: > 0 };
        // Whole-program GQR invariants hold at every point, labels a resume can enter included,
        // once each unproven write to them carries its runtime check. A resumable body proves a
        // write from its own operand only, since a resume can skip the constant load before it.
        func = GqrConstantPropagation.EnforceInvariants(func, gqrInvariants, invariantsOnly: resumableBody);
        if (!resumableBody)
        {
            func = GqrConstantPropagation.Specialize(
                func, gqrEntryConstants, gqrCalleeWriteMasks,
                gqrConstantsRequireRuntimeGuard, invariants: gqrInvariants);
            if (isGuestCallFree && CanSpecializeFloatPairs(func))
            {
                func = GqrConstantPropagation.Specialize(
                    func, FloatPairEntry, requireRuntimeGuard: true);
            }
        }
        else
        {
            func = GqrConstantPropagation.Specialize(
                func, invariants: gqrInvariants, invariantsOnly: true);
        }
        var linkedAddressRemap = moduleLinkBase.HasValue && moduleGuestBase.HasValue && moduleLinkedCodeSize != 0
            ? new LinkedAddressRemap(moduleLinkBase.Value, moduleGuestBase.Value, moduleLinkedCodeSize, resumableBody)
            : null;
        // Call-free proven kernels amortize very small ranges. Ordinary functions
        // use the epoch-safe scalar form and a higher threshold to avoid adding
        // pointer locals for incidental field pairs. Range resolves and access pairs
        // are placed by the static CFG, so a resumable body keeps its plain accesses.
        if (!resumableBody)
        {
            func = GuestMemoryRangeLowering.Lower(
                func, minimumAccesses: hasProvenKernelEntry ? 2 : 8, ignoreDisabledPcTraces: true,
                scalarOnly: !hasProvenKernelEntry, packStackGprs: linkedAddressRemap is null);
        }
        var architecturalFunc = func;
        var guestAbiContract = GuestAbiContractAnalyzer.Analyze(architecturalFunc, guestAbiContracts);
        if (resumableBody)
        {
            // The analysis follows CFG paths only. A resume can read a register
            // past the write that path saw, so callers get a full fence instead.
            guestAbiContract = guestAbiContract with
            {
                GprReadBeforeWriteMask = uint.MaxValue,
                FprReadBeforeWriteMask = uint.MaxValue,
                CrReadBeforeWriteMask = byte.MaxValue,
                ReadsXerBeforeWrite = true,
                ReadsCtrBeforeWrite = true,
                ReadsLrBeforeWrite = true,
                ReadsFpscrBeforeWrite = true,
                GqrReadBeforeWriteMask = byte.MaxValue,
                HidReadBeforeWriteMask = byte.MaxValue,
                GprDefiniteWriteMask = 0,
                FprDefiniteWriteMask = 0,
                CrDefiniteWriteMask = 0,
                DefinitelyWritesXer = false,
                DefinitelyWritesCtr = false,
                DefinitelyWritesLr = false,
                DefinitelyWritesFpscr = false,
                GqrDefiniteWriteMask = 0,
                HidDefiniteWriteMask = 0,
                BoundaryFlags = guestAbiContract.BoundaryFlags | GuestCallBoundaryFlags.RequiresCompleteContext
            };
        }
        var cfg = IrCfg.Build(func);
        // Condition-flag elision is planned once against the final IR so every
        // emission of this body (recording pass, public entry, state-free
        // fallback) suppresses exactly the same instruction positions.
        var flagElision = PlanFlagElision(
            func, cfg, types, guestAbiContracts, modOverridableCallTargets,
            nonReturningCallTargets, lrContinuationCallTargets);
        // Flattened once per function: the emitter used to hash a (block, index)
        // tuple for every instruction of every emission of this body.
        var suppressedInstructionMasks = BuildSuppressedInstructionMasks(func, flagElision);
        var cxxName = SanitizeIdentifier(signature.Name);
        var leafPreservedFprMask = LeafStackPreservedFprMask(architecturalFunc);
        var nonvolatileFprWriteMask = FunctionNonvolatileFprWriteMask(architecturalFunc) & ~leafPreservedFprMask;
        var preservesNonvolatileFprs = nonvolatileFprWriteMask == 0;
        var stackFacts = StackAddressFacts.Build(func, trustRegisterCopies: !resumableBody);
        // Register residency supersedes the leaf register cache (localizes state via the
        // expression layer instead of rewriting text, and covers non-leaf bodies too);
        // residency owns every primary body, so the text-rewriting cache survives only for the state-free clone below.
        var residencyOwnsPrimaryBody = !emitStateFreeLeafVariant;
        var cachedRegisters = emitStateFreeLeafVariant
            ? CollectLeafRegisterCacheRegisters(func, _guestAbiProvider, guestAbiContracts)
            : LeafRegisterCache.Empty;
        var registerCacheInitializers = !cachedRegisters.IsEmpty
            ? BuildLeafRegisterCacheInitializers(
                func, cfg, cachedRegisters, _guestAbiProvider, guestAbiContract,
                emitStateFreeLeafVariant ? guestAbiContracts : null)
            : LeafRegisterCacheInitializers.Empty;
        var sb = new StringBuilder();
        sb.AppendLine("#include <cstdint>");
        sb.AppendLine("#include \"guest_abi/guest_abi.h\"");
        sb.AppendLine();

        var forwardDecls = CollectCallTargets(func)
            .Select(FormatSymbol)
            .Where(t => t.StartsWith("func_", StringComparison.OrdinalIgnoreCase) && !string.Equals(t, cxxName, StringComparison.Ordinal) && !TryParseAddress(t, out _))
            .Distinct(StringComparer.OrdinalIgnoreCase)
            .ToList();

        foreach (var target in forwardDecls.OrderBy(t => t, StringComparer.OrdinalIgnoreCase))
        {
            sb.AppendLine($"extern \"C\" void {target}(CpuContext* ctx);");
        }
        if (forwardDecls.Count > 0)
        {
            sb.AppendLine();
        }

        var implementationName = cxxName;
        foreach (var target in guestAbiContract.DirectCallTargets.Where(stateFreeCallSymbols.ContainsKey))
        {
            if (!stateFreeAbiContracts.TryGetValue(target, out var stateFreeContract))
                continue;
            AppendStateFreeResultDeclaration(sb, target, stateFreeContract);
            sb.AppendLine($"extern \"C\" {StateFreeReturnType(target, stateFreeContract)} {StateFreeCallingConvention(stateFreeContract)}{stateFreeCallSymbols[target]}({StateFreeParameterList(stateFreeContract, includeNames: false)});");
        }
        foreach (var variant in stateFreeCallSiteVariants.Values
                     .DistinctBy(static variant => variant.Symbol, StringComparer.Ordinal)
                     .OrderBy(static variant => variant.Symbol, StringComparer.Ordinal))
        {
            AppendStateFreeResultDeclaration(sb, variant.Target, variant.Contract);
            sb.AppendLine($"extern \"C\" {StateFreeReturnType(variant.Target, variant.Contract)} {StateFreeCallingConvention(variant.Contract)}{variant.Symbol}({StateFreeParameterList(variant.Contract, includeNames: false)});");
        }
        if (guestAbiContract.DirectCallTargets.Any(stateFreeCallSymbols.ContainsKey)) sb.AppendLine();
        // Collect and declare only non-register local variables (temporaries)
        var locals = CollectNonRegisterLocals(func);
        var orderedLocals = locals.OrderBy(x => x, StringComparer.Ordinal).ToArray();
        var guestRangeResolves = func.Blocks.SelectMany(static block => block.Instructions)
            .OfType<IrResolveGuestMemoryRange>()
            .GroupBy(static resolve => resolve.Destination, StringComparer.Ordinal)
            .Select(static group => group.First())
            .OrderBy(static resolve => resolve.Destination, StringComparer.Ordinal)
            .ToArray();
        var gqrEntryGuards = CollectGqrEntryGuards(func);

        var labelNames = func.Blocks.ToDictionary(b => b.Label, b => SanitizeLabel(b.Label), StringComparer.OrdinalIgnoreCase);
        var instructionContinuationLabels = new Dictionary<uint, string>();
        var continuationCallCount = func.Blocks.Sum(block =>
        {
            var term = block.Instructions.LastOrDefault();
            var emittedInstructionCount = term is IrBranch or IrJump or IrReturn or IrJumpTable or IrUndefined
                ? Math.Max(0, block.Instructions.Count - 1)
                : block.Instructions.Count;
            var suppressed = suppressedInstructionMasks.TryGetValue(block.Label, out var mask) ? mask : null;
            return Enumerable.Range(0, emittedInstructionCount).Count(index =>
            {
                if ((suppressed is not null && index < suppressed.Length && suppressed[index]) ||
                    block.Instructions[index] is not IrCall call ||
                    !TryParseAddress(call.Target, out var target) ||
                    TryGetInlineGuestThunkSpec(target, out _))
                {
                    return false;
                }

                return nonReturningCallTargets.Contains(target) ||
                    (lrContinuationCallTargets.Contains(target) &&
                     TryGetLocalFallthroughLr(block.Instructions, index, nonReturningCallTargets, lrContinuationCallTargets).HasValue);
            });
        });
        // Labels remain available for every recognized continuation target.
        // Sharing the terminal dispatcher is narrower: it only applies when
        // more than one emitted call can actually jump there.
        var needsInstructionContinuationLabels = func.Blocks
            .SelectMany(static block => block.Instructions)
            .OfType<IrCall>()
            .Any(call =>
                TryParseAddress(call.Target, out var target) &&
                (nonReturningCallTargets.Contains(target) || lrContinuationCallTargets.Contains(target)));
        if (needsInstructionContinuationLabels)
        {
            foreach (var trace in func.Blocks.SelectMany(static block => block.Instructions).OfType<IrTracePpc>())
            {
                var irLabel = $"0x{trace.Address:X8}";
                if (!labelNames.ContainsKey(irLabel))
                {
                    var cxxLabel = SanitizeLabel(irLabel);
                    labelNames.Add(irLabel, cxxLabel);
                    instructionContinuationLabels.TryAdd(trace.Address, cxxLabel);
                }
            }
        }
        var continuationLabelStarts = new Dictionary<string, Dictionary<int, string>>(StringComparer.OrdinalIgnoreCase);
        foreach (var block in func.Blocks)
        {
            if (MapContinuationLabelsToInstructionStarts(block.Instructions, instructionContinuationLabels) is { } starts)
            {
                continuationLabelStarts[block.Label] = starts;
            }
        }
        // a resume can enter after a proving load, so only use local facts in ordinary bodies.
        var knownSingleFacts = resumableBody || needsInstructionContinuationLabels
            ? KnownSingleFprFacts.None
            : ComputeKnownSingleFprFacts(func, cfg, guestAbiContracts, modOverridableCallTargets, _guestAbiProvider);
        var extendedMoves = new HashSet<IrInstruction>(ReferenceEqualityComparer.Instance);
        var (nativeSingles, nativePairs, savedPs1, copiedPs1, extendedPs1) =
            CollectNativeFprs(func, knownSingleFacts, extendedMoves);
        uint scalarInputs = 0;
        if (extendedPs1 != 0 && func.Blocks.Count > 1 &&
            _guestAbiProvider.TryGetGuestFunctionAbi($"func_{entryPoint:X8}", out var entryAbi))
        {
            foreach (var name in entryAbi.ScalarFloatArgumentRegisters)
                scalarInputs |= FprBit(name);
        }
        var pairedFlow = ComputePairedFlowStates(
            func, cfg, _guestAbiProvider, extendedMoves,
            continuationLabelStarts.ToDictionary(
                static pair => pair.Key,
                static pair => (IReadOnlySet<int>)pair.Value.Keys.ToHashSet(),
                StringComparer.OrdinalIgnoreCase));
        var pairedIn = pairedFlow.In;
        var pairedOut = pairedFlow.Out;
        var pairedEdgeLiveness = ComputeRegisterLiveness(
            func, cfg,
            new LeafRegisterCache(
                new SortedSet<int>(), new SortedSet<int>(Enumerable.Range(0, 32)),
                new SortedSet<int>(), new SortedSet<int> { 1 }),
            _guestAbiProvider);
        var guestJumpReturns = FindGuestJumpReturns(func);
        // A resume can jump to any label from any continuation call site. Each
        // label keeps the paired state its CFG predecessors give it, and the
        // dispatch converts the call site's state to that one, the same way a
        // CFG edge into the label would.
        Dictionary<string, HashSet<string>>? resumeLabelPairedStates = null;
        if (needsInstructionContinuationLabels || guestJumpReturns.Length != 0)
        {
            resumeLabelPairedStates = new Dictionary<string, HashSet<string>>(StringComparer.Ordinal);
            foreach (var block in func.Blocks)
            {
                resumeLabelPairedStates[labelNames[block.Label]] = pairedIn[block.Label];
            }
            foreach (var (blockLabel, starts) in continuationLabelStarts)
            {
                foreach (var (index, label) in starts)
                {
                    resumeLabelPairedStates[label] = pairedFlow.Before[(blockLabel, index)];
                }
            }
        }
        // The shared dispatcher cannot know which call site it came from, so it
        // is only used when every target label expects scalar FPRs.
        var shareLrContinuationDispatch = continuationCallCount > 1 &&
            (resumeLabelPairedStates?.Values.All(static state => state.Count == 0) ?? true);
        savedPs1 |= copiedPs1 & pairedFlow.PackedMoveDestinations;
        var nextBlockLabels = BuildNextBlockLabelMap(func);
        var addresses = BuildAddressFacts(func);
        // Burst coalescing is planned once against the final IR so every
        // emission of this body sees the same runs and the same buffer names. A
        // resume into the middle of a burst would flush slots it never wrote.
        var gpuFifoBurstPlan = BuildGpuFifoBurstPlan(
            func, addresses.Constants, enableGpuFifoBurstCoalescing && !needsInstructionContinuationLabels);
        // The state-free clone is derived by rewriting this body's text, and it
        // rewrites the ctx-carrying PSQ helper spellings into the explicit-state
        // ones. Hoisting changes those spellings, so leave it off for the bodies
        // that clone is made from. A resume label can sit past a reload, so a
        // resumable body reads its GQRs at each use.
        var hoistedGqrIndices = CollectHoistableGqrIndices(
            func, stackFacts, !emitStateFreeLeafVariant && !resumableBody);
        var allowStackQuads = !resumableBody && !needsInstructionContinuationLabels && linkedAddressRemap is null;
        var allowStackFprs = allowStackQuads && !emitStateFreeLeafVariant;
        var stackRanges = guestRangeResolves.Length != 0 ? FindStackRanges(func, allowStackQuads, allowStackFprs) : null;
        // The complete function body is produced by this local function so it
        // can be emitted more than once with a different residency mode. The
        // inputs above are all deterministic and immutable from here on, so two
        // invocations with the same residency produce identical text.
        // A resumable body is entered on edges the CFG liveness does not see, so its calls keep the
        // contract-wide boundary.
        var directCallLiveAfter = PlanDirectCallLiveAfter(
            func, guestAbiContracts, modOverridableCallTargets, suppressedInstructionMasks, flagElision,
            enabled: !resumableBody && !needsInstructionContinuationLabels && continuationCallCount == 0);
        var exitRestoredGprMask = PlanExitRestoredGprMask(
            func, cfg,
            enabled: residencyOwnsPrimaryBody && !resumableBody && !needsInstructionContinuationLabels &&
                     continuationCallCount == 0);
        var emittedDirectCallTargets = new SortedSet<uint>();
        var emittedLocalLabelAddresses = new SortedSet<uint>();
        string EmitFunctionBody(RegisterResidency? residency, int bufferBaseLength, bool discardResult = false)
        {
            var previousResidency = _activeResidency;
            var previousDirectCallTargets = _emittedDirectCallTargets;
            var previousLocalLabels = _emittedLocalLabelAddresses;
            var previousFifoBurstSlot = _activeGpuFifoBurstSlot;
            var previousHoistedGqrIndices = _hoistedGqrIndices;
            var previousExitRestoredGprMask = _exitRestoredGprMask;
            var previousNativeFprs = _nativeFprs;
            var previousGuestJumpReturns = _guestJumpReturns;
            _guestJumpReturns = guestJumpReturns;
            _nativeFprs = (nativeSingles | nativePairs) != 0
                ? new NativeFprs(nativeSingles, nativePairs, func, cfg, knownSingleFacts, pairedFlow, flagElision)
                : null;
            _exitRestoredGprMask = exitRestoredGprMask;
            var previousFlatReadStoreProofs = _flatReadStoreProofs;
            _activeResidency = residency;
            _emittedDirectCallTargets = emittedDirectCallTargets;
            _emittedLocalLabelAddresses = emittedLocalLabelAddresses;
            _activeGpuFifoBurstSlot = null;
            _hoistedGqrIndices = hoistedGqrIndices;
            var body = _reusableFunctionBodyBuilder ?? new StringBuilder(FunctionBodyBuilderCapacity);
            _reusableFunctionBodyBuilder = null;
            try
            {
                body.AppendLine("{");
                if (guestJumpReturns.Length != 0) AppendGuestJumpEntry(body);
                foreach (var local in orderedLocals)
                {
                    var representation = types.Get(local);
                    var type = RepresentationFormatter.ToCxx(representation);
                    var initValue = RepresentationFormatter.DefaultValue(representation);
                    var valueSuffix = string.IsNullOrWhiteSpace(initValue) ? string.Empty : $" = {initValue}";
                    // ABI preservation locals stay in the native stack frame on purpose: a
                    // callee-saved host register would raise pressure in exactly the call-heavy
                    // paths this targets, and a volatile slot still beats guest address translation + byte swapping.
                    var qualifier = local.StartsWith("abi_saved_lr_", StringComparison.Ordinal)
                        ? "volatile "
                        : string.Empty;
                    body.AppendLine($"    {qualifier}{type} {local}{valueSuffix};");
                }
                foreach (var resolve in guestRangeResolves)
                {
                    body.AppendLine($"    uint8_t* {resolve.Destination} = nullptr;");
                }
                for (var fpr = 0; fpr < 32; fpr++)
                {
                    if ((nativeSingles & (1u << fpr)) != 0)
                        body.AppendLine($"    float {SingleName(fpr)}{{}};");
                    if ((nativePairs & (1u << fpr)) != 0)
                        body.AppendLine($"    PpcPairVec {PairName(fpr)}{{}};");
                    if ((savedPs1 & (1u << fpr)) != 0)
                        body.AppendLine($"    {((extendedPs1 & (1u << fpr)) != 0 ? "PpcExtendedPs1" : "float")} {Ps1Name(fpr)}{{}};");
                }
                foreach (var guard in gqrEntryGuards)
                {
                    body.AppendLine($"    const bool {GqrEntryGuardName(guard.Index, guard.Value)} = ctx->gqr[{guard.Index}u] == 0x{guard.Value:X8}u;");
                }
                foreach (var run in gpuFifoBurstPlan.Runs)
                {
                    body.AppendLine(run.IsCommand
                        ? $"    uint32_t {run.BufferName}[3];"
                        : $"    uint8_t {run.BufferName}[{run.TotalBytes}];");
                }
                if (orderedLocals.Length > 0 || guestRangeResolves.Length > 0 ||
                    gqrEntryGuards.Count > 0 || gpuFifoBurstPlan.Runs.Count > 0)
                {
                    body.AppendLine();
                }
                if (residency is not null)
                {
                    var beforeEntryLoads = body.Length;
                    residency.AppendEntryLoads(body);
                    if (body.Length != beforeEntryLoads)
                    {
                        body.AppendLine();
                    }
                }
                EmitHoistedGqrPrologue(body, hoistedGqrIndices);

                if (guestJumpReturns.Length != 0) AppendGuestJumpDispatch(body, guestJumpReturns);
                body.AppendLine($"    goto {labelNames[func.EntryLabel]};");
                body.AppendLine();

                for (var blockIndex = 0; blockIndex < func.Blocks.Count; ++blockIndex)
                {
                    var block = func.Blocks[blockIndex];
                    var localConstants = new Dictionary<string, uint>(StringComparer.OrdinalIgnoreCase);
                    var label = labelNames[block.Label];
                    RecordEmittedLocalLabel(label);
                    _activeResidency?.BeginBlock(block.Label);
                    _nativeFprs?.BeginBlock(blockIndex);
                    body.AppendLine($"{label}:");
                    body.AppendLine("{");
                    if (!resumableBody && !emitStateFreeLeafVariant && linkedAddressRemap is null)
                    {
                        EmitByteCopyPrefix(func.Blocks, blockIndex, body, types);
                        EmitSqrtPrefix(func.Blocks, blockIndex, body, types);
                    }
                    var fprState = knownSingleFacts.StateIn(block.Label);
                    var localPaired = new Dictionary<string, bool>(StringComparer.OrdinalIgnoreCase);
                    if (pairedIn.TryGetValue(block.Label, out var pairedAtEntry))
                    {
                        foreach (var reg in pairedAtEntry)
                        {
                            localPaired[reg] = true;
                        }
                    }

                    var term = block.Instructions.LastOrDefault();
                    var nonTerminatorCount = term is IrBranch or IrJump or IrReturn or IrJumpTable or IrUndefined
                        ? Math.Max(0, block.Instructions.Count - 1)
                        : block.Instructions.Count;
                    // Per-target call counter for this block. It replaces an
                    // O(n^2) rescan of the prefix and must therefore advance for
                    // every call position the rescan used to see, including the
                    // ones the flag-elision plan suppresses below.
                    var directCallOrdinals = new Dictionary<string, int>(StringComparer.Ordinal);
                    var blockSuppressed = suppressedInstructionMasks.TryGetValue(block.Label, out var suppressedMask)
                        ? suppressedMask
                        : null;
                    continuationLabelStarts.TryGetValue(block.Label, out var continuationLabelsByStart);
                    // A resumed body can enter mid-block, after the proving load.
                    _flatReadStoreProofs = resumeLabelPairedStates is null
                        ? FlatReadStoreProofs.Build(block.Instructions, nonTerminatorCount, blockSuppressed, types, addresses, stackFacts)
                        : null;

                    var stackFallbackEnd = -1;
                    for (var i = 0; i < nonTerminatorCount; i++)
                    {
                        if (continuationLabelsByStart is not null &&
                            continuationLabelsByStart.TryGetValue(i, out var continuationLabel))
                        {
                            // A resume reaches this label from another call site
                            // in the state the flow gives it, so the fallthrough is
                            // brought to that same state.
                            var labelPaired = resumeLabelPairedStates![continuationLabel];
                            EmitConvertPairedState(body, "    ", localPaired, labelPaired);
                            localPaired.Clear();
                            foreach (var reg in labelPaired)
                            {
                                localPaired[reg] = true;
                            }
                            RecordEmittedLocalLabel(continuationLabel);
                            body.AppendLine($"{continuationLabel}: ;");
                        }

                        // Advanced for every position, suppressed ones included, so it
                        // tracks the same transfer the analysis applied.
                        var before = fprState;
                        fprState = knownSingleFacts.Transfer(block.Instructions[i], fprState);

                        var directCallOrdinal = -1;
                        if (block.Instructions[i] is IrCall ordinalCall)
                        {
                            directCallOrdinals.TryGetValue(ordinalCall.Target, out var priorCalls);
                            directCallOrdinals[ordinalCall.Target] = priorCalls + 1;
                            directCallOrdinal = priorCalls;
                        }

                        if (blockSuppressed is not null && i < blockSuppressed.Length && blockSuppressed[i])
                        {
                            // Provably dead condition-flag or link-register
                            // traffic. The constant tracker still observes it so
                            // address folding is unchanged.
                            if (linkedAddressRemap is not null)
                                UpdateKnownUIntConstants(block.Instructions[i], localConstants);
                            continue;
                        }

                        var localFallthroughLr = TryGetLocalFallthroughLr(block.Instructions, i, nonReturningCallTargets, lrContinuationCallTargets);
                        // State-free bodies are cloned after register caching and lose their
                        // direct-call fallbacks, so this initial emission (which must stay a
                        // genuine CpuContext fallback) only requests cache-boundary sync for the legacy resident ABI.
                        var inlineGuestThunkStackBase = block.Instructions[i] is IrCall &&
                            HasLocallyProvenStackFrameBase(block.Instructions, i, stackFacts);
                        _activeGpuFifoBurstSlot = gpuFifoBurstPlan.Slot(block.Label, i);
                        _knownSingleFprsBefore = before.Values;
                        _ps1Before = (before.Local,
                            before.DefinedPs1 & savedPs1, before.SeparatePs1 & savedPs1);
                        _nativeFprs?.BeginInstruction(body, block.Instructions[i], fprState.Values);
                        _directCallLiveAfter = directCallLiveAfter is not null &&
                                               directCallLiveAfter.TryGetValue((block.Label, i), out var liveAfterCall)
                            ? liveAfterCall
                            : null;
                        try
                        {
                            if (allowStackQuads && i > stackFallbackEnd)
                            {
                                stackFallbackEnd = block.Instructions[i] switch
                                {
                                    IrStore { SizeBytes: 8 } or IrResolvedStore { SizeBytes: 8 } when allowStackFprs =>
                                        BeginStackFprSave(block.Instructions, i, stackRanges, localPaired, stackFacts, body, types),
                                    IrResolvedLoad { SizeBytes: 8 } when allowStackFprs && stackRanges is not null =>
                                        BeginStackFprRestore(block.Instructions, i, stackRanges, body, types),
                                    IrResolvedLoadPair or IrResolvedStorePair when stackRanges is not null =>
                                        BeginStackGprGroup(block.Instructions, i, stackRanges, body, types),
                                    _ => -1
                                };
                            }
                            var depth = i <= stackFallbackEnd ? 2 : 1;
                            if (extendedMoves.Count != 0 && extendedMoves.Contains(block.Instructions[i]))
                            {
                                EmitExtendedMove(block.Instructions[i], body, IndentPad(depth), types, localPaired, savedPs1);
                            }
                            else
                            {
                                EmitInstruction(block.Label, directCallOrdinal, block.Instructions[i], body, bufferBaseLength, depth, cfg, labelNames, types, signature, localPaired, _guestAbiProvider, addresses, localConstants, linkedAddressRemap, nonReturningCallTargets, lrContinuationCallTargets, stackFacts, inlineGuestThunkStackBase, localFallthroughLr, guestAbiContracts, stateFreeAbiContracts, stateFreeCallSymbols, stateFreeCallSiteVariants, modOverridableCallTargets, shareLrContinuationDispatch, resumeLabelPairedStates, stackRanges,
                                    i > 0 ? block.Instructions[i - 1] as IrBinary : null);
                                if (savedPs1 != 0)
                                {
                                    var writes = LaneWrites(block.Instructions[i], guestAbiContracts, modOverridableCallTargets).Both;
                                    EmitPs1Writes(body, writes & savedPs1, fprState.Values, nativeSingles, nativePairs);
                                }
                            }
                        }
                        finally
                        {
                            _activeGpuFifoBurstSlot = null;
                            _nativeFprs?.EndInstruction();
                            _knownSingleFprsBefore = KnownSingleFprs.None;
                            _ps1Before = default;
                            _directCallLiveAfter = null;
                        }
                        if (linkedAddressRemap is not null)
                            UpdateKnownUIntConstants(block.Instructions[i], localConstants);
                        if (i == stackFallbackEnd) body.AppendLine("    }");
                        if (gpuFifoBurstPlan.Completion(block.Label, i) is { } completedBurst)
                        {
                            var buffer = completedBurst.BufferName;
                            body.AppendLine(completedBurst.IsCommand
                                ? $"    GX_HLE_FIFO_WriteCommand({buffer}[0], {buffer}[1], {buffer}[2]);"
                                : $"    GX_HLE_FIFO_WriteBurst({buffer}, {completedBurst.TotalBytes}u);");
                        }
                        EmitHoistedGqrReloads(body, "    ", block.Instructions[i], hoistedGqrIndices, gqrCalleeWriteMasks);
                    }

                    _nativeFprs?.EndBlock(body, blockIndex, fprState);
                    (uint Missing, uint PackedInputs) MissingPs1(string target)
                    {
                        var next = knownSingleFacts.StateIn(target);
                        var missing = savedPs1 & next.DefinedPs1 & ~fprState.DefinedPs1;
                        var packed = missing & next.WidePs1 & ~(fprState.DefinedPs0 | scalarInputs) & (VolatileFprs & ~1u);
                        if (packed != 0 && pairedEdgeLiveness.In.TryGetValue(target, out var live))
                        {
                            for (var bit = 1; bit <= 13; ++bit)
                                if (!live.Contains(FprRegisterName(bit))) packed &= ~(1u << bit);
                        }
                        return (missing, packed);
                    }
                    switch (term)
                    {
                        case IrUndefined undef:
                            EmitInstruction(block.Label, -1, undef, body, bufferBaseLength, 1, cfg, labelNames, types, signature, localPaired, _guestAbiProvider, addresses, localConstants, linkedAddressRemap, nonReturningCallTargets, lrContinuationCallTargets, stackFacts, inlineGuestThunkStackBase: false, localFallthroughLr: null, guestAbiContracts, stateFreeAbiContracts, stateFreeCallSymbols, stateFreeCallSiteVariants, modOverridableCallTargets, shareLrContinuationDispatch, resumeLabelPairedStates);
                            AppendExitFlush(body, "    ");
                            body.AppendLine("    return;");
                            break;

                        case IrReturn ret:
                            EmitUnpackReturn(body, "    ", localPaired);
                            AppendExitFlush(body, "    ");
                            body.AppendLine("    return;");
                            break;

                        case IrJump jump:
                            EmitNormalizePairedStateOnEdge(body, "    ", block.Label, jump.TargetLabel, pairedOut, pairedIn, resumableBody ? null : pairedEdgeLiveness.In, MissingPs1(jump.TargetLabel));
                            EmitGotoUnlessFallthrough(body, "    ", block.Label, jump.TargetLabel, nextBlockLabels, labelNames, signature.Name);
                            break;

                        case IrBranch br:
                            var trueLabel = RequireLabel(br.TrueLabel, labelNames, block.Label, signature.Name);
                            var falseLabel = RequireLabel(br.FalseLabel, labelNames, block.Label, signature.Name);
                            var hasFused = flagElision.FusedBranches.TryGetValue(block.Label, out var fusedCompare);
                            var cond = hasFused
                                ? FusedConditionExpression(fusedCompare!, types, localPaired)
                                : ToCondition(br.Condition, br.ConditionRegister, types);
                            // The false edge is often pure fallthrough with no
                            // representation normalization, which used to emit an
                            // empty "} else {}". Build it first and keep the else
                            // only when it actually carries something.
                            var falseEdge = new StringBuilder();
                            EmitFusedCrEdge(falseEdge, fusedCompare, FusedCrMaterializeEdge.False, types, localPaired);
                            EmitNormalizePairedStateOnEdge(falseEdge, "        ", block.Label, br.FalseLabel, pairedOut, pairedIn, resumableBody ? null : pairedEdgeLiveness.In, MissingPs1(br.FalseLabel));
                            EmitGotoUnlessFallthrough(falseEdge, "        ", block.Label, br.FalseLabel, nextBlockLabels, labelNames, signature.Name);
                            body.AppendLine($"    if ({cond}) {{");
                            EmitFusedCrEdge(body, fusedCompare, FusedCrMaterializeEdge.True, types, localPaired);
                            EmitNormalizePairedStateOnEdge(body, "        ", block.Label, br.TrueLabel, pairedOut, pairedIn, resumableBody ? null : pairedEdgeLiveness.In, MissingPs1(br.TrueLabel));
                            EmitGotoUnlessFallthrough(body, "        ", block.Label, br.TrueLabel, nextBlockLabels, labelNames, signature.Name);
                            if (falseEdge.Length != 0)
                            {
                                body.AppendLine("    } else {");
                                body.Append(falseEdge);
                            }
                            body.AppendLine("    }");
                            break;

                        case IrJumpTable table:
                            var selectorExpr = IndirectBranchTarget(IrValue.Register(table.Selector), types);
                            body.AppendLine($"    switch ({selectorExpr}) {{");
                            foreach (var jt in table.Cases)
                            {
                                var caseLabel = RequireLabel(jt.TargetLabel, labelNames, block.Label, signature.Name);
                                body.AppendLine($"    case 0x{jt.TargetAddress:X8}u:");
                                EmitNormalizePairedStateOnEdge(body, "        ", block.Label, jt.TargetLabel, pairedOut, pairedIn, resumableBody ? null : pairedEdgeLiveness.In, MissingPs1(jt.TargetLabel));
                                body.AppendLine($"        goto {caseLabel};");
                                body.AppendLine("        break;");
                            }
                            body.AppendLine("    default:");
                            // Unlisted selectors leave this frame through the
                            // dispatcher: publish the locals and never write
                            // them back afterwards.
                            AppendExitFlush(body, "        ");
                            // the selector can also land in this function, past the listed cases
                            EmitUnpackRegisters(body, "        ", AllFloatRegisters, localPaired);
                            body.AppendLine($"        InvokeIndirectJump({selectorExpr}, ctx);");
                            body.AppendLine("        return;");
                            body.AppendLine("    }");
                            break;

                        default:
                            // Fallthrough to next block if present.
                            var succ = cfg.Successors(block.Label).FirstOrDefault();
                            if (!string.IsNullOrWhiteSpace(succ))
                            {
                                EmitNormalizePairedStateOnEdge(body, "    ", block.Label, succ!, pairedOut, pairedIn, resumableBody ? null : pairedEdgeLiveness.In, MissingPs1(succ!));
                                EmitGotoUnlessFallthrough(body, "    ", block.Label, succ!, nextBlockLabels, labelNames, signature.Name);
                            }
                            else
                            {
                                // An indirect jump already published the locals
                                // and returned; the trailing return below is
                                // unreachable and must not write them back.
                                if (term is not IrIndirectJump)
                                {
                                    EmitUnpackReturn(body, "    ", localPaired);
                                    AppendExitFlush(body, "    ");
                                }
                                body.AppendLine("    return;");
                            }
                            break;
                    }

                    body.AppendLine("}");
                    body.AppendLine();
                }

                if (shareLrContinuationDispatch)
                {
                    // Every call site has already reloaded the callee's state.
                    // Keep the complete local target set, but emit it only once.
                    body.AppendLine("    return;");
                    body.AppendLine("lr_continuation_dispatch:");
                    EmitLocalLrContinuationDispatch(body, "    ", labelNames);
                    body.AppendLine($"    if (TranslatedFunctionRegistry::FindByAddressPtr({LrBranchTarget}) != nullptr) {{");
                    body.AppendLine($"        InvokeIndirectCpu({LrBranchTarget}, ctx);");
                    body.AppendLine("    }");
                    body.AppendLine("    return;");
                }
                if (guestJumpReturns.Length != 0) AppendGuestJumpExit(body);
                body.Append('}');
                // The residency discovery pass only exists for its side effects
                // on the recorder; materializing its text costs a full copy of
                // the largest string this translator builds.
                return discardResult ? string.Empty : body.ToString();
            }
            finally
            {
                body.Clear();
                _reusableFunctionBodyBuilder = body;
                _activeResidency = previousResidency;
                _emittedDirectCallTargets = previousDirectCallTargets;
                _emittedLocalLabelAddresses = previousLocalLabels;
                _activeGpuFifoBurstSlot = previousFifoBurstSlot;
                _hoistedGqrIndices = previousHoistedGqrIndices;
                _exitRestoredGprMask = previousExitRestoredGprMask;
                _nativeFprs = previousNativeFprs;
                _guestJumpReturns = previousGuestJumpReturns;
                _flatReadStoreProofs = previousFlatReadStoreProofs;
            }
        }

        // Discovery pass: emit the body once with a recording residency to observe every register the emitter
        // really formats (inline EABI thunks read r11 with no IR operand; raw branch conditions reference CR/CTR
        // as plain text), then discard the result. The buffer offset below matters because call-site temporaries
        // uniquify themselves by position in the translation unit.
        sb.AppendLine(TranslatedEntryDefinition(implementationName));
        var bodyBufferBaseLength = sb.Length +
            FunctionDefinitionSignature(implementationName).Length +
            Environment.NewLine.Length;
        RegisterResidency? residency = null;
        {
            // A body that can resume through a local LR-continuation label has CFG edges the dirty-register
            // analysis does not model, so it keeps the write-back-everything-written behaviour.
            var recorder = RegisterResidency.CreateRecorder(func.EntryLabel, conservative: continuationCallCount > 0 || guestJumpReturns.Length != 0);
            EmitFunctionBody(recorder, bodyBufferBaseLength, discardResult: true);
            var discovered = recorder.Snapshot(
                !resumableBody && !needsInstructionContinuationLabels ? cfg : null,
                residencyOwnsPrimaryBody ? ~exitRestoredGprMask : 0);
            // Even a call-only wrapper must validate outputs, unlike the guarded state-free clone.
            if (!discovered.IsEmpty || guestAbiContract.DirectCallTargets.Count != 0)
            {
                RequireResidencyNamesAreFree(
                    discovered,
                    entryPoint,
                    orderedLocals
                        .Concat(guestRangeResolves.Select(static resolve => resolve.Destination))
                        .Concat(gqrEntryGuards.Select(static guard => GqrEntryGuardName(guard.Index, guard.Value))));
                residency = discovered;
            }
        }

        sb.AppendLine(FunctionDefinitionSignature(implementationName));
        sb.AppendLine(EmitFunctionBody(residencyOwnsPrimaryBody ? residency : null, bodyBufferBaseLength));

        var aliasName = $"func_{entryPoint:X8}";
        if (!emitModRegistration && !cxxName.Equals(aliasName, StringComparison.OrdinalIgnoreCase))
        {
            sb.AppendLine();
            sb.AppendLine(PublicFunctionDefinitionSignature(aliasName));
            sb.AppendLine("{");
            sb.AppendLine($"    {cxxName}(ctx);");
            sb.AppendLine("}");
        }

        sb.AppendLine();
        var guestAbiMarker = GeneratedMarkers.GuestAbi(guestAbiContract);
        sb.AppendLine($"// {guestAbiMarker}");
        // Registration is translator-internal, not code: real registration happens via the shard emitter's bulk
        // registration TUs. This survives only as a marker comment (matching RECOMP_GUEST_ABI's shape) that the
        // shard emitter and dispatch profile parse out, then strip when composing a compiled shard.
        CxxBuildRegistrationFacts? registration = null;
        if (emitModRegistration)
        {
            var prettyName = EscapeCxxStringLiteral(signature.Name);
            sb.AppendLine(GeneratedMarkers.ModRegistration(
                entryPoint,
                cxxName,
                prettyName,
                preservesNonvolatileFprs,
                nonvolatileFprWriteMask,
                modRegistrationPriority,
                modRegistrationModuleId));
        }
        else
        {
            sb.AppendLine(GeneratedMarkers.BaseRegistration(
                entryPoint, cxxName, preservesNonvolatileFprs, nonvolatileFprWriteMask));
            registration = new CxxBuildRegistrationFacts(
                cxxName, preservesNonvolatileFprs, nonvolatileFprWriteMask);
        }

        var code = sb.ToString();
        GuestStateFreeEmissionFacts? stateFreeFacts = null;
        var stateFreeVariantFacts = new List<GuestStateFreeEmissionFacts>();
        // The state-free clone is derived by rewriting this register-cached body's text, so the ordinary
        // CpuContext body must be captured here, before caching is applied, since it's also the mandatory
        // fallback for mod overrides and unavailable descendants. It's re-emitted with residency and swapped
        // in after the clone is produced.
        var ordinaryStateFreeFallbackBody = emitStateFreeLeafVariant
            ? (residency is not null
                ? EmitFunctionBody(residency, bodyBufferBaseLength)
                : ExtractFunctionBody(code, implementationName))
            : null;
        if (!cachedRegisters.IsEmpty)
        {
            code = ApplyLeafRegisterCache(
                code,
                implementationName,
                cachedRegisters,
                registerCacheInitializers);
        }
        if (emitStateFreeLeafVariant && stateFreeCallSymbols.TryGetValue(entryPoint, out var stateFreeSymbol))
        {
            static uint StateFreeRegisterMask(IEnumerable<int> values) =>
                values.Aggregate(0u, static (mask, value) => mask | (1u << value));
            var exactContract = guestAbiContract with
            {
                GprReadBeforeWriteMask = StateFreeRegisterMask(registerCacheInitializers.Gprs),
                GprPossibleWriteMask = StateFreeRegisterMask(cachedRegisters.WrittenGprs),
                // Full FPR caching can include values read only to preserve the
                // public nonvolatile ABI. They are not semantic inputs to a
                // state-free call and must not inflate its native signature.
                FprReadBeforeWriteMask = StateFreeRegisterMask(registerCacheInitializers.Fprs) &
                                         guestAbiContract.FprReadBeforeWriteMask,
                // An unlinked direct branch is a tail call.  Its callee returns
                // through this function's incoming LR even when LR never appears
                // as an ordinary register initializer in the caller body.
                ReadsLrBeforeWrite = guestAbiContract.ReadsLrBeforeWrite ||
                    func.Blocks.SelectMany(static block => block.Instructions)
                        .OfType<IrCall>()
                        .Any(static call => string.IsNullOrWhiteSpace(call.Destination))
            };
            if (stateFreeAbiContracts.TryGetValue(entryPoint, out var plannedContract))
            {
                exactContract = exactContract with
                {
                    DefiniteFullFprWriteMask = plannedContract.DefiniteFullFprWriteMask,
                    GprPossibleWriteMask = exactContract.GprPossibleWriteMask & plannedContract.GprPossibleWriteMask,
                    FprPossibleWriteMask = exactContract.FprPossibleWriteMask & plannedContract.FprPossibleWriteMask,
                    CrPossibleWriteMask = (byte)(exactContract.CrPossibleWriteMask & plannedContract.CrPossibleWriteMask),
                    MayWriteXer = exactContract.MayWriteXer && plannedContract.MayWriteXer,
                    MayWriteCtr = exactContract.MayWriteCtr && plannedContract.MayWriteCtr,
                    MayWriteLr = exactContract.MayWriteLr && plannedContract.MayWriteLr,
                    MayWriteFpscr = exactContract.MayWriteFpscr && plannedContract.MayWriteFpscr,
                    GqrPossibleWriteMask = (byte)(exactContract.GqrPossibleWriteMask & plannedContract.GqrPossibleWriteMask),
                    HidPossibleWriteMask = (byte)(exactContract.HidPossibleWriteMask & plannedContract.HidPossibleWriteMask)
                };
            }
            // Clone before GQR template versioning. The public CpuContext entry
            // may retain its guarded template wrapper, while this clone owns
            // the original cached register values and receives GQRs explicitly.
            code = AppendStateFreeLeafVariant(
                code, implementationName, stateFreeSymbol, entryPoint, exactContract,
                out var primaryStateFreeFacts,
                boundaryContextTargets: new HashSet<uint>(),
                guestAbiContracts: guestAbiContracts);
            stateFreeFacts = primaryStateFreeFacts;
        }
        if (emitStateFreeLeafVariant)
        {
            if (stateFreeFacts is null && stateFreeEntryVariants.Count == 0)
                throw new InvalidOperationException($"Missing state-free symbol for 0x{entryPoint:X8}.");
            foreach (var variant in stateFreeEntryVariants)
            {
                code = AppendStateFreeLeafVariant(
                    code, implementationName, variant.Symbol, entryPoint, variant.Contract,
                    out var variantFacts, preferInline: true);
                stateFreeVariantFacts.Add(variantFacts);
            }
            code = ReplaceFunctionBody(
                code,
                implementationName,
                ordinaryStateFreeFallbackBody ?? throw new InvalidOperationException(
                    $"Missing ordinary state-free fallback body for 0x{entryPoint:X8}."));
        }
        if (CanVersionGuardedGqrFunction(func, gqrEntryGuards))
        {
            code = ApplyGuardedGqrFunctionVersioning(code, implementationName, gqrEntryGuards);
        }

        return new CxxEmissionResult(
            code,
            guestAbiContract,
            guestAbiMarker,
            registration,
            emittedDirectCallTargets.ToArray(),
            emittedLocalLabelAddresses.ToArray(),
            stateFreeFacts,
            stateFreeVariantFacts);
    }

    private static string EscapeCxxStringLiteral(string value) =>
        value.Replace("\\", "\\\\", StringComparison.Ordinal)
            .Replace("\"", "\\\"", StringComparison.Ordinal);

    /// <summary>
    /// A guest instruction's trace follows its lowered IR, but a resume through LR
    /// must run that instruction, so its label goes where the instruction's IR starts.
    /// </summary>
    private static Dictionary<int, string>? MapContinuationLabelsToInstructionStarts(
        IReadOnlyList<IrInstruction> instructions,
        IReadOnlyDictionary<uint, string> continuationLabels)
    {
        if (continuationLabels.Count == 0)
        {
            return null;
        }

        Dictionary<int, string>? labelsByStart = null;
        var start = 0;
        for (var i = 0; i < instructions.Count; i++)
        {
            if (instructions[i] is not IrTracePpc trace)
            {
                continue;
            }

            if (continuationLabels.TryGetValue(trace.Address, out var label))
            {
                (labelsByStart ??= new Dictionary<int, string>())[start] = label;
            }

            start = i + 1;
        }

        return labelsByStart;
    }

    private static uint? TryGetLocalFallthroughLr(
        IReadOnlyList<IrInstruction> instructions,
        int index,
        IReadOnlySet<uint> nonReturningCallTargets,
        IReadOnlySet<uint> lrContinuationCallTargets)
    {
        if (index <= 0 ||
            instructions[index] is not IrCall ||
            instructions[index - 1] is not IrAssign { Value.Kind: "const", Value.Constant: { } lrValue } lrAssign ||
            !string.Equals(GetRegisterBaseName(lrAssign.Destination), "lr", StringComparison.OrdinalIgnoreCase))
        {
            return null;
        }

        return unchecked((uint)lrValue);
    }

    internal sealed record AddressFacts(Dictionary<string, uint> Constants, HashSet<string> IndexedMmio)
    {
        public bool IsHardwareAccess(IrAddress address) =>
            TryGetKnownEffectiveAddress(address, Constants, out var value)
                ? FlatWriteNeedsPolicy(value)
                : IndexedMmio.Contains(address.Base);

        public bool TryResolve(IrAddress address, out uint value) =>
            TryGetKnownEffectiveAddress(address, Constants, out value);
    }

    internal static AddressFacts BuildAddressFacts(IrFunction func)
    {
        var constants = new Dictionary<string, uint>(StringComparer.OrdinalIgnoreCase);
        var indexed = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        var facts = new AddressFacts(constants, indexed);
        var hasHardwareLiteral = false;

        foreach (var block in func.Blocks)
        {
            foreach (var instruction in block.Instructions)
            {
                switch (instruction)
                {
                    case IrAssign assign when TryGetUIntConstant(assign.Value, constants, out var value):
                        constants[assign.Destination] = value;
                        break;

                    case IrBinary binary when TryEvaluateUIntBinary(binary, constants, out var value):
                        constants[binary.Destination] = value;
                        break;

                    case IrBinary { Op: "add" or "or" } add:
                        hasHardwareLiteral |= IsHardwareLiteral(add.Left) || IsHardwareLiteral(add.Right);
                        break;
                }
            }
        }

        // a signed displacement can move the final access across either edge
        static bool NearHardware(uint address) => address is >= 0xCBFF8000u and < 0xCE008000u;
        if (!hasHardwareLiteral && constants.Count == 0)
            return facts;

        // indexed bases need checked reads but cannot prove fifo or ram stores
        static bool IsHardwareLiteral(IrValue value) =>
            value.Constant is { } literal && NearHardware(unchecked((uint)literal));
        bool IsHardwareBase(string name) => constants.TryGetValue(name, out var value)
            ? NearHardware(value) : indexed.Contains(name);
        bool IsHardware(IrValue value) => value.RegisterName is { } name
            ? IsHardwareBase(name) : IsHardwareLiteral(value);

        // seed loop phis from their entry edges, then discard any with a non-hardware input
        void Propagate(bool prune)
        {
            bool changed;
            do
            {
                changed = false;
                foreach (var block in func.Blocks)
                foreach (var instruction in block.Instructions)
                {
                    var (destination, hardware) = instruction switch
                    {
                        IrAssign a => (a.Destination, IsHardware(a.Value)),
                        IrBinary { Op: "add" or "or" or "sub" or "and" or "xor" or "shl" or "shr" or "rotl" } b =>
                            (b.Destination, IsHardware(b.Left) || IsHardware(b.Right)),
                        IrPhi phi => (phi.Destination, prune
                            ? phi.Sources.Values.All(IsHardwareBase)
                            : phi.Sources.Values.Any(IsHardwareBase)),
                        _ => (null, false)
                    };
                    if (destination is null || constants.ContainsKey(destination))
                        continue;
                    if (prune && !hardware)
                        changed |= indexed.Remove(destination);
                    else if (!prune && hardware)
                        changed |= indexed.Add(destination);
                }
            } while (changed);
        }

        // arithmetic on a hidden former constant can form a hardware address
        // even when neither operand was in the hardware window.
        uint derivedGprs = 0;
        foreach (var op in func.Blocks.SelectMany(static b => b.Instructions).Where(static op => op is IrBinary or IrAssign or IrPhi))
            foreach (var use in IrRegisterDataFlow.Uses(op))
                if (TryParseGprRegisterIndex(use, out var index))
                    derivedGprs |= 1u << index;
        var cfg = IrCfg.Build(func);
        var defined = func.Blocks.SelectMany(static block => block.Instructions)
            .SelectMany(IrRegisterDataFlow.Definitions)
            .ToHashSet(StringComparer.OrdinalIgnoreCase);

        // a version nothing defines hides what reached it, so follow the guest register there instead.
        // calls keep the bit, being wrong only costs a checked read
        bool AddUndefinedBases()
        {
            var added = false;
            void AddUse(string name, uint hardware)
            {
                if (TryParseGprRegisterIndex(name, out var gpr) && (hardware & (1u << gpr)) != 0 &&
                    !defined.Contains(name))
                    added |= indexed.Add(name);
            }

            var entry = func.Blocks.ToDictionary(static block => block.Label, static _ => 0u,
                StringComparer.OrdinalIgnoreCase);
            var work = new Queue<string>(entry.Keys);
            while (work.TryDequeue(out var label))
            {
                var hardware = entry[label];
                foreach (var instruction in cfg.Blocks[label].Instructions)
                {
                    // phi inputs are read on the incoming edges below
                    if (instruction is not IrPhi)
                        foreach (var use in IrRegisterDataFlow.Uses(instruction))
                            AddUse(use, hardware);
                    foreach (var definition in IrRegisterDataFlow.Definitions(instruction))
                        if (TryParseGprRegisterIndex(definition, out var gpr))
                            hardware = IsHardwareBase(definition) || (constants.ContainsKey(definition) && (derivedGprs & (1u << gpr)) != 0)
                                ? hardware | (1u << gpr) : hardware & ~(1u << gpr);
                }

                foreach (var successor in cfg.Successors(label))
                {
                    foreach (var phi in cfg.Blocks[successor].Instructions.OfType<IrPhi>())
                        if (phi.Sources.TryGetValue(label, out var source))
                            AddUse(source, hardware);
                    if ((hardware & ~entry[successor]) == 0)
                        continue;
                    entry[successor] |= hardware;
                    work.Enqueue(successor);
                }
            }

            return added;
        }

        do
        {
            Propagate(prune: false);
            if (indexed.Count != 0)
                Propagate(prune: true);
        } while (AddUndefinedBases());
        return facts;
    }

    private static void UpdateKnownUIntConstants(IrInstruction instruction, Dictionary<string, uint> constants)
    {
        if (instruction is IrAssign assign && TryGetUIntConstant(assign.Value, constants, out var assigned))
        {
            constants[assign.Destination] = assigned;
            constants[GetRegisterBaseName(assign.Destination)] = assigned;
            return;
        }
        if (instruction is IrBinary binary && TryEvaluateUIntBinary(binary, constants, out var calculated))
        {
            constants[binary.Destination] = calculated;
            constants[GetRegisterBaseName(binary.Destination)] = calculated;
            return;
        }

        if (constants.Count == 0) return;
        foreach (var destination in IrRegisterDataFlow.Definitions(instruction))
        {
            constants.Remove(destination);
            constants.Remove(GetRegisterBaseName(destination));
        }

        var writes = SsaTransformer.CallClobberedGprs(instruction);
        if (writes == 0) return;

        // remapping can look up either the ssa name or the bare register.
        foreach (var name in constants.Keys)
            if (TryParseGprRegisterIndex(name, out var index) && (writes & (1u << index)) != 0)
                constants.Remove(name);
    }

    // GuardAgainstResume: the constant behind a remap may come from an
    // instruction a resume skipped, so the literal is only used when the runtime
    // address still equals that constant.
    private sealed record LinkedAddressRemap(uint LinkBase, uint GuestBase, uint CodeSize, bool GuardAgainstResume);

    private static bool TryEvaluateUIntBinary(
        IrBinary binary,
        IReadOnlyDictionary<string, uint> constants,
        out uint value)
    {
        value = 0;
        if (!TryGetUIntConstant(binary.Left, constants, out var left) ||
            !TryGetUIntConstant(binary.Right, constants, out var right))
        {
            return false;
        }

        value = binary.Op switch
        {
            "add" => unchecked(left + right),
            "sub" => unchecked(left - right),
            "and" => left & right,
            "or" => left | right,
            "xor" => left ^ right,
            "shl" => unchecked(left << (int)(right & 31)),
            "rotl" => unchecked((left << (int)(right & 31)) | (left >> (int)((32 - right) & 31))),
            "shr" => left >> (int)(right & 31),
            _ => 0
        };

        return binary.Op is "add" or "sub" or "and" or "or" or "xor" or "shl" or "shr" or "rotl";
    }

    private static bool TryGetUIntConstant(
        IrValue value,
        IReadOnlyDictionary<string, uint> constants,
        out uint result)
    {
        if (value.Kind == "const" && value.Constant.HasValue)
        {
            result = unchecked((uint)value.Constant.Value);
            return true;
        }

        if (value.Kind == "register" &&
            value.RegisterName != null &&
            constants.TryGetValue(value.RegisterName, out result))
        {
            return true;
        }

        result = 0;
        return false;
    }

    private static Dictionary<string, string?> BuildNextBlockLabelMap(IrFunction func)
    {
        var nextBlockLabels = new Dictionary<string, string?>(StringComparer.OrdinalIgnoreCase);
        for (var i = 0; i < func.Blocks.Count; i++)
        {
            nextBlockLabels[func.Blocks[i].Label] = i + 1 < func.Blocks.Count
                ? func.Blocks[i + 1].Label
                : null;
        }

        return nextBlockLabels;
    }

    private static void EmitGotoUnlessFallthrough(
        StringBuilder sb,
        string pad,
        string currentLabel,
        string targetLabel,
        IReadOnlyDictionary<string, string?> nextBlockLabels,
        Dictionary<string, string> labelNames,
        string functionName)
    {
        if (nextBlockLabels.TryGetValue(currentLabel, out var nextLabel) &&
            string.Equals(nextLabel, targetLabel, StringComparison.OrdinalIgnoreCase))
        {
            return;
        }

        var cxxLabel = RequireLabel(targetLabel, labelNames, currentLabel, functionName);
        sb.AppendLine($"{pad}goto {cxxLabel};");
    }

    private static uint FunctionNonvolatileFprWriteMask(IrFunction func)
    {
        uint mask = 0;
        foreach (var block in func.Blocks)
        {
            foreach (var instruction in block.Instructions)
            {
                mask |= InstructionNonvolatileFprWriteMask(instruction);
            }
        }

        return mask;
    }

    private static uint LeafStackPreservedFprMask(IrFunction func)
    {
        if (!FunctionEligibleForLeafRegisterCache(func))
            return 0;

        var order = 0;
        var returns = new List<int>();
        var saves = new Dictionary<int, int>();
        var restores = new Dictionary<int, int>();
        foreach (var block in func.Blocks)
        {
            foreach (var instruction in block.Instructions)
            {
                if (instruction is IrReturn)
                    returns.Add(order);
                if (instruction is IrAssign assign)
                {
                    if (block.Label.Equals(func.EntryLabel, StringComparison.OrdinalIgnoreCase) &&
                        assign.Value.Kind == "register" &&
                        TryParseNonvolatileFpr(assign.Value.RegisterName, out var savedFpr) &&
                        assign.Destination.Equals(LeafStackSavedFprName(savedFpr), StringComparison.OrdinalIgnoreCase))
                    {
                        saves[savedFpr] = order;
                    }

                    if (TryParseNonvolatileFpr(assign.Destination, out var restoredFpr) &&
                        assign.Value.Kind == "register" &&
                        assign.Value.RegisterName is { } source &&
                        source.Equals(LeafStackSavedFprName(restoredFpr), StringComparison.OrdinalIgnoreCase))
                    {
                        restores[restoredFpr] = order;
                    }
                }
                ++order;
            }
        }

        if (returns.Count != 1)
            return 0;

        uint mask = 0;
        foreach (var fpr in saves.Keys)
        {
            if (restores.TryGetValue(fpr, out var restoreOrder) &&
                saves[fpr] < restoreOrder && restoreOrder < returns[0])
            {
                mask |= 1u << fpr;
            }
        }
        return mask;
    }

    private static uint InstructionNonvolatileFprWriteMask(IrInstruction instruction)
    {
        switch (instruction)
        {
            case IrAssign assign:
                return NonvolatileFprMask(assign.Destination);

            case IrBinary binary:
                return NonvolatileFprMask(binary.Destination);

            case IrLoad load:
                return NonvolatileFprMask(load.Destination);

            case IrResolvedLoad load:
                return NonvolatileFprMask(load.Destination);

            case IrResolvedPsqLoad load:
                return NonvolatileFprMask(load.Destination);

            case IrResolvedLoadPair pair:
                return NonvolatileFprMask(pair.FirstDestination) | NonvolatileFprMask(pair.SecondDestination);

            case IrCall call:
                return InlineRestoreNonvolatileFprMask(call) |
                       (string.IsNullOrWhiteSpace(call.Destination) ? 0 : NonvolatileFprMask(call.Destination));

            case IrIndirectCall indirectCall:
                return string.IsNullOrWhiteSpace(indirectCall.Destination)
                    ? 0
                    : NonvolatileFprMask(indirectCall.Destination);

            case IrPhi phi:
                return NonvolatileFprMask(phi.Destination);

            default:
                return 0;
        }
    }

    private static uint InlineRestoreNonvolatileFprMask(IrCall call)
    {
        if (!TryParseAddress(call.Target, out var address) ||
            !TryGetInlineGuestThunkSpec(address, out var spec) ||
            spec.Kind != InlineGuestThunkKind.RestFpr)
        {
            return 0;
        }

        uint mask = 0;
        for (var fpr = Math.Max(14, spec.StartRegister); fpr <= 31; fpr++)
        {
            mask |= 1u << fpr;
        }
        return mask;
    }

    private static uint NonvolatileFprMask(string registerName)
    {
        if (string.IsNullOrWhiteSpace(registerName) ||
            !IsFloatRegister(registerName))
        {
            return 0;
        }

        var index = ParseFloatRegisterIndex(registerName);
        return index is >= 14 and <= 31 ? 1u << index : 0;
    }

    /// <summary>
    /// Converts every FPR whose tag differs between the current state and the
    /// state a resume label expects. Liveness is not consulted, because CFG
    /// liveness does not see the resume paths.
    /// </summary>
    private static void EmitConvertPairedState(
        StringBuilder sb,
        string pad,
        IReadOnlyDictionary<string, bool> fromPaired,
        IReadOnlySet<string> toPaired)
    {
        var candidateRegs = new HashSet<string>(toPaired, StringComparer.OrdinalIgnoreCase);
        candidateRegs.UnionWith(fromPaired.Where(static pair => pair.Value).Select(static pair => pair.Key));
        foreach (var reg in candidateRegs
                     .Where(IsFloatRegister)
                     .OrderBy(ParseFloatRegisterIndex)
                     .ThenBy(static reg => reg, StringComparer.OrdinalIgnoreCase))
        {
            var fromIsPaired = fromPaired.TryGetValue(reg, out var paired) && paired;
            var toIsPaired = toPaired.Contains(reg);
            if (fromIsPaired == toIsPaired)
                continue;

            var regIndex = ParseFloatRegisterIndex(reg);
            var regExpr = _activeResidency is null
                ? $"ctx->fpr[{regIndex}].d"
                : _activeResidency.FprScalar(regIndex, written: true);
            sb.AppendLine(toIsPaired
                ? $"{pad}{regExpr} = PPC_PsFromScalarInline({regExpr});"
                : $"{pad}{regExpr} = PPC_PsToScalarInline({regExpr});");
        }
    }

    private static void EmitNormalizePairedStateOnEdge(
        StringBuilder sb,
        string pad,
        string fromLabel,
        string toLabel,
        IReadOnlyDictionary<string, HashSet<string>> pairedOut,
        IReadOnlyDictionary<string, HashSet<string>> pairedIn,
        IReadOnlyDictionary<string, HashSet<string>>? liveIn,
        (uint Missing, uint PackedInputs) missingPs1)
    {
        // The edge's own register writes (normalization) and its target are what the dirty-register
        // dataflow needs; every emitted CFG edge goes through here.
        _activeResidency?.BeginEdge(sb, pad, fromLabel, toLabel);
        pairedOut.TryGetValue(fromLabel, out var fromSet);
        pairedIn.TryGetValue(toLabel, out var toSet);

        // before the conversions below, those can drop the lane.
        EmitPs1OnEdge(sb, pad, missingPs1.Missing, missingPs1.PackedInputs, fromSet);

        fromSet ??= new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        toSet ??= new HashSet<string>(StringComparer.OrdinalIgnoreCase);

        var candidateRegs = new HashSet<string>(fromSet, StringComparer.OrdinalIgnoreCase);
        candidateRegs.UnionWith(toSet);
        // Without liveness every mismatch is converted: CFG liveness does not
        // see a resume that reads the register later.
        if (liveIn is not null)
        {
            if (liveIn.TryGetValue(toLabel, out var targetLive))
                candidateRegs.IntersectWith(targetLive);
            else
                candidateRegs.Clear();
        }

        foreach (var reg in candidateRegs
                     .Where(IsFloatRegister)
                     .OrderBy(ParseFloatRegisterIndex)
                     .ThenBy(r => r, StringComparer.OrdinalIgnoreCase))
        {
            var fromPaired = fromSet.Contains(reg);
            var toPaired = toSet.Contains(reg);
            if (fromPaired == toPaired)
                continue;

            var regIndex = ParseFloatRegisterIndex(reg);
            // A CFG edge is not a call boundary: the resident local is the
            // authoritative representation that has to be normalized here.
            var regExpr = _activeResidency is null
                ? $"ctx->fpr[{regIndex}].d"
                : _activeResidency.FprScalar(regIndex, written: true);
            sb.AppendLine(toPaired
                ? $"{pad}{regExpr} = PPC_PsFromScalarInline({regExpr});"
                : $"{pad}{regExpr} = PPC_PsToScalarInline({regExpr});");
        }

        _activeResidency?.EndEdge();
    }

    private static int ParseFloatRegisterIndex(string name)
    {
        var baseName = GetRegisterBaseName(name);
        if (baseName.Length > 1 &&
            baseName[0] == 'f' &&
            int.TryParse(baseName.AsSpan(1), out var index))
        {
            return index;
        }

        return int.MaxValue;
    }
}
