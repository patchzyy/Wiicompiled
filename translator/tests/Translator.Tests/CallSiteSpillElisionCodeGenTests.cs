using System;
using System.Collections.Generic;
using Translator.Core.Analysis;
using Translator.Core.Analysis.Representation;
using Translator.Core.Analysis.Ssa;
using Translator.Core.CodeGen;
using Translator.Core.Ir;
using Translator.Core.Representation;
using Xunit;

namespace Translator.Tests;

/// <summary>
/// A direct call boundary syncs only what the caller can still observe after the call. A register
/// the caller overwrites before any read or exit is neither flushed (unless the callee reads it) nor
/// reloaded, and a GPR the callee overwrites on every path is reloaded without a flush.
/// </summary>
public sealed class CallSiteSpillElisionCodeGenTests
{
    private const uint Callee = 0x80002000u;
    private const string CallText = "InvokeDirectCpu<0x80002000u>(ctx);";

    private static string Emit(
        IrFunction function,
        IReadOnlyDictionary<uint, GuestAbiContract> contracts,
        IReadOnlySet<uint>? modOverridableCallTargets = null) =>
        FunctionBody(
            new CxxLinearCodeGenerator().Emit(
                0x80001000u,
                new SsaTransformer().Convert(function),
                new FunctionAbiClassification(function.Name, ValueRepresentation.Void),
                new RepresentationEnvironment(new Dictionary<string, ValueRepresentation>()),
                guestAbiContracts: contracts,
                modOverridableCallTargets: modOverridableCallTargets),
            function.Name);

    private static GuestAbiContract Contract(
        uint gprRead = 0,
        uint gprWrite = 0,
        uint gprDefinite = 0,
        uint fprRead = 0,
        uint fprWrite = 0) =>
        new(
            GprReadBeforeWriteMask: gprRead,
            GprPossibleWriteMask: gprWrite,
            GprReturnMask: 0,
            FprReadBeforeWriteMask: fprRead,
            FprPossibleWriteMask: fprWrite,
            FprReturnMask: 0,
            CrReadBeforeWriteMask: 0,
            CrPossibleWriteMask: 0,
            ReadsXerBeforeWrite: false,
            MayWriteXer: false,
            ReadsCtrBeforeWrite: false,
            MayWriteCtr: false,
            ReadsLrBeforeWrite: false,
            MayWriteLr: false,
            BoundaryFlags: GuestCallBoundaryFlags.None,
            DirectCallTargets: Array.Empty<uint>())
        {
            GprDefiniteWriteMask = gprDefinite
        };

    private static IrFunction Function(string name, params IrInstruction[] instructions) =>
        new(name, "entry", new[] { new IrBasicBlock("entry", instructions) });

    private static IrInstruction Inc(string register) =>
        new IrBinary(register, IrValue.Register(register), IrValue.Imm(1), "add");

    private static IrCall Call(string target = "0x80002000") =>
        new(string.Empty, target, Array.Empty<IrValue>());

    private static string FunctionBody(string code, string name)
    {
        code = code.ReplaceLineEndings("\n");
        var declaration =
            $"extern \"C\" void MKW_TRANSLATED_BODY_CALL MKW_TRANSLATED_BODY({name})(CpuContext* MKW_RESTRICT ctx)";
        var start = code.IndexOf(declaration, StringComparison.Ordinal);
        Assert.True(start >= 0, $"missing definition of {name}");
        var open = code.IndexOf('{', start);
        var depth = 0;
        for (var index = open; index < code.Length; ++index)
        {
            if (code[index] == '{') ++depth;
            else if (code[index] == '}' && --depth == 0) return code[open..(index + 1)];
        }

        throw new InvalidOperationException("unterminated body");
    }

    private static (string Before, string After) SplitAtCall(string body, string call = CallText)
    {
        var index = body.IndexOf(call, StringComparison.Ordinal);
        Assert.True(index > 0, $"missing {call}");
        return (body[..index], body[index..]);
    }

