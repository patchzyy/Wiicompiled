using System;
using System.Collections.Generic;
using Translator.Core.Analysis.Ssa;
using Translator.Core.Analysis.Representation;
using Translator.Core.Analysis;
using Translator.Core.CodeGen;
using Translator.Core.Ir;
using Translator.Core.Representation;
using Xunit;

namespace Translator.Tests;

public class ResidentAbiCodeGenTests
{
    private static readonly GuestAbiContract NoEffects = new(
        0, 0, 0, 0, 0, 0, 0, 0,
        false, false, false, false, false, false,
        GuestCallBoundaryFlags.None, Array.Empty<uint>());

    private static string EmitStateFreeCaller(
        uint callee, GuestAbiContract contract, string symbol, params IrInstruction[] instructions)
    {
        var function = new IrFunction("state_free_caller", "entry",
            [new IrBasicBlock("entry", [.. instructions, new IrReturn(null)])]);
        return new CxxLinearCodeGenerator().Emit(
            0x80064000u,
            new SsaTransformer().Convert(function),
            new FunctionAbiClassification(function.Name, ValueRepresentation.Void),
            new RepresentationEnvironment(),
            stateFreeAbiContracts: new Dictionary<uint, GuestAbiContract> { [callee] = contract },
            stateFreeCallSymbols: new Dictionary<uint, string> { [callee] = symbol });
    }

    [Fact]
    public void StateFreeLeafElidesDeadLrAssignmentWithNoncanonicalSource()
    {
        const uint address = 0x80063FE0u;
        var function = new IrFunction("state_free_dead_lr", "entry", new[]
        {
            new IrBasicBlock("entry", new IrInstruction[]
            {
                new IrAssign("lr", IrValue.Register("r0")),
                new IrReturn(null)
            })
        });
        var planned = GuestAbiContractAnalyzer.Analyze(function) with { MayWriteLr = false };

        var code = new CxxLinearCodeGenerator().Emit(
            address,
            new SsaTransformer().Convert(function),
            new FunctionAbiClassification("state_free_dead_lr", ValueRepresentation.Void),
            new RepresentationEnvironment(),
            emitStateFreeLeafVariant: true,
            stateFreeAbiContracts: new Dictionary<uint, GuestAbiContract> { [address] = planned },
            stateFreeCallSymbols: new Dictionary<uint, string> { [address] = "state_free_dead_lr_native" });

        var start = code.IndexOf("state_free_dead_lr_native(", StringComparison.Ordinal);
        var marker = code.IndexOf("RECOMP_STATE_FREE_ABI", start, StringComparison.Ordinal);
        var variant = code[start..marker];
        Assert.DoesNotContain("ctx->lr", variant, StringComparison.Ordinal);
        Assert.DoesNotContain("CpuContext", variant, StringComparison.Ordinal);
    }

    [Theory]
    // Six integer-class inputs fit the System V argument registers, a seventh spills.
    [InlineData(0x3Fu, 1u << 3, 0u, true)]
    [InlineData(0x7Fu, 1u << 3, 0u, false)]
    // Four 4-byte results fill the 16-byte register return.
    [InlineData(0x1u, 0x0Fu, 0u, true)]
    [InlineData(0x1u, 0x1Fu, 0u, false)]
    // Two GPRs pack in front of one 8-byte aligned FPR: 16 bytes. A third GPR grows it to 24.
    [InlineData(0x1u, 0x3u, 1u << 1, true)]
    [InlineData(0x1u, 0x7u, 1u << 1, false)]
    public void StateFreeRegisterBudgetFollowsSystemVRegisters(uint gprIn, uint gprOut, uint fprOut, bool fits)
    {
        var contract = NoEffects with
        {
            GprReadBeforeWriteMask = gprIn,
            GprPossibleWriteMask = gprOut,
            GprReturnMask = gprOut,
            FprPossibleWriteMask = fprOut,
            FprReturnMask = fprOut
        };
        Assert.Equal(fits, CxxLinearCodeGenerator.StateFreeFitsRegisterBudget(contract));
    }

