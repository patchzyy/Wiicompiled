using System;
using System.Collections.Generic;
using System.Linq;
using Translator.Core;
using Translator.Core.Analysis;
using Translator.Core.Analysis.Ssa;
using Translator.Core.Ir;

namespace Translator.Core.CodeGen;

public sealed partial class CxxLinearCodeGenerator
{
    /// <summary>
    /// Architectural state still observable right after the direct call being emitted, or null when
    /// the call has no proven live set and keeps its contract-wide boundary sync.
    /// </summary>
    [ThreadStatic]
    private static GuestStateMask? _directCallLiveAfter;

    // These are facts about the translated body. A native with the same register masks
    // may run guest callbacks, and a scalar FPR write can preserve the incoming PS1.
    public static GuestAbiContract WithLeafCallFacts(IrFunction function, GuestAbiContract contract)
    {
        if ((contract.HasFullSynchronizationFence || contract.DirectCallTargets.Count != 0) &&
            !contract.HasNativeGprSignature &&
            PlanGuardedConstantReturn(function) is { } guardedReturn)
            return contract with { GuardedReturn = guardedReturn };

        if (contract.BoundaryFlags != GuestCallBoundaryFlags.None ||
            contract.DirectCallTargets.Count != 0 || !FunctionEligibleForLeafRegisterCache(function))
            return contract;

        var callbackFree = true;
        // A nonvolatile FPR can be restored by a dispatch guard.
        var fullFpr = contract.FprDefiniteWriteMask & 0x3FFFu;
        foreach (var instruction in function.Blocks.SelectMany(static block => block.Instructions))
        {
            if (instruction is IrCall thunk && GuestTargetParser.TryParseAddress(thunk.Target, out _) ||
                instruction is IrPhi phi && !GuestStateLivenessAnalyzer.IsCoalescedPhi(phi))
                return contract;
            // Even a leaf can write to the GX gather pipe and service a retrace or an alarm.
            callbackFree &= instruction switch
            {
                IrAssign or IrBinary or IrLoad or IrSetCrField or IrPhi or IrBranch or IrJump or
                    IrReturn or IrComment or IrTracePpc or IrResolvedLoad or IrResolvedLoadPair or
                    IrResolvedPsqLoad or IrResolveGuestMemoryRange => true,
                IrStore store => RegisterNameUtils.StripNumericSuffixSpan(store.Address.Base.AsSpan())
                    .Equals("r1", StringComparison.Ordinal),
                IrCall call => call.Target is "PPC_Cntlzw" or "PPC_GetCarry" or "PPC_UpdateCarryAdd" or
                    "PPC_UpdateCarrySub" or "PPC_UpdateCarryShiftRight" ||
                    (IsFloatRegister(call.Destination) && (IsPairedProducerTarget(call.Target) ||
                        IsScalarFloatConsumerTarget(call.Target))),
                _ => false
            };

            // Double loads replace all eight bytes, as do paired producers.
            if (fullFpr == 0 || instruction is IrResolvedPsqLoad or IrPhi or IrLoad { SizeBytes: 8 } or
                IrResolvedLoad { SizeBytes: 8 } ||
                instruction is IrCall producer && IsPairedProducerTarget(producer.Target))
                continue;
            foreach (var name in IrRegisterDataFlow.Definitions(instruction))
                if (ClassifyRegister(name, out var fpr) == GuestRegisterClass.Fpr)
                    fullFpr &= ~(1u << fpr);
        }

        return contract with
        {
            IsCallbackFreeLeaf = callbackFree,
            DefiniteFullFprWriteMask = callbackFree ? fullFpr : 0,
            RestoredGprMask = (contract.GprPossibleWriteMask & (1u << 1)) == 0
                ? 0
                : PlanExitRestoredGprMask(function, IrCfg.Build(function), enabled: true)
        };
    }

