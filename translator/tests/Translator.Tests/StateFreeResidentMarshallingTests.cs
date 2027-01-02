using System;
using System.Collections.Generic;
using System.Reflection;
using System.Text;
using Translator.Core.Analysis;
using Translator.Core.Analysis.Representation;
using Translator.Core.Analysis.Ssa;
using Translator.Core.CodeGen;
using Translator.Core.Ir;
using Translator.Core.Representation;
using Xunit;
using static Translator.Tests.CodeGenExpressionCoverageTests;

namespace Translator.Tests;

/// <summary>
/// Pins that a resident call's fast arm carries no CpuContext traffic, while the
/// <c>InvokeDirectCpu</c> arm (used when a mod overlay replaces the callee) keeps
/// its own flush/reload pair.
/// </summary>
public class StateFreeResidentMarshallingTests
{
    private const uint CallerAddress = 0x80001000u;
    private const uint CalleeAddress = 0x80002000u;

    private static GuestAbiContract SpecialRegisters() =>
        Contract(crRead: 1, crWrite: 1, readsXer: true, writesXer: true) with
        {
            ReadsCtrBeforeWrite = true, MayWriteCtr = true,
            ReadsLrBeforeWrite = true, MayWriteLr = true,
            ReadsFpscrBeforeWrite = true, MayWriteFpscr = true,
            GqrReadBeforeWriteMask = 2, GqrPossibleWriteMask = 2,
            HidReadBeforeWriteMask = 4, HidPossibleWriteMask = 4
        };

    [Fact]
    public void CompactBodyGetsANewlineBeforeTheClosingBrace()
    {
        var code = CxxLinearCodeGenerator.FunctionDefinitionSignature("tiny") + "\n{ return;}";
        var rewritten = InvokePrivate<string>("AppendStateFreeLeafVariant", code, "tiny", "tiny_native",
            CallerAddress, Contract(), null, false);
        Assert.Contains(" return;" + Environment.NewLine + "}", rewritten);
    }

    [Fact]
    public void SpecialRegisterResultsKeepTheSameLayoutForResidentAndContextCalls()
    {
        var contract = SpecialRegisters();
        string[] fields = ["cr", "xer", "ctr", "lr", "fpscr", "gqr1", "hid2"];
        var parameters = InvokePrivate<string>("StateFreeParameterList", contract, true);
        Assert.Equal("uint32_t native_cr, uint32_t native_xer, uint32_t native_ctr, uint32_t native_lr, " +
            "uint32_t native_fpscr, uint32_t native_gqr1, uint32_t native_hid2", parameters);
        Assert.Equal("uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t",
            InvokePrivate<string>("StateFreeParameterList", contract, false));
        Assert.Equal("return { native_cr, native_xer, native_ctr, native_lr, native_fpscr, native_gqr1, native_hid2 };",
            InvokePrivate<string>("StateFreeReturnExpression", contract, ""));

        var residency = typeof(CxxLinearCodeGenerator).GetNestedType("RegisterResidency", BindingFlags.NonPublic)!
            .GetMethod("CreateRecorder")!.Invoke(null, [null, false]);
        var resident = new StringBuilder();
        var context = new StringBuilder();
        var declaration = new StringBuilder();
        InvokePrivate<object?>("AppendStateFreeResultDeclaration", declaration, CalleeAddress, contract);
        InvokePrivate<object?>("AppendStateFreeResidentResultStores", resident, "", residency, contract, "result");
        InvokePrivate<object?>("AppendStateFreeResultStores", context, "", CalleeAddress, contract, "result");
        foreach (var field in fields)
        {
            var member = field == "gqr1" ? "gqr[1]" : field;
            var local = field is "cr" or "xer" or "ctr" ? field : "ctx->" + member;
            Assert.Contains($"uint32_t {field};", declaration.ToString());
            Assert.Contains($"{local} = static_cast<uint32_t>(result.{field});", resident.ToString());
            Assert.Contains($"ctx->{member} = static_cast<uint32_t>(result.{field});", context.ToString());
        }
    }