    [Fact]
    public void TypedNativeArgumentsStayResidentOnlyForTheRuntimePureWinner()
    {
        var caller = Function("native_caller", Inc("r3"), Inc("r4"), Call(), Inc("r3"), new IrReturn(null));
        var contract = Contract(gprRead: (1u << 3) | (1u << 4), gprWrite: 1u << 3) with
        {
            HasNativeGprSignature = true,
            IsCallbackFreeLeaf = true
        };
        var contracts = new Dictionary<uint, GuestAbiContract> { [Callee] = contract };
        var body = Emit(caller, contracts);
        var (fast, fallback) = SplitAtCall(body, "if (!TryInvokeResidentNativeCpu<0x80002000u>(&r3, r3, r4))");
        Assert.DoesNotContain("ctx->gpr[3] = r3;", fast, StringComparison.Ordinal);
        var (before, after) = SplitAtCall(fallback);
        Assert.Contains("ctx->gpr[3] = r3;", before, StringComparison.Ordinal);
        Assert.Contains("ctx->gpr[4] = r4;", before, StringComparison.Ordinal);
        Assert.Contains("r3 = ctx->gpr[3];", after, StringComparison.Ordinal);
        Assert.Contains("ctx->gpr[3] = r3;", after, StringComparison.Ordinal);
        Assert.DoesNotContain("TryInvokeResidentNativeCpu", Emit(caller, contracts, new HashSet<uint> { Callee }),
            StringComparison.Ordinal);

        contracts[Callee] = contract with { IsCallbackFreeLeaf = false };
        var rejected = Emit(caller, contracts);
        Assert.DoesNotContain("TryInvokeResidentNativeCpu", rejected, StringComparison.Ordinal);
        Assert.Contains(CallText, rejected, StringComparison.Ordinal);

        contracts[Callee] = contract with { GprPossibleWriteMask = 0 };
        Assert.Contains("TryInvokeResidentNativeCpu<0x80002000u>(nullptr, r3, r4)", Emit(caller, contracts),
            StringComparison.Ordinal);
    }

    [Fact]
    public void RegisterOverwrittenAfterTheCallIsNeitherFlushedNorReloaded()
    {
        // The callee may clobber r5, but this caller assigns r5 again before reading it or
        // returning, so the callee's value is never observed and the old local value is never
        // published.
        var function = Function("dead_after_call",
            Inc("r5"),
            Call(),
            new IrAssign("r5", IrValue.Imm(7)),
            new IrReturn(null));

        var body = Emit(function, new Dictionary<uint, GuestAbiContract> { [Callee] = Contract(gprWrite: 1u << 5) });
        var (before, after) = SplitAtCall(body);

        Assert.DoesNotContain("ctx->gpr[5] = r5;", before, StringComparison.Ordinal);
        Assert.DoesNotContain("r5 = ctx->gpr[5];", after, StringComparison.Ordinal);
        // The exit still publishes the caller's final r5 for whoever called this body.
        Assert.Contains("ctx->gpr[5] = r5;", after, StringComparison.Ordinal);
    }

    [Fact]
    public void RegisterTheCalleeReadsIsFlushedEvenWhenDeadAfterTheCall()
    {
        var function = Function("read_by_callee",
            Inc("r5"),
            Call(),
            new IrAssign("r5", IrValue.Imm(7)),
            new IrReturn(null));

        var body = Emit(function, new Dictionary<uint, GuestAbiContract>
        {
            [Callee] = Contract(gprRead: 1u << 5, gprWrite: 1u << 5)
        });
        var (before, after) = SplitAtCall(body);

        Assert.Contains("ctx->gpr[5] = r5;", before, StringComparison.Ordinal);
        Assert.DoesNotContain("r5 = ctx->gpr[5];", after, StringComparison.Ordinal);
    }

