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

    // the two loops of fdlibm's sqrt as every mwcc library has them. nothing in them is relocated.
    private static readonly string[] SqrtHighWordLoop =
    [
        "0x7C8B3A14", "0x7C043000", "0x41810010", "0x7D643A14", "0x7CC43050", "0x7D8C3A14", "0x54050FFE",
        "0x7C863214", "0x7CC52214", "0x7C000214", "0x54E7F87E", "0x2C070000", "0x4082FFD0"
    ];

    private static readonly string[] SqrtLowWordLoop =
    [
        "0x7C0B3000", "0x7D655B78", "0x7D093A14", "0x41800010", "0x40820044", "0x7C080040", "0x4181003C",
        "0x55040000", "0x7D283A14", "0x3C848000", "0x28040000", "0x40820010", "0x55240001", "0x40820008",
        "0x396B0001", "0x7C004040", "0x7CC53050", "0x40800008", "0x38C6FFFF", "0x7C080050", "0x7D4A3A14",
        "0x54050FFE", "0x7C863214", "0x7CC52214", "0x7C000214", "0x54E7F87E", "0x2C070000", "0x4082FF94"
    ];

    private static void EmitSqrtPrefix(
        IReadOnlyList<IrBasicBlock> blocks, int index, StringBuilder body, RepresentationEnvironment types)
    {
        string Reg(string name) => ToDestination(name, types);
        if (StartsWithCode(blocks, index, SqrtHighWordLoop))
            body.AppendLine($"    PpcSqrtHighWordPrefix({Reg("r6")}, {Reg("r0")}, {Reg("r7")}, {Reg("r11")}, {Reg("r12")});");
        else if (StartsWithCode(blocks, index, SqrtLowWordLoop))
            body.AppendLine($"    PpcSqrtLowWordPrefix({Reg("r6")}, {Reg("r0")}, {Reg("r7")}, {Reg("r11")}, {Reg("r9")}, {Reg("r10")}, " +
                            $"{RegisterToCtxRead("r12", types)});");
    }

    /// <summary>Whether the guest code from this block on is exactly these consecutive instructions.</summary>
    private static bool StartsWithCode(IReadOnlyList<IrBasicBlock> blocks, int index, string[] words)
    {
        var count = 0;
        var start = 0u;
        for (; index < blocks.Count; ++index)
        {
            foreach (var instruction in blocks[index].Instructions)
            {
                if (instruction is not IrTracePpc trace) continue;
                if (count == 0) start = trace.Address;
                if (trace.RawHex != words[count] || trace.Address != start + (uint)count * 4) return false;
                if (++count == words.Length) return true;
            }
            if (count == 0) return false;
        }
        return false;
    }

    // Chained address arithmetic can move well outside the stack frame.
    private static bool IsPsqStackSlot(StackAddressFacts stackFacts, IrValue address) =>
        stackFacts.TryResolve(address, out var offset) &&
        offset is >= short.MinValue and <= short.MaxValue - 7;

    // float stores truncate the original double, while integer stores round before scaling.
    private static string ToPsqStoreExpression(
        IrValue source, long w, RepresentationEnvironment types, IReadOnlyDictionary<string, bool> localPaired)
    {
        var value = ToExpression(source, types);
        if (IsPairedFloatValue(source, localPaired))
            return value;
        return w == 0 && HasSeparatePs1(source)
            ? $"PpcPsqStoreSource{{{value}, {Ps1Name(KnownSingleFprBit(source.RegisterName))}}}"
            : $"PpcPsqStoreSource{{{value}}}";
    }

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
        StackAddressFacts stackFacts,
        IrBinary? previousBinary)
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

        if (target == "PPC_PsSetResultFlags" && call.Arguments is [var laneIndex, var resultValue] &&
            HasSeparatePs1(resultValue) && !IsPairedFloatValue(resultValue, localPaired))
        {
            var resultLane = laneIndex.Constant == 1
                ? $"PpcExtendedPs1{{{Ps1Name(KnownSingleFprBit(resultValue.RegisterName))}}}.Value()"
                : WrapForScalar(1);
            sb.AppendLine($"{pad}PPC_SetResultFlags(1, {resultLane});");
            return true;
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
                var floatPair = knownW == 0 && knownI == 0 && knownGqr == 0;
                var displacement = 0;
                var stackDisplacement = stack && floatPair &&
                    call.Arguments[0].RegisterName is { } temporary && !IsCpuRegister(temporary) &&
                    stackFacts.TryResolve(call.Arguments[0], out displacement);
                var offset = !stack && floatPair &&
                    previousBinary is { Op: "add", Right.Constant: { } d, Left.RegisterName: not null } &&
                    d is >= -2048 and <= 2047 &&
                    previousBinary.Destination == call.Arguments[0].RegisterName
                        ? (int)d : displacement;
                // The guard's else-arm is the generic helper, so it takes the
                // hoisted GQR local exactly like an unguarded generic site.
                var hoistedFallback = !stack && IsGqrHoisted(knownI);
                if (knownLoad && hasDest)
                {
                    var helper = stack
                        ? "PPC_PsqLKnownStackInline"
                        : "PPC_PsqLKnownInline";
                    var knownCall = offset != 0
                        ? $"PpcLoadPairPsqFloatDInline<{offset}>({address})"
                        : $"{helper}<{knownW}u, {knownI}u, 0x{knownGqr:X8}u>(ctx, {address})";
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
                    var value = ToPsqStoreExpression(call.Arguments[1], knownW, types, localPaired);
                    if (!guardedKnown && floatPair &&
                        _nativeFprs?.QuietPair(call.Arguments[1]) is { } quiet)
                    {
                        var suffix = offset != 0 ? $"<{offset}>" : string.Empty;
                        sb.AppendLine($"{pad}PpcStoreQuietPairPsqFloatInline{suffix}({address}, {quiet});");
                        return true;
                    }
                    var knownHelperCall = $"{helper}<{knownW}u, {knownI}u, 0x{knownGqr:X8}u>(ctx, {address}, {value})";
                    if (!IsPairedFloatValue(call.Arguments[1], localPaired) &&
                        (knownW == 1 || !HasSeparatePs1(call.Arguments[1])))
                    {
                        if (stackDisplacement && !guardedKnown)
                        {
                            sb.AppendLine($"{pad}PpcStorePairPsqFloatStackFromScalarDInline<{displacement}>({address}, {WrapForScalar(1)});");
                            return true;
                        }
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
                var nativeInputs = 0;
                for (var i = 0; i < arguments.Length; i++)
                {
                    var index = pairedSpec.ArgumentOrder[i];
                    var value = index < call.Arguments.Count ? call.Arguments[index] : null;
                    if (value is not null && IsPairedFloatValue(value, localPaired) &&
                        _nativeFprs?.Read(value, paired: true) is { } pair)
                    {
                        arguments[i] = pair;
                        nativeInputs |= 1 << i;
                    }
                    else if (value is not null && !HasSeparatePs1(value) && _knownSingleFprsBefore.IsRounded(value) &&
                             _nativeFprs?.Read(value, paired: false) is { } single)
                    {
                        arguments[i] = $"PpcSplatPairInline({single})";
                        nativeInputs |= 1 << i;
                    }
                    else
                    {
                        // Read overlapping sources before Destination marks the result pending.
                        arguments[i] = WrapForPaired(index, pairedSpec.NoNiVariant);
                    }
                }

                var native = _nativeFprs?.Destination(call.Destination!, paired: true, quietPair: pairedSpec.QuietResult);
                if (native is not null || nativeInputs != 0)
                {
                    for (var i = 0; i < arguments.Length; i++)
                    {
                        if ((nativeInputs & (1 << i)) == 0)
                            arguments[i] = $"PpcPsToM128Inline({arguments[i]})";
                    }
                    var result = NativePairExpression(pairedSpec.Helper, arguments);
                    if (native is not null)
                        sb.AppendLine($"{pad}{native} = {result};");
                    else
                        EmitPairedResult($"PpcM128ToPsInline({result})");
                }
                else
                {
                    EmitPairedResult($"{pairedSpec.Helper}({string.Join(", ", arguments)})");
                }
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

                string? FloatArguments()
                {
                    if (scalarSpec.KnownSingleHelper is null) return null;
                    var singles = new string[arguments.Length];
                    for (var i = 0; i < singles.Length; ++i)
                    {
                        if (Argument(i) is not { } arg || SingleOperand(arg, arguments[i], localPaired) is not { } single)
                            return null;
                        singles[i] = single;
                    }
                    return string.Join(", ", singles);
                }

                // capture the source lanes before an aliased destination changes their rounding facts.
                var floats = FloatArguments();
                var native = _nativeFprs?.Destination(call.Destination!, paired: false);
                var knownMultiplier = arguments.Length >= 2 && Argument(1) is { } multiplier &&
                    IsKnownSingleOperand(multiplier, localPaired);
                var returnsFloat = true;
                string expression;
                if (floats is not null)
                    expression = $"{scalarSpec.KnownSingleHelper}({floats})";
                else if (scalarSpec.Kind == ScalarInlineKind.FusedSingle)
                    expression = $"PpcRoundedMaddInline<{scalarSpec.Helper}, {(knownMultiplier ? "true" : "false")}>({string.Join(", ", arguments)})";
                else if (scalarSpec.Kind == ScalarInlineKind.RoundedBinary)
                {
                    expression = $"{scalarSpec.Helper}({arguments[0]}, {arguments[1]})";
                    if (scalarSpec.NoNiVariant) expression = $"static_cast<float>({expression})";
                }
                else if (native is not null && scalarSpec.SingleMultiplierHelper is not null)
                {
                    var c = knownMultiplier ? arguments[1] : $"PpcForce25BitInline({arguments[1]})";
                    expression = $"PpcRoundedFmulInline({arguments[0]}, {c})";
                }
                else
                {
                    var helper = knownMultiplier && scalarSpec.SingleMultiplierHelper is not null
                        ? scalarSpec.SingleMultiplierHelper : scalarSpec.Helper;
                    expression = $"{helper}({string.Join(", ", arguments)})";
                    returnsFloat = false;
                }

                if (returnsFloat && native is null) expression = $"static_cast<double>({expression})";
                if (!returnsFloat && native is not null) expression = $"static_cast<float>({expression})";
                sb.AppendLine($"{pad}{native ?? dest} = {expression};");
            }

            // Match the old scalar helper cases: a missing destination is a
            // handled call that emits no statement.
            return true;
        }

        // Match and inline specific PPC helpers
        switch (InlineHelperSwitchKey(target))
        {
            case "PPC_FCMP":
                var field = TryGetConstArg(0, out var fcmpField)
                    ? $"{fcmpField & 7}"
                    : $"static_cast<uint32_t>({GetArg(0)}) & 7u";
                EmitFloatCompare(sb, pad, field, WrapForScalar(1), WrapForScalar(2));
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

            case "PPC_FRES":
                EmitPairedResult($"PpcFresScalarInline({WrapForScalar(0)})");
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
                // only unclassified live-ins use the raw packed calling convention.
                if (hasDest)
                    EmitPairedResult(call.Arguments is [var source] && (_ps1Before.Local & FprBit(source.RegisterName)) != 0
                        ? WrapForPaired(0) : GetArg(0));
                return true;

            case "PPC_PSCMPO0":
            case "PPC_PSCMPU0":
            case "PPC_PSCMPO1":
            case "PPC_PSCMPU1":
                {
                    // An empty destination selects the CR field in argument zero.
                    var lane = target.EndsWith("1", StringComparison.OrdinalIgnoreCase) ? 1 : 0;
                    var laneHelper = lane == 0 ? "PpcGetPs0Inline" : "PpcGetPs1Inline";
                    string CompareLane(int index)
                    {
                        var arg = call.Arguments[index];
                        if (lane == 0 && (_ps1Before.Local & FprBit(arg.RegisterName)) != 0 &&
                            !IsPairedFloatValue(arg, localPaired))
                            return WrapForScalar(index);
                        if (lane == 1 && HasSeparatePs1(arg) && !IsPairedFloatValue(arg, localPaired))
                            return $"PpcExtendedPs1{{{Ps1Name(KnownSingleFprBit(arg.RegisterName))}}}.Value()";
                        return $"PpcWidenLaneInline({laneHelper}({WrapForPaired(index)}))";
                    }
                    EmitFloatCompare(sb, pad, $"static_cast<uint32_t>({GetArg(0)}) & 7u",
                        CompareLane(1), CompareLane(2), dest);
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
                    var value = ToPsqStoreExpression(call.Arguments[1], storeW, types, localPaired);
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

    private static string NativePairExpression(string helper, string[] args)
    {
        var a = args[0];
        var b = args.Length > 1 ? args[1] : null;
        var c = args.Length > 2 ? args[2] : null;
        return helper switch
        {
            "PPC_PsMulInline" or "PPC_PsMulNoNiInline" => $"PpcMulPairInline({a}, {b})",
            "PPC_PsAddInline" or "PPC_PsAddNoNiInline" => $"PpcAddPairInline({a}, {b})",
            "PPC_PsSubInline" or "PPC_PsSubNoNiInline" => $"PpcSubPairInline({a}, {b})",
            "PPC_PsDivInline" => $"PpcDivPairInline({a}, {b})",
            "PPC_PsNegInline" => $"PpcNegPairInline({a})",
            "PPC_PsAbsInline" => $"PpcAbsPairInline({a})",
            "PPC_PsMaddInline" or "PPC_PsMaddNoNiInline" => $"PpcFmaddPairInline({a}, {b}, {c})",
            "PPC_PsMsubInline" or "PPC_PsMsubNoNiInline" => $"PpcFmsubPairInline({a}, {b}, {c})",
            "PPC_PsNmaddInline" => $"PpcNegateNonNanLanesInline(PpcFmaddPairInline({a}, {b}, {c}))",
            "PPC_PsNmsubInline" or "PPC_PsNmsubNoNiInline" =>
                $"PpcNegateNonNanLanesInline(PpcFmsubPairInline({a}, {b}, {c}))",
            "PPC_PsMuls0Inline" => $"PpcMulPairInline({a}, PpcBroadcastPs0Inline({b}))",
            "PPC_PsMuls1Inline" => $"PpcMulPairInline({a}, PpcBroadcastPs1Inline({b}))",
            "PPC_PsMadds0Inline" => $"PpcFmaddBroadcastInline<0>({a}, {b}, {c})",
            "PPC_PsMadds1Inline" => $"PpcFmaddBroadcastInline<1>({a}, {b}, {c})",
            "PPC_PsMerge00Inline" => $"PpcMergePairInline<0, 0>({a}, {b})",
            "PPC_PsMerge01Inline" => $"PpcMergePairInline<0, 1>({a}, {b})",
            "PPC_PsMerge10Inline" => $"PpcMergePairInline<1, 0>({a}, {b})",
            "PPC_PsMerge11Inline" => $"PpcMergePairInline<1, 1>({a}, {b})",
            "PPC_PsSum0Inline" => $"PpcSumPairInline<0>({a}, {b}, {c})",
            "PPC_PsSum1Inline" => $"PpcSumPairInline<1>({a}, {b}, {c})",
            _ => throw new InvalidOperationException($"Unknown pair helper {helper}.")
        };
    }

    private enum ScalarInlineKind
    {
        HelperCall,
        RoundedBinary,
        FusedSingle,
    }

    private readonly record struct PairedInlineSpec(
        string Helper,
        bool NoNiVariant,
        int[] ArgumentOrder,
        bool QuietResult);

    /// <param name="KnownSingleHelper">
    /// Float-evaluated replacement emitted when all operands are known singles or paired lanes.
    /// </param>
    /// <param name="SingleMultiplierHelper">
    /// Replacement emitted when the multiplier (argument position 1) is known single.
    /// </param>
    private readonly record struct ScalarInlineSpec(
        ScalarInlineKind Kind,
        string Helper,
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

        void Add(string target, string helper, bool quietResult, params int[] argumentOrder) =>
            specs.Add(target, new PairedInlineSpec(helper, false, argumentOrder, quietResult));

        void AddArithmetic(
            string target,
            string noNiTarget,
            string helper,
            string noNiHelper,
            params int[] argumentOrder)
        {
            Add(target, helper, true, argumentOrder);
            specs.Add(noNiTarget, new PairedInlineSpec(noNiHelper, true, argumentOrder, true));
        }

        Add("PPC_PSMERGE00", "PPC_PsMerge00Inline", false, 0, 1);
        Add("PPC_PSMERGE01", "PPC_PsMerge01Inline", false, 0, 1);
        Add("PPC_PSMERGE10", "PPC_PsMerge10Inline", false, 0, 1);
        Add("PPC_PSMERGE11", "PPC_PsMerge11Inline", false, 0, 1);

        AddArithmetic(
            "PPC_PSADD", "PPC_PSADDNONI",
            "PPC_PsAddInline", "PPC_PsAddNoNiInline", 0, 1);
        AddArithmetic(
            "PPC_PSSUB", "PPC_PSSUBNONI",
            "PPC_PsSubInline", "PPC_PsSubNoNiInline", 0, 1);
        Add("PPC_PSDIV", "PPC_PsDivInline", true, 0, 1);
        AddArithmetic(
            "PPC_PSMUL", "PPC_PSMULNONI",
            "PPC_PsMulInline", "PPC_PsMulNoNiInline", 0, 1);

        Add("PPC_PSNEG", "PPC_PsNegInline", false, 0);
        Add("PPC_PSABS", "PPC_PsAbsInline", false, 0);
        Add("PPC_PSMULS0", "PPC_PsMuls0Inline", true, 0, 1);
        Add("PPC_PSMULS1", "PPC_PsMuls1Inline", true, 0, 1);

        AddArithmetic(
            "PPC_PSMADD", "PPC_PSMADDNONI",
            "PPC_PsMaddInline", "PPC_PsMaddNoNiInline", 0, 1, 2);
        AddArithmetic(
            "PPC_PSMSUB", "PPC_PSMSUBNONI",
            "PPC_PsMsubInline", "PPC_PsMsubNoNiInline", 0, 1, 2);
        AddArithmetic(
            "PPC_PSNMSUB", "PPC_PSNMSUBNONI",
            "PPC_PsNmsubInline", "PPC_PsNmsubNoNiInline", 0, 1, 2);
        Add("PPC_PSNMADD", "PPC_PsNmaddInline", true, 0, 1, 2);
        Add("PPC_PSMADDS0", "PPC_PsMadds0Inline", true, 0, 1, 2);
        Add("PPC_PSMADDS1", "PPC_PsMadds1Inline", true, 0, 1, 2);
        Add("PPC_PSSUM0", "PPC_PsSum0Inline", false, 0, 1, 2);
        Add("PPC_PSSUM1", "PPC_PsSum1Inline", false, 0, 1, 2);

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
                    NoNiVariant: true,
                    ArgumentOrder: argumentOrder));
        }

        static void AddRoundedBinary(
            Dictionary<string, ScalarInlineSpec> destination,
            string target,
            string noNiTarget,
            string helper,
            string noNiHelper)
        {
            var spec = new ScalarInlineSpec(ScalarInlineKind.RoundedBinary, helper, false, new[] { 0, 1 });
            destination.Add(target, spec);
            destination.Add(noNiTarget, spec with { Helper = noNiHelper, NoNiVariant = true });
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

        AddRoundedBinary(specs, "PPC_FADDS", "PPC_FADDSNONI", "PpcRoundedFaddInline", "PpcFaddInline");
        AddRoundedBinary(specs, "PPC_FSUBS", "PPC_FSUBSNONI", "PpcRoundedFsubInline", "PpcFsubInline");
        AddHelperNoNi(
            specs, "PPC_FMULS", "PPC_FMULSNONI",
            "PpcFmulsInline", "PpcFmulsNoNiInline", 0, 1);
        AddRoundedBinary(specs, "PPC_FDIVS", "PPC_FDIVSNONI", "PpcRoundedFdivInline", "PpcFdivInline");
        AddKnownSingle(specs, "PPC_FADDS", "PpcFaddsSingleInline", null);
        AddKnownSingle(specs, "PPC_FSUBS", "PpcFsubsSingleInline", null);
        AddKnownSingle(specs, "PPC_FMULS", "PpcFmulsSingleInline", "PpcFmulsSingleMultiplierInline");
        AddKnownSingle(specs, "PPC_FDIVS", "PpcFdivsSingleInline", null);

        void AddFusedSingle(string target, string flags) =>
            specs.Add(target, new ScalarInlineSpec(ScalarInlineKind.FusedSingle, flags, false,
                new[] { 0, 1, 2 }, $"PpcMaddSingleInline<{flags}>"));

        AddFusedSingle("PPC_FMADDS", "false, false");
        AddFusedSingle("PPC_FMSUBS", "true, false");
        AddFusedSingle("PPC_FNMADDS", "false, true");
        AddFusedSingle("PPC_FNMSUBS", "true, true");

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
        "PPC_FCMP", "PPC_FRES", "PPC_CRSETBIT", "PPC_CRLOGICAL", "PPC_MCRF", "PPC_CNTLZW", "PPC_GETCARRY",
        "PPC_UPDATECARRYSUB", "PPC_UPDATECARRYADD", "PPC_UPDATECARRYSHIFTRIGHT", "PPC_PSFROMSCALAR",
        "PPC_PSTOSCALAR", "PPC_PSMR", "PPC_PSCMPO0", "PPC_PSCMPU0", "PPC_PSCMPO1", "PPC_PSCMPU1",
        "PPC_PSQL", "PPC_PSQST"
    };

    private static string InlineHelperSwitchKey(string target) =>
        InlineExpandedHelperTargets.TryGetValue(target, out var canonical) ? canonical : string.Empty;
}