    [Fact]
    public void OversizedStateFreeRegionCannotBypassContextBoundary()
    {
        var contract = NoEffects with { GprReadBeforeWriteMask = 0x7Fu, GprPossibleWriteMask = 1u << 3, GprReturnMask = 1u << 3 };

        var code = EmitStateFreeCaller(0x80063FF0u, contract, "oversized_state_free_native",
            new IrCall(string.Empty, "0x80063FF0", Array.Empty<IrValue>()));

        Assert.Contains("if (false) {", code, StringComparison.Ordinal);
        Assert.Contains("InvokeDirectCpu<0x80063FF0u>(ctx);", code, StringComparison.Ordinal);
    }

    [Fact]
    public void ExactCallSiteCanSelectCompactSpecializedResultContract()
    {
        const uint calleeAddress = 0x80063FF0u;
        var function = new IrFunction("state_free_specialized_caller", "entry", new[]
        {
            new IrBasicBlock("entry", new IrInstruction[]
            {
                new IrCall(string.Empty, $"0x{calleeAddress:X8}", Array.Empty<IrValue>()),
                new IrAssign("r7", IrValue.Imm(1)),
                new IrCall(string.Empty, $"0x{calleeAddress:X8}", Array.Empty<IrValue>()),
                new IrReturn(null)
            })
        });
        var globalContract = new GuestAbiContract(
            (1u << 3) | (1u << 5), (1u << 4) | (1u << 6), 0,
            0, 0, 0, 0, 0,
            false, false, false, false, false, false,
            GuestCallBoundaryFlags.None, Array.Empty<uint>());
        var specializedContract = globalContract with
        {
            GprReadBeforeWriteMask = 1u << 3,
            GprPossibleWriteMask = 1u << 4
        };
        var variant = new GuestStateFreeCallVariant(
            calleeAddress, "state_free_store_native_v0", specializedContract);

        var code = new CxxLinearCodeGenerator().Emit(
            0x80063FE0,
            new SsaTransformer().Convert(function),
            new FunctionAbiClassification("state_free_specialized_caller", ValueRepresentation.Void),
            new RepresentationEnvironment(),
            stateFreeAbiContracts: new Dictionary<uint, GuestAbiContract> { [calleeAddress] = globalContract },
            stateFreeCallSymbols: new Dictionary<uint, string> { [calleeAddress] = "state_free_store_native" },
            stateFreeCallSiteVariants: new Dictionary<GuestStateFreeCallSiteKey, GuestStateFreeCallVariant>
            {
                [new GuestStateFreeCallSiteKey("entry", calleeAddress, 0)] = variant
            });

        Assert.Contains("state_free_store_native_v0(r3)", code, StringComparison.Ordinal);
        Assert.Contains("state_free_store_native(r3, r5)", code, StringComparison.Ordinal);
        Assert.DoesNotContain("state_free_store_native_v0(r5)", code, StringComparison.Ordinal);
    }

    [Fact]
    public void StateFreeDirectCallPassesDefinedFallthroughLrInsteadOfContextLr()
    {
        var contract = NoEffects with { GprReadBeforeWriteMask = 1u << 3, ReadsLrBeforeWrite = true };

        var code = EmitStateFreeCaller(0x80063FF0u, contract, "state_free_lr_native",
            new IrAssign("lr", IrValue.Imm(0x80064008u)),
            new IrCall("lr", "0x80063FF0", Array.Empty<IrValue>()));

        Assert.Contains("state_free_lr_native(r3, 0x80064008u)", code, StringComparison.Ordinal);
        Assert.DoesNotContain("state_free_lr_native(r3, ctx->lr)", code, StringComparison.Ordinal);
    }

