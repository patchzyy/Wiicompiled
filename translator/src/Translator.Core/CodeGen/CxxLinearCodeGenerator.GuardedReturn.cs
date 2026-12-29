using System;
using System.Collections.Generic;
using System.Linq;
using System.Text;
using Translator.Core.Analysis;
using Translator.Core.Ir;

namespace Translator.Core.CodeGen;

public sealed partial class CxxLinearCodeGenerator
{
    // A guarded initializer can have an opaque call graph while its initialized arm
    // just returns a constant. Prove the entire nonzero path, including the frame.
    private static GuardedConstantReturn? PlanGuardedConstantReturn(IrFunction function)
    {
        if (function.Blocks.Count < 2 || function.Blocks[0].Label != function.EntryLabel ||
            function.Blocks[0].Instructions.LastOrDefault() is not IrBranch branch ||
            !TryParseSingleCrBitTest(branch, out var field, out var bit, out var testSet) || bit != CrBit.Equal)
            return null;

        static IrInstruction[] Body(IrBasicBlock block) => block.Instructions
            .Where(static i => i is not IrTracePpc && !(i is IrPhi phi && GuestStateLivenessAnalyzer.IsCoalescedPhi(phi)))
            .ToArray();
        static bool Reg(IrValue value, string name) =>
            value is { Kind: "register", RegisterName: { } source } && GetRegisterBaseName(source) == name;
        static bool Stack(IrAddress address) => GetRegisterBaseName(address.Base) == "r1";

        if (Body(function.Blocks[0]) is not
            [
                IrStore { SizeBytes: 4 } backChain,
                IrBinary { Op: "add", Right.Kind: "const" } push,
                IrAssign link,
                IrStore { SizeBytes: 4 } saveLink,
                IrStore { SizeBytes: 4, Source.Kind: "register", Source.RegisterName: { } saved } save,
                IrLoad { SizeBytes: 1 } guard,
                IrBinary { Op: "sext", Right.Kind: "const", Right.Constant: 8 } extend,
                IrSetCrField { Right.Kind: "const", Right.Constant: 0, IsUnsigned: false } compare,
                IrBranch
            ] ||
            !Stack(backChain.Address) || !Reg(backChain.Source, "r1") ||
            GetRegisterBaseName(push.Destination) != "r1" || !Reg(push.Left, "r1") ||
            push.Right.Constant != backChain.Address.Offset ||
            GetRegisterBaseName(link.Destination) != "r0" || !Reg(link.Value, "lr") ||
            !Stack(saveLink.Address) || !Reg(saveLink.Source, "r0") || !Stack(save.Address) ||
            ClassifyRegister(saved, out var savedGpr) != GuestRegisterClass.Gpr || savedGpr < 14 ||
            ClassifyRegister(guard.Address.Base, out var guardBase) != GuestRegisterClass.Gpr || guardBase < 2 ||
            GetRegisterBaseName(guard.Destination) != "r0" || !Reg(extend.Left, "r0") ||
            GetRegisterBaseName(extend.Destination) != "r0" || !Reg(compare.Left, "r0") ||
            compare.FieldIndex != field)
            return null;

        // Back chain at the bottom, saved GPR inside the frame, LR in the caller's linkage area.
        if (backChain.Address.Offset is < short.MinValue or > -8)
            return null;
        var size = -backChain.Address.Offset;
        if (saveLink.Address.Offset != size + 4 || save.Address.Offset < 4 || save.Address.Offset > size - 4)
            return null;

        var nonzero = testSet ? branch.FalseLabel : branch.TrueLabel;
        var exit = function.Blocks.FirstOrDefault(b => b.Label == nonzero);
        if (exit is null || Body(exit) is not
            [
                IrLoad { SizeBytes: 4 } restore,
                IrAssign { Value.Kind: "const", Value.Constant: { } start } result,
                IrLoad { SizeBytes: 4 } restoreLink,
                IrBinary { Op: "add", Right.Kind: "const", Right.Constant: { } delta } add,
                IrAssign returnLink,
                IrBinary { Op: "add", Right.Kind: "const" } pop,
                IrReturn { Value: null }
            ] ||
            !Stack(restore.Address) || restore.Address.Offset != save.Address.Offset ||
            GetRegisterBaseName(restore.Destination) != GprRegisterName(savedGpr) ||
            GetRegisterBaseName(result.Destination) != "r3" || !Reg(add.Left, "r3") ||
            GetRegisterBaseName(add.Destination) != "r3" ||
            !Stack(restoreLink.Address) || restoreLink.Address.Offset != saveLink.Address.Offset ||
            GetRegisterBaseName(restoreLink.Destination) != "r0" ||
            GetRegisterBaseName(returnLink.Destination) != "lr" || !Reg(returnLink.Value, "r0") ||
            GetRegisterBaseName(pop.Destination) != "r1" || !Reg(pop.Left, "r1") || pop.Right.Constant != size)
            return null;

        return new GuardedConstantReturn(size, savedGpr, save.Address.Offset - size, guardBase,
            guard.Address.Offset, field, unchecked((uint)(start + delta)), compare.SummaryOverflowClear);
    }