    [Fact]
    public void SmallSpecialRegisterReturnsUsePackedWords()
    {
        foreach (var (contract, field) in new[]
        {
            (Contract(writesXer: true), "xer"),
            (Contract() with { MayWriteCtr = true }, "ctr"),
            (Contract() with { MayWriteFpscr = true }, "fpscr"),
            (Contract() with { GqrPossibleWriteMask = 2 }, "gqr1"),
            (Contract() with { HidPossibleWriteMask = 4 }, "hid2")
        })
            Assert.Equal($"return static_cast<uint64_t>(native_{field});",
                InvokePrivate<string>("StateFreeReturnExpression", contract, ""));
    }

    [Fact]
    public void LeafCacheFlushesModifiedXerAndCtrBeforeReturningNativeResults()
    {
        var function = new IrFunction("special", "entry",
        [
            new IrBasicBlock("entry",
            [
                new IrAssign("xer", IrValue.Register("r3")),
                new IrAssign("ctr", IrValue.Register("r4")),
                new IrReturn(null)
            ])
        ]);
        var code = new CxxLinearCodeGenerator().Emit(
            CallerAddress, new SsaTransformer().Convert(function),
            new FunctionAbiClassification(function.Name, ValueRepresentation.Void), new RepresentationEnvironment(),
            emitStateFreeLeafVariant: true,
            stateFreeCallSymbols: new Dictionary<uint, string> { [CallerAddress] = "special_native" });
        Assert.Contains("uint32_t cached_xer = native_xer;", code);
        Assert.Contains("uint32_t cached_ctr = native_ctr;", code);
        Assert.Contains("return { static_cast<uint64_t>(cached_xer), static_cast<uint64_t>(cached_ctr) };", code);
    }

    private static GuestAbiContract Contract(
        uint gprRead = 0,
        uint gprWrite = 0,
        byte crRead = 0,
        byte crWrite = 0,
        bool readsXer = false,
        bool writesXer = false) =>
        new(
            GprReadBeforeWriteMask: gprRead,
            GprPossibleWriteMask: gprWrite,
            GprReturnMask: 0,
            FprReadBeforeWriteMask: 0,
            FprPossibleWriteMask: 0,
            FprReturnMask: 0,
            CrReadBeforeWriteMask: crRead,
            CrPossibleWriteMask: crWrite,
            ReadsXerBeforeWrite: readsXer,
            MayWriteXer: writesXer,
            ReadsCtrBeforeWrite: false,
            MayWriteCtr: false,
            ReadsLrBeforeWrite: false,
            MayWriteLr: false,
            BoundaryFlags: GuestCallBoundaryFlags.None,
            DirectCallTargets: Array.Empty<uint>());

    private static string Emit(IrFunction function, GuestAbiContract calleeContract)
    {
        return new CxxLinearCodeGenerator().Emit(
            CallerAddress,
            new SsaTransformer().Convert(function),
            new FunctionAbiClassification(function.Name, ValueRepresentation.Void),
            new RepresentationEnvironment(new Dictionary<string, ValueRepresentation>()),
            stateFreeAbiContracts: new Dictionary<uint, GuestAbiContract> { [CalleeAddress] = calleeContract },
            stateFreeCallSymbols: new Dictionary<uint, string> { [CalleeAddress] = "callee_native" });
    }

    private static IrFunction Caller() =>
        new("state_free_caller", "entry", new[]
        {
            new IrBasicBlock("entry", new IrInstruction[]
            {
                new IrBinary("r3", IrValue.Register("r3"), IrValue.Register("r4"), "add"),
                new IrCall(string.Empty, "0x80002000", Array.Empty<IrValue>()),
                new IrBinary("r3", IrValue.Register("r3"), IrValue.Register("r4"), "add"),
                new IrReturn(null)
            })
        });

