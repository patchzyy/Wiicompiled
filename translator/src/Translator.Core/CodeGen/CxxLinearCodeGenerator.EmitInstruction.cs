using System;
using System.Collections.Generic;
using System.Linq;
using System.Text;
using Translator.Core.Analysis.Ssa;
using Translator.Core.Ir;
using Translator.Core.Lifting;
using Translator.Core.Analysis.Representation;
using Translator.Core.Analysis;
using Translator.Core.Representation;

namespace Translator.Core.CodeGen;

public sealed partial class CxxLinearCodeGenerator
{
    private static void EmitInstruction(string currentLabel, int directCallOrdinal, IrInstruction ins, StringBuilder sb, int bufferBaseLength, int indent,
        IrCfg cfg, Dictionary<string, string> labelNames, RepresentationEnvironment types, FunctionAbiClassification signature,
        Dictionary<string, bool> localPaired, IGuestFunctionAbiProvider guestAbiProvider,
        AddressFacts addresses,
        IReadOnlyDictionary<string, uint> localConstants,
        LinkedAddressRemap? linkedAddressRemap,
        IReadOnlySet<uint> nonReturningCallTargets,
        IReadOnlySet<uint> lrContinuationCallTargets,
        StackAddressFacts stackFacts,
        bool inlineGuestThunkStackBase,
        uint? localFallthroughLr,
        IReadOnlyDictionary<uint, GuestAbiContract> guestAbiContracts,
        IReadOnlyDictionary<uint, GuestAbiContract> stateFreeAbiContracts,
        IReadOnlyDictionary<uint, string> stateFreeCallSymbols,
        IReadOnlyDictionary<GuestStateFreeCallSiteKey, GuestStateFreeCallVariant> stateFreeCallSiteVariants,
        IReadOnlySet<uint> modOverridableCallTargets,
        bool shareLrContinuationDispatch,
        IReadOnlyDictionary<string, HashSet<string>>? resumeLabelPairedStates,
        IReadOnlySet<string>? stackRanges = null, IrBinary? previousBinary = null)
    {
        if (ins is IrPhi)
        {
            return; // Phi nodes are eliminated before codegen.
        }

        // Only a body that a callee can resume mid-block has resume targets.
        var resumableBody = resumeLabelPairedStates is not null;

        var pad = IndentPad(indent);
        switch (ins)
        {
            case IrAssign assign:
                {
                    var dest = ToDestination(assign.Destination, types);
                    var src = ToRegisterAssignmentExpression(assign.Destination, assign.Value, types);
                    var paired = IsPairedFloatValue(assign.Value, localPaired);
                    if (paired && (_ps1Before.Saved & FprBit(assign.Destination)) != 0)
                    {
                        // fmr copies ps0 only. keep the packed return convention for a packed source.
                        var lane = Ps1Name(KnownSingleFprBit(assign.Destination));
                        var merged = $"PpcPackPairedInline(PpcGetPs0Inline({src}), {lane})";
                        sb.AppendLine($"{pad}{PairedAssignment(assign.Destination, merged, types)}");
                        localPaired[GetRegisterBaseName(assign.Destination)] = true;
                        break;
                    }
                    var copyPair = _knownSingleFprsBefore.IsPaired(assign.Value);
                    if (_nativeFprs?.Destination(assign.Destination, copyPair) is { } native)
                    {
                        if (_nativeFprs.TryReuseWidenedCopy(assign))
                            sb.AppendLine($"{pad}{dest} = {src};");
                        dest = native;
                        src = _nativeFprs.Read(assign.Value, copyPair) ??
                            throw new InvalidOperationException($"Missing native FPR for {assign.Value.RegisterName}.");
                    }
                    sb.AppendLine($"{pad}{dest} = {src};");
                    if (IsFloatRegister(assign.Destination))
                    {
                        localPaired[GetRegisterBaseName(assign.Destination)] = paired;
                    }
                }
                break;
            case IrBinary bin:
                {
                    var dest = ToDestination(bin.Destination, types);
                    var scalarFloatOperation = IsFloatRegister(bin.Destination);
                    var left = scalarFloatOperation
                        ? ToScalarFloatExpression(bin.Left, types, localPaired)
                        : ToExpression(bin.Left, types);
                    var right = scalarFloatOperation
                        ? ToScalarFloatExpression(bin.Right, types, localPaired)
                        : ToExpression(bin.Right, types);
                    var expr = BinaryExpressionWithOperands(bin, left, right);
                    if (_nativeFprs?.Destination(bin.Destination, paired: false) is { } native)
                    {
                        dest = native;
                        expr = bin.Op switch
                        {
                            "frsp" => $"PpcForceSingleValueInline({left})",
                            "frsp_noni" => $"static_cast<float>({left})",
                            _ => BinaryExpressionWithOperands(bin, _nativeFprs.Read(bin.Left, paired: false) ??
                                throw new InvalidOperationException($"Missing native FPR for {bin.Left.RegisterName}."), right)
                        };
                    }
                    sb.AppendLine($"{pad}{dest} = {expr};");
                    if (IsFloatRegister(bin.Destination))
                    {
                        localPaired[GetRegisterBaseName(bin.Destination)] = false;
                    }
                }
                break;
            case IrLoad load:
                {
                    var dest = ToDestination(load.Destination, types);
                    var destType = types.Get(load.Destination);
                    var isFloatDest = (destType is ValueRepresentation pt && pt.IsFloat) ||
                                      IsFloatRegister(load.Destination);

                    if (load.SizeBytes == 4 && _nativeFprs?.Destination(load.Destination, paired: false) is { } native)
                    {
                        var address = stackFacts.TryResolve(load.Address, out _)
                            ? Address(load.Address, types)
                            : RemapAddress(load.Address, types, localConstants, linkedAddressRemap);
                        var word = FlatAccessCall(GuestLoadHelper(4, isFloat: false), load.Address, address, types);
                        sb.AppendLine($"{pad}{native} = PpcBitCastToFloatInline({word});");
                        dest = $"PpcBitCastToU32Inline({native})";
                    }
                    else if (TryEmitStackLoad(load, dest, isFloatDest, sb, pad, types, stackFacts))
                    {
                    }
                    else if (isFloatDest && load.SizeBytes == 4)
                    {
                        sb.AppendLine($"{pad}{dest} = {FlatAccessCall(GuestLoadHelper(4, isFloat: true), load.Address, RemapAddress(load.Address, types, localConstants, linkedAddressRemap), types)};");
                    }
                    else if (isFloatDest && load.SizeBytes == 8)
                    {
                        sb.AppendLine($"{pad}{dest} = {FlatAccessCall(GuestLoadHelper(8, isFloat: true), load.Address, RemapAddress(load.Address, types, localConstants, linkedAddressRemap), types)};");
                    }
                    else if (InlinedDeviceCall(load.Address, load.SizeBytes, isWrite: false, addresses) is { } deviceRead)
                    {
                        sb.AppendLine($"{pad}{dest} = {deviceRead}();");
                    }
                    else if (addresses.IsHardwareAccess(load.Address))
                    {
                        // The flat view maps the MMIO window no-access. The checked read reports the register
                        // and the function that needs a native.
                        sb.AppendLine($"{pad}{dest} = {CheckedMmioLoadHelper(load.SizeBytes)}({RemapAddress(load.Address, types, localConstants, linkedAddressRemap)});");
                    }
                    else
                    {
                        sb.AppendLine($"{pad}{dest} = {FlatAccessCall(GuestLoadHelper(load.SizeBytes, isFloat: false), load.Address, RemapAddress(load.Address, types, localConstants, linkedAddressRemap), types)};");
                    }
                    if (_flatReadStoreProofs?.IsWitness(load) == true)
                    {
                        sb.AppendLine($"{pad}MemoryInline::FlatReadWitness({dest});");
                    }
                    if (IsFloatRegister(load.Destination))
                    {
                        localPaired[GetRegisterBaseName(load.Destination)] = false;
                    }
                }
                break;
            case IrStore store:
                {
                    var srcExpr = ToScalarFloatExpression(store.Source, types, localPaired);
                    var isFloatStore = store.Source.Kind == "register" && 
                                       store.Source.RegisterName != null &&
                                       IsFloatRegister(store.Source.RegisterName);

                    // Both forms below trust the constant a static def produced: the
                    // FIFO form drops the address and the RAM form skips the MMIO test.
                    // A resumed body may not have run that def. The checked MMIO load
                    // above still reads the runtime address, so it stays.
                    var single = isFloatStore && store.SizeBytes == 4 ? _nativeFprs?.Read(store.Source, paired: false) : null;
                    if (!resumableBody && TryEmitKnownGpuFifoStore(store, srcExpr, single, isFloatStore, sb, pad, addresses.Constants))
                    {
                        break;
                    }

                    if (InlinedDeviceCall(store.Address, store.SizeBytes, isWrite: true, addresses) is { } deviceWrite)
                    {
                        sb.AppendLine($"{pad}{deviceWrite}({srcExpr});");
                        break;
                    }

                    // A translate-time-constant address outside the MMIO window (gather-pipe already handled
                    // above) always takes the flat helper's plain-store arm, so the runtime MMIO test is provably dead.
                    var provenRamStore = !resumableBody &&
                        TryGetKnownEffectiveAddress(store.Address, addresses.Constants, out var knownStoreAddress) &&
                        IsProvenRamStore(knownStoreAddress, store.SizeBytes);
                    // An earlier flat load of the identical address in this block rules out MMIO.
                    var afterReadStore = !provenRamStore && _flatReadStoreProofs?.IsProven(store) == true;
                    string StoreHelper(int sizeBytes, bool isFloat) => provenRamStore
                        ? FlatWriteRamHelper(Bits(sizeBytes), isFloat)
                        : afterReadStore
                            ? FlatWriteAfterReadHelper(Bits(sizeBytes), isFloat)
                            : GuestStoreHelper(sizeBytes, isFloat);

                    var suffix = single is null ? string.Empty : "Native";
                    if (TryEmitStackStore(store, single ?? srcExpr, isFloatStore, sb, pad, types, stackFacts, suffix))
                    {
                    }
                    else if (isFloatStore && store.SizeBytes == 4)
                    {
                        sb.AppendLine($"{pad}{FlatAccessCall(StoreHelper(4, isFloat: true) + suffix, store.Address, RemapAddress(store.Address, types, localConstants, linkedAddressRemap), types, single ?? srcExpr)};");
                    }
                    else if (isFloatStore && store.SizeBytes == 8)
                    {
                        sb.AppendLine($"{pad}{FlatAccessCall(StoreHelper(8, isFloat: true), store.Address, RemapAddress(store.Address, types, localConstants, linkedAddressRemap), types, srcExpr)};");
                    }
                    else
                    {
                        // Memory::Write8/Write16 take uint8_t/uint16_t, so cast to
                        // the exact parameter type instead of widening to
                        // uint32_t and letting the call narrow it again. The
                        // stored bytes are identical either way. Write64 keeps a
                        // 32-bit cast: it has no 64-bit integer producer here.
                        var integerSource = store.SizeBytes switch
                        {
                            4 => srcExpr,
                            1 or 2 => $"static_cast<uint{Bits(store.SizeBytes)}_t>({srcExpr})",
                            _ => $"static_cast<uint32_t>({srcExpr})"
                        };
                        sb.AppendLine($"{pad}{FlatAccessCall(StoreHelper(store.SizeBytes, isFloat: false), store.Address, RemapAddress(store.Address, types, localConstants, linkedAddressRemap), types, integerSource)};");
                    }
                }
                break;
            case IrResolveGuestMemoryRange resolve:
                {
                    if (stackRanges?.Contains(resolve.Destination) == true)
                    {
                        var stackStart = Address(new IrAddress(resolve.Base.RegisterName!, resolve.MinOffset), types);
                        sb.AppendLine($"{pad}{resolve.Destination} = MemoryInline::ResolveStackRangeHost({stackStart}, {resolve.Length}u);");
                        break;
                    }
                    var start = RemapAddress(
                        new IrAddress(resolve.Base.RegisterName!, resolve.MinOffset),
                        types, localConstants, linkedAddressRemap);
                    sb.AppendLine($"{pad}{resolve.Destination} = MemoryInline::ResolveRangeHost({start}, 0, {resolve.Length}u, {(resolve.NeedsReadAccess ? "true" : "false")}, {(resolve.NeedsWriteAccess ? "true" : "false")});");
                }
                break;
            case IrResolvedLoad load:
                {
                    var dest = ToDestination(load.Destination, types);
                    var destType = types.Get(load.Destination);
                    var isFloatDest = (destType is ValueRepresentation pt && pt.IsFloat) || IsFloatRegister(load.Destination);
                    var address = RemapAddress(load.OriginalAddress, types, localConstants, linkedAddressRemap);
                    var helper = isFloatDest ? $"Float{Bits(load.SizeBytes)}" : Bits(load.SizeBytes).ToString();
                    if (load.SizeBytes == 4 && _nativeFprs?.Destination(load.Destination, paired: false) is { } native)
                        sb.AppendLine($"{pad}{native} = PpcBitCastToFloatInline(MemoryInline::ReadResolved32({load.Range}, {load.RangeOffset}u, {address}));");
                    else
                        sb.AppendLine($"{pad}{dest} = MemoryInline::ReadResolved{helper}({load.Range}, {load.RangeOffset}u, {address});");
                    if (IsFloatRegister(load.Destination))
                        localPaired[GetRegisterBaseName(load.Destination)] = false;
                }
                break;
            case IrResolvedStore store:
                {
                    var srcExpr = ToScalarFloatExpression(store.Source, types, localPaired);
                    var isFloatStore = store.Source.Kind == "register" && store.Source.RegisterName is not null &&
                                       IsFloatRegister(store.Source.RegisterName);
                    var address = RemapAddress(store.OriginalAddress, types, localConstants, linkedAddressRemap);
                    var helper = isFloatStore ? $"Float{Bits(store.SizeBytes)}" : Bits(store.SizeBytes).ToString();
                    if (isFloatStore && store.SizeBytes == 4 && _nativeFprs?.Read(store.Source, paired: false) is { } native)
                    {
                        helper += "Native";
                        srcExpr = native;
                    }
                    var value = isFloatStore || store.SizeBytes == 4 ? srcExpr : $"static_cast<uint{Bits(store.SizeBytes)}_t>({srcExpr})";
                    sb.AppendLine($"{pad}MemoryInline::WriteResolved{helper}({store.Range}, {store.RangeOffset}u, {address}, {value});");
                }
                break;
            case IrResolvedPsqLoad load:
                {
                    var address = ToExpression(load.OriginalAddress, types);
                    var genericCall = IsGqrHoisted(load.I)
                        ? $"PPC_PsqLResolvedGqrInline<{load.W}u, {load.I}u>(ctx, {HoistedGqrName(load.I)}, {load.Range}, {load.RangeOffset}u, {address})"
                        : $"PPC_PsqLResolvedInline<{load.W}u, {load.I}u>(ctx, {load.Range}, {load.RangeOffset}u, {address})";
                    if (load.KnownGqr.HasValue)
                    {
                        var knownCall = $"PPC_PsqLKnownResolvedInline<{load.W}u, {load.I}u, 0x{load.KnownGqr.Value:X8}u>(ctx, {load.Range}, {load.RangeOffset}u, {address})";
                        if (load.GuardKnownGqr)
                        {
                            sb.AppendLine($"{pad}if ({GqrEntryGuardName(load.I, load.KnownGqr.Value)}) {{");
                            sb.AppendLine($"{pad}    {PairedAssignment(load.Destination, knownCall, types)}");
                            sb.AppendLine($"{pad}}} else {{");
                            sb.AppendLine($"{pad}    {PairedAssignment(load.Destination, genericCall, types)}");
                            sb.AppendLine($"{pad}}}");
                        }
                        else sb.AppendLine($"{pad}{PairedAssignment(load.Destination, knownCall, types)}");
                    }
                    else sb.AppendLine($"{pad}{PairedAssignment(load.Destination, genericCall, types)}");
                    if (IsFloatRegister(load.Destination))
                        localPaired[GetRegisterBaseName(load.Destination)] = true;
                }
                break;
            case IrResolvedPsqStore store:
                {
                    var value = ToPsqStoreExpression(store.Source, store.W, types, localPaired);
                    var address = ToExpression(store.OriginalAddress, types);
                    var genericCall = IsGqrHoisted(store.I)
                        ? $"PPC_PsqStResolvedGqrInline<{store.W}u, {store.I}u>(ctx, {HoistedGqrName(store.I)}, {store.Range}, {store.RangeOffset}u, {address}, {value})"
                        : $"PPC_PsqStResolvedInline<{store.W}u, {store.I}u>(ctx, {store.Range}, {store.RangeOffset}u, {address}, {value})";
                    if (store.KnownGqr.HasValue)
                    {
                        var knownCall = $"PPC_PsqStKnownResolvedInline<{store.W}u, {store.I}u, 0x{store.KnownGqr.Value:X8}u>(ctx, {store.Range}, {store.RangeOffset}u, {address}, {value})";
                        if (store.GuardKnownGqr)
                        {
                            sb.AppendLine($"{pad}if ({GqrEntryGuardName(store.I, store.KnownGqr.Value)}) {{");
                            sb.AppendLine($"{pad}    {knownCall};");
                            sb.AppendLine($"{pad}}} else {{");
                            sb.AppendLine($"{pad}    {genericCall};");
                            sb.AppendLine($"{pad}}}");
                        }
                        else sb.AppendLine($"{pad}{knownCall};");
                    }
                    else sb.AppendLine($"{pad}{genericCall};");
                }
                break;
            case IrResolvedLoadPair pair:
                {
                    bool IsFloat(string destination) =>
                        (types.Get(destination) is ValueRepresentation primitive && primitive.IsFloat) || IsFloatRegister(destination);
                    var firstFloat = IsFloat(pair.FirstDestination);
                    var secondFloat = IsFloat(pair.SecondDestination);
                    var firstAddress = RemapAddress(pair.FirstOriginalAddress, types, localConstants, linkedAddressRemap);
                    var secondAddress = RemapAddress(pair.SecondOriginalAddress, types, localConstants, linkedAddressRemap);
                    var pairHelper = pair.ElementSizeBytes == 2
                        ? $"MemoryInline::ReadResolvedPair16({pair.Range}, {pair.RangeOffset}u)"
                        : $"MemoryInline::ReadResolvedPair32({pair.Range}, {pair.RangeOffset}u)";
                    string Assignment(string destination, bool isFloat, string member, string address, long offset, bool fast)
                    {
                        var dest = ToDestination(destination, types);
                        var native = pair.ElementSizeBytes == 4 ? _nativeFprs?.Destination(destination, paired: false) : null;
                        var helper = isFloat && native is null ? $"Float{Bits(pair.ElementSizeBytes)}" : Bits(pair.ElementSizeBytes).ToString();
                        var value = fast ? $"resolved_pair.{member}" : $"MemoryInline::ReadResolved{helper}({pair.Range}, {offset}u, {address})";
                        if (native is not null) return $"{native} = PpcBitCastToFloatInline({value});";
                        if (fast && isFloat) value = $"PpcWidenSingleBitsInline({value})";
                        return $"{dest} = {value};";
                    }
                    var firstMember = pair.Descending ? "second" : "first";
                    var secondMember = pair.Descending ? "first" : "second";
                    var firstOffset = pair.Descending ? pair.RangeOffset + pair.ElementSizeBytes : pair.RangeOffset;
                    var secondOffset = pair.Descending ? pair.RangeOffset : pair.RangeOffset + pair.ElementSizeBytes;
                    sb.AppendLine($"{pad}{{");
                    sb.AppendLine($"{pad}    const auto resolved_pair = {pairHelper};");
                    sb.AppendLine($"{pad}    if (resolved_pair.valid) {{");
                    sb.AppendLine($"{pad}        {Assignment(pair.FirstDestination, firstFloat, firstMember, firstAddress, firstOffset, true)}");
                    sb.AppendLine($"{pad}        {Assignment(pair.SecondDestination, secondFloat, secondMember, secondAddress, secondOffset, true)}");
                    sb.AppendLine($"{pad}    }} else {{");
                    sb.AppendLine($"{pad}        {Assignment(pair.FirstDestination, firstFloat, firstMember, firstAddress, firstOffset, false)}");
                    sb.AppendLine($"{pad}        {Assignment(pair.SecondDestination, secondFloat, secondMember, secondAddress, secondOffset, false)}");
                    sb.AppendLine($"{pad}    }}");
                    sb.AppendLine($"{pad}}}");
                    if (IsFloatRegister(pair.FirstDestination)) localPaired[GetRegisterBaseName(pair.FirstDestination)] = false;
                    if (IsFloatRegister(pair.SecondDestination)) localPaired[GetRegisterBaseName(pair.SecondDestination)] = false;
                }
                break;
            case IrResolvedStorePair pair:
                {
                    (string Value, string Word, string Helper) Source(IrValue source)
                    {
                        if (pair.ElementSizeBytes == 4 && source.RegisterName is { } name && IsFloatRegister(name))
                        {
                            if (_nativeFprs?.Read(source, paired: false) is { } single)
                                return (single, $"PpcBitCastToU32Inline({single})", "Float32Native");
                            var scalar = ToScalarFloatExpression(source, types, localPaired);
                            return (scalar, $"MemoryInline::ConvertPpcDoubleToSingleBits({scalar})", "Float32");
                        }

                        var expression = ToExpression(source, types);
                        return (expression, $"static_cast<uint32_t>({expression})", Bits(pair.ElementSizeBytes).ToString());
                    }
                    var first = Source(pair.FirstSource);
                    var second = Source(pair.SecondSource);
                    var lowSource = pair.Descending ? second : first;
                    var highSource = pair.Descending ? first : second;
                    var packed = pair.ElementSizeBytes == 2
                        ? $"((static_cast<uint32_t>(static_cast<uint16_t>({lowSource.Value})) << 16) | static_cast<uint16_t>({highSource.Value}))"
                        : $"((static_cast<uint64_t>({lowSource.Word}) << 32) | {highSource.Word})";
                    var firstAddress = RemapAddress(pair.FirstOriginalAddress, types, localConstants, linkedAddressRemap);
                    var secondAddress = RemapAddress(pair.SecondOriginalAddress, types, localConstants, linkedAddressRemap);
                    var fast = pair.ElementSizeBytes == 2
                        ? $"MemoryInline::WriteResolvedPair16({pair.Range}, {pair.RangeOffset}u, {packed})"
                        : $"MemoryInline::WriteResolvedPair32({pair.Range}, {pair.RangeOffset}u, {packed})";
                    var firstOffset = pair.Descending ? pair.RangeOffset + pair.ElementSizeBytes : pair.RangeOffset;
                    var secondOffset = pair.Descending ? pair.RangeOffset : pair.RangeOffset + pair.ElementSizeBytes;
                    sb.AppendLine($"{pad}if (!{fast}) {{");
                    sb.AppendLine($"{pad}    MemoryInline::WriteResolved{first.Helper}({pair.Range}, {firstOffset}u, {firstAddress}, {first.Value});");
                    sb.AppendLine($"{pad}    MemoryInline::WriteResolved{second.Helper}({pair.Range}, {secondOffset}u, {secondAddress}, {second.Value});");
                    sb.AppendLine($"{pad}}}");
                }
                break;
            case IrCall call:
                if (TryParseAddress(call.Target, out var addr))
                {
                    if (TryEmitInlineGuestThunk(addr, sb, pad, types, inlineGuestThunkStackBase, localPaired))
                    {
                        // A restore replaces those FPRs with scalar stack values.
                        // A resumable body relies on its tags matching the flow,
                        // which models the same reset.
                        if (TryGetInlineGuestThunkSpec(addr, out var thunkSpec) &&
                            thunkSpec.Kind == InlineGuestThunkKind.RestFpr)
                        {
                            for (var reg = thunkSpec.StartRegister; reg <= 31; reg++)
                            {
                                localPaired[$"f{reg}"] = false;
                            }
                        }
                        break;
                    }

                    if (TryEmitGuestJumpCall(sb, pad, addr, localFallthroughLr, localPaired))
                        break;

                    // Guest call boundary: CpuContext becomes authoritative for the callee. Argument normalization
                    // and state-free marshalling both read/write CpuContext directly, so the flush choice below
                    // can't be narrowed when either is present; normalization is built into its own buffer first
                    // so the emit order stays fixed.
                    var argumentNormalization = new StringBuilder();
                    EmitNormalizeGuestCallFloatArguments(
                        call.Target, call.Arguments, argumentNormalization, pad, localPaired, guestAbiProvider);
                    var callSiteKey = new GuestStateFreeCallSiteKey(currentLabel, addr, directCallOrdinal);
                    var hasCallSiteVariant = stateFreeCallSiteVariants.TryGetValue(callSiteKey, out var callSiteVariant);
                    if (hasCallSiteVariant)
                    {
                        var siteOnly = !stateFreeCallSymbols.ContainsKey(addr);
                        hasCallSiteVariant = (!siteOnly || argumentNormalization.Length == 0) &&
                                             StateFreeCallCoversOutputs(addr, callSiteVariant!.Contract, guestAbiContracts, siteOnly);
                    }
                    var stateFreeSymbol = hasCallSiteVariant
                        ? callSiteVariant!.Symbol
                        : stateFreeCallSymbols.GetValueOrDefault(addr);
                    var stateFreeContract = hasCallSiteVariant
                        ? callSiteVariant!.Contract
                        : stateFreeAbiContracts.GetValueOrDefault(addr);
                    // State-free signatures and call-site variants are narrowed by
                    // CFG liveness, which does not see a resume reading an output.
                    var usesStateFreeCall = !resumableBody &&
                                            stateFreeSymbol is not null && stateFreeContract is not null &&
                                            IsStateFreeCallSafe(stateFreeContract) &&
                                            (hasCallSiteVariant || StateFreeCallCoversOutputs(
                                                addr, stateFreeContract, guestAbiContracts));
                    var resumesThroughLinkRegister =
                        nonReturningCallTargets.Contains(addr) ||
                        (lrContinuationCallTargets.Contains(addr) && localFallthroughLr.HasValue);
                    // The explicit-state signature carries everything the callee reads/writes, so a resident caller
                    // can pass host registers instead of spilling to CpuContext. Excluded: paired-single argument
                    // normalization rewrites ctx->fpr[N] directly, and LR-continuation sites dispatch on ctx->lr
                    // after the callee writes it, so those keep the full boundary.
                    var marshalsStateFreeThroughResidency =
                        usesStateFreeCall &&
                        _activeResidency is not null &&
                        argumentNormalization.Length == 0 &&
                        !resumesThroughLinkRegister;
                    if (marshalsStateFreeThroughResidency)
                    {
                        _nativeFprs?.FlushForCall(sb, ResidencyBoundarySync.Full);
                        EmitResidentStateFreeCall(
                            sb, pad, bufferBaseLength, addr, stateFreeSymbol!, stateFreeContract!,
                            localFallthroughLr, stateFreeAbiContracts, stateFreeCallSymbols);
                        localPaired["f1"] = false;
                        break;
                    }
                    // A resume through LR can run code outside this callee's
                    // contract, including another function reading ctx.
                    var boundarySync = usesStateFreeCall || argumentNormalization.Length != 0 || resumesThroughLinkRegister
                        ? ResidencyBoundarySync.Full
                        : ResolveDirectCallBoundarySync(addr, guestAbiContracts, modOverridableCallTargets);
                    _nativeFprs?.FlushForCall(sb, boundarySync);
                    if (!resumableBody && !resumesThroughLinkRegister &&
                        !usesStateFreeCall && argumentNormalization.Length == 0 &&
                        linkedAddressRemap is null && !modOverridableCallTargets.Contains(addr) &&
                        TryEmitGuardedConstantReturn(sb, pad, addr, guestAbiContracts, boundarySync))
                    {
                        localPaired["f1"] = false;
                        break;
                    }
                    if (!boundarySync.IsFull &&
                        TryEmitResidentNativeCall(sb, pad, addr, guestAbiContracts, boundarySync))
                    {
                        localPaired["f1"] = false;
                        break;
                    }
                    AppendFlush(sb, pad, boundarySync);
                    sb.Append(argumentNormalization);
                    if (usesStateFreeCall)
                    {
                        sb.AppendLine($"{pad}if ({StateFreeAvailabilityCondition(addr, stateFreeAbiContracts, stateFreeCallSymbols, stateFreeContract!)}) {{");
                        if (StateFreeHasOutputs(stateFreeContract!))
                        {
                            // Uniquified by the call site's position in the
                            // translation unit. The body is built in its own
                            // buffer, so the offset of that buffer inside the
                            // unit has to be added back.
                            var stateFreeResult = $"state_free_result_{addr:X8}_{bufferBaseLength + sb.Length:X}";
                            sb.AppendLine($"{pad}    const auto {stateFreeResult} = {stateFreeSymbol}({StateFreeCallArguments(stateFreeContract!, localFallthroughLr)});");
                            AppendStateFreeResultStores(sb, pad + "    ", addr, stateFreeContract!, stateFreeResult);
                        }
                        else
                        {
                            sb.AppendLine($"{pad}    {stateFreeSymbol}({StateFreeCallArguments(stateFreeContract!, localFallthroughLr)});");
                        }
                        sb.AppendLine($"{pad}}} else {{");
                        RecordEmittedDirectCallTarget(addr);
                        sb.AppendLine($"{pad}    InvokeDirectCpu<0x{addr:X8}u>(ctx);");
                        sb.AppendLine($"{pad}}}");
                    }
                    else
                    {
                        RecordEmittedDirectCallTarget(addr);
                        sb.AppendLine($"{pad}InvokeDirectCpu<0x{addr:X8}u>(ctx);");
                    }
                    if (resumesThroughLinkRegister)
                    {
                        // The callee may resume this body through a local LR
                        // continuation label, so the locals must be refreshed
                        // from the context it just wrote. The exit paths below
                        // return without writing locals back.
                        localPaired["f1"] = false;
                        AppendReload(sb, pad, boundarySync);
                        var fallbackPad = pad;
                        if (localFallthroughLr.HasValue)
                        {
                            sb.AppendLine($"{pad}if (({LrBranchTarget}) != 0x{localFallthroughLr.Value:X8}u) {{");
                            fallbackPad = IndentPad(indent + 1);
                        }

                        if (shareLrContinuationDispatch)
                        {
                            // Shared only when every target expects scalar FPRs.
                            EmitConvertPairedState(
                                sb, fallbackPad, localPaired,
                                new HashSet<string>(StringComparer.OrdinalIgnoreCase));
                            sb.AppendLine($"{fallbackPad}goto lr_continuation_dispatch;");
                        }
                        else
                        {
                            EmitLocalLrContinuationDispatch(sb, fallbackPad, labelNames, localPaired, resumeLabelPairedStates);
                            sb.AppendLine($"{fallbackPad}if (TranslatedFunctionRegistry::FindByAddressPtr({LrBranchTarget}) != nullptr) {{");
                            sb.AppendLine($"{fallbackPad}    InvokeIndirectCpu({LrBranchTarget}, ctx);");
                            sb.AppendLine($"{fallbackPad}}}");
                            sb.AppendLine($"{fallbackPad}return;");
                        }
                        if (localFallthroughLr.HasValue)
                        {
                            sb.AppendLine($"{pad}}}");
                        }
                        break;
                    }
                    localPaired["f1"] = false;
                    AppendReload(sb, pad, boundarySync);
                }
                else if (IsGuestCallTarget(call.Target))
                {
                    var targetSymbol = FormatSymbol(call.Target);
                    AppendFlush(sb, pad);
                    EmitNormalizeGuestCallFloatArguments(call.Target, call.Arguments, sb, pad, localPaired, guestAbiProvider);
                    sb.AppendLine($"{pad}{targetSymbol}(ctx);");
                    localPaired["f1"] = false;
                    AppendReload(sb, pad);
                }
                else
                {
                    // Try inline expansion first for performance
                    if (TryEmitInlinePpc(call, sb, pad, types, localPaired, stackFacts, previousBinary))
                    {
                        // Inline code was emitted - update paired tracking
                        if (!string.IsNullOrWhiteSpace(call.Destination) && IsFloatRegister(call.Destination))
                        {
                            localPaired[GetRegisterBaseName(call.Destination)] = IsPairedProducerTarget(call.Target);
                        }
                        break;
                    }

                    // Helper function call (e.g., PPC_Ps*, memory helpers)
                    var isPairedConsumer = IsPairedConsumerTarget(call.Target);
                    var isSingleConsumer = IsSinglePrecisionConsumerTarget(call.Target);
                    var isScalarConsumer = IsScalarFloatConsumerTarget(call.Target);
                    var args = new List<string>(call.Arguments.Count);
                    for (var argIndex = 0; argIndex < call.Arguments.Count; argIndex++)
                    {
                        var argVal = call.Arguments[argIndex];
                        var expr = isPairedConsumer
                            ? ToPairedFloatExpression(argVal, types, localPaired)
                            : (isSingleConsumer || isScalarConsumer)
                                ? ToScalarFloatExpression(argVal, types, localPaired)
                                : ToExpression(argVal, types);
                        args.Add(expr);
                    }
                    // Helpers can implicitly touch guest state through CpuContext (PPC_Stwcx writes CR0, PPC_Lswi
                    // writes GPRs, OSSystemCall is a full boundary). Resident locals can't observe that, so the
                    // cataloged effect becomes a mini boundary: flush what it may read, reload what it may write.
                    var helperSync = _activeResidency is not null
                        ? ResidencyBoundarySync.FromHelperEffect(AnalyzeGuestHelperEffect(call))
                        : null;
                    if (helperSync is not null && !helperSync.IsEmpty)
                    {
                        AppendFlush(sb, pad, helperSync);
                    }
                    // pass the restricted context explicitly so an inlined retry loop observes the cr0 write
                    var callExpr = call.Target == "PPC_Stwcx"
                        ? $"PPC_StwcxWithContext(ctx, {string.Join(", ", args)})"
                        : $"{FormatSymbol(call.Target)}({string.Join(", ", args)})";
                    if (!string.IsNullOrWhiteSpace(call.Destination))
                    {
                        sb.AppendLine(IsPairedProducerTarget(call.Target)
                            ? $"{pad}{PairedAssignment(call.Destination, callExpr, types)}"
                            : $"{pad}{ToDestination(call.Destination, types)} = {callExpr};");
                    }
                    else
                    {
                        sb.AppendLine($"{pad}{callExpr};");
                    }
                    if (helperSync is not null && !helperSync.IsEmpty)
                    {
                        // An explicit destination carries the helper's return
                        // value in the local; reloading it from CpuContext would
                        // clobber that result with stale state.
                        var reloadSync = ExcludeDestinationFromReload(helperSync, call.Destination);
                        AppendReload(sb, pad, reloadSync);
                    }
                }
                if (!string.IsNullOrWhiteSpace(call.Destination) && IsFloatRegister(call.Destination))
                {
                    localPaired[GetRegisterBaseName(call.Destination)] = IsPairedProducerTarget(call.Target);
                }
                break;
            case IrIndirectCall icall:
                {
                    var indirectTarget = IndirectBranchTarget(icall.Target, types);
                    AppendFlush(sb, pad);
                    EmitUnpackRegisters(sb, pad, icall.Arguments, localPaired);
                    EmitIndirectDispatch(sb, pad, indirectTarget, jump: false);
                    AppendReload(sb, pad);
                    // f1 is the conventional scalar floating-point return.
                    localPaired["f1"] = false;
                }
                break;
            case IrIndirectJump ijump:
                {
                    var jumpTarget = IndirectBranchTarget(ijump.Target, types);
                    // Tail dispatch: the callee inherits authoritative context
                    // and this frame never observes registers again, so the
                    // locals must not be written back afterwards.
                    AppendExitFlush(sb, pad);
                    EmitUnpackRegisters(sb, pad, PpcLifter.AbiCallArguments, localPaired);
                    EmitIndirectDispatch(sb, pad, jumpTarget, jump: true);
                    sb.AppendLine($"{pad}return;");
                }
                break;
            case IrComment comment:
                {
                    // Emit as a C++ comment - these are legitimate comments like nop, mtcrf no-op, psq operations
                    sb.AppendLine($"{pad}// {EscapeForCxxLiteral(comment.Text)}");
                }
                break;
            case IrTracePpc trace:
                {
                }
                break;
            case IrUndefined undef:
                {
                    var details = undef.Reason == null
                        ? $"{undef.Disassembly}"
                        : $"{undef.Disassembly} | {undef.Reason}";
                    var escaped = EscapeForCxxLiteral(details);
                    sb.AppendLine($"{pad}UNDEFINED(0x{undef.Address:X8}u, 0x{undef.RawInstruction:X8}u, \"{escaped}\");");
                }
                break;
            case IrSetCrField setCr:
                {
                    EmitSetCrField(sb, pad, setCr, types, localPaired);
                }
                break;
        }
    }