    private static bool TryEmitGuardedConstantReturn(
        StringBuilder sb, string pad, uint target, IReadOnlyDictionary<uint, GuestAbiContract> guestAbiContracts,
        ResidencyBoundarySync sync)
    {
        if (_activeResidency is not { } residency || !guestAbiContracts.TryGetValue(target, out var contract) ||
            contract.GuardedReturn is not { } plan)
            return false;

        // A narrower call is only eligible if liveness accounted for every input on this arm.
        var inputs = (1u << 1) | (1u << plan.SavedGpr) | (1u << plan.GuardBase);
        const uint outputs = (1u << 0) | (1u << 3);
        if (!contract.HasFullSynchronizationFence &&
            (_directCallLiveAfter is null || (contract.GprReadBeforeWriteMask & inputs) != inputs ||
             !contract.ReadsLrBeforeWrite || !(contract.ReadsXerBeforeWrite || plan.SummaryOverflowClear) ||
             (contract.GprPossibleWriteMask & outputs) != outputs ||
             (contract.CrPossibleWriteMask & (1 << plan.CrField)) == 0))
            return false;

        var sp = residency.Gpr(1, written: false);
        var guardBase = residency.Gpr(plan.GuardBase, written: false);
        var saved = residency.Gpr(plan.SavedGpr, written: false);
        var inner = pad + "    ";
        var address = $"0x{target:X8}u";
        var trait = $"KnownTranslatedCpuCall<{address}>";
        residency.BeginAlternatives();
        sb.AppendLine($"{pad}if (const int32_t guard = {trait}::kAvailable && {trait}::kNonvolatileFprWriteMask == 0 && " +
                      $"!{trait}::kMustRemainDynamicallyDispatchable && !KnownNativeCpuCall<{address}>::kAvailable && " +
                      $"!KnownTypedNativeCpuCall<{address}>::kAvailable && " +
                      $"!HasRuntimeCallOptions({address}) && IsBaseTranslatedCpuTargetActive<{address}>() ? " +
                      $"MemoryInline::ProbeStackGuard8({guardBase} + {plan.GuardOffset}, {sp} - {plan.FrameSize}u, {plan.FrameSize + 8}u) : 0) [[likely]] {{");
        sb.AppendLine($"{inner}MemoryInline::FlatWriteRam32D<{-plan.FrameSize}>({sp}, {sp});");
        sb.AppendLine($"{inner}MemoryInline::FlatWriteRam32D<4>({sp}, ctx->lr);");
        sb.AppendLine($"{inner}MemoryInline::FlatWriteRam32D<{plan.SavedOffset}>({sp}, {saved});");
        sb.AppendLine($"{inner}SetCRResident({residency.Cr(written: true)}, {CompareXer(residency, plan.SummaryOverflowClear)}, {plan.CrField}, guard, 0);");
        sb.AppendLine($"{inner}{residency.Gpr(0, written: true)} = ctx->lr;");
        sb.AppendLine($"{inner}{residency.Gpr(3, written: true)} = 0x{plan.Result:X8}u;");
        sb.AppendLine($"{pad}}} else {{");
        residency.NextAlternative();
        AppendFlush(sb, inner, sync);
        RecordEmittedDirectCallTarget(target);
        sb.AppendLine($"{inner}InvokeDirectCpu<{address}>(ctx);");
        AppendReload(sb, inner, sync);
        residency.EndAlternatives();
        sb.AppendLine($"{pad}}}");
        return true;
    }
}