    [Fact]
    public void ConditionalOutputRetainsItsInputOnTheUnwrittenPath()
    {
        var function = new IrFunction("conditional_output", "entry",
        [
            new IrBasicBlock("entry", [new IrBranch("beq", "write", "exit")]),
            new IrBasicBlock("write", [new IrAssign("r5", IrValue.Imm(9))]),
            new IrBasicBlock("exit", [new IrReturn(null)])
        ]);
        var code = new CxxLinearCodeGenerator().Emit(
            CallerAddress,
            new SsaTransformer().Convert(function),
            new FunctionAbiClassification(function.Name, ValueRepresentation.Void),
            new RepresentationEnvironment(new Dictionary<string, ValueRepresentation>()),
            emitStateFreeLeafVariant: true,
            stateFreeCallSymbols: new Dictionary<uint, string> { [CallerAddress] = "conditional_native" });
        Assert.Contains("uint32_t cached_r5 = native_r5;", code, StringComparison.Ordinal);
        Assert.Contains("return static_cast<uint64_t>(cached_r5);", code, StringComparison.Ordinal);
    }

    [Theory]
    [InlineData("PPC_PsCmpo0", "PpcGetPs0Inline")]
    [InlineData("PPC_PsCmpu0", "PpcGetPs0Inline")]
    [InlineData("PPC_PsCmpo1", "PpcGetPs1Inline")]
    [InlineData("PPC_PsCmpu1", "PpcGetPs1Inline")]
    [InlineData("PPC_Fcmp", null)]
    public void StateFreeCompareAndBranchUseTheSameConditionRegister(string helper, string? lane)
    {
        var function = new IrFunction("compare", "entry",
        [
            new IrBasicBlock("entry",
            [
                new IrCall(string.Empty, helper, [IrValue.Imm(0), IrValue.Register("f1"), IrValue.Register("f2")]),
                new IrBranch("beq", "equal", "other")
            ]),
            new IrBasicBlock("equal", [new IrAssign("r3", IrValue.Imm(1)), new IrReturn(null)]),
            new IrBasicBlock("other", [new IrAssign("r3", IrValue.Imm(0)), new IrReturn(null)])
        ]);
        var code = new CxxLinearCodeGenerator().Emit(
            CallerAddress, new SsaTransformer().Convert(function),
            new FunctionAbiClassification(function.Name, ValueRepresentation.Void),
            new RepresentationEnvironment(new Dictionary<string, ValueRepresentation>()),
            emitStateFreeLeafVariant: true,
            stateFreeCallSymbols: new Dictionary<uint, string> { [CallerAddress] = "compare_native" });
        var start = code.IndexOf("compare_native(", StringComparison.Ordinal);
        Assert.True(start >= 0);
        var body = code[start..code.IndexOf("\n}", start, StringComparison.Ordinal)];
        Assert.DoesNotContain(helper + "(", body, StringComparison.Ordinal);
        Assert.Contains("SetCRFloatResident(cached_cr,", body, StringComparison.Ordinal);
        if (lane is not null) Assert.Contains($"PpcWidenLaneInline({lane}(", body, StringComparison.Ordinal);
        Assert.Contains("cached_cr & 0x20000000u", body, StringComparison.Ordinal);
    }

    [Fact]
    public void NestedConditionalGprOutputKeepsTheCallersInput() =>
        AssertNestedConditionalInput("r12", "r3");

    [Fact]
    public void NestedConditionalFprOutputKeepsTheCallersInput() =>
        AssertNestedConditionalInput("f12", "f1");