    [Fact]
    public void StateFreeLeafReturnsExplicitGprAndFprStateWithoutCpuContext()
    {
        var function = new IrFunction("state_free_results", "entry", new[]
        {
            new IrBasicBlock("entry", new IrInstruction[]
            {
                new IrAssign("r3", IrValue.Register("r4")),
                new IrAssign("f1", IrValue.Register("f2")),
                new IrReturn(null)
            })
        });

        var code = new CxxLinearCodeGenerator().Emit(
            0x80063FD0,
            new SsaTransformer().Convert(function),
            new FunctionAbiClassification("state_free_results", ValueRepresentation.Void),
            new RepresentationEnvironment(),
            emitStateFreeLeafVariant: true,
            stateFreeCallSymbols: new Dictionary<uint, string>
            {
                [0x80063FD0] = "state_free_results_native"
            });

        var variantStart = code.IndexOf("MkwStateFreeResult2 MKW_STATE_FREE_CALL state_free_results_native(", StringComparison.Ordinal);
        var markerEnd = code.IndexOf('\n', code.IndexOf("RECOMP_STATE_FREE_ABI", variantStart, StringComparison.Ordinal));
        var variant = code[variantStart..markerEnd];
        Assert.Contains("MkwStateFreeResult2", variant, StringComparison.Ordinal);
        Assert.Contains("state_free_results_native(", variant, StringComparison.Ordinal);
        Assert.Contains("PPC_FPR native_f1", variant, StringComparison.Ordinal);
        Assert.Contains("PPC_FPR native_f2", variant, StringComparison.Ordinal);
        Assert.Contains("return { static_cast<uint64_t>(cached_r3), cached_f1.raw };", variant, StringComparison.Ordinal);
        Assert.DoesNotContain("ctx->", variant, StringComparison.Ordinal);
    }

    [Fact]
    public void TwoValueSpecializationDoesNotReuseLargerAddressResultStruct()
    {
        const uint address = 0x80063FC0u;
        var function = new IrFunction("state_free_result_collision", "entry", new[]
        {
            new IrBasicBlock("entry", new IrInstruction[]
            {
                new IrAssign("r3", IrValue.Imm(1)),
                new IrAssign("r4", IrValue.Imm(2)),
                new IrAssign("r5", IrValue.Imm(3)),
                new IrReturn(null)
            })
        });
        var publicContract = GuestAbiContractAnalyzer.Analyze(function);
        var compactContract = publicContract with { GprPossibleWriteMask = (1u << 3) | (1u << 4) };

        var code = new CxxLinearCodeGenerator().Emit(
            address,
            new SsaTransformer().Convert(function),
            new FunctionAbiClassification("state_free_result_collision", ValueRepresentation.Void),
            new RepresentationEnvironment(),
            emitStateFreeLeafVariant: true,
            stateFreeAbiContracts: new Dictionary<uint, GuestAbiContract> { [address] = publicContract },
            stateFreeCallSymbols: new Dictionary<uint, string> { [address] = "state_free_result_collision_native" },
            stateFreeEntryVariants: new[]
            {
                new GuestStateFreeCallVariant(address, "state_free_result_collision_native_v0", compactContract)
            });

        Assert.Contains("MkwStateFreeResult_80063FC0_38_0_0 MKW_STATE_FREE_CALL state_free_result_collision_native(", code, StringComparison.Ordinal);
        Assert.Contains("MkwStateFreeResult2 MKW_STATE_FREE_CALL state_free_result_collision_native_v0(", code, StringComparison.Ordinal);
        Assert.DoesNotContain("using MkwStateFreeResult_80063FC0", code, StringComparison.Ordinal);
    }

    [Fact]
    public void DirectStateFreeCallExtractsRawBitsFromStructFprResults()
    {
        var contract = NoEffects with { FprPossibleWriteMask = (1u << 0) | (1u << 2) | (1u << 3) | (1u << 4) };

        var code = EmitStateFreeCaller(0x80063FBCu, contract, "state_free_struct_native",
            new IrCall(string.Empty, "0x80063FBC", Array.Empty<IrValue>()));

        Assert.Matches(@"f0\.raw = static_cast<uint64_t>\(state_free_result_[0-9A-F_]+\.f0\.raw\);", code);
        Assert.Matches(@"f4\.raw = static_cast<uint64_t>\(state_free_result_[0-9A-F_]+\.f4\.raw\);", code);
    }

