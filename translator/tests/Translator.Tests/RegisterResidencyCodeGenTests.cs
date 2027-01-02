using System;
using System.Collections.Generic;
using System.Linq;
using Translator.Core.Analysis;
using Translator.Core.Analysis.Representation;
using Translator.Core.Analysis.Ssa;
using Translator.Core.CodeGen;
using Translator.Core.Ir;
using Translator.Core.Representation;
using Xunit;

namespace Translator.Tests;

public class RegisterResidencyCodeGenTests
{
    private static string Emit(
        IrFunction function,
        IReadOnlyDictionary<uint, GuestAbiContract>? guestAbiContracts = null,
        IReadOnlySet<uint>? lrContinuationCallTargets = null) =>
        new CxxLinearCodeGenerator().Emit(
            0x80001000u,
            new SsaTransformer().Convert(function),
            new FunctionAbiClassification(function.Name, ValueRepresentation.Void),
            new RepresentationEnvironment(),
            guestAbiContracts: guestAbiContracts,
            lrContinuationCallTargets: lrContinuationCallTargets);

    /// <summary>
    /// A synthetic callee contract. Everything not named here is empty, which is
    /// what makes the narrowing observable.
    /// </summary>
    private static GuestAbiContract NarrowContract(
        uint gprRead = 0,
        uint gprWrite = 0,
        byte crRead = 0,
        byte crWrite = 0,
        bool readsCtr = false,
        bool writesCtr = false,
        GuestCallBoundaryFlags flags = GuestCallBoundaryFlags.None) =>
        new(
            GprReadBeforeWriteMask: gprRead,
            GprPossibleWriteMask: gprWrite,
            GprReturnMask: 0,
            FprReadBeforeWriteMask: 0,
            FprPossibleWriteMask: 0,
            FprReturnMask: 0,
            CrReadBeforeWriteMask: crRead,
            CrPossibleWriteMask: crWrite,
            ReadsXerBeforeWrite: false,
            MayWriteXer: false,
            ReadsCtrBeforeWrite: readsCtr,
            MayWriteCtr: writesCtr,
            ReadsLrBeforeWrite: false,
            MayWriteLr: false,
            BoundaryFlags: flags,
            DirectCallTargets: Array.Empty<uint>());

    private static IrFunction CallerAcross(string name, string target) =>
        new(name, "entry", new[]
        {
            new IrBasicBlock("entry", new IrInstruction[]
            {
                new IrBinary("r3", IrValue.Register("r3"), IrValue.Register("r4"), "add"),
                new IrBinary("r5", IrValue.Register("r5"), IrValue.Register("r6"), "add"),
                new IrCall(string.Empty, target, Array.Empty<IrValue>()),
                new IrBinary("r3", IrValue.Register("r3"), IrValue.Register("r5"), "add"),
                new IrReturn(null)
            })
        });