    // bclr and bcctr ignore the low two bits without changing the source register.
    private const string LrBranchTarget = "ctx->lr & ~3u";

    private static string IndirectBranchTarget(IrValue target, RepresentationEnvironment types)
    {
        var expression = ToExpression(target, types);
        return target.Constant.HasValue ? expression : $"{expression} & ~3u";
    }

    private static void EmitIndirectDispatch(StringBuilder sb, string pad, string target, bool jump)
    {
        var invoke = jump ? "InvokeIndirectJump" : "InvokeIndirectCpu";
        sb.AppendLine($"{pad}{{");
        sb.AppendLine($"{pad}    static IndirectDispatchSite indirect_site;");
        sb.AppendLine($"{pad}    {invoke}({target}, ctx, &indirect_site);");
        sb.AppendLine($"{pad}}}");
    }

    private static void EmitFloatCompare(
        StringBuilder sb, string pad, string field, string left, string right, string? cr = null)
    {
        cr ??= _activeResidency?.Cr(written: true);
        sb.AppendLine(cr is null
            ? $"{pad}SetCRFloat(ctx, {field}, {left}, {right});"
            : $"{pad}SetCRFloatResident({cr}, {field}, {left}, {right});");
    }

    private static void EmitSetCrField(
        StringBuilder sb,
        string pad,
        IrSetCrField setCr,
        RepresentationEnvironment types,
        Dictionary<string, bool> localPaired)
    {
        var leftExpr = ToExpression(setCr.Left, types);
        var rightExpr = ToExpression(setCr.Right, types);
        // Float compares read no XER bits; integer compares copy XER.SO into the
        // field, and SetCRResident reads/writes the resident cr/xer locals directly
        // instead of reloading CpuContext after potentially aliasing guest stores.
        if (IsFloatValue(setCr.Left, types) || IsFloatValue(setCr.Right, types))
        {
            leftExpr = ToScalarFloatExpression(setCr.Left, types, localPaired);
            rightExpr = ToScalarFloatExpression(setCr.Right, types, localPaired);
            EmitFloatCompare(sb, pad, $"{setCr.FieldIndex}", leftExpr, rightExpr);
        }
        else
        {
            var leftCast = setCr.IsUnsigned
                ? $"static_cast<uint32_t>({leftExpr})"
                : $"static_cast<int32_t>({leftExpr})";
            var rightCast = setCr.IsUnsigned
                ? $"static_cast<uint32_t>({rightExpr})"
                : $"static_cast<int32_t>({rightExpr})";
            sb.AppendLine(_activeResidency is null
                ? $"{pad}SetCR(ctx, {setCr.FieldIndex}, {leftCast}, {rightCast});"
                : $"{pad}SetCRResident({_activeResidency.Cr(written: true)}, {CompareXer(_activeResidency, setCr.SummaryOverflowClear)}, {setCr.FieldIndex}, {leftCast}, {rightCast});");
        }
    }

