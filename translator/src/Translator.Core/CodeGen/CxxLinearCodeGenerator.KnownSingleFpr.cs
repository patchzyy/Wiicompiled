using System;
using System.Collections.Generic;
using System.Linq;
using System.Text;
using Translator.Core.Analysis;
using Translator.Core.Analysis.Ssa;
using Translator.Core.Ir;

namespace Translator.Core.CodeGen;

/// <summary>
/// Known-single FPR facts: which FPRs provably hold a value exactly representable as a float at a
/// given point, so fmuls can skip rounding its multiplier and single-precision arithmetic and stfs
/// can use host float forms (see the known-single helpers in ppc_isa_float.h and memory_access.h).
/// </summary>
public sealed partial class CxxLinearCodeGenerator
{
    /// <summary>
    /// Per-FPR masks (bit N = fN). <see cref="Single"/>: the value is exactly a float.
    /// <see cref="Rounded"/> (a subset): the value came out of a single-precision rounding in this
    /// function, so under FPSCR[NI] it is never a single subnormal (the rounding flushed it), and
    /// the host's NI mode (FTZ/FZ) cannot change it when it is narrowed back to a float.
    /// An lfs result is only <see cref="Single"/>: it may be a subnormal the narrowing would zero.
    /// <see cref="Paired"/> holds a packed pair produced in this body, away from context edges.
    /// </summary>
    internal readonly record struct KnownSingleFprs(uint Single, uint Rounded, uint Paired = 0)
    {
        public static readonly KnownSingleFprs None = default;

        public KnownSingleFprs Meet(KnownSingleFprs other) =>
            new(Single & other.Single, Rounded & other.Rounded, Paired & other.Paired);

        public KnownSingleFprs Set(string? destination, bool single, bool rounded, bool paired = false)
        {
            var bit = KnownSingleFprBit(destination);
            if (bit < 0)
            {
                return this;
            }

            var mask = 1u << bit;
            return new(
                single ? Single | mask : Single & ~mask,
                single && rounded ? Rounded | mask : Rounded & ~mask,
                paired ? Paired | mask : Paired & ~mask);
        }

        public KnownSingleFprs Copy(string? destination, IrValue source) =>
            Set(destination, IsSet(Single, source), IsSet(Rounded, source), IsSet(Paired, source));

        public bool IsSingle(IrValue value) => IsSet(Single, value);

        public bool IsRounded(IrValue value) => IsSet(Rounded, value);

        public bool IsPaired(IrValue value) => IsSet(Paired, value);

        private static bool IsSet(uint mask, IrValue value)
        {
            if (value is not { Kind: "register", RegisterName: { } name })
            {
                return false;
            }

            var bit = KnownSingleFprBit(name);
            return bit >= 0 && (mask & (1u << bit)) != 0;
        }
    }

    /// <summary>
    /// Settled known-single facts at each block entry. <see cref="None"/> disables the analysis
    /// for a body: every block starts unknown and nothing is learned inside one either.
    /// </summary>
    internal sealed record KnownSingleFprFacts(
        IReadOnlyDictionary<string, FprState> BlockIn,
        IReadOnlyDictionary<uint, GuestAbiContract>? Contracts = null,
        IReadOnlySet<uint>? Overridable = null,
        IReadOnlySet<IrInstruction>? PackedWrites = null,
        bool Enabled = true)
    {
        public static readonly KnownSingleFprFacts None = new(new Dictionary<string, FprState>(), Enabled: false);

        public FprState StateIn(string blockLabel) => BlockIn.GetValueOrDefault(blockLabel);

        public KnownSingleFprs In(string blockLabel) => StateIn(blockLabel).Values;

        /// <summary>The facts after <paramref name="ins"/>; always empty when disabled.</summary>
        public FprState Transfer(IrInstruction ins, FprState facts) =>
            Enabled ? facts.Transfer(ins, Contracts, Overridable, PackedWrites) : default;
    }