    private static string FunctionBody(string code, string name)
    {
        var declaration = CxxLinearCodeGenerator.FunctionDefinitionSignature(name);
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

    [Fact]
    public void GuestCallIsBracketedByFlushAndReload()
    {
        var function = new IrFunction("resident_call", "entry", new[]
        {
            new IrBasicBlock("entry", new IrInstruction[]
            {
                new IrBinary("r3", IrValue.Register("r3"), IrValue.Register("r4"), "add"),
                new IrCall(string.Empty, "0x80002000", Array.Empty<IrValue>()),
                new IrBinary("r3", IrValue.Register("r3"), IrValue.Register("r4"), "add"),
                new IrReturn(null)
            })
        });

        var body = FunctionBody(Emit(function), "resident_call");
        var flush = body.IndexOf("    ctx->gpr[3] = r3;", StringComparison.Ordinal);
        var call = body.IndexOf("InvokeDirectCpu<0x80002000u>(ctx);", StringComparison.Ordinal);
        var reload = body.IndexOf("    r3 = ctx->gpr[3];", StringComparison.Ordinal);

        Assert.True(flush > 0 && call > flush && reload > call,
            "the call must be preceded by a flush and followed by a reload");
        // A register that is only read still has to be reloaded: the callee may
        // clobber it. It must not be flushed, because it was never modified.
        Assert.Contains("    r4 = ctx->gpr[4];", body, StringComparison.Ordinal);
        Assert.DoesNotContain("ctx->gpr[4] = r4;", body, StringComparison.Ordinal);
    }

    [Theory]
    [InlineData("bdnz", "(ctr != 0)")]
    [InlineData("bdz", "(ctr == 0)")]
    public void CountBranchesTestTheResidentCounter(string branch, string condition)
    {
        var body = FunctionBody(Emit(new IrFunction("count_branch", "entry",
        [
            new IrBasicBlock("entry",
            [
                new IrBinary("ctr", IrValue.Register("ctr"), IrValue.Imm(-1), "add"),
                new IrBranch(branch, "entry", "exit", "ctr")
            ]),
            new IrBasicBlock("exit", [new IrReturn(null)])
        ])), "count_branch");

        Assert.Contains(condition, body, StringComparison.Ordinal);
    }

    [Fact]
    public void IndirectCallsAndTailJumpInOneBlockUseSeparateSites()
    {
        var function = new IrFunction("separate_sites", "entry",
        [
            new IrBasicBlock("entry",
            [
                new IrIndirectCall(string.Empty, IrValue.Register("r12"), []),
                new IrIndirectCall(string.Empty, IrValue.Register("r12"), []),
                new IrIndirectJump(IrValue.Register("r12"))
            ])
        ]);

        var body = FunctionBody(Emit(function), "separate_sites");
        var sites = body.Split("static IndirectDispatchSite indirect_site;", StringSplitOptions.None);
        Assert.Equal(4, sites.Length);
        Assert.Contains("InvokeIndirectCpu(r12 & ~3u, ctx, &indirect_site);", sites[1], StringComparison.Ordinal);
        Assert.Contains("InvokeIndirectCpu(r12 & ~3u, ctx, &indirect_site);", sites[2], StringComparison.Ordinal);
        Assert.Contains("InvokeIndirectJump(r12 & ~3u, ctx, &indirect_site);", sites[3], StringComparison.Ordinal);
    }

    [Fact]
    public void IndirectJumpFlushesWithoutWritingLocalsBack()
    {
        var function = new IrFunction("resident_tail", "entry", new[]
        {
            new IrBasicBlock("entry", new IrInstruction[]
            {
                new IrBinary("r3", IrValue.Register("r3"), IrValue.Register("r4"), "add"),
                new IrIndirectJump(IrValue.Register("r3"))
            })
        });

        var body = FunctionBody(Emit(function), "resident_tail");
        var flush = body.IndexOf("ctx->gpr[3] = r3;", StringComparison.Ordinal);
        var jump = body.IndexOf("InvokeIndirectJump(r3 & ~3u, ctx, &indirect_site);", StringComparison.Ordinal);

        Assert.True(flush > 0 && jump > flush);
        // Exactly one publication: nothing may be written back after the tail
        // dispatch, because the callee owns the architectural state from there.
        Assert.Equal(
            1,
            body.Split("ctx->gpr[3] = r3;", StringSplitOptions.None).Length - 1);
    }

    [Fact]
    public void RawBranchConditionTextIsRoutedThroughTheResidentCondition()
    {
        // PpcLifter emits the general bc/bcctr condition as raw C++ text. It is
        // the only register access that bypasses the expression layer, so a
        // resident body must rewrite it or silently read a stale CR/CTR.
        var function = new IrFunction("resident_raw_condition", "entry", new[]
        {
            new IrBasicBlock("entry", new IrInstruction[]
            {
                new IrBranch(
                    "raw",
                    "entry",
                    "exit",
                    "(((((ctx->ctr != 0)) ^ false)) && ((GetCRBit(ctx, 0, 2) == true)))")
            }),
            new IrBasicBlock("exit", new IrInstruction[] { new IrReturn(null) })
        });

        var code = Emit(function);

        Assert.Contains("(((ctr != 0)) ^ false)", code, StringComparison.Ordinal);
        Assert.Contains("GetCRBitResident(cr, 0, 2)", code, StringComparison.Ordinal);
        Assert.DoesNotContain("ctx->ctr !=", code, StringComparison.Ordinal);
        Assert.DoesNotContain("GetCRBit(ctx,", code, StringComparison.Ordinal);
    }

    [Fact]
    public void BoundaryNarrowingSyncsOnlyTheContractIntersectionAtADirectCall()
    {
        // The callee reads r4 before writing it and can only write r3, so the
        // boundary needs r3 (it is in this frame's write set and in the callee
        // write set), r4 (the callee reads it), and nothing else on the flush;
        // the reload is limited to r3.
        var contracts = new Dictionary<uint, GuestAbiContract>
        {
            [0x80002000u] = NarrowContract(gprRead: 1u << 4, gprWrite: 1u << 3)
        };

        var body = FunctionBody(
            Emit(
                CallerAcross("narrowed_call", "0x80002000"),
                guestAbiContracts: contracts),
            "narrowed_call");
        var call = body.IndexOf("InvokeDirectCpu<0x80002000u>(ctx);", StringComparison.Ordinal);
        Assert.True(call > 0);
        var beforeCall = body[..call];
        var afterCall = body[call..];

        Assert.Contains("ctx->gpr[3] = r3;", beforeCall, StringComparison.Ordinal);
        // r5 is written by this frame but the callee neither reads nor writes it.
        Assert.DoesNotContain("ctx->gpr[5] = r5;", beforeCall, StringComparison.Ordinal);
        Assert.Contains("    r3 = ctx->gpr[3];", afterCall, StringComparison.Ordinal);
        Assert.DoesNotContain("r4 = ctx->gpr[4];", afterCall, StringComparison.Ordinal);
        Assert.DoesNotContain("r5 = ctx->gpr[5];", afterCall, StringComparison.Ordinal);
    }

    [Fact]
    public void BoundaryNarrowingDoesNotApplyToLrContinuationCalls()
    {
        // The callee can resume through ctx->lr into code outside its own
        // contract, which reads every register from the context.
        var function = new IrFunction("lr_continuation_call", "entry", new[]
        {
            new IrBasicBlock("entry", new IrInstruction[]
            {
                new IrBinary("r5", IrValue.Register("r5"), IrValue.Register("r6"), "add"),
                new IrAssign("lr", IrValue.Imm(0x80001010)),
                new IrCall(string.Empty, "0x80002000", Array.Empty<IrValue>()),
                new IrBinary("r3", IrValue.Register("r3"), IrValue.Register("r5"), "add"),
                new IrReturn(null)
            })
        });
        var contracts = new Dictionary<uint, GuestAbiContract>
        {
            [0x80002000u] = NarrowContract(gprWrite: 1u << 3)
        };

        var body = FunctionBody(
            Emit(
                function,
                guestAbiContracts: contracts,
                lrContinuationCallTargets: new HashSet<uint> { 0x80002000u }),
            "lr_continuation_call");
        var call = body.IndexOf("InvokeDirectCpu<0x80002000u>(ctx);", StringComparison.Ordinal);
        Assert.True(call > 0);

        Assert.Contains("ctx->gpr[5] = r5;", body[..call], StringComparison.Ordinal);
    }

    [Fact]
    public void BoundaryNarrowingSyncsConditionAndCountRegistersOnAnyIntersectingField()
    {
        // The contract describes CR per field while the local is the packed
        // register, so a single intersecting field forces the whole sync. CTR is
        // synced whenever the contract cannot prove the callee leaves it alone.
        var function = new IrFunction("narrowed_special", "entry", new[]
        {
            new IrBasicBlock("entry", new IrInstruction[]
            {
                new IrAssign("ctr", IrValue.Register("r3")),
                new IrSetCrField(2, IrValue.Register("r3"), IrValue.Imm(0), false),
                new IrCall(string.Empty, "0x80002000", Array.Empty<IrValue>()),
                new IrBranch("bdnz", "entry", "exit", "ctr")
            }),
            new IrBasicBlock("exit", new IrInstruction[] { new IrReturn(null) })
        });

        string BodyFor(GuestAbiContract contract) => FunctionBody(
            Emit(
                function,
                guestAbiContracts: new Dictionary<uint, GuestAbiContract> { [0x80002000u] = contract }),
            "narrowed_special");

        var touched = BodyFor(NarrowContract(crRead: 1 << 5, crWrite: 1 << 1, writesCtr: true));
        Assert.Contains("ctx->cr = cr;", touched, StringComparison.Ordinal);
        Assert.Contains("    cr = ctx->cr;", touched, StringComparison.Ordinal);
        Assert.Contains("ctx->ctr = ctr;", touched, StringComparison.Ordinal);
        Assert.Contains("    ctr = ctx->ctr;", touched, StringComparison.Ordinal);

        var untouched = BodyFor(NarrowContract(gprWrite: 1u << 3));
        var call = untouched.IndexOf("InvokeDirectCpu<0x80002000u>(ctx);", StringComparison.Ordinal);
        // The exit flush still publishes CR/CTR; only the call boundary drops it.
        Assert.DoesNotContain("ctx->cr = cr;", untouched[..call], StringComparison.Ordinal);
        Assert.DoesNotContain("ctx->ctr = ctr;", untouched[..call], StringComparison.Ordinal);
        Assert.DoesNotContain("    cr = ctx->cr;", untouched[call..], StringComparison.Ordinal);
        Assert.DoesNotContain("    ctr = ctx->ctr;", untouched[call..], StringComparison.Ordinal);
    }

    [Theory]
    [InlineData(true)]
    [InlineData(false)]
    public void BoundaryNarrowingFallsBackToAFullSyncWithoutAPreciseContract(bool haveContract)
    {
        // A missing contract and a full-synchronization fence are the same thing
        // here: neither proves anything about the callee's register usage.
        var contracts = haveContract
            ? new Dictionary<uint, GuestAbiContract>
            {
                [0x80002000u] = NarrowContract(
                    gprWrite: 1u << 3,
                    flags: GuestCallBoundaryFlags.RequiresCompleteContext)
            }
            : new Dictionary<uint, GuestAbiContract>();

        var caller = CallerAcross("narrowed_fence", "0x80002000");
        var narrowed = FunctionBody(
            Emit(caller, guestAbiContracts: contracts),
            "narrowed_fence");

        // Full synchronization, asserted by shape: r5 is flushed even though the
        // callee is declared unable to write it, and r4 is reloaded even though
        // this frame only reads it. Narrowing would have dropped both.
        var call = narrowed.IndexOf("InvokeDirectCpu<0x80002000u>(ctx);", StringComparison.Ordinal);
        Assert.Contains("ctx->gpr[5] = r5;", narrowed[..call], StringComparison.Ordinal);
        Assert.Contains("    r4 = ctx->gpr[4];", narrowed[call..], StringComparison.Ordinal);
    }
}