    private static void AssertNestedConditionalInput(string register, string result)
    {
        var callee = new IrFunction("conditional", "entry",
        [
            new IrBasicBlock("entry", [new IrBranch("beq", "write", "exit")]),
            new IrBasicBlock("write", [new IrAssign($"{register}_1", IrValue.Imm(9))]),
            new IrBasicBlock("exit",
            [
                new IrPhi($"{register}_2", new Dictionary<string, string>
                {
                    ["entry"] = $"{register}_0", ["write"] = $"{register}_1"
                }),
                new IrReturn(null)
            ])
        ]);
        var contract = GuestAbiContractAnalyzer.Analyze(callee);
        Assert.Equal(0u, contract.GprReadBeforeWriteMask | contract.FprReadBeforeWriteMask);
        Assert.Equal(0u, contract.GprDefiniteWriteMask | contract.FprDefiniteWriteMask);
        var caller = new IrFunction("outer", "entry",
        [
            new IrBasicBlock("entry",
            [
                new IrCall("lr", "0x80002000", []),
                new IrAssign(result, IrValue.Register(register)),
                new IrAssign(register, IrValue.Imm(0)),
                new IrReturn(null)
            ])
        ]);
        var contracts = new Dictionary<uint, GuestAbiContract> { [CalleeAddress] = contract };
        var outer = GuestAbiContractAnalyzer.Analyze(caller, contracts);
        Assert.Equal(1u << 12, outer.GprReadBeforeWriteMask | outer.FprReadBeforeWriteMask);
        var compact = new GuestStateFreeCallVariant(CallerAddress, "outer_compact", outer with
        {
            GprPossibleWriteMask = outer.GprPossibleWriteMask & ~(1u << 12),
            FprPossibleWriteMask = outer.FprPossibleWriteMask & ~(1u << 12)
        });
        var code = new CxxLinearCodeGenerator().Emit(
            CallerAddress, new SsaTransformer().Convert(caller),
            new FunctionAbiClassification(caller.Name, ValueRepresentation.Void),
            new RepresentationEnvironment(new Dictionary<string, ValueRepresentation>()),
            guestAbiContracts: contracts, emitStateFreeLeafVariant: true,
            stateFreeAbiContracts: new Dictionary<uint, GuestAbiContract>
            {
                [CalleeAddress] = contract with
                {
                    GprReadBeforeWriteMask = GuestStateLivenessAnalyzer.RequiredStateFreeGprInputs(
                        contract, contract.GprPossibleWriteMask)
                }
            },
            stateFreeCallSymbols: new Dictionary<uint, string>
            {
                [CalleeAddress] = "inner_native", [CallerAddress] = "outer_native"
            }, stateFreeEntryVariants: [compact]);
        foreach (var symbol in new[] { "outer_native", "outer_compact" })
        {
            var start = code.IndexOf(symbol + "(", StringComparison.Ordinal);
            Assert.True(start >= 0);
            var body = code[start..code.IndexOf("\n}", start, StringComparison.Ordinal)];
            Assert.Contains($"cached_{register} = native_{register};", body, StringComparison.Ordinal);
            Assert.Contains($"inner_native(cached_{register}, cached_cr)", body, StringComparison.Ordinal);
        }
    }

    [Fact]
    public void LaterOverrideCanObserveOutputsHiddenByTheBaseSignature()
    {
        const uint next = 0x80003000;
        var callee = Contract(gprRead: 1u << 3, gprWrite: (1u << 3) | (1u << 4));
        var compact = callee with { GprPossibleWriteMask = 1u << 3 };
        var contracts = new Dictionary<uint, GuestAbiContract>
        {
            [CalleeAddress] = callee,
            [next] = Contract(gprWrite: 1u << 4) with { GprDefiniteWriteMask = 1u << 4 }
        };
        string EmitSite(bool modded, bool readAfter)
        {
            var instructions = new List<IrInstruction>
            {
                new IrCall(string.Empty, "0x80002000", []),
                new IrCall(string.Empty, "0x80003000", [])
            };
            if (readAfter)
                instructions.Add(new IrAssign("r6", IrValue.Register("r4")));
            instructions.Add(new IrReturn(null));
            var function = new IrFunction("overridable", "entry", [new IrBasicBlock("entry", instructions)]);
            return new CxxLinearCodeGenerator().Emit(
                CallerAddress, new SsaTransformer().Convert(function),
                new FunctionAbiClassification(function.Name, ValueRepresentation.Void),
                new RepresentationEnvironment(new Dictionary<string, ValueRepresentation>()),
                guestAbiContracts: contracts,
                stateFreeAbiContracts: new Dictionary<uint, GuestAbiContract> { [CalleeAddress] = compact },
                stateFreeCallSymbols: new Dictionary<uint, string> { [CalleeAddress] = "compact_before_override" },
                modOverridableCallTargets: modded ? new HashSet<uint> { next } : null);
        }

        Assert.Contains("compact_before_override(r3)", EmitSite(false, true), StringComparison.Ordinal);
        Assert.DoesNotContain("MkwStateFreeAbiEnabled", EmitSite(true, false), StringComparison.Ordinal);
        var code = EmitSite(true, true);
        Assert.DoesNotContain("MkwStateFreeAbiEnabled", code, StringComparison.Ordinal);
        var first = code.IndexOf("InvokeDirectCpu<0x80002000u>(ctx);", StringComparison.Ordinal);
        var second = code.IndexOf("InvokeDirectCpu<0x80003000u>(ctx);", StringComparison.Ordinal);
        Assert.True(first > 0 && second > first);
        var reloaded = code.IndexOf("r4 = ctx->gpr[4];", second, StringComparison.Ordinal);
        Assert.True(reloaded > second && code.IndexOf("r6 = r4;", reloaded, StringComparison.Ordinal) > reloaded);
    }