    [Fact]
    public void ClobberedRegisterTheCallerReadsKeepsItsFlushAndReload()
    {
        // The callee only may write r5, and the caller reads r5 afterwards: on the path where the
        // callee leaves r5 alone the reload must see the caller's own value.
        var function = Function("read_after_call",
            Inc("r5"),
            Call(),
            new IrBinary("r3", IrValue.Register("r3"), IrValue.Register("r5"), "add"),
            new IrReturn(null));

        var body = Emit(function, new Dictionary<uint, GuestAbiContract> { [Callee] = Contract(gprWrite: 1u << 5) });
        var (before, after) = SplitAtCall(body);

        Assert.Contains("ctx->gpr[5] = r5;", before, StringComparison.Ordinal);
        Assert.Contains("r5 = ctx->gpr[5];", after, StringComparison.Ordinal);
    }

    [Fact]
    public void RegisterReachingTheExitStaysLiveForUnknownCallers()
    {
        // No later instruction reads r5, but the exit publishes the whole context to any caller,
        // indirect dispatch included, so the callee's possible write has to reach CpuContext.
        var function = Function("live_at_exit",
            Inc("r5"),
            Call(),
            new IrReturn(null));

        var body = Emit(function, new Dictionary<uint, GuestAbiContract> { [Callee] = Contract(gprWrite: 1u << 5) });
        var (before, after) = SplitAtCall(body);

        Assert.Contains("ctx->gpr[5] = r5;", before, StringComparison.Ordinal);
        Assert.Contains("r5 = ctx->gpr[5];", after, StringComparison.Ordinal);
    }

    [Fact]
    public void DefinitelyWrittenGprIsReloadedWithoutAFlush()
    {
        var function = Function("definite_write",
            Inc("r5"),
            Call(),
            new IrBinary("r3", IrValue.Register("r3"), IrValue.Register("r5"), "add"),
            new IrReturn(null));

        var body = Emit(function, new Dictionary<uint, GuestAbiContract>
        {
            [Callee] = Contract(gprWrite: 1u << 5, gprDefinite: 1u << 5)
        });
        var (before, after) = SplitAtCall(body);

        Assert.DoesNotContain("ctx->gpr[5] = r5;", before, StringComparison.Ordinal);
        Assert.Contains("r5 = ctx->gpr[5];", after, StringComparison.Ordinal);
    }

    [Fact]
    public void WholePairedOverwriteSkipsFlushAndKeepsTheLiveReload()
    {
        var callee = Function("paired",
            new IrCall("f5", "PPC_PsMul", [IrValue.Register("f1"), IrValue.Register("f2")]),
            new IrReturn(null));
        var contract = CxxLinearCodeGenerator.WithLeafCallFacts(callee, GuestAbiContractAnalyzer.Analyze(callee));
        var function = Function("caller",
            new IrAssign("f5", IrValue.Register("f6")),
            Call(),
            new IrAssign("f3", IrValue.Register("f5")),
            new IrReturn(null));

        var (before, after) = SplitAtCall(Emit(function, new Dictionary<uint, GuestAbiContract> { [Callee] = contract }));
        Assert.DoesNotContain("ctx->fpr[5] = f5;", before, StringComparison.Ordinal);
        Assert.Contains("f5 = ctx->fpr[5];", after, StringComparison.Ordinal);
    }

    [Fact]
    public void DeadNativeSingleCanSkipWideningOnlyAtAnUnobservableLeafBoundary()
    {
        var caller = Function("native_single",
            new IrLoad("f5", new IrAddress("r3", 0), 4),
            new IrStore(new IrAddress("r4", 0), IrValue.Register("f5"), 4),
            Call(), new IrLoad("f5", new IrAddress("r3", 8), 8), new IrReturn(null));
        var leaf = Contract() with { IsCallbackFreeLeaf = true };
        var contracts = new Dictionary<uint, GuestAbiContract> { [Callee] = leaf };
        const string widen = "PpcWidenSingleInline(PpcLoadedSingle{fpr_single_5})";
        var before = SplitAtCall(Emit(caller, contracts)).Before;
        Assert.Contains("FlatWriteFloat32Native(r4, fpr_single_5)", before, StringComparison.Ordinal);
        Assert.DoesNotContain(widen, before, StringComparison.Ordinal);
        Assert.Contains(widen, SplitAtCall(Emit(caller, contracts, new HashSet<uint> { Callee })).Before, StringComparison.Ordinal);
        contracts[Callee] = leaf with { FprReadBeforeWriteMask = 1u << 5 };
        Assert.Contains(widen, SplitAtCall(Emit(caller, contracts)).Before, StringComparison.Ordinal);
        contracts[Callee] = Contract();
        Assert.Contains(widen, SplitAtCall(Emit(caller, contracts)).Before, StringComparison.Ordinal);
    }

