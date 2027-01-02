using System;
using System.Collections.Generic;
using System.Text;
using Translator.Core.Ir;
using Translator.Core.Representation;

namespace Translator.Core.CodeGen;

public sealed partial class CxxLinearCodeGenerator
{
    private static void EmitBodyDeclarations(
        StringBuilder body, RepresentationEnvironment types, bool hasGuestJumps,
        string[] orderedLocals, IrResolveGuestMemoryRange[] guestRangeResolves,
        uint nativeSingles, uint nativePairs, uint savedPs1, uint extendedPs1,
        IReadOnlyList<GqrEntryGuard> gqrEntryGuards, GpuFifoBurstPlan gpuFifoBurstPlan)
    {
        body.AppendLine("{");
        if (hasGuestJumps) AppendGuestJumpEntry(body);
        foreach (var local in orderedLocals)
        {
            var representation = types.Get(local);
            if (representation == ValueRepresentation.Void)
                throw new InvalidOperationException($"void local {local} cannot be declared");
            var type = RepresentationFormatter.ToCxx(representation);
            var initValue = RepresentationFormatter.DefaultValue(representation);
            // ABI preservation locals stay in the native stack frame on purpose: a
            // callee-saved host register would raise pressure in exactly the call-heavy
            // paths this targets, and a volatile slot still beats guest address translation + byte swapping.
            var qualifier = local.StartsWith("abi_saved_lr_", StringComparison.Ordinal)
                ? "volatile "
                : string.Empty;
            body.AppendLine($"    {qualifier}{type} {local} = {initValue};");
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
            if (run.IsCommand)
                body.AppendLine($"    uint32_t {run.BufferName}[3];");
            else
                body.AppendLine($"    uint8_t {run.BufferName}[{run.TotalBytes}];");
        }
        if (orderedLocals.Length > 0 || guestRangeResolves.Length > 0 ||
            gqrEntryGuards.Count > 0 || gpuFifoBurstPlan.Runs.Count > 0)
        {
            body.AppendLine();
        }
    }

    private static void EmitBodyEntry(StringBuilder body, RegisterResidency? residency,
        IReadOnlySet<uint> hoistedGqrIndices, uint[] guestJumpReturns, uint entryPoint, string entryLabel)
    {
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

        if (guestJumpReturns.Length != 0) AppendGuestJumpDispatch(body, guestJumpReturns, entryPoint);
        body.AppendLine($"    goto {entryLabel};");
        body.AppendLine();
    }

    private static void BeginBodyBlock(StringBuilder body, string label, string blockLabel, int blockIndex)
    {
        RecordEmittedLocalLabel(label);
        _activeResidency?.BeginBlock(blockLabel);
        _nativeFprs?.BeginBlock(blockIndex);
        body.AppendLine($"{label}:");
        body.AppendLine("{");
    }

    private static void EmitContinuationLabel(StringBuilder body, string continuationLabel,
        Dictionary<string, bool> localPaired, HashSet<string> labelPaired)
    {
        // A resume reaches this label from another call site
        // in the state the flow gives it, so the fallthrough is
        // brought to that same state.
        EmitConvertPairedState(body, "    ", localPaired, labelPaired);
        localPaired.Clear();
        foreach (var reg in labelPaired)
        {
            localPaired[reg] = true;
        }
        RecordEmittedLocalLabel(continuationLabel);
        body.AppendLine($"{continuationLabel}: ;");
    }

    private static void FinishInstructionGroup(StringBuilder body, bool closeStackFallback, GpuFifoBurstRun? completedBurst)
    {
        if (closeStackFallback) body.AppendLine("    }");
        if (completedBurst is null) return;
        var buffer = completedBurst.BufferName;
        if (completedBurst.IsCommand)
            body.AppendLine($"    GX_HLE_FIFO_WriteCommand({buffer}[0], {buffer}[1], {buffer}[2]);");
        else
            body.AppendLine($"    GX_HLE_FIFO_WriteBurst({buffer}, {completedBurst.TotalBytes}u);");
    }

    private static void EmitBodyReturn(StringBuilder body, Dictionary<string, bool>? localPaired, bool flush = true)
    {
        if (localPaired is not null) EmitUnpackReturn(body, "    ", localPaired);
        if (flush) AppendExitFlush(body, "    ");
        body.AppendLine("    return;");
    }

    private static void EmitBranchStart(StringBuilder body, string condition, FusedCompare? fusedCompare,
        RepresentationEnvironment types, Dictionary<string, bool> localPaired)
    {
        body.AppendLine($"    if ({condition}) {{");
        EmitFusedCrEdge(body, fusedCompare, FusedCrMaterializeEdge.True, types, localPaired);
    }

    private static void EmitBranchEnd(StringBuilder body, StringBuilder falseEdge)
    {
        if (falseEdge.Length != 0)
        {
            body.AppendLine("    } else {");
            body.Append(falseEdge);
        }
        body.AppendLine("    }");
    }

    private static string BeginJumpTable(StringBuilder body, IrJumpTable table, RepresentationEnvironment types)
    {
        var selectorExpr = IndirectBranchTarget(IrValue.Register(table.Selector), types);
        body.AppendLine($"    switch ({selectorExpr}) {{");
        return selectorExpr;
    }

    private static void EmitJumpTableCase(StringBuilder body, IrJumpTableCase jt, string caseLabel,
        string blockLabel, PairedFlowStateMaps pairedFlow, IReadOnlyDictionary<string, HashSet<string>>? liveIn,
        (uint Missing, uint PackedInputs) missingPs1)
    {
        body.AppendLine($"    case 0x{jt.TargetAddress:X8}u:");
        EmitNormalizePairedStateOnEdge(body, "        ", blockLabel, jt.TargetLabel,
            pairedFlow.Out, pairedFlow.In, liveIn, missingPs1);
        body.AppendLine($"        goto {caseLabel};");
        body.AppendLine("        break;");
    }

    private static void EndJumpTable(StringBuilder body, string selectorExpr, Dictionary<string, bool> localPaired)
    {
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
    }

    private static void EndBodyBlock(StringBuilder body)
    {
        body.AppendLine("}");
        body.AppendLine();
    }

    private static void EmitBodyExit(StringBuilder body, bool shareLrContinuationDispatch,
        IReadOnlyDictionary<string, string> labelNames, bool hasGuestJumps)
    {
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
        if (hasGuestJumps) AppendGuestJumpExit(body);
        body.Append('}');
    }
}