    // a compare only takes SO from xer, so without SO it needs no xer local
    private static string CompareXer(RegisterResidency residency, bool summaryOverflowClear) =>
        summaryOverflowClear ? "0u" : residency.Xer(written: false);

    private static bool TryEmitStackLoad(
        IrLoad load,
        string dest,
        bool isFloatDest,
        StringBuilder sb,
        string pad,
        RepresentationEnvironment types,
        StackAddressFacts stackFacts)
    {
        if (!stackFacts.TryResolve(load.Address, out _))
        {
            return false;
        }

        var address = Address(load.Address, types);
        if (isFloatDest && load.SizeBytes == 4)
        {
            sb.AppendLine($"{pad}{dest} = {FlatAccessCall(StackLoadHelper(4, isFloat: true), load.Address, address, types)};");
            return true;
        }
        if (isFloatDest && load.SizeBytes == 8)
        {
            sb.AppendLine($"{pad}{dest} = {FlatAccessCall(StackLoadHelper(8, isFloat: true), load.Address, address, types)};");
            return true;
        }

        sb.AppendLine($"{pad}{dest} = {FlatAccessCall(StackLoadHelper(load.SizeBytes, isFloat: false), load.Address, address, types)};");
        return true;
    }

    private static bool TryEmitStackStore(
        IrStore store,
        string srcExpr,
        bool isFloatStore,
        StringBuilder sb,
        string pad,
        RepresentationEnvironment types,
        StackAddressFacts stackFacts,
        string knownSingleSuffix = "")
    {
        if (!stackFacts.TryResolve(store.Address, out _))
        {
            return false;
        }

        var address = Address(store.Address, types);
        if (isFloatStore && store.SizeBytes == 4)
        {
            sb.AppendLine($"{pad}{FlatAccessCall(StackStoreHelper(4, isFloat: true) + knownSingleSuffix, store.Address, address, types, srcExpr)};");
            return true;
        }
        if (isFloatStore && store.SizeBytes == 8)
        {
            sb.AppendLine($"{pad}{FlatAccessCall(StackStoreHelper(8, isFloat: true), store.Address, address, types, srcExpr)};");
            return true;
        }

        var bits = Bits(store.SizeBytes);
        var integerSource = bits == 32 ? srcExpr : $"static_cast<uint{bits}_t>({srcExpr})";
        sb.AppendLine($"{pad}{FlatAccessCall(StackStoreHelper(store.SizeBytes, isFloat: false), store.Address, address, types, integerSource)};");
        return true;
    }