    [Fact]
    public void OnlyAFullOverwriteDiscardsALiveNativeSingleAtACall()
    {
        var callee = Function("paired",
            new IrCall("f5", "PPC_PsMul", [IrValue.Register("f1"), IrValue.Register("f2")]), new IrReturn(null));
        var contract = CxxLinearCodeGenerator.WithLeafCallFacts(callee, GuestAbiContractAnalyzer.Analyze(callee));
        var caller = Function("caller",
            new IrLoad("f5", new IrAddress("r3", 0), 4), new IrLoad("f6", new IrAddress("r3", 4), 4),
            new IrCall("f7", "PPC_Fadds", [IrValue.Register("f5"), IrValue.Register("f6")]),
            Call(), new IrReturn(null));
        var contracts = new Dictionary<uint, GuestAbiContract> { [Callee] = contract };
        var (before, after) = SplitAtCall(Emit(caller, contracts));
        Assert.DoesNotContain("f5.d = PpcWidenSingleInline", before, StringComparison.Ordinal);
        Assert.Contains("f6.d = PpcWidenSingleInline", before, StringComparison.Ordinal);
        Assert.Contains("f5 = ctx->fpr[5];", after, StringComparison.Ordinal);
        contracts[Callee] = contract with { DefiniteFullFprWriteMask = 0 };
        Assert.Contains("f5.d = PpcWidenSingleInline", SplitAtCall(Emit(caller, contracts)).Before, StringComparison.Ordinal);
    }

    [Fact]
    public void ScalarOrConditionalWritesDoNotProveAPackedOverwrite()
    {
        var callee = new IrFunction("partial", "entry",
        [
            new IrBasicBlock("entry",
            [
                new IrBinary("f5", IrValue.Register("f1"), IrValue.Register("f2"), "add"),
                new IrBranch("beq", "packed", "exit")
            ]),
            new IrBasicBlock("packed",
            [
                new IrCall("f5", "PPC_PsMul", [IrValue.Register("f1"), IrValue.Register("f2")]),
                new IrCall("f6", "PPC_PsMul", [IrValue.Register("f1"), IrValue.Register("f2")])
            ]),
            new IrBasicBlock("exit", [new IrReturn(null)])
        ]);
        var contract = CxxLinearCodeGenerator.WithLeafCallFacts(callee, GuestAbiContractAnalyzer.Analyze(callee));
        Assert.Equal(1u << 5, contract.FprDefiniteWriteMask);
        Assert.Equal(0u, contract.DefiniteFullFprWriteMask);
    }

    [Fact]
    public void BalancedLeafFrameKeepsTheCallersStackPointerResident()
    {
        var callee = Function("framed", AdjustStack(-32), AdjustStack(32), new IrReturn(null));
        var contract = CxxLinearCodeGenerator.WithLeafCallFacts(callee, GuestAbiContractAnalyzer.Analyze(callee));
        var caller = Function("caller", AdjustStack(-64), Call(), AdjustStack(64), new IrReturn(null));
        var contracts = new Dictionary<uint, GuestAbiContract> { [Callee] = contract };
        var (before, after) = SplitAtCall(Emit(caller, contracts));
        Assert.Contains("ctx->gpr[1] = r1;", before, StringComparison.Ordinal);
        Assert.DoesNotContain("r1 = ctx->gpr[1];", after, StringComparison.Ordinal);
        Assert.Contains("ctx->gpr[1] = r1;", after, StringComparison.Ordinal);

        var (_, modded) = SplitAtCall(Emit(caller, contracts, new HashSet<uint> { Callee }));
        Assert.Contains("r1 = ctx->gpr[1];", modded, StringComparison.Ordinal);
    }