    /// <summary>
    /// The known-single facts in front of the instruction being emitted. Set by the block loop in
    /// <c>EmitWithFacts</c> and read by the float arithmetic and store emitters; empty outside it,
    /// so any other emission path sees every FPR as unknown. Thread-static like the other ambient
    /// emission state, since translation runs Parallel.For over functions.
    /// </summary>
    [ThreadStatic]
    private static KnownSingleFprs _knownSingleFprsBefore;

    /// <summary>Single-precision arithmetic: the result is rounded to single (and NI-flushed).</summary>
    private static readonly HashSet<string> KnownSingleProducerTargets = new(StringComparer.OrdinalIgnoreCase)
    {
        "PPC_Fadds", "PPC_Fsubs", "PPC_Fmuls", "PPC_Fdivs",
        "PPC_FaddsNoNi", "PPC_FsubsNoNi", "PPC_FmulsNoNi", "PPC_FdivsNoNi",
        "PPC_Fmadds", "PPC_Fmsubs", "PPC_Fnmadds", "PPC_Fnmsubs"
    };

    /// <summary>
    /// FPSCR writers. One can switch FPSCR[NI] (and with it the host flush mode) between producing
    /// a value and consuming it, so a single subnormal rounded under NI=0 could be narrowed for
    /// float arithmetic that runs with the flush on.
    /// </summary>
    private static readonly HashSet<string> FpscrWriterTargets = new(StringComparer.OrdinalIgnoreCase)
    {
        "PPC_Mtfsb0", "PPC_Mtfsb1", "PPC_Mtfsf", "PPC_Mtfsfi"
    };

    /// <summary>
    /// Forward must-analysis over the CFG. A value is known single only when it comes from a
    /// float32 load, a single-precision arithmetic result, frsp, or fmr/fneg/fabs of a known-single
    /// value. Function entry, unreachable blocks, guest calls, indirect calls, FPSCR writes and
    /// helpers that may write FPRs through the context make everything (or what they write)
    /// unknown, and a join keeps only what every predecessor (self edges included) agrees on.
    /// </summary>
    internal static KnownSingleFprFacts ComputeKnownSingleFprFacts(
        IrFunction func, IrCfg cfg, IReadOnlyDictionary<uint, GuestAbiContract>? contracts = null,
        IReadOnlySet<uint>? overridable = null, IGuestFunctionAbiProvider? abi = null)
    {
        var comparer = StringComparer.OrdinalIgnoreCase;
        var blocks = func.Blocks;
        var blockCount = blocks.Count;
        var blockIndices = new Dictionary<string, int>(blockCount, comparer);
        for (var i = 0; i < blockCount; i++)
        {
            blockIndices.TryAdd(blocks[i].Label, i);
        }

        // Anything not reachable from the entry along CFG edges is entered (if at all) some way
        // the CFG does not show, so it starts from nothing known.
        var reachable = new bool[blockCount];
        if (blockIndices.TryGetValue(func.EntryLabel, out var entryIndex))
        {
            var work = new Stack<int>();
            reachable[entryIndex] = true;
            work.Push(entryIndex);
            while (work.Count > 0)
            {
                var current = work.Pop();
                foreach (var successor in cfg.Successors(blocks[current].Label))
                {
                    if (blockIndices.TryGetValue(successor, out var next) && !reachable[next])
                    {
                        reachable[next] = true;
                        work.Push(next);
                    }
                }
            }
        }

        var predecessors = new List<int>[blockCount];
        for (var i = 0; i < blockCount; i++)
        {
            predecessors[i] = new List<int>();
            foreach (var predecessor in cfg.Predecessors(blocks[i].Label))
            {
                if (blockIndices.TryGetValue(predecessor, out var index))
                {
                    predecessors[i].Add(index);
                }
            }
        }

        bool StartsUnknown(int b) =>
            !reachable[b] || b == entryIndex || predecessors[b].Count == 0;

        var packedWrites = FindPackedArgumentWrites(func, predecessors, contracts, overridable, abi);

        // Optimistic start for the greatest fixpoint, so a loop can keep a fact the body preserves.
        // ps1 definitions are collected from any path, so those start empty.
        var all = new FprState(new(uint.MaxValue, uint.MaxValue, uint.MaxValue),
            uint.MaxValue, 0, uint.MaxValue, uint.MaxValue);
        var inFacts = new FprState[blockCount];
        var outFacts = new FprState[blockCount];
        for (var i = 0; i < blockCount; i++)
        {
            inFacts[i] = outFacts[i] = StartsUnknown(i) ? default : all;
        }

        var changed = true;
        while (changed)
        {
            changed = false;
            for (var b = 0; b < blockCount; b++)
            {
                var newIn = default(FprState);
                if (!StartsUnknown(b))
                {
                    newIn = all;
                    foreach (var p in predecessors[b])
                    {
                        newIn = newIn.Meet(outFacts[p]);
                    }
                }

                var newOut = newIn;
                foreach (var ins in blocks[b].Instructions)
                {
                    newOut = newOut.Transfer(ins, contracts, overridable, packedWrites);
                }

                if (newIn != inFacts[b] || newOut != outFacts[b])
                {
                    inFacts[b] = newIn;
                    outFacts[b] = newOut;
                    changed = true;
                }
            }
        }

        var blockIn = new Dictionary<string, FprState>(blockCount, comparer);
        for (var i = 0; i < blockCount; i++)
        {
            blockIn.TryAdd(blocks[i].Label, inFacts[i]);
        }

        return new KnownSingleFprFacts(blockIn, contracts, overridable, packedWrites);
    }

