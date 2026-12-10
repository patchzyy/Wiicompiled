using System;
using System.Collections.Generic;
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
    /// the host's NI mode (DAZ/FZ) cannot read it differently in float arithmetic than in double.
    /// An lfs result is only <see cref="Single"/>: it may be a subnormal that DAZ would zero.
    /// <see cref="Shadowed"/> (a subset of <see cref="Single"/>): the FPR's float shadow local
    /// (<see cref="FprShadowName"/>) was written with the value, as an lfs result and its
    /// fmr/fneg/fabs copies do. A shadow is exactly the float the double widens from, or a NaN
    /// for "unknown" (an lfs of a subnormal, infinity or NaN; see PpcWidenSingleBitsInline), so a
    /// float op may read it where a subnormal operand would be wrong under DAZ.
    /// </summary>
    internal readonly record struct KnownSingleFprs(uint Single, uint Rounded, uint Shadowed = 0)
    {
        public static readonly KnownSingleFprs None = default;

        public KnownSingleFprs Meet(KnownSingleFprs other) =>
            new(Single & other.Single, Rounded & other.Rounded, Shadowed & other.Shadowed);

        public KnownSingleFprs Set(string? destination, bool single, bool rounded, bool shadowed = false)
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
                single && shadowed ? Shadowed | mask : Shadowed & ~mask);
        }

        /// <summary>
        /// Copies <paramref name="source"/>'s facts to <paramref name="destination"/>. The emitter
        /// copies the shadow along with them (<see cref="EmitFprShadowCopy"/>).
        /// </summary>
        public KnownSingleFprs Copy(string? destination, IrValue source) =>
            Set(destination, IsSet(Single, source), IsSet(Rounded, source), IsSet(Shadowed, source));

        public bool IsSingle(IrValue value) => IsSet(Single, value);

        public bool IsRounded(IrValue value) => IsSet(Rounded, value);

        public bool IsShadowed(IrValue value) => IsSet(Shadowed, value);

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
    internal sealed record KnownSingleFprFacts(IReadOnlyDictionary<string, KnownSingleFprs> BlockIn, bool Enabled = true)
    {
        public static readonly KnownSingleFprFacts None = new(new Dictionary<string, KnownSingleFprs>(), Enabled: false);

        public KnownSingleFprs In(string blockLabel) =>
            BlockIn.TryGetValue(blockLabel, out var facts) ? facts : KnownSingleFprs.None;

        /// <summary>The facts after <paramref name="ins"/>; always empty when disabled.</summary>
        public KnownSingleFprs Transfer(IrInstruction ins, KnownSingleFprs facts) =>
            Enabled ? TransferKnownSingleFprs(ins, facts) : KnownSingleFprs.None;
    }

    /// <summary>
    /// The known-single facts in front of the instruction being emitted. Set by the block loop in
    /// <c>EmitWithFacts</c> and read by the float arithmetic and store emitters; empty outside it,
    /// so any other emission path sees every FPR as unknown. Thread-static like the other ambient
    /// emission state, since translation runs Parallel.For over functions.
    /// </summary>
    [ThreadStatic]
    private static KnownSingleFprs _knownSingleFprsBefore;

    /// <summary>
    /// Appended to a float32 store helper name (FlatWriteFloat32, FlatWriteRamFloat32,
    /// WriteResolvedFloat32, StackWriteFloat32) to select its known-single form.
    /// </summary>
    private const string KnownSingleFloat32StoreSuffix = "KnownSingle";

    /// <summary>Single-precision arithmetic: the result is rounded to single (and NI-flushed).</summary>
    private static readonly HashSet<string> KnownSingleProducerTargets = new(StringComparer.OrdinalIgnoreCase)
    {
        "PPC_Fadds", "PPC_Fsubs", "PPC_Fmuls", "PPC_Fdivs",
        "PPC_FaddsNoNi", "PPC_FsubsNoNi", "PPC_FmulsNoNi", "PPC_FdivsNoNi",
        "PPC_Fmadds", "PPC_Fmsubs", "PPC_Fnmadds", "PPC_Fnmsubs"
    };

    /// <summary>
    /// FPSCR writers. One can switch FPSCR[NI] (and with it the host flush mode) between producing
    /// a value and consuming it, so a single subnormal rounded under NI=0 could reach float
    /// arithmetic that runs with DAZ.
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
    internal static KnownSingleFprFacts ComputeKnownSingleFprFacts(IrFunction func, IrCfg cfg)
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

        // Optimistic start for the greatest fixpoint, so a loop can keep a fact the body preserves.
        var all = new KnownSingleFprs(uint.MaxValue, uint.MaxValue, uint.MaxValue);
        var inFacts = new KnownSingleFprs[blockCount];
        var outFacts = new KnownSingleFprs[blockCount];
        for (var i = 0; i < blockCount; i++)
        {
            inFacts[i] = outFacts[i] = StartsUnknown(i) ? KnownSingleFprs.None : all;
        }

        var changed = true;
        while (changed)
        {
            changed = false;
            for (var b = 0; b < blockCount; b++)
            {
                var newIn = KnownSingleFprs.None;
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
                    newOut = TransferKnownSingleFprs(ins, newOut);
                }

                if (newIn != inFacts[b] || newOut != outFacts[b])
                {
                    inFacts[b] = newIn;
                    outFacts[b] = newOut;
                    changed = true;
                }
            }
        }

        var blockIn = new Dictionary<string, KnownSingleFprs>(blockCount, comparer);
        for (var i = 0; i < blockCount; i++)
        {
            blockIn.TryAdd(blocks[i].Label, inFacts[i]);
        }

        return new KnownSingleFprFacts(blockIn);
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
                    "fneg" or "fabs" => facts.Copy(bin.Destination, bin.Left),
                    _ => facts.Set(bin.Destination, single: false, rounded: false)
                };
            // Every float32 load into an FPR writes the FPR's shadow (see FprShadowArgument).
            case IrLoad load:
                return facts.Set(load.Destination, load.SizeBytes == 4, rounded: false, shadowed: true);
            case IrResolvedLoad load:
                return facts.Set(load.Destination, load.SizeBytes == 4, rounded: false, shadowed: true);
            case IrResolvedLoadPair pair:
                return facts
                    .Set(pair.FirstDestination, pair.ElementSizeBytes == 4, rounded: false, shadowed: true)
                    .Set(pair.SecondDestination, pair.ElementSizeBytes == 4, rounded: false, shadowed: true);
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
                    if (!InlineScalarCallSpecs.ContainsKey(call.Target))
                    {
                        var effect = AnalyzeGuestHelperEffect(call);
                        if (effect.BoundaryFlags != GuestCallBoundaryFlags.None)
                        {
                            return KnownSingleFprs.None;
                        }

                        facts = new(facts.Single & ~effect.FprWriteMask, facts.Rounded & ~effect.FprWriteMask,
                            facts.Shadowed & ~effect.FprWriteMask);
                    }

                    if (string.IsNullOrWhiteSpace(call.Destination))
                    {
                        return facts;
                    }

                    var produced = KnownSingleProducerTargets.Contains(call.Target);
                    return facts.Set(call.Destination, produced, produced);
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
                // Anything else that defines an FPR (e.g. a paired-single psq load) is unknown.
                foreach (var definition in IrRegisterDataFlow.Definitions(ins))
                {
                    facts = facts.Set(definition, single: false, rounded: false);
                }

                return facts;
        }
    }

    /// <summary>
    /// The FPRs whose float shadows the body being emitted declares and writes
    /// (<see cref="CollectFprShadowMask"/>). Set per body together with the facts; zero for a body
    /// without facts, which never reads a shadow.
    /// </summary>
    [ThreadStatic]
    private static uint _fprShadowMask;

    /// <summary>The float shadow local of FPR <paramref name="fpr"/>.</summary>
    internal static string FprShadowName(int fpr) => $"fpr_shadow_{fpr}";

    /// <summary>
    /// The FPRs a body keeps float shadows for: those a shadow is written for (float32 load and
    /// fmr/fneg/fabs destinations, the only instructions that write one) and that can be read as
    /// one (an operand of a float-evaluated single op or the source of a float32 store, or the
    /// source of a copy into such an FPR). A Shadowed fact is only used for an FPR in this mask.
    /// </summary>
    internal static uint CollectFprShadowMask(IrFunction func)
    {
        var written = 0u;
        var read = 0u;
        var copies = new List<(int Destination, int Source)>();
        static uint BitOf(string? name)
        {
            var bit = KnownSingleFprBit(name);
            return bit >= 0 ? 1u << bit : 0u;
        }

        static uint BitOfValue(IrValue value) =>
            value is { Kind: "register", RegisterName: { } name } ? BitOf(name) : 0u;

        void AddCopy(string destination, IrValue source)
        {
            written |= BitOf(destination);
            var destinationBit = KnownSingleFprBit(destination);
            var sourceBit = source is { Kind: "register", RegisterName: { } name } ? KnownSingleFprBit(name) : -1;
            if (destinationBit >= 0 && sourceBit >= 0)
            {
                copies.Add((destinationBit, sourceBit));
            }
        }

        foreach (var block in func.Blocks)
        {
            foreach (var ins in block.Instructions)
            {
                switch (ins)
                {
                    case IrLoad { SizeBytes: 4 } load:
                        written |= BitOf(load.Destination);
                        break;
                    case IrResolvedLoad { SizeBytes: 4 } load:
                        written |= BitOf(load.Destination);
                        break;
                    case IrResolvedLoadPair { ElementSizeBytes: 4 } pair:
                        written |= BitOf(pair.FirstDestination) | BitOf(pair.SecondDestination);
                        break;
                    case IrAssign assign:
                        AddCopy(assign.Destination, assign.Value);
                        break;
                    case IrBinary { Op: "fneg" or "fabs" } bin:
                        AddCopy(bin.Destination, bin.Left);
                        break;
                    case IrStore { SizeBytes: 4 } store:
                        read |= BitOfValue(store.Source);
                        break;
                    case IrResolvedStore { SizeBytes: 4 } store:
                        read |= BitOfValue(store.Source);
                        break;
                    case IrCall call when InlineScalarCallSpecs.TryGetValue(call.Target, out var spec) &&
                                          spec.KnownSingleHelper is not null:
                        foreach (var argument in call.Arguments)
                        {
                            read |= BitOfValue(argument);
                        }

                        break;
                }
            }
        }

        // A copy into a read FPR reads its source's shadow.
        for (var changed = true; changed;)
        {
            changed = false;
            foreach (var (destination, source) in copies)
            {
                if ((read & (1u << destination)) != 0 && (read & (1u << source)) == 0)
                {
                    read |= 1u << source;
                    changed = true;
                }
            }
        }

        return written & read;
    }

    /// <summary>Whether <paramref name="value"/>'s shadow holds its float here.</summary>
    private static bool HasFprShadow(IrValue value) =>
        value is { Kind: "register", RegisterName: { } name } &&
        KnownSingleFprBit(name) is var bit and >= 0 &&
        (_fprShadowMask & (1u << bit)) != 0 &&
        _knownSingleFprsBefore.IsShadowed(value);

    /// <summary>
    /// The trailing shadow argument of a float32 load helper writing <paramref name="destination"/>
    /// (", fpr_shadow_N"), or empty when the destination is no FPR or the body writes no shadows.
    /// Matches the Shadowed fact every such load sets in <see cref="TransferKnownSingleFprs"/>.
    /// </summary>
    private static string FprShadowArgument(string destination)
    {
        var bit = KnownSingleFprBit(destination);
        return bit >= 0 && (_fprShadowMask & (1u << bit)) != 0 ? $", {FprShadowName(bit)}" : string.Empty;
    }

    /// <summary>
    /// After fmr/fneg/fabs of a shadowed FPR, writes the destination's shadow, keeping it in step
    /// with the Shadowed fact <see cref="KnownSingleFprs.Copy"/> gives the destination. A
    /// negated or absolute shadow is still exact (the double op only changes the sign bit too),
    /// and an unknown (NaN) shadow stays NaN.
    /// </summary>
    private static void EmitFprShadowCopy(StringBuilder sb, string pad, string destination, IrValue source, string op)
    {
        var destinationBit = KnownSingleFprBit(destination);
        if (destinationBit < 0 || (_fprShadowMask & (1u << destinationBit)) == 0 ||
            !_knownSingleFprsBefore.IsShadowed(source) || source.RegisterName is null)
        {
            return;
        }

        // The mask's copy closure puts a shadowed source of a kept destination in the mask too;
        // otherwise the destination's Shadowed fact would claim a shadow nobody wrote.
        if (!HasFprShadow(source))
        {
            throw new InvalidOperationException(
                $"FPR shadow copy {destination} <- {source.RegisterName} has no source shadow.");
        }

        var sourceShadow = FprShadowName(KnownSingleFprBit(source.RegisterName));
        var value = op switch
        {
            "fneg" => $"-{sourceShadow}",
            "fabs" => $"std::fabs({sourceShadow})",
            _ => sourceShadow
        };
        sb.AppendLine($"{pad}{FprShadowName(destinationBit)} = {value};");
    }

    /// <summary>
    /// The float an operand of a float-evaluated single op is passed as: static_cast of a value
    /// rounded in this function (exact, and folded into its producer), else its shadow. Null when
    /// it is neither, so the generic forms apply.
    /// </summary>
    private static string? SingleOperandFloatExpression(IrValue value, string expression, IReadOnlyDictionary<string, bool> localPaired)
    {
        if (IsRoundedSingleOperand(value, localPaired))
        {
            return $"static_cast<float>({expression})";
        }

        if (HasFprShadow(value) && IsScalarOperand(value, localPaired))
        {
            return FprShadowName(KnownSingleFprBit(value.RegisterName!));
        }

        return null;
    }

    /// <summary>
    /// Helper name suffix and trailing argument of an stfs of <paramref name="source"/>: the
    /// known-single narrowing for a rounded single, the shadow store for an lfs value (its shadow
    /// passed last), else the generic store.
    /// </summary>
    private static (string Suffix, string Argument) Float32StoreForm(IrValue source, IReadOnlyDictionary<string, bool> localPaired)
    {
        if (IsRoundedSingleOperand(source, localPaired))
        {
            return (KnownSingleFloat32StoreSuffix, string.Empty);
        }

        if (HasFprShadow(source) && IsScalarOperand(source, localPaired))
        {
            return (ShadowFloat32StoreSuffix, $", {FprShadowName(KnownSingleFprBit(source.RegisterName!))}");
        }

        return (string.Empty, string.Empty);
    }

    /// <summary>
    /// Appended to a float32 store helper name to select its shadow form, which takes the source
    /// FPR's shadow as an extra last argument.
    /// </summary>
    private const string ShadowFloat32StoreSuffix = "Shadow";

    private static int KnownSingleFprBit(string? name) =>
        name is not null && ClassifyRegister(name, out var index) == GuestRegisterClass.Fpr ? index : -1;

    /// <summary>
    /// The paired tag check is redundant with the analysis (paired producers never yield a known
    /// single value) and only keeps the two from ever disagreeing silently.
    /// </summary>
    private static bool IsScalarOperand(IrValue value, IReadOnlyDictionary<string, bool> localPaired) =>
        !IsPairedFloatValue(value, localPaired);

    /// <summary>Whether an operand of the instruction being emitted is exactly a float.</summary>
    private static bool IsKnownSingleOperand(IrValue value, IReadOnlyDictionary<string, bool> localPaired) =>
        _knownSingleFprsBefore.IsSingle(value) && IsScalarOperand(value, localPaired);

    /// <summary>
    /// Whether an operand of the instruction being emitted is a single-precision result rounded in
    /// the current FP mode (see <see cref="KnownSingleFprs.Rounded"/>).
    /// </summary>
    private static bool IsRoundedSingleOperand(IrValue value, IReadOnlyDictionary<string, bool> localPaired) =>
        _knownSingleFprsBefore.IsRounded(value) && IsScalarOperand(value, localPaired);
}