    [Fact]
    public void NonLeafStateFreeVariantCallsNativeCalleeWithoutContextFallback()
    {
        const uint callerAddress = 0x80063FB0u;
        const uint calleeAddress = 0x80063FA0u;
        var callee = new GuestAbiContract(
            1u << 3, 1u << 4, 1u << 4, 0, 0, 0, 0, 0,
            false, false, false, false, false, false,
            GuestCallBoundaryFlags.None, Array.Empty<uint>());
        var caller = new GuestAbiContract(
            1u << 3, (1u << 4) | (1u << 5), 0, 0, 0, 0, 0, 0,
            false, false, false, false, false, false,
            GuestCallBoundaryFlags.None, new[] { calleeAddress });
        var function = new IrFunction("state_free_nonleaf", "entry", new[]
        {
            new IrBasicBlock("entry", new IrInstruction[]
            {
                new IrCall("lr", $"0x{calleeAddress:X8}", Array.Empty<IrValue>()),
                new IrAssign("r5", IrValue.Register("r4")),
                new IrReturn(null)
            })
        });
        var code = new CxxLinearCodeGenerator().Emit(
            callerAddress,
            new SsaTransformer().Convert(function),
            new FunctionAbiClassification("state_free_nonleaf", ValueRepresentation.Void),
            new RepresentationEnvironment(),
            emitStateFreeLeafVariant: true,
            guestAbiContracts: new Dictionary<uint, GuestAbiContract> { [calleeAddress] = callee },
            stateFreeAbiContracts: new Dictionary<uint, GuestAbiContract>
            {
                [callerAddress] = caller with { GprPossibleWriteMask = 1u << 5 },
                [calleeAddress] = callee
            },
            stateFreeCallSymbols: new Dictionary<uint, string>
            {
                [callerAddress] = "state_free_nonleaf_native",
                [calleeAddress] = "state_free_callee_native"
            });

        var start = code.IndexOf("state_free_nonleaf_native(", StringComparison.Ordinal);
        var marker = code.IndexOf("RECOMP_STATE_FREE_ABI", start, StringComparison.Ordinal);
        var variant = code[start..marker];
        Assert.Contains("state_free_callee_native(", variant, StringComparison.Ordinal);
        Assert.Contains("return static_cast<uint64_t>(cached_r5);", variant, StringComparison.Ordinal);
        Assert.DoesNotContain("CpuContext", variant, StringComparison.Ordinal);
        Assert.DoesNotContain("ctx->", variant, StringComparison.Ordinal);
        Assert.DoesNotContain("InvokeDirectCpu", variant, StringComparison.Ordinal);
        Assert.DoesNotContain("KnownTranslatedCpuCall", variant, StringComparison.Ordinal);
    }

    [Fact]
    public void StateFreeTailCallerForwardsIncomingLrWithoutContextAccess()
    {
        const uint callerAddress = 0x80063FB0u;
        const uint calleeAddress = 0x80063FA0u;
        var callee = new GuestAbiContract(
            1u << 3, 1u << 3, 1u << 3, 0, 0, 0, 0, 0,
            false, false, false, false, true, false,
            GuestCallBoundaryFlags.None, Array.Empty<uint>());
        var caller = new GuestAbiContract(
            1u << 3, 1u << 3, 1u << 3, 0, 0, 0, 0, 0,
            false, false, false, false, false, false,
            GuestCallBoundaryFlags.None, new[] { calleeAddress });
        var function = new IrFunction("state_free_tail_caller", "entry", new[]
        {
            new IrBasicBlock("entry", new IrInstruction[]
            {
                new IrCall(string.Empty, $"0x{calleeAddress:X8}", Array.Empty<IrValue>()),
                new IrReturn(null)
            })
        });

        var code = new CxxLinearCodeGenerator().Emit(
            callerAddress,
            new SsaTransformer().Convert(function),
            new FunctionAbiClassification("state_free_tail_caller", ValueRepresentation.Void),
            new RepresentationEnvironment(),
            emitStateFreeLeafVariant: true,
            guestAbiContracts: new Dictionary<uint, GuestAbiContract> { [calleeAddress] = callee },
            stateFreeAbiContracts: new Dictionary<uint, GuestAbiContract>
            {
                [callerAddress] = caller,
                [calleeAddress] = callee
            },
            stateFreeCallSymbols: new Dictionary<uint, string>
            {
                [callerAddress] = "state_free_tail_caller_native",
                [calleeAddress] = "state_free_tail_callee_native"
            });

        var start = code.IndexOf("state_free_tail_caller_native(", StringComparison.Ordinal);
        var marker = code.IndexOf("RECOMP_STATE_FREE_ABI", start, StringComparison.Ordinal);
        var variant = code[start..marker];
        Assert.Contains("uint32_t native_lr", variant, StringComparison.Ordinal);
        Assert.Contains("state_free_tail_callee_native(cached_r3, native_lr)", variant, StringComparison.Ordinal);
        Assert.DoesNotContain("ctx->", variant, StringComparison.Ordinal);
    }