    /// <summary>One instruction's effect on the known-single facts.</summary>
    internal static KnownSingleFprs TransferKnownSingleFprs(IrInstruction ins, KnownSingleFprs facts)
    {
        switch (ins)
        {
            case IrAssign assign:
                return facts.Copy(assign.Destination, assign.Value);
            case IrBinary bin:
                return bin.Op switch
                {
                    "frsp" or "frsp_noni" => facts.Set(bin.Destination, single: true, rounded: true),
                    "fneg" or "fabs" => facts.Set(bin.Destination, facts.IsSingle(bin.Left), facts.IsRounded(bin.Left)),
                    _ => facts.Set(bin.Destination, single: false, rounded: false)
                };
            case IrLoad load:
                return facts.Set(load.Destination, load.SizeBytes == 4, rounded: false);
            case IrResolvedLoad load:
                return facts.Set(load.Destination, load.SizeBytes == 4, rounded: false);
            case IrResolvedLoadPair pair:
                return facts
                    .Set(pair.FirstDestination, pair.ElementSizeBytes == 4, rounded: false)
                    .Set(pair.SecondDestination, pair.ElementSizeBytes == 4, rounded: false);
            case IrResolvedPsqLoad load:
                return facts.Set(load.Destination, single: false, rounded: false, paired: true);
            case IrCall call:
                {
                    if (IsGuestCallTarget(call.Target) || FpscrWriterTargets.Contains(call.Target))
                    {
                        // A callee (including the save/restore thunks) is a context boundary,
                        // and an FPSCR write can change the host flush mode.
                        return KnownSingleFprs.None;
                    }

                    // The scalar arithmetic table is always expanded inline with no context
                    // sync, so those targets only redefine their destination.
                    if (!InlineScalarCallSpecs.ContainsKey(call.Target) && !InlinePairedCallSpecs.ContainsKey(call.Target) &&
                        InlineHelperSwitchKey(call.Target) is not ("PPC_PSFROMSCALAR" or "PPC_PSTOSCALAR"))
                    {
                        var effect = AnalyzeGuestHelperEffect(call);
                        if (effect.BoundaryFlags != GuestCallBoundaryFlags.None)
                        {
                            return KnownSingleFprs.None;
                        }

                        facts = new(facts.Single & ~effect.FprWriteMask, facts.Rounded & ~effect.FprWriteMask,
                            facts.Paired & ~effect.FprWriteMask);
                    }

                    if (string.IsNullOrWhiteSpace(call.Destination))
                    {
                        return facts;
                    }

                    var produced = KnownSingleProducerTargets.Contains(call.Target);
                    return facts.Set(call.Destination, produced, produced, IsPairedProducerTarget(call.Target));
                }
            case IrIndirectCall:
            case IrUndefined:
                return KnownSingleFprs.None;
            case IrPhi phi:
                {
                    // The emitter drops phis and works on base registers, so a phi that only
                    // merges versions of its own register is the block-entry join already
                    // applied; anything else is treated as a fresh unknown value.
                    var destinationBit = KnownSingleFprBit(phi.Destination);
                    if (destinationBit < 0)
                    {
                        return facts;
                    }

                    foreach (var source in phi.Sources.Values)
                    {
                        if (KnownSingleFprBit(source) != destinationBit)
                        {
                            return facts.Set(phi.Destination, single: false, rounded: false);
                        }
                    }

                    return facts;
                }
            default:
                // Anything else that defines an FPR is unknown.
                foreach (var definition in IrRegisterDataFlow.Definitions(ins))
                {
                    facts = facts.Set(definition, single: false, rounded: false);
                }

                return facts;
        }
    }