    private static bool TryEmitKnownGpuFifoStore(
        IrStore store,
        string srcExpr,
        string? single,
        bool isFloatStore,
        StringBuilder sb,
        string pad,
        IReadOnlyDictionary<string, uint> knownConstants)
    {
        if (!TryGetKnownGpuFifoStore(store, isFloatStore, knownConstants, out var fifoStore))
        {
            return false;
        }

        if (isFloatStore)
        {
            // stfs narrows the register bits independently of the host rounding mode
            var value = single is null
                ? $"PpcBitCastToFloatInline(MemoryInline::ConvertPpcDoubleToSingleBits({srcExpr}))"
                : single;
            if (_activeGpuFifoBurstSlot is { } floatSlot)
            {
                EmitGpuFifoBurstSlotStore(sb, pad, floatSlot, value);
                return true;
            }

            sb.AppendLine($"{pad}GX_HLE_FIFO_WriteFloat({value});");
            return true;
        }

        if (_activeGpuFifoBurstSlot is { } slot)
        {
            EmitGpuFifoBurstSlotStore(sb, pad, slot, srcExpr);
            return true;
        }

        var helper = fifoStore.ByteLength switch
        {
            1 => "GX_HLE_FIFO_Write8",
            2 => "GX_HLE_FIFO_Write16",
            4 => "GX_HLE_FIFO_Write32",
            _ => throw new InvalidOperationException($"Unexpected GPU FIFO width {fifoStore.ByteLength}.")
        };
        sb.AppendLine($"{pad}{helper}(static_cast<uint{fifoStore.ByteLength * 8}_t>({srcExpr}));");
        return true;
    }

