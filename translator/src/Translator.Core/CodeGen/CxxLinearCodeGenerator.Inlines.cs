using System;
using System.Collections.Generic;
using System.Globalization;
using System.Text;
using Translator.Core.Analysis;
using Translator.Core.Ir;
using Translator.Core.Representation;

namespace Translator.Core.CodeGen;

public sealed partial class CxxLinearCodeGenerator
{
    private static void EmitByteCopyPrefix(
        IReadOnlyList<IrBasicBlock> blocks, int index, StringBuilder body, RepresentationEnvironment types)
    {
        // lbzu / stbu followed by addic. / bne back to the load.
        if (index + 2 >= blocks.Count || blocks[index].Instructions is not
            [IrBinary { Op: "add", Left.RegisterName: { } source, Right.Constant: 1 or -1 } src,
             IrLoad { SizeBytes: 1, Address.Offset: 0 } load, IrTracePpc,
             IrBinary { Op: "add", Left.RegisterName: { } destination } dst,
             IrStore { SizeBytes: 1, Address.Offset: 0 } store, IrAssign update, IrTracePpc] ||
            src.Right != dst.Right || load.Address.Base != src.Destination ||
            store.Address.Base != dst.Destination || store.Source.RegisterName != load.Destination ||
            update.Value.RegisterName != dst.Destination || TryParseGprRegisterIndex(dst.Destination, out _) ||
            blocks[index + 2].Instructions is not
                [IrTracePpc, IrBranch { Condition: "bne" } branch] ||
            branch.TrueLabel != blocks[index].Label || GetRegisterBaseName(branch.ConditionRegister) != "cr0")
            return;

        var header = blocks[index + 1].Instructions;
        if (header.Count < 5 || header[^1] is not IrTracePpc ||
            header[^2] is not IrSetCrField { FieldIndex: 0, Right.Constant: 0 } compare ||
            header[^3] is not IrCall { Target: "PPC_UpdateCarryAdd", Arguments: [var operand, { Constant: -1 }, { Constant: 0 }] } carry ||
            header[^4] is not IrBinary { Op: "add", Right.Constant: -1 } dec ||
            header[^5] is not IrAssign { Value.RegisterName: { } count } save ||
            dec.Left.RegisterName != save.Destination || operand != dec.Left ||
            compare.Left.RegisterName != dec.Destination || GetRegisterBaseName(carry.Destination) != "xer" ||
            TryParseGprRegisterIndex(save.Destination, out _))
            return;
        for (var i = 0; i < header.Count - 5; ++i)
            if (header[i] is not IrPhi) return;

        if (!TryParseGprRegisterIndex(source, out var s) || !TryParseGprRegisterIndex(destination, out var d) ||
            !TryParseGprRegisterIndex(count, out var n) || !TryParseGprRegisterIndex(load.Destination, out var b) ||
            s == d || s == n || s == b || d == n || d == b || n == b ||
            GetRegisterBaseName(source) != GetRegisterBaseName(src.Destination) ||
            GetRegisterBaseName(destination) != GetRegisterBaseName(update.Destination) ||
            GetRegisterBaseName(count) != GetRegisterBaseName(dec.Destination))
            return;

        var srcReg = RegisterToCtxRead(source, types);
        var dstReg = RegisterToCtxRead(destination, types);
        var countReg = RegisterToCtxRead(count, types);
        body.AppendLine($"    MemoryInline::CopyByteLoopPrefix<{src.Right.Constant}>({srcReg}, {dstReg}, {countReg});");
    }

    // Chained address arithmetic can move well outside the stack frame.
    private static bool IsPsqStackSlot(StackAddressFacts stackFacts, IrValue address) =>
        stackFacts.TryResolve(address, out var offset) &&
        offset is >= short.MinValue and <= short.MaxValue - 7;