    [Fact]
    public void CompactPairedVariantRetainsTheRawBranchCondition()
    {
        var leaf = new IrFunction("raw_condition", "entry",
        [
            new IrBasicBlock("entry",
            [
                new IrCall("f0", "PPC_PsAdd", [IrValue.Register("f2"), IrValue.Register("f3")]),
                new IrCall("f0", "PPC_PsAdd", [IrValue.Register("f0"), IrValue.Register("f4")]),
                new IrBranch("raw", "a", "b", "GetCRBit(ctx, 0, 2)")
            ]),
            new IrBasicBlock("a",
            [
                new IrCall("f0", "PPC_PsAdd", [IrValue.Register("f0"), IrValue.Register("f5")]),
                new IrReturn(null)
            ]),
            new IrBasicBlock("b",
            [
                new IrCall("f0", "PPC_PsAdd", [IrValue.Register("f0"), IrValue.Register("f6")]),
                new IrReturn(null)
            ])
        ]);
        var contract = CxxLinearCodeGenerator.WithLeafCallFacts(leaf, GuestAbiContractAnalyzer.Analyze(leaf));
        var inputs = GuestStateLivenessAnalyzer.Analyze(
            leaf, new Dictionary<uint, GuestAbiContract>(), GuestStateMask.Empty with { Fpr = 1 }).BlockLiveIn["entry"];
        Assert.Equal(byte.MaxValue, inputs.Cr);
        Assert.Equal(0x7Cu, inputs.Fpr);
        Assert.True(CxxLinearCodeGenerator.StateFreeFitsRegisterBudget(contract));
        var variant = new GuestStateFreeCallVariant(CalleeAddress, "paired_branch", contract with
        {
            CrReadBeforeWriteMask = inputs.Cr, FprReadBeforeWriteMask = inputs.Fpr
        });
        var code = new CxxLinearCodeGenerator().Emit(
            CalleeAddress, new SsaTransformer().Convert(leaf),
            new FunctionAbiClassification(leaf.Name, ValueRepresentation.Void),
            new RepresentationEnvironment(new Dictionary<string, ValueRepresentation>()),
            emitStateFreeLeafVariant: true, stateFreeEntryVariants: [variant]);
        Assert.Contains("uint32_t cached_cr = native_cr;", code, StringComparison.Ordinal);
    }

