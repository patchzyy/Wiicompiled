using System;
using System.Collections.Generic;
using System.Linq;
using System.Text;
using Translator.Core.Analysis;
using Translator.Core.Ir;
using Translator.Core.Representation;

namespace Translator.Core.CodeGen;

public sealed partial class CxxLinearCodeGenerator
{
    private static bool IsPairedMove(IrInstruction ins) => ins is IrCall
    {
        Target: "PPC_PsMr" or "PPC_PsNeg" or "PPC_PsAbs" or "PPC_PsNabs" or
            "PPC_PsMerge00" or "PPC_PsMerge01" or "PPC_PsMerge10" or "PPC_PsMerge11" or
            "PPC_PsSel" or "PPC_PsSum0" or "PPC_PsSum1" or "PPC_PsRes" or "PPC_PsRsqrte"
    };

    // a callee only receives one 64-bit fpr. keep the packed lowering for the
    // reaching definitions of paired arguments, including across branches.
    private static HashSet<IrInstruction>? FindPackedArgumentWrites(IrFunction function,
        List<int>[] predecessors, IReadOnlyDictionary<uint, GuestAbiContract>? contracts,
        IReadOnlySet<uint>? overridable, IGuestFunctionAbiProvider? abi)
    {
        HashSet<IrInstruction>? writes = null;
        var blocks = function.Blocks;
        if (!blocks.Any(static block => block.Instructions.Any(IsPairedMove))) return null;
        uint[]? seen = null;
        Stack<(int Block, uint Mask)>? pending = null;

        void Walk(int block, uint mask, bool collectCalls)
        {
            var instructions = blocks[block].Instructions;
            for (var i = instructions.Count - 1; i >= 0; --i)
            {
                var ins = instructions[i];
                if (collectCalls && ins is IrCall call && IsGuestCallTarget(call.Target))
                {
                    var direct = TryParseAddress(call.Target, out var address);
                    if (direct && TryGetInlineGuestThunkSpec(address, out _))
                        continue;
                    uint inputs = VolatileFprs & ~1u;
                    var hasContract = false;
                    if (direct && contracts?.TryGetValue(address, out var contract) == true &&
                        !contract.HasFullSynchronizationFence && overridable?.Contains(address) != true)
                    {
                        inputs = contract.FprReadBeforeWriteMask;
                        hasContract = true;
                        mask &= ~contract.DefiniteFullFprWriteMask;
                    }
                    if (inputs != 0 && abi?.TryGetGuestFunctionAbi(call.Target, out var signature) == true)
                    {
                        if (!hasContract && signature.HasKnownArgumentRegisters &&
                            (!direct || overridable?.Contains(address) != true))
                        {
                            inputs = 0;
                            foreach (var name in signature.ArgumentRegisters)
                                inputs |= FprBit(name);
                        }
                        foreach (var name in signature.ScalarFloatArgumentRegisters)
                            inputs &= ~FprBit(name);
                    }
                    mask |= inputs;
                }
                else if (mask != 0)
                {
                    var (both, scalar, _) = LaneWrites(ins, contracts, overridable);
                    if ((both & mask) != 0 && IsPairedMove(ins))
                        (writes ??= new(ReferenceEqualityComparer.Instance)).Add(ins);
                    // fmr replaces ps0 only. the callee still needs the old ps1.
                    mask &= ins is IrAssign ? ~both : ~(both | scalar);
                    if (mask == 0 && !collectCalls) break;
                }
            }
            if (mask == 0 || predecessors[block].Count == 0) return;
            seen ??= new uint[blocks.Count];
            foreach (var pred in predecessors[block])
            {
                var fresh = mask & ~seen[pred];
                if (fresh == 0) continue;
                seen[pred] |= fresh;
                (pending ??= new()).Push((pred, fresh));
            }
        }

        for (var block = 0; block < blocks.Count; ++block)
            Walk(block, 0, collectCalls: true);
        while (pending is { Count: > 0 })
        {
            var (block, mask) = pending.Pop();
            Walk(block, mask, collectCalls: false);
        }
        return writes;
    }