    // A compact site can fit even when the union of every caller's outputs does not.
    // Without a primary clone there is no signature refinement pass to discover hidden GQR inputs.
    public static bool CanSpecializeLeafAtCallSites(IrFunction function, GuestAbiContract contract) =>
        contract.IsCallbackFreeLeaf && !contract.HasNativeGprSignature &&
        (contract.FprPossibleWriteMask & ~0x3FFFu) == 0 &&
        !contract.MayWriteLr && !contract.MayWriteXer && !contract.MayWriteFpscr &&
        contract.GqrPossibleWriteMask == 0 && contract.HidPossibleWriteMask == 0 &&
        GuestStateLivenessAnalyzer.CanDeconstructWithoutContext(function) &&
        !function.Blocks.SelectMany(static block => block.Instructions).Any(static instruction =>
            instruction is IrResolvedPsqLoad || instruction is IrCall call &&
            call.Target.StartsWith("PPC_Psq", StringComparison.OrdinalIgnoreCase));

    private static bool StateFreeCallCoversOutputs(
        uint target, GuestAbiContract selected, IReadOnlyDictionary<uint, GuestAbiContract> guestAbiContracts,
        bool siteOnly = false)
    {
        // The clone is guarded as a whole. Its ordinary wrapper must also handle a later
        // mod override reading state that the base body's canonical liveness dropped.
        if (_activeResidency is null || !guestAbiContracts.TryGetValue(target, out var callee))
            return !siteOnly;
        if (siteOnly && (_directCallLiveAfter is null || !callee.IsCallbackFreeLeaf))
            return false;
        var required = GuestStateMask.FromContractWrites(callee).Intersect(_directCallLiveAfter ?? GuestStateMask.Full);
        required = required with { Gpr = required.Gpr & ~callee.RestoredGprMask };
        return required.Except(GuestStateMask.FromContractWrites(selected)).IsEmpty;
    }

    /// <summary>
    /// Per direct call site, what this body can still read after the call: a later instruction, a
    /// later boundary that may observe CpuContext, or the exit, which keeps the whole context since
    /// any caller (direct, indirect, host or mod code) may inspect it. Solved on the exact IR the
    /// emitter walks, with the instructions it suppresses removed and a fused branch reading the
    /// operands of the compare it replaced, so a register outside the set is overwritten before
    /// anything can look at it.
    /// </summary>
    private static IReadOnlyDictionary<(string Block, int Index), GuestStateMask>? PlanDirectCallLiveAfter(
        IrFunction func,
        IReadOnlyDictionary<uint, GuestAbiContract> guestAbiContracts,
        IReadOnlySet<uint> modOverridableCallTargets,
        IReadOnlyDictionary<string, bool[]> suppressedInstructionMasks,
        FlagElisionPlan flags,
        bool enabled)
    {
        if (!enabled || guestAbiContracts.Count == 0)
            return null;

        // The suppressed compare is gone, but its branch still compares the same operands, after
        // any call between the two. Materializing the CR field on an edge also reads XER's SO bit.
        var terminatorReads = new Dictionary<string, GuestStateMask>(StringComparer.Ordinal);
        foreach (var (label, fused) in flags.FusedBranches)
        {
            var reads = GuestStateLivenessAnalyzer.ValueReads([fused.Left, fused.Right]);
            if (fused.SourceCompare is { SummaryOverflowClear: false })
                reads = reads.Union(GuestStateMask.Empty with { Xer = true });
            terminatorReads[label] = reads;
        }
        var options = new GuestStateLivenessOptions
        {
            OpaqueCallTargets = modOverridableCallTargets,
            // An adjacent compare packed on both edges still overwrites its CR field
            // on every path. Keep that kill at the original instruction for liveness.
            IsSuppressed = (label, index) =>
                suppressedInstructionMasks.TryGetValue(label, out var mask) && index < mask.Length && mask[index] &&
                flags.SplitCompares?.Contains((label, index)) != true,
            TerminatorReads = terminatorReads
        };
        var liveness = GuestStateLivenessAnalyzer.Analyze(func, guestAbiContracts, GuestStateMask.Full, options);
        var plan = new Dictionary<(string Block, int Index), GuestStateMask>(liveness.DirectCalls.Count);
        foreach (var call in liveness.DirectCalls)
            plan[(call.BlockLabel, call.InstructionIndex)] = call.LiveAfter;
        return plan;
    }