    [Fact]
    public void CompactCallsCannotBypassTheNonvolatileGuardOfAnyRegionMember()
    {
        const uint leafAddress = 0x80003000;
        var leaf = new IrFunction("guarded", "entry",
        [
            new IrBasicBlock("entry",
            [
                new IrCall("f0", "PPC_PsAdd", [IrValue.Register("f2"), IrValue.Register("f3")]),
                new IrCall("f0", "PPC_PsAdd", [IrValue.Register("f0"), IrValue.Register("f4")]),
                new IrCall("f0", "PPC_PsAdd", [IrValue.Register("f0"), IrValue.Register("f5")]),
                new IrLoad("f14", new IrAddress("r3", 0), 8),
                new IrReturn(null)
            ])
        ]);
        var contract = CxxLinearCodeGenerator.WithLeafCallFacts(leaf, GuestAbiContractAnalyzer.Analyze(leaf));
        Assert.True(CxxLinearCodeGenerator.StateFreeFitsRegisterBudget(contract));
        var caller = Caller();
        var code = new CxxLinearCodeGenerator().Emit(
            CallerAddress, new SsaTransformer().Convert(caller),
            new FunctionAbiClassification(caller.Name, ValueRepresentation.Void),
            new RepresentationEnvironment(new Dictionary<string, ValueRepresentation>()),
            stateFreeAbiContracts: new Dictionary<uint, GuestAbiContract>
            {
                [CalleeAddress] = Contract() with { DirectCallTargets = [leafAddress] },
                [leafAddress] = contract
            },
            stateFreeCallSymbols: new Dictionary<uint, string>
            {
                [CalleeAddress] = "root_native", [leafAddress] = "guarded_native"
            });
        Assert.Contains("KnownTranslatedCpuCall<0x80002000u>::kNonvolatileFprWriteMask == 0", code, StringComparison.Ordinal);
        Assert.Contains("KnownTranslatedCpuCall<0x80003000u>::kNonvolatileFprWriteMask == 0", code, StringComparison.Ordinal);
        Assert.Contains("InvokeDirectCpu<0x80002000u>(ctx);", code, StringComparison.Ordinal);
    }

    [Fact]
    public void ResolvedLoadsStillRequireTheDispatchFprGuard()
    {
        var function = new IrFunction("resolved_fprs", "entry",
        [
            new IrBasicBlock("entry",
            [
                new IrResolveGuestMemoryRange("range", IrValue.Register("r3"), 0, 32, true, false),
                new IrResolvedLoad("f14", "range", new IrAddress("r3", 0), 0, 8),
                new IrResolvedLoadPair("f15", "f16", "range", new IrAddress("r3", 8), new IrAddress("r3", 12), 8, 4),
                new IrResolvedPsqLoad("f17", "range", IrValue.Register("r3"), 16, 0, 0, 0),
                new IrReturn(null)
            ])
        ]);
        var result = new CxxLinearCodeGenerator().EmitWithFacts(
            CalleeAddress, new SsaTransformer().Convert(function),
            new FunctionAbiClassification(function.Name, ValueRepresentation.Void),
            new RepresentationEnvironment(new Dictionary<string, ValueRepresentation>()));
        Assert.Equal(0xFu << 14, result.Registration!.NonvolatileFprWriteMask);
    }

    [Fact]
    public void FullDoubleLoadDropsOnlyTheOverwrittenNativeInput()
    {
        var callee = new IrFunction("load_double", "entry",
        [
            new IrBasicBlock("entry",
            [
                new IrLoad("f5", new IrAddress("r3", 0), 8),
                new IrLoad("f6", new IrAddress("r3", 8), 4),
                new IrReturn(null)
            ])
        ]);
        var contract = CxxLinearCodeGenerator.WithLeafCallFacts(callee, GuestAbiContractAnalyzer.Analyze(callee));
        Assert.Equal(1u << 5, contract.DefiniteFullFprWriteMask);
        var definition = new CxxLinearCodeGenerator().Emit(
            CalleeAddress, new SsaTransformer().Convert(callee),
            new FunctionAbiClassification(callee.Name, ValueRepresentation.Void),
            new RepresentationEnvironment(new Dictionary<string, ValueRepresentation>()),
            emitStateFreeLeafVariant: true,
            stateFreeAbiContracts: new Dictionary<uint, GuestAbiContract> { [CalleeAddress] = contract },
            stateFreeCallSymbols: new Dictionary<uint, string> { [CalleeAddress] = "callee_native" });
        Assert.DoesNotContain("native_f5", definition, StringComparison.Ordinal);
        Assert.Contains("native_f6", definition, StringComparison.Ordinal);
        Assert.Contains("callee_native(r3, f6)", Emit(Caller(), contract), StringComparison.Ordinal);
    }