    /// <summary>
    /// Tries to emit inline C++ code for a PPC helper call instead of generating a function call.
    /// Returns true if inline code was emitted, false if the caller should fall back to function call.
    /// </summary>
    private static bool TryEmitInlinePpc(
        IrCall call,
        StringBuilder sb,
        string pad,
        RepresentationEnvironment types,
        Dictionary<string, bool> localPaired,
        StackAddressFacts stackFacts)
    {
        var target = call.Target;
        if (string.IsNullOrWhiteSpace(target))
            return false;

        // Get destination if any
        var hasDest = !string.IsNullOrWhiteSpace(call.Destination);
        var dest = hasDest ? ToDestination(call.Destination!, types) : null;

        void EmitPairedResult(string expression)
        {
            if (!hasDest) return;
            sb.AppendLine($"{pad}{PairedAssignment(call.Destination!, expression, types)}");
        }

        // Helper to get argument expression
        string GetArg(int index)
        {
            if (index >= call.Arguments.Count)
                return "0";
            return ToExpression(call.Arguments[index], types);
        }

        bool TryGetConstArg(int index, out long value)
        {
            value = 0;
            if (index >= call.Arguments.Count)
                return false;
            var argVal = call.Arguments[index];
            if (argVal.Kind != "const" || !argVal.Constant.HasValue)
                return false;
            value = argVal.Constant.Value;
            return true;
        }

        // Wrap scalar in PsFromScalar if needed for paired consumer
        string WrapForPaired(int index, bool fpscrNiDisabled = false)
        {
            if (index >= call.Arguments.Count)
                return "0";
            return ToPairedFloatExpression(
                call.Arguments[index], types, localPaired, fpscrNiDisabled);
        }

        // Extract ps0 for scalar consumers if the source is paired
        string WrapForScalar(int index)
        {
            if (index >= call.Arguments.Count)
                return "0";
            return ToScalarFloatExpression(call.Arguments[index], types, localPaired);
        }

        var guardedKnown = target.StartsWith("PPC_PsqLKnownGuarded_", StringComparison.OrdinalIgnoreCase) ||
                           target.StartsWith("PPC_PsqStKnownGuarded_", StringComparison.OrdinalIgnoreCase);
        var knownPrefix = target.StartsWith("PPC_PsqLKnownGuarded_", StringComparison.OrdinalIgnoreCase)
            ? "PPC_PsqLKnownGuarded_"
            : target.StartsWith("PPC_PsqStKnownGuarded_", StringComparison.OrdinalIgnoreCase)
                ? "PPC_PsqStKnownGuarded_"
                : target.StartsWith("PPC_PsqLKnown_", StringComparison.OrdinalIgnoreCase)
                    ? "PPC_PsqLKnown_"
                    : target.StartsWith("PPC_PsqStKnown_", StringComparison.OrdinalIgnoreCase)
                        ? "PPC_PsqStKnown_"
                        : null;
        if (knownPrefix != null &&
            uint.TryParse(target.AsSpan(knownPrefix.Length), NumberStyles.HexNumber, CultureInfo.InvariantCulture, out var knownGqr))
        {
            var knownLoad = knownPrefix.StartsWith("PPC_PsqL", StringComparison.OrdinalIgnoreCase);
            var wIndex = knownLoad ? 1 : 2;
            var iIndex = knownLoad ? 2 : 3;
            if (TryGetConstArg(wIndex, out var knownW) && TryGetConstArg(iIndex, out var knownI) &&
                knownW is 0 or 1 && knownI is >= 0 and < 8)
            {
                var address = GetArg(0);
                var stack = IsPsqStackSlot(stackFacts, call.Arguments[0]);
                // The guard's else-arm is the generic helper, so it takes the
                // hoisted GQR local exactly like an unguarded generic site.
                var hoistedFallback = !stack && IsGqrHoisted(knownI);
                if (knownLoad && hasDest)
                {
                    var helper = stack
                        ? "PPC_PsqLKnownStackInline"
                        : "PPC_PsqLKnownInline";
                    var knownCall = $"{helper}<{knownW}u, {knownI}u, 0x{knownGqr:X8}u>(ctx, {address})";
                    var knownExpression = knownCall;
                    if (guardedKnown)
                    {
                        var fallback = hoistedFallback
                            ? $"PPC_PsqLGqrInline<{knownW}u, {knownI}u>(ctx, {HoistedGqrName(knownI)}, {address})"
                            : $"{(stack ? "PPC_PsqLStackInline" : "PPC_PsqLInline")}<{knownW}u, {knownI}u>(ctx, {address})";
                        knownExpression = $"{GqrEntryGuardName((uint)knownI, knownGqr)} ? {knownCall} : {fallback}";
                    }
                    EmitPairedResult(knownExpression);
                    return true;
                }
                if (!knownLoad)
                {
                    var helper = stack
                        ? "PPC_PsqStKnownStackInline"
                        : "PPC_PsqStKnownInline";
                    var value = WrapForPaired(1);
                    // An FPR held as a scalar double reaches psq_st through PPC_PsFromScalarInline,
                    // which puts one single in both lanes; the Scalar helpers take the double and
                    // store that same pair without building it (prologue saves of f14..f31).
                    var knownHelperCall = $"{helper}<{knownW}u, {knownI}u, 0x{knownGqr:X8}u>(ctx, {address}, {value})";
                    if (call.Arguments.Count > 1 && !IsPairedFloatValue(call.Arguments[1], localPaired))
                    {
                        var scalarHelper = stack
                            ? "PPC_PsqStKnownStackScalarInline"
                            : "PPC_PsqStKnownScalarInline";
                        knownHelperCall = $"{scalarHelper}<{knownW}u, {knownI}u, 0x{knownGqr:X8}u>(ctx, {address}, {WrapForScalar(1)})";
                    }
                    if (guardedKnown)
                    {
                        var fallback = hoistedFallback
                            ? $"PPC_PsqStGqrInline<{knownW}u, {knownI}u>(ctx, {HoistedGqrName(knownI)}, {address}, {value})"
                            : $"{(stack ? "PPC_PsqStStackInline" : "PPC_PsqStInline")}<{knownW}u, {knownI}u>(ctx, {address}, {value})";
                        sb.AppendLine($"{pad}if ({GqrEntryGuardName((uint)knownI, knownGqr)}) {knownHelperCall};");
                        sb.AppendLine($"{pad}else {fallback};");
                    }
                    else sb.AppendLine($"{pad}{knownHelperCall};");
                    return true;
                }
            }
        }

        if (InlinePairedCallSpecs.TryGetValue(target, out var pairedSpec))
        {
            if (hasDest)
            {
                var arguments = new string[pairedSpec.ArgumentOrder.Length];
                for (var i = 0; i < arguments.Length; i++)
                {
                    arguments[i] = WrapForPaired(
                        pairedSpec.ArgumentOrder[i], pairedSpec.NoNiVariant);
                }

                EmitPairedResult($"{pairedSpec.Helper}({string.Join(", ", arguments)})");
            }

            // The hand-written arithmetic cases historically returned true
            // without a destination, suppressing a malformed helper call. Keep
            // that behavior in the table-driven path.
            return true;
        }

        if (InlineScalarCallSpecs.TryGetValue(target, out var scalarSpec))
        {
            if (hasDest)
            {
                var arguments = new string[scalarSpec.ArgumentOrder.Length];
                for (var i = 0; i < arguments.Length; i++)
                {
                    arguments[i] = WrapForScalar(scalarSpec.ArgumentOrder[i]);
                }

                IrValue? Argument(int position) =>
                    scalarSpec.ArgumentOrder[position] < call.Arguments.Count
                        ? call.Arguments[scalarSpec.ArgumentOrder[position]]
                        : null;

                // Both operands known as floats (rounded in this function, or lfs values with
                // their shadows): host float arithmetic. Otherwise a known-single multiplier
                // (argument position 1) only skips its 25-bit rounding.
                string? leftFloat = null, rightFloat = null;
                var floatEvaluated =
                    scalarSpec.KnownSingleHelper is not null &&
                    Argument(0) is { } left && (leftFloat = SingleOperandFloatExpression(left, arguments[0], localPaired)) is not null &&
                    Argument(1) is { } right && (rightFloat = SingleOperandFloatExpression(right, arguments[1], localPaired)) is not null;
                var expression = floatEvaluated
                    ? $"{scalarSpec.KnownSingleHelper}({arguments[0]}, {arguments[1]}, {leftFloat}, {rightFloat})"
                    : scalarSpec.SingleMultiplierHelper is not null &&
                      Argument(1) is { } multiplier && IsKnownSingleOperand(multiplier, localPaired)
                        ? $"{scalarSpec.SingleMultiplierHelper}({string.Join(", ", arguments)})"
                        : scalarSpec.Kind switch
                {
                    ScalarInlineKind.HelperCall =>
                        $"{scalarSpec.Helper}({string.Join(", ", arguments)})",
                    ScalarInlineKind.RoundedBinary =>
                        $"static_cast<double>({(scalarSpec.NoNiVariant
                            ? $"static_cast<float>({arguments[0]} {scalarSpec.Operator} {arguments[1]})"
                            : $"PpcForceSingleValueInline({arguments[0]} {scalarSpec.Operator} {arguments[1]})")})",
                    _ => throw new InvalidOperationException(
                        $"Unknown scalar inline kind '{scalarSpec.Kind}'.")
                };
                sb.AppendLine($"{pad}{dest} = {expression};");
            }

            // Match the old scalar helper cases: a missing destination is a
            // handled call that emits no statement.
            return true;
        }

        // Match and inline specific PPC helpers
        switch (InlineHelperSwitchKey(target))
        {
            // fcmpo/fcmpu lower to IrSetCrField today, but the PPC_Fcmp helper
            // writes a CR field through the thread-local CpuContext, which a
            // resident CR local can never observe. Keep a resident expansion as
            // a safety net in case a lifter path ever produces the helper form.
            case "PPC_FCMP":
                if (_activeResidency is null || !TryGetConstArg(0, out var fcmpField))
                    return false;
                sb.AppendLine($"{pad}SetCRFloatResident({_activeResidency.Cr(written: true)}, {fcmpField & 7}, {WrapForScalar(1)}, {WrapForScalar(2)});");
                return true;

            case "PPC_CRSETBIT":
                if (!hasDest)
                    return false;
                sb.AppendLine($"{pad}{dest} = PpcCrSetBitResident({dest}, static_cast<uint32_t>({GetArg(0)}), static_cast<uint32_t>({GetArg(1)}));");
                return true;

            case "PPC_CRLOGICAL":
                if (!hasDest)
                    return false;
                sb.AppendLine($"{pad}{dest} = PpcCrLogicalResident({dest}, static_cast<uint32_t>({GetArg(0)}), static_cast<uint32_t>({GetArg(1)}), static_cast<uint32_t>({GetArg(2)}), static_cast<uint32_t>({GetArg(3)}));");
                return true;

            case "PPC_MCRF":
                if (!hasDest)
                    return false;
                sb.AppendLine($"{pad}{dest} = PpcMcrfResident({dest}, static_cast<uint32_t>({GetArg(0)}), static_cast<uint32_t>({GetArg(1)}));");
                return true;

            case "PPC_CNTLZW":
                if (!hasDest)
                    return false;
                sb.AppendLine($"{pad}{dest} = PPC_CntlzwInline(static_cast<uint32_t>({GetArg(0)}));");
                return true;

            case "PPC_GETCARRY":
                if (!hasDest)
                    return false;
                {
                    var carrySource = _activeResidency is null
                        ? "ctx->xer"
                        : _activeResidency.Xer(written: false);
                    sb.AppendLine($"{pad}{dest} = ({carrySource} >> 29) & 1u;");
                }
                return true;

            case "PPC_UPDATECARRYSUB":
                if (!hasDest)
                    return false;
                sb.AppendLine($"{pad}{dest} = ({dest} & 0xDFFFFFFFu) | " +
                              $"((static_cast<uint32_t>({GetArg(0)}) >= static_cast<uint32_t>({GetArg(1)}) ? 1u : 0u) << 29);");
                return true;

            case "PPC_UPDATECARRYADD":
                if (!hasDest)
                    return false;
                sb.AppendLine($"{pad}{{");
                sb.AppendLine($"{pad}    const uint64_t ppcCarryWide = static_cast<uint64_t>(static_cast<uint32_t>({GetArg(0)})) + " +
                              $"static_cast<uint64_t>(static_cast<uint32_t>({GetArg(1)})) + " +
                              $"(static_cast<uint64_t>(static_cast<uint32_t>({GetArg(2)})) & 1u);");
                sb.AppendLine($"{pad}    {dest} = ({dest} & 0xDFFFFFFFu) | " +
                              "(static_cast<uint32_t>((ppcCarryWide >> 32) & 1u) << 29);");
                sb.AppendLine($"{pad}}}");
                return true;

            case "PPC_UPDATECARRYSHIFTRIGHT":
                if (!hasDest)
                    return false;
                sb.AppendLine($"{pad}{{");
                sb.AppendLine($"{pad}    const uint32_t ppcCarryValue = static_cast<uint32_t>({GetArg(0)});");
                sb.AppendLine($"{pad}    const uint32_t ppcCarryShift = static_cast<uint32_t>({GetArg(1)}) & 0x3Fu;");
                sb.AppendLine($"{pad}    const bool ppcCarryNegative = (ppcCarryValue & 0x80000000u) != 0;");
                sb.AppendLine($"{pad}    const uint32_t ppcCarry = ppcCarryShift == 0 ? 0u : " +
                              "(ppcCarryShift >= 32 ? (ppcCarryNegative && ppcCarryValue != 0 ? 1u : 0u) : " +
                              "(ppcCarryNegative && (ppcCarryValue & ((1u << ppcCarryShift) - 1u)) != 0 ? 1u : 0u));");
                sb.AppendLine($"{pad}    {dest} = ({dest} & 0xDFFFFFFFu) | (ppcCarry << 29);");
                sb.AppendLine($"{pad}}}");
                return true;

            case "PPC_PSFROMSCALAR":
                // PPC_PsFromScalar(value): Pack scalar float into both ps0 and ps1
                if (hasDest)
                {
                    var arg = WrapForScalar(0);
                    EmitPairedResult($"PPC_PsFromScalarInline({arg})");
                }
                return true;

            case "PPC_PSTOSCALAR":
                // PPC_PsToScalar(value): Extract ps0 as double
                if (hasDest)
                {
                    var arg = WrapForScalar(0);
                    sb.AppendLine($"{pad}{dest} = {arg};");
                }
                return true;

            case "PPC_PSMR":
                // ps_mr owns both lanes; do not lower it through the scalar
                // IrAssign path used by fmr.
                if (hasDest)
                    EmitPairedResult(GetArg(0));
                return true;

            case "PPC_PSCMPO0":
            case "PPC_PSCMPU0":
            case "PPC_PSCMPO1":
            case "PPC_PSCMPU1":
                {
                    // ps_cmpX lifts with an empty destination and the CR field as argument 0, so the
                    // resident CR local is the real destination. Falling through to the PPC_PsCmpX helper
                    // on a missing destination wrote CR through CpuContext instead, invisible to the
                    // resident local, which froze ps_cmp-gated loops and flipped branch decisions.
                    var lane = target.EndsWith("1", StringComparison.OrdinalIgnoreCase) ? 1 : 0;
                    var laneHelper = lane == 0 ? "PpcGetPs0Inline" : "PpcGetPs1Inline";
                    var left = WrapForPaired(1);
                    var right = WrapForPaired(2);
                    var crDestination = hasDest
                        ? dest
                        : _activeResidency?.Cr(written: true);
                    if (crDestination is null)
                        return false;
                    sb.AppendLine($"{pad}SetCRFloatResident({crDestination}, static_cast<uint32_t>({GetArg(0)}) & 7u, " +
                                  $"{laneHelper}({left}), {laneHelper}({right}));");
                    return true;
                }

            case "PPC_PSQL":
                if (hasDest &&
                    TryGetConstArg(1, out var loadW) &&
                    TryGetConstArg(2, out var loadI) &&
                    loadW is 0 or 1 &&
                    loadI is >= 0 and < 8)
                {
                    var addr = GetArg(0);
                    var stackLoad = IsPsqStackSlot(stackFacts, call.Arguments[0]);
                    EmitPairedResult(!stackLoad && IsGqrHoisted(loadI)
                        ? $"PPC_PsqLGqrInline<{loadW}u, {loadI}u>(ctx, {HoistedGqrName(loadI)}, {addr})"
                        : $"{(stackLoad ? "PPC_PsqLStackInline" : "PPC_PsqLInline")}<{loadW}u, {loadI}u>(ctx, {addr})");
                    return true;
                }
                return false;

            case "MEMSET_ZERO_32":
                if (!hasDest && call.Arguments.Count >= 1)
                {
                    sb.AppendLine($"{pad}MemoryInline::FlatZero32(static_cast<uint32_t>({GetArg(0)}));");
                    return true;
                }
                return false;

            case "PPC_PSQST":
                if (TryGetConstArg(2, out var storeW) &&
                    TryGetConstArg(3, out var storeI) &&
                    storeW is 0 or 1 &&
                    storeI is >= 0 and < 8)
                {
                    var addr = GetArg(0);
                    var value = WrapForPaired(1);
                    var stackStore = IsPsqStackSlot(stackFacts, call.Arguments[0]);
                    sb.AppendLine(!stackStore && IsGqrHoisted(storeI)
                        ? $"{pad}PPC_PsqStGqrInline<{storeW}u, {storeI}u>(ctx, {HoistedGqrName(storeI)}, {addr}, {value});"
                        : $"{pad}{(stackStore ? "PPC_PsqStStackInline" : "PPC_PsqStInline")}<{storeW}u, {storeI}u>(ctx, {addr}, {value});");
                    return true;
                }
                return false;

            default:
                // Not handled - fall back to function call
                return false;
        }
    }

    private enum ScalarInlineKind
    {
        HelperCall,
        RoundedBinary,
    }

    private readonly record struct PairedInlineSpec(
        string Helper,
        bool NoNiVariant,
        int[] ArgumentOrder);

    /// <param name="KnownSingleHelper">
    /// Float-evaluated replacement emitted when both operands are known as floats (rounded
    /// single-precision results or shadowed lfs values, see
    /// <c>CxxLinearCodeGenerator.KnownSingleFpr.cs</c>), taking the two doubles and then the two floats.
    /// </param>
    /// <param name="SingleMultiplierHelper">
    /// Replacement emitted when the multiplier (argument position 1) is known single.
    /// </param>
    private readonly record struct ScalarInlineSpec(
        ScalarInlineKind Kind,
        string? Helper,
        string? Operator,
        bool NoNiVariant,
        int[] ArgumentOrder,
        string? KnownSingleHelper = null,
        string? SingleMultiplierHelper = null);

    /// <summary>
    /// Descriptor table for paired arithmetic helpers. NoNI aliases are
    /// explicit entries so the helper name and scalar-to-paired conversion mode
    /// cannot drift independently.
    /// </summary>
    private static readonly IReadOnlyDictionary<string, PairedInlineSpec> InlinePairedCallSpecs =
        BuildPairedInlineCallSpecs();

    private static IReadOnlyDictionary<string, PairedInlineSpec> BuildPairedInlineCallSpecs()
    {
        var specs = new Dictionary<string, PairedInlineSpec>(StringComparer.OrdinalIgnoreCase);

        static void Add(
            Dictionary<string, PairedInlineSpec> destination,
            string target,
            string helper,
            bool noNiVariant,
            params int[] argumentOrder) =>
            destination.Add(
                target,
                new PairedInlineSpec(helper, noNiVariant, argumentOrder));

        static void AddNoNi(
            Dictionary<string, PairedInlineSpec> destination,
            string target,
            string noNiTarget,
            string helper,
            string noNiHelper,
            params int[] argumentOrder)
        {
            Add(destination, target, helper, false, argumentOrder);
            Add(destination, noNiTarget, noNiHelper, true, argumentOrder);
        }

        Add(specs, "PPC_PSMERGE00", "PPC_PsMerge00Inline", false, 0, 1);
        Add(specs, "PPC_PSMERGE01", "PPC_PsMerge01Inline", false, 0, 1);
        Add(specs, "PPC_PSMERGE10", "PPC_PsMerge10Inline", false, 0, 1);
        Add(specs, "PPC_PSMERGE11", "PPC_PsMerge11Inline", false, 0, 1);

        AddNoNi(
            specs, "PPC_PSADD", "PPC_PSADDNONI",
            "PPC_PsAddInline", "PPC_PsAddNoNiInline", 0, 1);
        AddNoNi(
            specs, "PPC_PSSUB", "PPC_PSSUBNONI",
            "PPC_PsSubInline", "PPC_PsSubNoNiInline", 0, 1);
        Add(specs, "PPC_PSDIV", "PPC_PsDivInline", false, 0, 1);
        AddNoNi(
            specs, "PPC_PSMUL", "PPC_PSMULNONI",
            "PPC_PsMulInline", "PPC_PsMulNoNiInline", 0, 1);

        Add(specs, "PPC_PSNEG", "PPC_PsNegInline", false, 0);
        Add(specs, "PPC_PSABS", "PPC_PsAbsInline", false, 0);
        Add(specs, "PPC_PSMULS0", "PPC_PsMuls0Inline", false, 0, 1);
        Add(specs, "PPC_PSMULS1", "PPC_PsMuls1Inline", false, 0, 1);

        AddNoNi(
            specs, "PPC_PSMADD", "PPC_PSMADDNONI",
            "PPC_PsMaddInline", "PPC_PsMaddNoNiInline", 0, 1, 2);
        AddNoNi(
            specs, "PPC_PSMSUB", "PPC_PSMSUBNONI",
            "PPC_PsMsubInline", "PPC_PsMsubNoNiInline", 0, 1, 2);
        AddNoNi(
            specs, "PPC_PSNMSUB", "PPC_PSNMSUBNONI",
            "PPC_PsNmsubInline", "PPC_PsNmsubNoNiInline", 0, 1, 2);
        Add(specs, "PPC_PSNMADD", "PPC_PsNmaddInline", false, 0, 1, 2);
        Add(specs, "PPC_PSMADDS0", "PPC_PsMadds0Inline", false, 0, 1, 2);
        Add(specs, "PPC_PSMADDS1", "PPC_PsMadds1Inline", false, 0, 1, 2);
        Add(specs, "PPC_PSSUM0", "PPC_PsSum0Inline", false, 0, 1, 2);
        Add(specs, "PPC_PSSUM1", "PPC_PsSum1Inline", false, 0, 1, 2);

        return specs;
    }

    /// <summary>
    /// Descriptor table for scalar arithmetic helpers. Rounded binary operators
    /// retain their distinct NI and NoNI expression forms; helper-call entries
    /// retain the runtime primitive names directly.
    /// </summary>
    private static readonly IReadOnlyDictionary<string, ScalarInlineSpec> InlineScalarCallSpecs =
        BuildScalarInlineCallSpecs();

    private static IReadOnlyDictionary<string, ScalarInlineSpec> BuildScalarInlineCallSpecs()
    {
        var specs = new Dictionary<string, ScalarInlineSpec>(StringComparer.OrdinalIgnoreCase);

        static void AddHelper(
            Dictionary<string, ScalarInlineSpec> destination,
            string target,
            string helper,
            params int[] argumentOrder) =>
            destination.Add(
                target,
                new ScalarInlineSpec(
                    ScalarInlineKind.HelperCall,
                    helper,
                    Operator: null,
                    NoNiVariant: false,
                    ArgumentOrder: argumentOrder));

        static void AddHelperNoNi(
            Dictionary<string, ScalarInlineSpec> destination,
            string target,
            string noNiTarget,
            string helper,
            string noNiHelper,
            params int[] argumentOrder)
        {
            AddHelper(destination, target, helper, argumentOrder);
            destination.Add(
                noNiTarget,
                new ScalarInlineSpec(
                    ScalarInlineKind.HelperCall,
                    noNiHelper,
                    Operator: null,
                    NoNiVariant: true,
                    ArgumentOrder: argumentOrder));
        }

        static void AddRoundedBinary(
            Dictionary<string, ScalarInlineSpec> destination,
            string target,
            string noNiTarget,
            string @operator)
        {
            destination.Add(
                target,
                new ScalarInlineSpec(
                    ScalarInlineKind.RoundedBinary,
                    Helper: null,
                    Operator: @operator,
                    NoNiVariant: false,
                    ArgumentOrder: new[] { 0, 1 }));
            destination.Add(
                noNiTarget,
                new ScalarInlineSpec(
                    ScalarInlineKind.RoundedBinary,
                    Helper: null,
                    Operator: @operator,
                    NoNiVariant: true,
                    ArgumentOrder: new[] { 0, 1 }));
        }

        // Known-single forms (ppc_isa_float.h). Only the NI entries get them: the lifter never
        // emits the NoNI targets.
        static void AddKnownSingle(
            Dictionary<string, ScalarInlineSpec> destination,
            string target,
            string? knownSingleHelper,
            string? singleMultiplierHelper) =>
            destination[target] = destination[target] with
            {
                KnownSingleHelper = knownSingleHelper,
                SingleMultiplierHelper = singleMultiplierHelper
            };

        AddRoundedBinary(specs, "PPC_FADDS", "PPC_FADDSNONI", "+");
        AddRoundedBinary(specs, "PPC_FSUBS", "PPC_FSUBSNONI", "-");
        AddHelperNoNi(
            specs, "PPC_FMULS", "PPC_FMULSNONI",
            "PpcFmulsInline", "PpcFmulsNoNiInline", 0, 1);
        AddRoundedBinary(specs, "PPC_FDIVS", "PPC_FDIVSNONI", "/");
        AddKnownSingle(specs, "PPC_FADDS", "PpcFaddsSingleInline", null);
        AddKnownSingle(specs, "PPC_FSUBS", "PpcFsubsSingleInline", null);
        AddKnownSingle(specs, "PPC_FMULS", "PpcFmulsSingleInline", "PpcFmulsSingleMultiplierInline");
        AddKnownSingle(specs, "PPC_FDIVS", "PpcFdivsSingleInline", null);

        AddHelper(specs, "PPC_FSQRT", "std::sqrt", 0);
        AddHelper(specs, "PPC_FMADD", "PpcFmaddInline", 0, 1, 2);
        AddHelper(specs, "PPC_FMSUB", "PpcFmsubInline", 0, 1, 2);
        AddHelper(specs, "PPC_FNMADD", "PpcFnmaddInline", 0, 1, 2);
        AddHelper(specs, "PPC_FNMSUB", "PpcFnmsubInline", 0, 1, 2);

        return specs;
    }

    /// <summary>
    /// Case-insensitive lookup table for the remaining hand-written inline
    /// cases. Table-driven arithmetic targets are looked up before this switch.
    /// </summary>
    private static readonly HashSet<string> InlineExpandedHelperTargets = new(StringComparer.OrdinalIgnoreCase)
    {
        "MEMSET_ZERO_32",
        "PPC_FCMP", "PPC_CRSETBIT", "PPC_CRLOGICAL", "PPC_MCRF", "PPC_CNTLZW", "PPC_GETCARRY",
        "PPC_UPDATECARRYSUB", "PPC_UPDATECARRYADD", "PPC_UPDATECARRYSHIFTRIGHT", "PPC_PSFROMSCALAR",
        "PPC_PSTOSCALAR", "PPC_PSMR", "PPC_PSCMPO0", "PPC_PSCMPU0", "PPC_PSCMPO1", "PPC_PSCMPU1",
        "PPC_PSQL", "PPC_PSQST"
    };

    private static string InlineHelperSwitchKey(string target) =>
        InlineExpandedHelperTargets.TryGetValue(target, out var canonical) ? canonical : string.Empty;
}