    [Fact]
    public void ALeafThatMayWriteToTheGatherPipeKeepsCallbackClobbers()
    {
        var caller = Function("caller", Inc("r3"), Call(), new IrReturn(null));
        var read = Function("read", new IrLoad("r4", new IrAddress("r3", 0), 4), new IrReturn(null));
        var write = Function("write", new IrStore(new IrAddress("r3", 0), IrValue.Register("r4"), 4), new IrReturn(null));

        string After(IrFunction callee) =>
            SplitAtCall(Emit(caller, new Dictionary<uint, GuestAbiContract>
            {
                [Callee] = CxxLinearCodeGenerator.WithLeafCallFacts(callee, GuestAbiContractAnalyzer.Analyze(callee))
            })).After;
        Assert.DoesNotContain("ctx->gpr[3] = r3;", After(read), StringComparison.Ordinal);
        Assert.Contains("ctx->gpr[3] = r3;", After(write), StringComparison.Ordinal);
        var indexed = Function("indexed",
            new IrBinary("r1_addr_0", IrValue.Register("r1"), IrValue.Register("r5"), "add"),
            new IrStore(new IrAddress("r1_addr_0", 0), IrValue.Register("r4"), 4), new IrReturn(null));
        Assert.False(CxxLinearCodeGenerator.WithLeafCallFacts(indexed, GuestAbiContractAnalyzer.Analyze(indexed)).IsCallbackFreeLeaf);
    }

    [Fact]
    public void DefinitelyWrittenFprKeepsItsFlushBecauseScalarWritesKeepPs1()
    {
        var function = Function("definite_fpr",
            new IrBinary("f5", IrValue.Register("f5"), IrValue.Register("f6"), "add"),
            Call(),
            new IrBinary("f3", IrValue.Register("f3"), IrValue.Register("f5"), "add"),
            new IrReturn(null));

        var body = Emit(function, new Dictionary<uint, GuestAbiContract>
        {
            [Callee] = Contract(fprWrite: 1u << 5) with { FprDefiniteWriteMask = 1u << 5 }
        });
        var (before, after) = SplitAtCall(body);

        Assert.Contains("ctx->fpr[5] = f5;", before, StringComparison.Ordinal);
        Assert.Contains("f5 = ctx->fpr[5];", after, StringComparison.Ordinal);
    }

    [Fact]
    public void ModOverridableCalleeKeepsTheFullBoundary()
    {
        // A mod overlay can replace the callee with code this contract does not describe.
        var function = Function("mod_overridable",
            Inc("r5"),
            Call(),
            new IrAssign("r5", IrValue.Imm(7)),
            new IrReturn(null));

        var body = Emit(
            function,
            new Dictionary<uint, GuestAbiContract> { [Callee] = Contract(gprWrite: 1u << 5) },
            new HashSet<uint> { Callee });
        var (before, after) = SplitAtCall(body);

        Assert.Contains("ctx->gpr[5] = r5;", before, StringComparison.Ordinal);
        Assert.Contains("r5 = ctx->gpr[5];", after, StringComparison.Ordinal);
    }