    [Fact]
    public void OversizedLeafCanExposeOnlyACompactSiteWithProvenOutputs()
    {
        var callee = new IrFunction("wide", "entry",
        [
            new IrBasicBlock("entry",
            [
                new IrAssign("r3", IrValue.Register("r8")),
                new IrAssign("r4", IrValue.Imm(4)),
                new IrAssign("r5", IrValue.Imm(5)),
                new IrAssign("r6", IrValue.Imm(6)),
                new IrAssign("r7", IrValue.Imm(7)),
                new IrReturn(null)
            ])
        ]);
        var contract = CxxLinearCodeGenerator.WithLeafCallFacts(callee, GuestAbiContractAnalyzer.Analyze(callee));
        Assert.False(CxxLinearCodeGenerator.StateFreeFitsRegisterBudget(contract));
        Assert.True(CxxLinearCodeGenerator.CanSpecializeLeafAtCallSites(callee, contract));
        Assert.False(CxxLinearCodeGenerator.CanSpecializeLeafAtCallSites(
            callee, contract with { HasNativeGprSignature = true }));
        var variant = new GuestStateFreeCallVariant(
            CalleeAddress, "only_compact", contract with { GprPossibleWriteMask = 1u << 3 });
        var types = new RepresentationEnvironment(new Dictionary<string, ValueRepresentation>());
        var definition = new CxxLinearCodeGenerator().Emit(
            CalleeAddress, new SsaTransformer().Convert(callee),
            new FunctionAbiClassification(callee.Name, ValueRepresentation.Void), types,
            emitStateFreeLeafVariant: true, stateFreeEntryVariants: [variant]);
        Assert.Contains("only_compact(uint32_t native_r8)", definition, StringComparison.Ordinal);
        Assert.Contains("return static_cast<uint64_t>(cached_r3);", definition, StringComparison.Ordinal);

        string EmitSite(bool readsR7 = false, bool modded = false, bool includePrimary = false)
        {
            var caller = new IrFunction("compact_caller", "entry",
            [
                new IrBasicBlock("entry",
                [
                    new IrCall(string.Empty, "0x80002000", []),
                    new IrAssign("r4", IrValue.Imm(1)),
                    new IrAssign("r5", IrValue.Imm(1)),
                    new IrAssign("r6", IrValue.Imm(1)),
                    new IrAssign("r7", readsR7 ? IrValue.Register("r7") : IrValue.Imm(1)),
                    new IrReturn(null)
                ])
            ]);
            return new CxxLinearCodeGenerator().Emit(
                CallerAddress, new SsaTransformer().Convert(caller),
                new FunctionAbiClassification(caller.Name, ValueRepresentation.Void), types,
                guestAbiContracts: new Dictionary<uint, GuestAbiContract> { [CalleeAddress] = contract },
                stateFreeAbiContracts: includePrimary ? new Dictionary<uint, GuestAbiContract> { [CalleeAddress] = contract } : null,
                stateFreeCallSymbols: includePrimary ? new Dictionary<uint, string> { [CalleeAddress] = "wide_primary" } : null,
                stateFreeCallSiteVariants: new Dictionary<GuestStateFreeCallSiteKey, GuestStateFreeCallVariant>
                {
                    [new("entry", CalleeAddress, 0)] = variant
                },
                modOverridableCallTargets: modded ? new HashSet<uint> { CalleeAddress } : null);
        }

        var code = EmitSite();
        Assert.Contains("MkwStateFreeAbiEnabled(0x80002000u)", code, StringComparison.Ordinal);
        Assert.Contains("IsBaseTranslatedCpuTargetActive<0x80002000u>()", code, StringComparison.Ordinal);
        Assert.Contains("only_compact(r8)", code, StringComparison.Ordinal);
        var withPrimary = EmitSite(includePrimary: true);
        Assert.Contains("only_compact(r8)", withPrimary, StringComparison.Ordinal);
        Assert.Contains("IsBaseTranslatedCpuTargetActive<0x80002000u>()", withPrimary, StringComparison.Ordinal);
        Assert.Contains("InvokeDirectCpu<0x80002000u>(ctx);", code, StringComparison.Ordinal);
        Assert.DoesNotContain("only_compact(r8)", EmitSite(readsR7: true), StringComparison.Ordinal);
        Assert.DoesNotContain("only_compact(r8)", EmitSite(modded: true), StringComparison.Ordinal);
    }

