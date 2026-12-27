using System;
using System.Collections.Generic;
using System.Numerics;
using System.Text;
using Translator.Core.Analysis;
using Translator.Core.Ir;

namespace Translator.Core.CodeGen;

public sealed partial class CxxLinearCodeGenerator
{
    // a double or scalar move replaces ps0 only. a single result writes both lanes.
    internal readonly record struct FprState(KnownSingleFprs Values, uint DefinedPs0, uint DefinedPs1, uint Replicated)
    {
        public uint SeparatePs1 => DefinedPs1 & ~(Replicated | Values.Paired);

        public FprState Meet(FprState other) =>
            new(Values.Meet(other.Values), DefinedPs0 & other.DefinedPs0, DefinedPs1 & other.DefinedPs1,
                Replicated & other.Replicated);

        public FprState Transfer(IrInstruction ins, IReadOnlyDictionary<uint, GuestAbiContract>? contracts,
            IReadOnlySet<uint>? overridable)
        {
            var values = TransferKnownSingleFprs(ins, Values);
            var (both, scalar, unknown) = LaneWrites(ins, contracts, overridable);
            var ps0 = (DefinedPs0 & ~unknown) | both | scalar;
            // a copy of an unclassified argument can still be carrying a packed input.
            if (ins is IrAssign assign && (DefinedPs0 & FprBit(assign.Value.RegisterName)) == 0)
                ps0 &= ~scalar;
            return new(values, ps0, (DefinedPs1 & ~unknown) | both,
                (Replicated & ~(both | scalar | unknown)) | (both & values.Single));
        }
    }

    private static (uint Both, uint Scalar, uint Unknown) LaneWrites(IrInstruction ins,
        IReadOnlyDictionary<uint, GuestAbiContract>? contracts, IReadOnlySet<uint>? overridable)
    {
        const uint volatileFprs = 0x3FFFu;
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
                        return (0, 0, contract.FprPossibleWriteMask & volatileFprs);
                }
                return (0, 0, volatileFprs);
            case IrIndirectCall:
                return (0, 0, volatileFprs);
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