    [Fact]
    public void CallerOfAPatchedFunctionKeepsTheFullBoundary()
    {
        // The callee calls a patched function. Its contract only covers the base body of that
        // function, while a mod may replace it with one reading r5, so r5 must reach CpuContext.
        const uint patched = 0x80003000u;
        var guestFunctions = new Dictionary<uint, IrFunction>
        {
            [Callee] = Function("unpatched_middle", Call("0x80003000"), new IrReturn(null)),
            [patched] = Function("patched_leaf", new IrAssign("r3", IrValue.Imm(0)), new IrReturn(null))
        };
        var contracts = GuestAbiInterproceduralAnalyzer.Analyze(guestFunctions).Contracts;
        var function = Function("calls_unpatched_middle",
            Inc("r5"),
            Call(),
            new IrAssign("r5", IrValue.Imm(7)),
            new IrReturn(null));

        var body = Emit(
            function,
            contracts,
            GuestAbiInterproceduralAnalyzer.WithTransitiveCallers(contracts, new HashSet<uint> { patched }));
        var (before, _) = SplitAtCall(body);

        Assert.Contains("ctx->gpr[5] = r5;", before, StringComparison.Ordinal);
    }

    [Theory]
    [InlineData("0x80003000")]
    [InlineData("mod_overridable_later")]
    public void LaterCallWithoutAPreciseContractKeepsEarlierValuesLive(string laterKind)
    {
        // The second call either has no contract or targets a mod-overridable function, so it may
        // read r5 from CpuContext: the first call must reload r5 after the callee's possible write.
        const uint later = 0x80003000u;
        var function = Function("opaque_later",
            Inc("r5"),
            Call(),
            Call("0x80003000"),
            new IrAssign("r5", IrValue.Imm(7)),
            new IrReturn(null));
        var contracts = new Dictionary<uint, GuestAbiContract> { [Callee] = Contract(gprWrite: 1u << 5) };
        HashSet<uint>? overridable = null;
        if (laterKind != "0x80003000")
        {
            contracts[later] = Contract();
            overridable = new HashSet<uint> { later };
        }

        var body = Emit(function, contracts, overridable);
        var (before, afterFirst) = SplitAtCall(body);
        var (betweenCalls, _) = SplitAtCall(afterFirst, "InvokeDirectCpu<0x80003000u>(ctx);");

        Assert.Contains("ctx->gpr[5] = r5;", before, StringComparison.Ordinal);
        Assert.Contains("r5 = ctx->gpr[5];", betweenCalls, StringComparison.Ordinal);
    }

    [Fact]
    public void IndirectCallAfterTheDirectCallKeepsEveryValueLive()
    {
        var function = Function("indirect_later",
            Inc("r5"),
            Call(),
            new IrIndirectCall("lr", IrValue.Register("ctr"), Array.Empty<IrValue>()),
            new IrAssign("r5", IrValue.Imm(7)),
            new IrReturn(null));

        var body = Emit(function, new Dictionary<uint, GuestAbiContract> { [Callee] = Contract(gprWrite: 1u << 5) });
        var (before, after) = SplitAtCall(body);

        Assert.Contains("ctx->gpr[5] = r5;", before, StringComparison.Ordinal);
        Assert.Contains("r5 = ctx->gpr[5];", after[..after.IndexOf("InvokeIndirectCpu", StringComparison.Ordinal)],
            StringComparison.Ordinal);
    }

    [Fact]
    public void PublicBodyExitPublishesEveryWrittenRegister()
    {
        // Every translated body is reachable through the indirect dispatch table and from mod and
        // host code, so its exit writes back all dirty registers even if every known caller ignores
        // them, here a volatile GPR and FPR no PPC caller would read.
        var function = Function("public_exit",
            Inc("r5"),
            new IrBinary("f3", IrValue.Register("f3"), IrValue.Register("f4"), "add"),
            new IrReturn(null));

        var body = Emit(function, new Dictionary<uint, GuestAbiContract> { [Callee] = Contract() });

        Assert.Contains("ctx->gpr[5] = r5;", body, StringComparison.Ordinal);
        Assert.Contains("ctx->fpr[3] = f3;", body, StringComparison.Ordinal);
    }

