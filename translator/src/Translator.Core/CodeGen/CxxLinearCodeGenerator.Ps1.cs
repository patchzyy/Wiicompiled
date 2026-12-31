using System;
using System.Collections.Generic;
using System.Numerics;
using System.Text;
using Translator.Core.Analysis;
using Translator.Core.Ir;

namespace Translator.Core.CodeGen;

public sealed partial class CxxLinearCodeGenerator
{
    private const uint VolatileFprs = 0x3FFFu;

    // a double or scalar move replaces ps0 only. a single result writes both lanes.
    internal readonly record struct FprState(
        KnownSingleFprs Values, uint DefinedPs0, uint DefinedPs1, uint Ps1OnAllPaths, uint Replicated,
        uint WidePs0 = 0, uint WidePs1 = 0)
    {
        // a volatile register left alone on some path can still hold the caller's packed argument.
        public uint Local => DefinedPs0 | Ps1OnAllPaths | WidePs1 | (DefinedPs1 & ~VolatileFprs);

        public uint SeparatePs1 => DefinedPs1 & ~(Replicated | Values.Paired);

        // ps1 only needs one path that defines it, the other edges into the join fill it in.
        public FprState Meet(FprState other) =>
            new(Values.Meet(other.Values), DefinedPs0 & other.DefinedPs0, DefinedPs1 | other.DefinedPs1,
                Ps1OnAllPaths & other.Ps1OnAllPaths, Replicated & other.Replicated,
                WidePs0 | other.WidePs0, WidePs1 | other.WidePs1);

        // a move fed by a local double may produce lanes outside the binary32 range.
        public bool NeedsExtendedLanes(IrInstruction ins, IReadOnlySet<IrInstruction>? packedWrites)
        {
            if ((WidePs0 | WidePs1) == 0) return false;
            if (ins is IrAssign copy) return (WidePs1 & FprBit(copy.Destination)) != 0;
            return ins is IrCall call && IsPairedMove(call) &&
                   ((WidePs0 | WidePs1) & PairedInputs(call)) != 0 && FprBit(call.Destination) != 0 &&
                   packedWrites?.Contains(ins) != true;
        }

        public FprState Transfer(IrInstruction ins, IReadOnlyDictionary<uint, GuestAbiContract>? contracts,
            IReadOnlySet<uint>? overridable, IReadOnlySet<IrInstruction>? packedWrites)
        {
            var values = TransferKnownSingleFprs(ins, Values);
            var (both, scalar, unknown) = LaneWrites(ins, contracts, overridable);
            var ps0 = (DefinedPs0 & ~unknown) | both | scalar;
            // guest returns use scalar f1, even when the caller has no callee contract.
            if (ins is IrIndirectCall || ins is IrCall call && IsGuestCallTarget(call.Target))
                ps0 |= unknown & (1u << 1);
            // a copy of an unclassified argument can still be carrying a packed input.
            if (ins is IrAssign assign && (DefinedPs0 & FprBit(assign.Value.RegisterName)) == 0)
                ps0 &= ~scalar;
            var extended = NeedsExtendedLanes(ins, packedWrites);
            if (extended)
                values = values with
                {
                    Paired = values.Paired & ~(both | scalar),
                    Single = values.Single & ~scalar,
                    Rounded = values.Rounded & ~scalar
                };
            var wide = scalar == 0 ? 0u : ins switch
            {
                IrAssign copy => (WidePs0 & FprBit(copy.Value.RegisterName)) != 0 ? scalar : 0u,
                IrBinary { Op: "fabs" or "fneg" } sign =>
                    (WidePs0 & FprBit(sign.Left.RegisterName)) != 0 ? scalar : 0u,
                _ => scalar
            };
            var widePair = extended ? both : 0u;
            return new(values, ps0, (DefinedPs1 & ~unknown) | both, (Ps1OnAllPaths & ~unknown) | both,
                (Replicated & ~(both | scalar | unknown)) | (both & values.Single),
                (WidePs0 & ~(both | scalar | unknown)) | wide | widePair,
                (WidePs1 & ~(both | unknown)) | widePair);
        }
    }