    private static int KnownSingleFprBit(string? name) =>
        name is not null && ClassifyRegister(name, out var index) == GuestRegisterClass.Fpr ? index : -1;

    private static uint FprBit(string? name) => KnownSingleFprBit(name) is var bit and >= 0 ? 1u << bit : 0u;

    // Only keep native locals that feed a single, paired or store instruction.
    private static (uint Singles, uint Pairs, uint SavedPs1, uint CopiedPs1, uint ExtendedPs1) CollectNativeFprs(
        IrFunction func, KnownSingleFprFacts analysis, HashSet<IrInstruction> extendedMoves)
    {
        if (!analysis.Enabled) return default;
        uint singles = 0, pairs = 0, savedPs1 = 0, copiedPs1 = 0, extendedPs1 = 0;
        var copies = new List<(uint Destination, uint Source)>();
        foreach (var block in func.Blocks)
        {
            var state = analysis.StateIn(block.Label);
            foreach (var ins in block.Instructions)
            {
                var facts = state.Values;
                savedPs1 |= state.SeparatePs1 & PairedInputs(ins);
                if (state.NeedsExtendedLanes(ins, analysis.PackedWrites))
                {
                    extendedMoves.Add(ins);
                    if (ins is IrCall move)
                        extendedPs1 |= FprBit(move.Destination);
                }
                if (ins is IrCall { Target: "PPC_PsSetResultFlags", Arguments: [_, var result] })
                    savedPs1 |= state.WidePs1 & FprBit(result.RegisterName);
                switch (ins)
                {
                    case IrAssign assign when FprBit(assign.Destination) != 0:
                        copies.Add((FprBit(assign.Destination), FprBit(assign.Value.RegisterName)));
                        copiedPs1 |= state.DefinedPs1 & FprBit(assign.Destination);
                        break;
                    case IrBinary { Op: "fneg" or "fabs" } bin:
                        copies.Add((FprBit(bin.Destination), FprBit(bin.Left.RegisterName)));
                        break;
                    case IrStore { SizeBytes: 4 } store:
                        singles |= facts.Single & FprBit(store.Source.RegisterName);
                        break;
                    case IrResolvedStore { SizeBytes: 4 } store:
                        singles |= facts.Single & FprBit(store.Source.RegisterName);
                        break;
                    case IrResolvedStorePair { ElementSizeBytes: 4 } store:
                        singles |= facts.Single & (FprBit(store.FirstSource.RegisterName) | FprBit(store.SecondSource.RegisterName));
                        break;
                    case IrCall { Arguments: [_, var source, { Constant: 0 }, { Constant: 0 }] } store
                        when store.Target.Equals("PPC_PsqStKnown_00000000", StringComparison.OrdinalIgnoreCase):
                        pairs |= facts.Paired & FprBit(source.RegisterName);
                        break;
                    case IrCall call when InlinePairedCallSpecs.ContainsKey(call.Target) ||
                                          IsSinglePrecisionConsumerTarget(call.Target):
                        var vector = InlinePairedCallSpecs.ContainsKey(call.Target);
                        if (!vector && !call.Arguments.All(arg => facts.IsSingle(arg) || facts.IsPaired(arg)))
                            break;
                        foreach (var arg in call.Arguments)
                        {
                            var bit = FprBit(arg.RegisterName);
                            singles |= (vector ? facts.Rounded : facts.Single) & bit;
                            pairs |= facts.Paired & bit;
                        }
                        break;
                }
                state = analysis.Transfer(ins, state);
            }
        }

        for (var changed = true; changed;)
        {
            var previous = (singles, pairs);
            foreach (var (dst, src) in copies)
            {
                if ((singles & dst) != 0) singles |= src;
                if ((pairs & dst) != 0) pairs |= src;
            }
            changed = previous != (singles, pairs);
        }

        return (singles, pairs, savedPs1, copiedPs1, extendedPs1);
    }