    [Fact]
    public void PublicLeafDoesNotElideNonvolatileGprStackRoundTrip()
    {
        var function = new IrFunction("public_leaf_gpr_save", "entry", new[]
        {
            new IrBasicBlock("entry", new IrInstruction[]
            {
                new IrStore(new IrAddress("r1", 12), IrValue.Register("r31"), 4),
                new IrAssign("r31", IrValue.Imm(7)),
                new IrLoad("r31", new IrAddress("r1", 12), 4),
                new IrReturn(null)
            })
        });

        var code = new CxxLinearCodeGenerator().Emit(
            0x80064008,
            new SsaTransformer().Convert(function),
            new FunctionAbiClassification("public_leaf_gpr_save", ValueRepresentation.Void),
            new RepresentationEnvironment(),
            enableLeafAbiSpillElision: true);

        Assert.Contains("FlatWriteRam32", code, StringComparison.Ordinal);
        Assert.Contains("FlatRead32", code, StringComparison.Ordinal);
        Assert.Contains("r31 = 7", code, StringComparison.Ordinal);
        Assert.Contains("r31 = MemoryInline::FlatRead32", code, StringComparison.Ordinal);
    }

    [Fact]
    public void StackFastPathFollowsMultipleSsaDerivedAddressRegisters()
    {
        var function = new IrFunction("transitive_stack_gpr", "entry", new[]
        {
            new IrBasicBlock("entry", new IrInstruction[]
            {
                new IrAssign("r11", IrValue.Register("r1")),
                new IrBinary("r12", IrValue.Register("r11"), IrValue.Imm(32), "add"),
                new IrStore(new IrAddress("r12", -8), IrValue.Register("r31"), 4),
                new IrLoad("r31", new IrAddress("r12", -8), 4),
                new IrReturn(null)
            })
        });

        var code = new CxxLinearCodeGenerator().Emit(
            0x80064018,
            new SsaTransformer().Convert(function),
            new FunctionAbiClassification("transitive_stack_gpr", ValueRepresentation.Void),
            new RepresentationEnvironment());

        // only the store side names the stack fast path in the emitted helper
        Assert.Contains("MemoryInline::FlatWriteRam32", code, StringComparison.Ordinal);
        Assert.Contains("MemoryInline::FlatRead32", code, StringComparison.Ordinal);
        Assert.DoesNotContain("MemoryInline::FlatWrite32", code, StringComparison.Ordinal);
    }

    [Fact]
    public void GuestAbiContractModelsInlineGprThunkRegisterEffects()
    {
        var function = new IrFunction("thunk_contract", "entry", new[]
        {
            new IrBasicBlock("entry", new IrInstruction[]
            {
                new IrCall(string.Empty, "0x80021580", Array.Empty<IrValue>()), // save r19-r31
                new IrCall(string.Empty, "0x800215CC", Array.Empty<IrValue>()), // rest r19-r31
                new IrReturn(null)
            })
        });

        var contract = GuestAbiContractAnalyzer.Analyze(function);
        const uint expected = 0xFFF80000u;
        Assert.Equal(expected, contract.GprReadBeforeWriteMask & expected);
        Assert.Equal(expected, contract.GprPossibleWriteMask & expected);
        Assert.Empty(contract.DirectCallTargets);
    }
}