    [Fact]
    public void FastArmPassesResidentLocalsAndWritesResultsBackIntoThem()
    {
        var code = Emit(Caller(), Contract(gprRead: 1u << 3, gprWrite: 1u << 3));

        var fastArm = code.IndexOf("callee_native(r3)", StringComparison.Ordinal);
        Assert.True(fastArm > 0, $"expected the fast arm to pass the resident local:\n{code}");
        Assert.DoesNotContain("callee_native(ctx->gpr[3])", code, StringComparison.Ordinal);

        // One output packs into a bare uint64_t, unpacked straight into the local.
        var resultStore = code.IndexOf("    r3 = static_cast<uint32_t>(state_free_result_80002000_", StringComparison.Ordinal);
        Assert.True(resultStore > fastArm, $"expected the result to land in the local:\n{code}");
    }

    [Fact]
    public void SlowArmKeepsItsOwnCompleteFlushAndReload()
    {
        var code = Emit(Caller(), Contract(gprRead: 1u << 3, gprWrite: 1u << 3));
        var elseArm = code.IndexOf("} else {", StringComparison.Ordinal);
        var call = code.IndexOf("InvokeDirectCpu<0x80002000u>(ctx);", StringComparison.Ordinal);
        var flush = code.IndexOf("        ctx->gpr[3] = r3;", StringComparison.Ordinal);
        var reload = code.IndexOf("        r3 = ctx->gpr[3];", StringComparison.Ordinal);

        Assert.True(elseArm > 0 && flush > elseArm && call > flush && reload > call,
            $"the InvokeDirectCpu arm must publish and re-read the locals itself:\n{code}");
    }

    /// <summary>
    /// The flush that used to bracket the whole call site is gone; only the two
    /// registers an HLE interrupt handler reads out of the architectural copy
    /// survive, and only when this frame actually wrote them.
    /// </summary>
    [Fact]
    public void FastArmEmitsNoBoundaryFlushOrReload()
    {
        var code = Emit(Caller(), Contract(gprRead: 1u << 3, gprWrite: 1u << 3));
        var fastArm = code.IndexOf("if (MkwStateFreeAbiEnabled(", StringComparison.Ordinal);
        Assert.True(fastArm > 0);

        // Nothing between the last body statement and the guard.
        var beforeGuard = code[..fastArm];
        Assert.DoesNotContain("ctx->gpr[3] = r3;", beforeGuard, StringComparison.Ordinal);
        Assert.DoesNotContain("ctx->gpr[4] = r4;", beforeGuard, StringComparison.Ordinal);
        // r4 is only read by this frame and is not part of the callee interface,
        // so it is neither passed nor reloaded on the fast arm.
        Assert.DoesNotContain("callee_native(r3, r4)", code, StringComparison.Ordinal);
    }

    [Fact]
    public void CrAndXerInterfaceRegistersUseTheResidentLocals()
    {
        var contract = Contract(gprRead: 1u << 3, crRead: 0x80, crWrite: 0x80, readsXer: true);
        var function = new IrFunction("state_free_cr_caller", "entry", new[]
        {
            new IrBasicBlock("entry", new IrInstruction[]
            {
                new IrSetCrField(0, IrValue.Register("r3"), IrValue.Imm(0), true),
                new IrCall(string.Empty, "0x80002000", Array.Empty<IrValue>()),
                new IrReturn(null)
            })
        });

        var code = Emit(function, contract);

        Assert.Contains("callee_native(r3, cr, xer)", code, StringComparison.Ordinal);
        Assert.Contains("    cr = static_cast<uint32_t>(state_free_result_80002000_", code, StringComparison.Ordinal);
        // XER is published for the interrupt-handler invariant, never reloaded.
        Assert.DoesNotContain("    xer = ctx->xer;\n    r3", code, StringComparison.Ordinal);
    }

}