    // a packed pair cannot hold the exponent of an lfd operand. keep ps0 in the
    // scalar register and use the existing saved lane for ps1 until a full write.
    private static void EmitExtendedMove(IrInstruction instruction, StringBuilder body, string pad,
        RepresentationEnvironment types, Dictionary<string, bool> localPaired, uint savedPs1)
    {
        if (instruction is IrAssign copy)
        {
            var value = ToScalarFloatExpression(copy.Value, types, localPaired);
            body.AppendLine($"{pad}{ToDestination(copy.Destination, types)} = {value};");
            localPaired[GetRegisterBaseName(copy.Destination)] = false;
            return;
        }

        var call = (IrCall)instruction;
        string Ps0(int index) => ToScalarFloatExpression(call.Arguments[index], types, localPaired);
        string Ps1(int index, string read = "Value")
        {
            var arg = call.Arguments[index];
            if (IsPairedFloatValue(arg, localPaired))
                return $"PpcWidenLaneInline(PpcGetPs1Inline({ToExpression(arg, types)}))";
            var source = HasSeparatePs1(arg) ? Ps1Name(KnownSingleFprBit(arg.RegisterName)) : Ps0(index);
            return $"PpcExtendedPs1{{{source}}}.{read}()";
        }

        string Round(string value) => $"PpcRoundPs0Inline({value})";
        string Sum() => $"PpcPsSumLaneInline({Ps0(0)}, {Ps1(1)})";
        var (first, second) = call.Target switch
        {
            "PPC_PsMr" => (Round(Ps0(0)), Ps1(0)),
            "PPC_PsNeg" => (Round($"-({Ps0(0)})"), $"-({Ps1(0)})"),
            "PPC_PsAbs" => (Round($"std::fabs({Ps0(0)})"), $"std::fabs({Ps1(0)})"),
            "PPC_PsNabs" => (Round($"-std::fabs({Ps0(0)})"), $"-std::fabs({Ps1(0)})"),
            "PPC_PsMerge00" => (Round(Ps0(0)), Ps0(1)),
            "PPC_PsMerge01" => (Round(Ps0(0)), Ps1(1)),
            "PPC_PsMerge10" => (Ps1(0), Ps0(1)),
            "PPC_PsMerge11" => (Ps1(0), Ps1(1)),
            "PPC_PsSel" => (Round($"PPC_Fsel({Ps0(1)}, {Ps0(2)}, {Ps0(0)})"),
                $"PPC_Fsel({Ps1(1)}, {Ps1(2)}, {Ps1(0)})"),
            "PPC_PsSum0" => (Sum(), Ps1(2)),
            "PPC_PsSum1" => ($"PpcRoundPs0Inline<true>({Ps0(2)})", Sum()),
            "PPC_PsRes" => ($"PpcTruncatePsLaneInline(PpcApproximateReciprocalInline({Ps0(0)}))",
                $"PpcApproximateReciprocalInline({Ps1(0, "ReciprocalInput")})"),
            "PPC_PsRsqrte" => ($"PpcTruncatePsLaneInline(PpcApproximateReciprocalSquareRootInline({Ps0(0)}))",
                $"PpcApproximateReciprocalSquareRootInline({Ps1(0, "RsqrteInput")})"),
            _ => throw new InvalidOperationException($"Unexpected extended move {call.Target}")
        };

        var dest = ToDestination(call.Destination, types);
        if ((savedPs1 & FprBit(call.Destination)) != 0)
        {
            // either source can alias the destination, including a lane swap.
            body.AppendLine($"{pad}{{");
            body.AppendLine($"{pad}    const double movedPs0 = {first};");
            body.AppendLine($"{pad}    {Ps1Name(KnownSingleFprBit(call.Destination))} = PpcExtendedPs1{{{second}}};");
            body.AppendLine($"{pad}    {dest} = movedPs0;");
            body.AppendLine($"{pad}}}");
        }
        else
            body.AppendLine($"{pad}{dest} = {first};");
        localPaired[GetRegisterBaseName(call.Destination)] = false;
    }
}
