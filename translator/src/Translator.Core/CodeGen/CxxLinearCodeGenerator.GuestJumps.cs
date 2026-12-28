using System;
using System.Collections.Generic;
using System.Linq;
using System.Text;
using Translator.Core.Analysis;
using Translator.Core.Ir;

namespace Translator.Core.CodeGen;

public sealed partial class CxxLinearCodeGenerator
{
    // where each setjmp in the emitted body returns to. longjmp enters the body again at one of these.
    [ThreadStatic]
    private static IReadOnlyList<uint>? _guestJumpReturns;

    private static uint[] FindGuestJumpReturns(IrFunction function)
    {
        if (GuestJumps.Current.IsEmpty) return [];
        var none = new HashSet<uint>();
        return function.Blocks.SelectMany(block => block.Instructions.Select((instruction, index) =>
                instruction is IrCall call && TryParseAddress(call.Target, out var target) &&
                GuestJumps.Current.TryGetSave(target, out _)
                    ? TryGetLocalFallthroughLr(block.Instructions, index, none, none)
                    : null))
            .OfType<uint>().Distinct().Order().ToArray();
    }

    private static string GuestJumpLabel(uint address) => $"guest_jump_{address:X8}";

    private static void AppendGuestJumpEntry(StringBuilder sb)
    {
        sb.AppendLine("    GuestJumpFrame jump_frame;");
        sb.AppendLine("guest_jump_entry:");
        sb.AppendLine("    try {");
    }

    // the entry loads before this already took the registers longjmp restored
    private static void AppendGuestJumpDispatch(StringBuilder sb, IReadOnlyList<uint> returns)
    {
        sb.AppendLine("    if (jump_frame.TakeLanding()) {");
        sb.AppendLine("        switch (ctx->lr) {");
        foreach (var address in returns)
            sb.AppendLine($"        case 0x{address:X8}u: goto {GuestJumpLabel(address)};");
        sb.AppendLine("        default: ReportMissingCpuTarget(ctx->lr, ctx);");
        sb.AppendLine("        }");
        sb.AppendLine("    }");
    }

    private static void AppendGuestJumpExit(StringBuilder sb)
    {
        sb.AppendLine("    } catch (const GuestJump& jump) {");
        sb.AppendLine("        jump_frame.Land(jump, ctx);");
        sb.AppendLine("    }");
        sb.AppendLine("    goto guest_jump_entry;");
    }

    private static bool TryEmitGuestJumpCall(
        StringBuilder sb, string pad, IrCall call, uint address, uint? localFallthroughLr,
        Dictionary<string, bool> localPaired, IGuestFunctionAbiProvider guestAbiProvider)
    {
        if (localFallthroughLr is { } returnAddress && GuestJumps.Current.TryGetSave(address, out var save))
        {
            _nativeFprs?.FlushForCall(sb, ResidencyBoundarySync.Full);
            AppendFlush(sb, pad);
            sb.AppendLine($"{pad}jump_frame.Mark(ctx);");
            RecordEmittedDirectCallTarget(save);
            sb.AppendLine($"{pad}InvokeDirectCpu<0x{save:X8}u>(ctx);");
            EmitNormalizeGuestCallFloatReturn(call.Target, sb, pad, localPaired, guestAbiProvider);
            sb.AppendLine($"{GuestJumpLabel(returnAddress)}: ;");
            AppendReload(sb, pad);
            return true;
        }

        if (!GuestJumps.Current.TryGetRestore(address, out var restore)) return false;
        var ownsFrame = _guestJumpReturns is { Count: > 0 };
        _nativeFprs?.FlushForCall(sb, ResidencyBoundarySync.Full);
        AppendFlush(sb, pad);
        RecordEmittedDirectCallTarget(restore);
        sb.AppendLine($"{pad}InvokeGuestLongjmp<0x{restore:X8}u>(ctx, {(ownsFrame ? "&jump_frame" : "nullptr")});");
        if (ownsFrame) sb.AppendLine($"{pad}goto guest_jump_entry;");
        EmitNormalizeGuestCallFloatReturn(call.Target, sb, pad, localPaired, guestAbiProvider);
        AppendReload(sb, pad);
        return true;
    }
}