    /// <summary>
    /// GPRs whose exit write-back is a no-op: the body never syncs them with CpuContext between the entry
    /// load and the exit, and every return sees them back at their entry value. Only r1 is tracked, as the
    /// sum of the immediates added to it; a frame popped by <c>lwz r1,0(r1)</c> or any other write stays unknown.
    /// </summary>
    [ThreadStatic]
    private static uint _exitRestoredGprMask;

    private static uint PlanExitRestoredGprMask(IrFunction func, IrCfg cfg, bool enabled)
    {
        if (!enabled)
            return 0;

        const uint stackPointer = 1u << 1;
        foreach (var instruction in func.Blocks.SelectMany(static block => block.Instructions))
        {
            switch (instruction)
            {
                case IrCall call when GuestTargetParser.TryParseAddress(call.Target, out var target):
                    // Inline save and restore thunks touch memory through r11; every other direct call
                    // flushes r1 at its boundary. A restore whose range starts at or below r1 loads r1
                    // itself, which the IR call does not show as a definition.
                    if (!GuestAbiContractAnalyzer.TryGetInlineThunk(target, out var thunk, out var start) ||
                        (thunk == GuestAbiContractAnalyzer.InlineThunkKind.RestGpr && start <= 1))
                        return 0;
                    break;
                case IrCall helper:
                    var effect = GuestHelperEffectCatalog.Analyze(helper);
                    if ((effect.BoundaryFlags & GuestCallBoundaryFlags.RequiresCompleteContext) != 0 ||
                        ((effect.GprReadMask | effect.GprWriteMask) & stackPointer) != 0)
                        return 0;
                    break;
                case IrIndirectCall or IrIndirectJump or IrJumpTable or IrUndefined:
                    return 0;
            }
        }

        // Forward dataflow over r1's offset from its entry value; null is unknown.
        var entryState = new Dictionary<string, long?>(StringComparer.OrdinalIgnoreCase) { [func.EntryLabel] = 0 };
        var pending = new Queue<string>();
        pending.Enqueue(func.EntryLabel);
        var visits = 0;
        while (pending.Count != 0)
        {
            if (++visits > func.Blocks.Count * 64)
                return 0;
            var label = pending.Dequeue();
            if (!cfg.Blocks.TryGetValue(label, out var block))
                return 0;
            var offset = StackPointerOffsetAfter(block, entryState[label], out _);
            foreach (var successor in cfg.Successors(label))
            {
                if (entryState.TryGetValue(successor, out var previous))
                {
                    if (previous is null || previous == offset)
                        continue;
                    entryState[successor] = null;
                }
                else
                {
                    entryState[successor] = offset;
                }
                pending.Enqueue(successor);
            }
        }

        foreach (var (label, start) in entryState)
        {
            var block = cfg.Blocks[label];
            var end = StackPointerOffsetAfter(block, start, out var unrestoredReturn);
            if (unrestoredReturn)
                return 0;
            // A block with no successor that does not end in a return still leaves the frame: the
            // emitter flushes and returns there.
            if (cfg.Successors(label).Count == 0 && block.Instructions.LastOrDefault() is not IrReturn && end != 0)
                return 0;
        }

        return stackPointer;
    }

    private static long? StackPointerOffsetAfter(IrBasicBlock block, long? offset, out bool unrestoredReturn)
    {
        unrestoredReturn = false;
        foreach (var instruction in block.Instructions)
        {
            if (instruction is IrReturn && offset != 0)
                unrestoredReturn = true;
            // The block-level join already merged the incoming offsets a phi would select from.
            if (instruction is IrPhi)
                continue;
            foreach (var definition in IrRegisterDataFlow.Definitions(instruction))
            {
                if (!IsStackPointer(definition))
                    continue;
                offset = offset is { } known &&
                         instruction is IrBinary { Op: "add", Left.Kind: "register", Right: { Kind: "const", Constant: { } step } } add &&
                         IsStackPointer(add.Left.RegisterName)
                    ? unchecked((int)(known + step))
                    : null;
            }
        }
        return offset;

        static bool IsStackPointer(string? name) =>
            name is not null && RegisterNameUtils.HardwareBase(name.AsSpan()).Equals("r1", StringComparison.Ordinal);
    }
}