    private static void EmitLocalLrContinuationDispatch(
        StringBuilder sb,
        string pad,
        IReadOnlyDictionary<string, string> labelNames,
        IReadOnlyDictionary<string, bool>? callSitePaired = null,
        IReadOnlyDictionary<string, HashSet<string>>? labelPairedStates = null)
    {
        var localContinuations = labelNames
            .Where(static pair => TryParseAddress(pair.Key, out _))
            .Select(static pair =>
            {
                TryParseAddress(pair.Key, out var address);
                return (Address: address, Label: pair.Value);
            })
            .OrderBy(static item => item.Address)
            .ToArray();

        if (localContinuations.Length == 0)
        {
            return;
        }

        sb.AppendLine($"{pad}switch ({LrBranchTarget}) {{");
        foreach (var (address, label) in localContinuations)
        {
            RecordEmittedLocalLabel(label);
            sb.AppendLine($"{pad}case 0x{address:X8}u:");
            // Each case is an edge from the call site into that label.
            if (callSitePaired is not null && labelPairedStates is not null)
            {
                EmitConvertPairedState(sb, pad + "    ", callSitePaired, labelPairedStates[label]);
            }
            sb.AppendLine($"{pad}    goto {label};");
        }

        sb.AppendLine($"{pad}default:");
        sb.AppendLine($"{pad}    break;");
        sb.AppendLine($"{pad}}}");
    }