    [Fact]
    public void RegisterDeadOnOnlyOneSuccessorStaysLive()
    {
        var function = new IrFunction("branch_join", "entry", new[]
        {
            new IrBasicBlock("entry", new IrInstruction[]
            {
                Inc("r5"),
                Call(),
                new IrBranch("beq", "overwrite", "use")
            }),
            new IrBasicBlock("overwrite", new IrInstruction[]
            {
                new IrAssign("r5", IrValue.Imm(7)),
                new IrReturn(null)
            }),
            new IrBasicBlock("use", new IrInstruction[]
            {
                new IrBinary("r3", IrValue.Register("r3"), IrValue.Register("r5"), "add"),
                new IrReturn(null)
            })
        });

        var body = Emit(function, new Dictionary<uint, GuestAbiContract> { [Callee] = Contract(gprWrite: 1u << 5) });
        var (before, after) = SplitAtCall(body);

        Assert.Contains("ctx->gpr[5] = r5;", before, StringComparison.Ordinal);
        Assert.Contains("r5 = ctx->gpr[5];", after, StringComparison.Ordinal);
    }

    private static IrInstruction AdjustStack(long delta) =>
        new IrBinary("r1", IrValue.Register("r1"), IrValue.Imm(delta), "add");

    [Fact]
    public void LeafThatRestoresItsStackPointerSkipsTheNoOpWriteBack()
    {
        // No boundary syncs r1, so CpuContext still holds the entry value the epilogue restored.
        var function = Function("restored_frame",
            AdjustStack(-32),
            new IrStore(new IrAddress("r1", 8), IrValue.Register("r5"), 4),
            Inc("r5"),
            AdjustStack(32),
            new IrReturn(null));

        var body = Emit(function, new Dictionary<uint, GuestAbiContract>());

        Assert.Contains("r1 = (r1 + -32);", body, StringComparison.Ordinal);
        Assert.DoesNotContain("ctx->gpr[1] = r1;", body, StringComparison.Ordinal);
        Assert.Contains("ctx->gpr[5] = r5;", body, StringComparison.Ordinal);
    }

    [Fact]
    public void StackPointerWriteBackStaysWhenTheExitValueIsNotProvenEqual()
    {
        var unbalanced = Function("unbalanced_frame",
            AdjustStack(-32),
            AdjustStack(16),
            new IrReturn(null));
        var loaded = Function("loaded_frame",
            AdjustStack(-32),
            new IrLoad("r1", new IrAddress("r1", 0), 4),
            new IrReturn(null));
        var oneBranch = new IrFunction("branch_frame", "entry", new[]
        {
            new IrBasicBlock("entry", new IrInstruction[] { AdjustStack(-32), new IrBranch("beq", "pop", "keep") }),
            new IrBasicBlock("pop", new IrInstruction[] { AdjustStack(32), new IrReturn(null) }),
            new IrBasicBlock("keep", new IrInstruction[] { new IrReturn(null) })
        });

        foreach (var function in new[] { unbalanced, loaded, oneBranch })
            Assert.Contains("ctx->gpr[1] = r1;", Emit(function, new Dictionary<uint, GuestAbiContract>()),
                StringComparison.Ordinal);
    }

    [Fact]
    public void StackPointerWriteBackStaysAtAnImplicitExit()
    {
        // Decoding stopped after the frame push, so the block has no return and no successor. The
        // emitter still flushes and returns there, with r1 below its entry value.
        var function = Function("implicit_exit_frame", AdjustStack(-32));

        Assert.Contains("ctx->gpr[1] = r1;", Emit(function, new Dictionary<uint, GuestAbiContract>()),
            StringComparison.Ordinal);
    }

    [Fact]
    public void StackPointerWriteBackStaysWhenACallSyncedItInBetween()
    {
        // The call flushes the lowered r1, so CpuContext no longer holds the entry value at the exit.
        var function = Function("call_frame",
            AdjustStack(-32),
            Call(),
            AdjustStack(32),
            new IrReturn(null));

        var body = Emit(function, new Dictionary<uint, GuestAbiContract> { [Callee] = Contract() });
        var (_, after) = SplitAtCall(body);

        Assert.Contains("ctx->gpr[1] = r1;", after, StringComparison.Ordinal);
    }