    private static (uint Both, uint Scalar, uint Unknown) LaneWrites(IrInstruction ins,
        IReadOnlyDictionary<uint, GuestAbiContract>? contracts, IReadOnlySet<uint>? overridable)
    {
        static (uint, uint, uint) Load(string destination, int size) =>
            size == 4 ? (FprBit(destination), 0u, 0u) : (0u, FprBit(destination), 0u);

        switch (ins)
        {
            case IrLoad load:
                return Load(load.Destination, load.SizeBytes);
            case IrResolvedLoad load:
                return Load(load.Destination, load.SizeBytes);
            case IrResolvedLoadPair { ElementSizeBytes: 4 } pair:
                return (FprBit(pair.FirstDestination) | FprBit(pair.SecondDestination), 0, 0);
            case IrResolvedPsqLoad load:
                return (FprBit(load.Destination), 0, 0);
            case IrAssign assign:
                return (0, FprBit(assign.Destination), 0);
            case IrBinary bin:
                return bin.Op is "frsp" or "frsp_noni"
                    ? (FprBit(bin.Destination), 0u, 0u) : (0u, FprBit(bin.Destination), 0u);
            case IrCall call when IsGuestCallTarget(call.Target):
                if (TryParseAddress(call.Target, out var address))
                {
                    if (TryGetInlineGuestThunkSpec(address, out var spec))
                        return spec.Kind == InlineGuestThunkKind.RestFpr
                            ? (0u, uint.MaxValue << spec.StartRegister, 0u) : default;
                    if (contracts is not null && contracts.TryGetValue(address, out var contract) &&
                        !contract.HasFullSynchronizationFence && overridable?.Contains(address) != true)
                        return (0, 0, contract.FprPossibleWriteMask & VolatileFprs);
                }
                return (0, 0, VolatileFprs);
            case IrIndirectCall:
                return (0, 0, VolatileFprs);
            case IrCall call:
                var destination = FprBit(call.Destination);
                if (IsPairedProducerTarget(call.Target) || KnownSingleProducerTargets.Contains(call.Target))
                    return (destination, 0, 0);
                if (call.Target.Equals("PPC_PsToScalar", StringComparison.OrdinalIgnoreCase))
                    return (0, destination, 0);
                return (0, destination, AnalyzeGuestHelperEffect(call).FprWriteMask);
            default:
                return default;
        }
    }

    private static uint PairedInputs(IrInstruction ins)
    {
        if (ins is IrResolvedPsqStore store)
            return FprBit(store.Source.RegisterName);
        if (ins is not IrCall call || !IsPairedConsumerTarget(call.Target))
            return 0;
        uint inputs = 0;
        foreach (var arg in call.Arguments)
            inputs |= FprBit(arg.RegisterName);
        return inputs;
    }

    [ThreadStatic]
    private static (uint Local, uint Saved, uint Separate) _ps1Before;

    private static bool HasSeparatePs1(IrValue value) => (_ps1Before.Separate & FprBit(value.RegisterName)) != 0;

    private static string Ps1Name(int bit) => $"fpr_ps1_{bit}";

    // an edge without a ps1 of its own uses what a paired read of the register would have seen there.
    private static void EmitPs1OnEdge(StringBuilder body, string pad, uint missing, uint packedInputs,
        IReadOnlySet<string>? paired)
    {
        for (; missing != 0; missing &= missing - 1)
        {
            var bit = BitOperations.TrailingZeroCount(missing);
            var value = _activeResidency?.FprScalar(bit, written: false) ?? CtxFprScalarName(bit);
            var packed = paired?.Contains(FprRegisterName(bit)) == true;
            var incoming = (packedInputs & (1u << bit)) != 0;
            var lane = packed || incoming ? "PpcGetPs1Inline" : "PpcNarrowPairedOperandInline";
            body.AppendLine($"{pad}{Ps1Name(bit)} = {lane}({value});");
            if (incoming && !packed)
            {
                // an untouched paired argument has no local paired tag. split it
                // on this edge so the join sees the same representation on both arms.
                var dest = _activeResidency?.FprScalar(bit, written: true) ?? CtxFprScalarName(bit);
                body.AppendLine($"{pad}{dest} = PPC_PsToScalarInline({value});");
            }
        }
    }

    // capture each full definition, including both predecessors of a mixed join.
    private static void EmitPs1Writes(StringBuilder body, uint writes, KnownSingleFprs after,
        uint nativeSingles, uint nativePairs)
    {
        while (writes != 0)
        {
            var bit = BitOperations.TrailingZeroCount(writes);
            var mask = 1u << bit;
            writes &= writes - 1;
            var paired = (after.Paired & mask) != 0;
            var value = (mask & (paired ? nativePairs : nativeSingles)) != 0
                ? paired ? $"PpcGetPs1Inline({PairName(bit)})" : SingleName(bit)
                : paired ? $"PpcGetPs1Inline({Storage()})" : $"PpcNarrowPairedOperandInline({Storage()})";
            body.AppendLine($"    {Ps1Name(bit)} = {value};");

            string Storage() => _activeResidency?.FprScalar(bit, written: false) ?? CtxFprScalarName(bit);
        }
    }
}