    private static bool TryGetKnownEffectiveAddress(
        IrAddress address,
        IReadOnlyDictionary<string, uint> knownConstants,
        out uint effectiveAddress)
    {
        if (knownConstants.TryGetValue(address.Base, out var baseAddress))
        {
            effectiveAddress = unchecked(baseAddress + (uint)address.Offset);
            return true;
        }

        effectiveAddress = 0;
        return false;
    }

    // sdk helpers that the console's compiler inlined into their callers, which leaves no function to replace.
    // each one belongs to the native that owns the device.
    internal static string? InlinedDeviceCall(IrAddress address, int sizeBytes, bool isWrite, AddressFacts facts) =>
        facts.TryResolve(address, out var value)
            ? (value, sizeBytes, isWrite) switch
            {
                (0xCC00206Eu, 2, false) => "VI_HLE_ReadCableStatus",
                (0xCC00500Au, 2, false) => "DSP_HLE_ReadControl",
                (0xCC00500Au, 2, true) => "DSP_HLE_WriteControl",
                (0xCD0000C0u, 4, false) => "WPAD_HLE_ReadSensorBar",
                (0xCD0000C0u, 4, true) => "WPAD_HLE_WriteSensorBar",
                _ => null
            }
            : null;

    internal static bool IsGpuFifoAddress(uint address) =>
        address >= 0xCC008000u && address < 0xCC008100u;