    [Fact]
    public void CalleeXerIsReloadedEvenWhenDeadBecauseTheNextCallPublishesXer()
    {
        // XER is dead after the first call (mtxer overwrites it), but every call flushes XER for
        // interrupt handlers. Without a reload the second call would publish the old local over
        // the first callee's XER.
        const uint second = 0x80003000u;
        var function = Function("xer_across_calls",
            new IrAssign("xer", IrValue.Register("r4")),
            Call(),
            Call("0x80003000"),
            new IrAssign("xer", IrValue.Register("r3")),
            new IrReturn(null));
        var contracts = new Dictionary<uint, GuestAbiContract>
        {
            [Callee] = Contract() with { MayWriteXer = true },
            [second] = Contract()
        };

        var body = Emit(function, contracts);
        var (_, after) = SplitAtCall(body);
        var secondCall = after.IndexOf("InvokeDirectCpu<0x80003000u>(ctx);", StringComparison.Ordinal);
        Assert.True(secondCall > 0);
        Assert.Contains("xer = ctx->xer;", after[..secondCall], StringComparison.Ordinal);
        Assert.DoesNotContain("ctx->xer = xer;", after[..secondCall], StringComparison.Ordinal);
    }

    [Fact]
    public void CalleeStackPointerIsReloadedEvenWhenDeadBecauseTheNextCallPublishesIt()
    {
        // Same as XER for r1, which every direct call flushes for HLE interrupt delivery.
        const uint second = 0x80003000u;
        var function = Function("r1_across_calls",
            new IrAssign("r1", IrValue.Register("r4")),
            Call(),
            Call("0x80003000"),
            new IrAssign("r1", IrValue.Register("r3")),
            new IrReturn(null));
        var contracts = new Dictionary<uint, GuestAbiContract>
        {
            [Callee] = Contract(gprWrite: 1u << 1),
            [second] = Contract()
        };

        var body = Emit(function, contracts);
        var (_, after) = SplitAtCall(body);
        var secondCall = after.IndexOf("InvokeDirectCpu<0x80003000u>(ctx);", StringComparison.Ordinal);
        Assert.True(secondCall > 0);
        Assert.Contains("r1 = ctx->gpr[1];", after[..secondCall], StringComparison.Ordinal);
        Assert.DoesNotContain("ctx->gpr[1] = r1;", after[..secondCall], StringComparison.Ordinal);
    }

    [Fact]
    public void ResultTestedByAFusedBranchIsReloaded()
    {
        // The compare of the callee's r3 is folded into the branch, which then reads r3 itself.
        // Both exits overwrite r3 and CR0, so the branch is the only reader of the reloaded value.
        static IrBasicBlock Exit(string label, long value) => new(label, new IrInstruction[]
        {
            new IrAssign("r3", IrValue.Imm(value)),
            new IrSetCrField(0, IrValue.Register("r3"), IrValue.Imm(0), false),
            new IrReturn(null)
        });
        var function = new IrFunction("fused_result_test", "entry", new[]
        {
            new IrBasicBlock("entry", new IrInstruction[]
            {
                Call(),
                new IrSetCrField(0, IrValue.Register("r3"), IrValue.Imm(0), false),
                new IrBranch("beq", "taken", "fallthrough", "cr0")
            }),
            Exit("taken", 1),
            Exit("fallthrough", 2)
        });

        var body = Emit(function, new Dictionary<uint, GuestAbiContract> { [Callee] = Contract(gprWrite: 1u << 3) });
        var (_, after) = SplitAtCall(body);

        const string fusedTest = "if ((static_cast<int32_t>(r3) == static_cast<int32_t>(0)))";
        Assert.Contains(fusedTest, after, StringComparison.Ordinal);
        var reload = after.IndexOf("r3 = ctx->gpr[3];", StringComparison.Ordinal);
        Assert.True(reload >= 0 && reload < after.IndexOf(fusedTest, StringComparison.Ordinal),
            "the callee's r3 must be reloaded before the fused branch tests it");
    }
}