    [ThreadStatic]
    private static NativeFprs? _nativeFprs;

    private static string SingleName(int bit) => $"fpr_single_{bit}";
    private static string PairName(int bit) => $"fpr_pair_{bit}";

    // The local is authoritative until a consumer asks for a double or a
    // context boundary needs the resident FPR. CFG joins only read locals
    // defined on every incoming edge.
    private sealed class NativeFprs(
        uint singles, uint pairs, IrFunction function, IrCfg cfg, KnownSingleFprFacts analysis,
        PairedFlowStateMaps pairFlow, FlagElisionPlan flags)
    {
        private uint _pending;
        private uint _quietPairs;
        private KnownSingleFprs _after;
        private int _join = -1;
        private uint _carried;

        public void BeginBlock(int index)
        {
            if (_join < 0) return;
            // Both arms start with the branch's values. At the join every
            // carried local holds the value written by the arm that ran.
            _pending = _carried;
            if (index == _join)
            {
                _join = -1;
                _carried = 0;
            }
        }

        public void EndBlock(StringBuilder body, int index, FprState state)
        {
            var (facts, definedPs1) = (state.Values, state.DefinedPs1);
            if (_pending == 0) return;
            var block = function.Blocks[index];
            var term = block.Instructions.LastOrDefault();
            if (_join >= 0)
            {
                _pending &= ~_carried;
            }
            else if (term is IrBranch branch)
            {
                var mask = _pending & facts.Single;
                // Fused comparisons read resident operands after this point.
                if (flags.FusedBranches.TryGetValue(block.Label, out var compare))
                    mask &= ~(FprBit(compare.Left.RegisterName) | FprBit(compare.Right.RegisterName));
                if (mask != 0 && DiamondJoin(index, branch) is var join and >= 0)
                {
                    // an arm that fills in ps1 at the join reads the resident register.
                    _carried = mask & analysis.In(function.Blocks[join].Label).Single &
                               ~(analysis.StateIn(function.Blocks[join].Label).DefinedPs1 & ~definedPs1);
                    if (_carried != 0) _join = join;
                    _pending &= ~_carried;
                }
            }
            else if (term is not (IrJumpTable or IrReturn or IrUndefined or IrIndirectJump) &&
                     cfg.Successors(block.Label) is [var next] &&
                     index + 1 < function.Blocks.Count && function.Blocks[index + 1].Label == next &&
                     cfg.Predecessors(next).Count == 1 && next != function.EntryLabel &&
                     analysis.In(next) == facts && pairFlow.Out[block.Label].SetEquals(pairFlow.In[next]) &&
                     function.Blocks[index + 1].Instructions.FirstOrDefault() is not IrPhi)
            {
                return;
            }
            Flush(body, facts);
        }

        // One block per arm, with an optional empty arm. No other entry,
        // context boundary or paired conversion.
        private int DiamondJoin(int index, IrBranch branch)
        {
            var blocks = function.Blocks;
            if (index + 2 >= blocks.Count) return -1;
            var first = blocks[index + 1].Label;
            var second = blocks[index + 2].Label;
            if (!((branch.TrueLabel == first && branch.FalseLabel == second) ||
                  (branch.FalseLabel == first && branch.TrueLabel == second)) ||
                cfg.Successors(first) is not [var next])
                return -1;
            var join = next == second ? index + 2 : index + 3;
            if (join >= blocks.Count || blocks[join].Label != next || cfg.Predecessors(next).Count != 2)
                return -1;

            var paired = pairFlow.Out[blocks[index].Label];
            for (var i = index + 1; i <= join; ++i)
            {
                var block = blocks[i];
                if (block.Label == function.EntryLabel ||
                    !paired.SetEquals(pairFlow.In[block.Label]) ||
                    block.Instructions.TakeWhile(static ins => ins is IrPhi).OfType<IrPhi>()
                        .Any(static phi => !GuestStateLivenessAnalyzer.IsCoalescedPhi(phi)))
                    return -1;
                if (i == join) break;
                if (cfg.Predecessors(block.Label).Count != 1 ||
                    cfg.Successors(block.Label) is not [var successor] || successor != next ||
                    !paired.SetEquals(pairFlow.Out[block.Label]) ||
                    block.Instructions.Any(static ins => ins is IrBranch or IrJumpTable or IrReturn || IsBoundary(ins)))
                    return -1;
            }
            return join;
        }

        public void BeginInstruction(StringBuilder body, IrInstruction ins, KnownSingleFprs after)
        {
            if (_pending != 0)
            {
                var before = _knownSingleFprsBefore;
                if (IsBoundary(ins))
                {
                    // Direct calls choose their synchronization after resolving
                    // argument normalization and any state-free fallback.
                    if (ins is not IrCall call || !TryParseAddress(call.Target, out var address) ||
                        TryGetInlineGuestThunkSpec(address, out _))
                        Flush(body, before);
                }
                else if ((_pending & before.Single & ~before.Rounded) != 0)
                    Flush(body, before, DoubleOperands(ins, before) & before.Single & ~before.Rounded);
            }
            _after = after;
        }

        public void FlushForCall(StringBuilder body, ResidencyBoundarySync sync)
        {
            if (sync.IsCallbackFreeLeaf && _directCallLiveAfter is { } live)
            {
                // Preserve caller values that survive the call and every input
                // needed to retain a partial or conditional callee write.
                _pending &= ~0x3FFFu | sync.FlushFprMask | (live.Fpr & ~sync.ReloadFprMask);
            }
            Flush(body, _knownSingleFprsBefore);
        }

        // A raw lfs needs a checked widening. Keep it in the resident FPR
        // once a double consumer requires it, also for the next boundary.
        private static uint DoubleOperands(IrInstruction ins, KnownSingleFprs before)
        {
            switch (ins)
            {
                case IrSetCrField cmp:
                    return FprBit(cmp.Left.RegisterName) | FprBit(cmp.Right.RegisterName);
                case IrBinary { Op: not ("fneg" or "fabs") } bin:
                    return FprBit(bin.Left.RegisterName) | FprBit(bin.Right.RegisterName);
                case IrCall call when InlineScalarCallSpecs.TryGetValue(call.Target, out var spec):
                    if (spec.KnownSingleHelper is not null &&
                        call.Arguments.All(arg => before.IsSingle(arg) || before.IsPaired(arg)))
                        return 0;
                    uint mask = 0;
                    foreach (var arg in call.Arguments)
                        mask |= FprBit(arg.RegisterName);
                    return mask;
                default:
                    return 0;
            }
        }

        private static bool IsBoundary(IrInstruction ins)
        {
            if (ins is not IrCall call)
                return ins is IrIndirectJump or IrIndirectCall or IrUndefined;
            if (IsGuestCallTarget(call.Target) || FpscrWriterTargets.Contains(call.Target))
                return true;
            if (InlineScalarCallSpecs.ContainsKey(call.Target) || InlinePairedCallSpecs.ContainsKey(call.Target))
                return false;
            var effect = AnalyzeGuestHelperEffect(call);
            return effect.BoundaryFlags != GuestCallBoundaryFlags.None ||
                   (effect.FprReadMask | effect.FprWriteMask) != 0;
        }

        public void EndInstruction() => _pending &= (_after.Single & singles) | (_after.Paired & pairs);

        // A compare may have already widened the source. Keep both forms on fmr.
        public bool TryReuseWidenedCopy(IrAssign copy)
        {
            var raw = _knownSingleFprsBefore.Single & ~_knownSingleFprsBefore.Rounded;
            if (_activeResidency is null || (raw & ~_pending & FprBit(copy.Value.RegisterName)) == 0)
                return false;
            _pending &= ~FprBit(copy.Destination);
            return true;
        }

        public string? Destination(string destination, bool paired, bool quietPair = false)
        {
            var bit = KnownSingleFprBit(destination);
            var active = paired ? _after.Paired & pairs : _after.Single & singles;
            if (bit < 0 || (active & (1u << bit)) == 0) return null;
            _pending |= 1u << bit;
            _quietPairs = quietPair ? _quietPairs | (1u << bit) : _quietPairs & ~(1u << bit);
            return paired ? PairName(bit) : SingleName(bit);
        }

        public string? QuietPair(IrValue value) =>
            (_pending & _quietPairs & FprBit(value.RegisterName)) != 0 ? Read(value, paired: true) : null;

        public string? Read(IrValue value, bool paired)
        {
            var active = paired ? _knownSingleFprsBefore.Paired & pairs : _knownSingleFprsBefore.Single & singles;
            var bit = KnownSingleFprBit(value.RegisterName);
            if (bit < 0 || (active & (1u << bit)) == 0) return null;
            return paired ? PairName(bit) : SingleName(bit);
        }

        public string? ReadPending(int bit) => (_pending & (1u << bit)) != 0
            ? Materialize(bit, _knownSingleFprsBefore)
            : null;

        private static string Materialize(int bit, KnownSingleFprs facts)
        {
            if ((facts.Paired & (1u << bit)) != 0)
                return $"PpcM128ToPsInline({PairName(bit)})";
            return (facts.Rounded & (1u << bit)) != 0
                ? $"static_cast<double>({SingleName(bit)})"
                : $"PpcWidenSingleInline(PpcLoadedSingle{{{SingleName(bit)}}})";
        }

        public void Flush(StringBuilder body, KnownSingleFprs facts, uint mask = uint.MaxValue)
        {
            var writes = _pending & mask;
            _pending &= ~mask;
            while (writes != 0)
            {
                var bit = System.Numerics.BitOperations.TrailingZeroCount(writes);
                writes &= writes - 1;
                var dest = _activeResidency is null ? CtxFprScalarName(bit) : _activeResidency.FprScalar(bit, written: true);
                body.AppendLine($"    {dest} = {Materialize(bit, facts)};");
            }
        }
    }

    private static string? SingleOperand(IrValue value, string scalar, IReadOnlyDictionary<string, bool> localPaired)
    {
        if (IsPairedFloatValue(value, localPaired))
        {
            var pair = _nativeFprs?.Read(value, paired: true);
            if (pair is null) return null;
            // only arithmetic pairs have rounded both lanes. a loaded or moved ps0 may be subnormal.
            var ps0 = $"PpcGetPs0Inline({pair})";
            return _nativeFprs!.QuietPair(value) is null ? $"PpcLoadedSingle{{{ps0}}}" : ps0;
        }

        if (_nativeFprs?.Read(value, paired: false) is { } single)
            return _knownSingleFprsBefore.IsRounded(value) ? single : $"PpcLoadedSingle{{{single}}}";
        return _knownSingleFprsBefore.IsRounded(value) ? $"static_cast<float>({scalar})" : null;
    }

    private static bool IsKnownSingleOperand(IrValue value, IReadOnlyDictionary<string, bool> localPaired) =>
        _knownSingleFprsBefore.IsSingle(value) ||
        (_knownSingleFprsBefore.IsPaired(value) && IsPairedFloatValue(value, localPaired));
}