    private static void EmitNormalizeGuestCallFloatArguments(
        string target,
        IReadOnlyList<IrValue> arguments,
        StringBuilder sb,
        string pad,
        Dictionary<string, bool> localPaired,
        IGuestFunctionAbiProvider guestAbiProvider)
    {
        foreach (var arg in arguments)
        {
            if (arg.Kind != "register" || arg.RegisterName == null)
            {
                continue;
            }

            var baseName = GetRegisterBaseName(arg.RegisterName);
            if (!localPaired.TryGetValue(baseName, out var isPaired) ||
                !isPaired ||
                !IsGuestScalarFloatArgument(guestAbiProvider, target, baseName))
            {
                continue;
            }

            var regIndex = ParseFloatRegisterIndex(baseName);
            sb.AppendLine($"{pad}ctx->fpr[{regIndex}].d = PPC_PsToScalarInline(ctx->fpr[{regIndex}].d);");
            localPaired[baseName] = false;
        }
    }

    private static readonly IrValue[] AllFloatRegisters =
        Enumerable.Range(0, 32).Select(static index => IrValue.Register($"f{index}")).ToArray();

    // an unknown callee reads every float register it is given as a scalar
    private static void EmitUnpackRegisters(
        StringBuilder sb, string pad, IReadOnlyList<IrValue> registers, Dictionary<string, bool> localPaired)
    {
        foreach (var value in registers)
        {
            if (value is not { Kind: "register", RegisterName: { } name }) continue;
            var register = GetRegisterBaseName(name);
            if (!localPaired.GetValueOrDefault(register)) continue;
            var index = ParseFloatRegisterIndex(register);
            sb.AppendLine($"{pad}ctx->fpr[{index}].d = PPC_PsToScalarInline(ctx->fpr[{index}].d);");
            localPaired[register] = false;
        }
    }

    // callers read f1 as a scalar, whichever way the function returned
    private static void EmitUnpackReturn(StringBuilder sb, string pad, IReadOnlyDictionary<string, bool> localPaired)
    {
        if (!localPaired.GetValueOrDefault("f1")) return;
        var f1 = _activeResidency is null ? "ctx->fpr[1].d" : _activeResidency.FprScalar(1, written: true);
        sb.AppendLine($"{pad}{f1} = PPC_PsToScalarInline({f1});");
    }
}
