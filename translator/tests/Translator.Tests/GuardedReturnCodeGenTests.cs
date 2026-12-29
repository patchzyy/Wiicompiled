using System;
using System.Buffers.Binary;
using System.Collections.Generic;
using Translator.Core.Analysis;
using Translator.Core.Analysis.Representation;
using Translator.Core.Analysis.Ssa;
using Translator.Core.CodeGen;
using Translator.Core.Ir;
using Translator.Core.Loading;
using Translator.Core.Representation;
using Translator.Core.Translation;
using Xunit;

namespace Translator.Tests;

public sealed class GuardedReturnCodeGenTests
{
    private const uint Callee = MemoryLayout.RamBase;
    private const string Dispatch = "InvokeDirectCpu<0x80000000u>(ctx);";

    private static GuestAbiContract Accessor(int replace = -1, uint word = 0)
    {
        uint[] words =
        [
            0x9421FFE0, // stwu r1,-32(r1)
            0x7C0802A6, // mflr r0
            0x90010024, // stw r0,36(r1)
            0x93C10018, // stw r30,24(r1)
            0x880DFFD4, // lbz r0,-44(r13)
            0x7C000775, // extsb. r0,r0
            0x40820008, // bne return
            0x4E800421, // bctrl
            0x83C10018, // lwz r30,24(r1)
            0x3C608123, // lis r3,0x8123
            0x80010024, // lwz r0,36(r1)
            0x3863FFF0, // addi r3,r3,-16
            0x7C0803A6, // mtlr r0
            0x38210020, // addi r1,r1,32
            0x4E800020  // blr
        ];
        if (replace >= 0) words[replace] = word;
        var memory = new byte[0x100];
        for (var i = 0; i < words.Length; ++i)
            BinaryPrimitives.WriteUInt32BigEndian(memory.AsSpan(i * 4), words[i]);
        var range = AddressRange.FromStartAndSize(Callee, (uint)memory.Length);
        var image = new ProgramImage(memory, range, range, default, "guarded-return");
        var function = new FunctionTranslator(image).Discover(Callee).Ssa.Function;
        return CxxLinearCodeGenerator.WithLeafCallFacts(function, GuestAbiContractAnalyzer.Analyze(function));
    }

    private static CxxEmissionResult Emit(GuestAbiContract? contract, bool patched = false,
        bool relocated = false, bool resumes = false, bool tail = false)
    {
        var body = new List<IrInstruction>
        {
            new IrAssign("r22", IrValue.Imm(42)),
            new IrAssign("r30", IrValue.Register("r4"))
        };
        if (!tail) body.Add(new IrAssign("lr", IrValue.Imm(0x80001004u)));
        body.Add(new IrCall(string.Empty, "0x80000000", []));
        body.Add(new IrReturn(null));
        var function = new IrFunction("caller", "entry", [new IrBasicBlock("entry", body)]);
        return new CxxLinearCodeGenerator().EmitWithFacts(
            0x80001000, new SsaTransformer().Convert(function),
            new FunctionAbiClassification(function.Name, ValueRepresentation.Void),
            new RepresentationEnvironment(new Dictionary<string, ValueRepresentation>()),
            guestAbiContracts: contract is null ? null : new Dictionary<uint, GuestAbiContract> { [Callee] = contract },
            modOverridableCallTargets: patched ? new HashSet<uint> { Callee } : null,
            lrContinuationCallTargets: resumes ? new HashSet<uint> { Callee } : null,
            moduleLinkBase: relocated ? 0x80800000u : null, moduleGuestBase: relocated ? 0x80900000u : null,
            moduleLinkedCodeSize: relocated ? 0x1000u : 0u);
    }

    [Theory]
    [InlineData(true)]
    [InlineData(false)]
    public void GuardedArmPreservesTheFrameAndFallsBackWithFullState(bool tail)
    {
        var contract = Accessor();
        Assert.True(contract.HasFullSynchronizationFence);
        var result = Emit(contract, tail: tail);
        Assert.Contains(Callee, result.EmittedDirectCallTargets);
        var code = result.Code;
        Assert.Contains("IsBaseTranslatedCpuTargetActive<0x80000000u>()", code);
        Assert.Contains("!HasRuntimeCallOptions(0x80000000u)", code);
        Assert.Contains("!KnownNativeCpuCall<0x80000000u>::kAvailable", code);
        Assert.Contains("!KnownTypedNativeCpuCall<0x80000000u>::kAvailable", code);
        Assert.Contains("MemoryInline::ProbeStackGuard8(r13 + -44, r1 - 32u, 40u)", code);
        var check = code.IndexOf("ProbeStackGuard8", StringComparison.Ordinal);
        var fallback = code.IndexOf("} else {", check, StringComparison.Ordinal);
        var fast = code[check..fallback];
        Assert.Contains("FlatWriteRam32D<-32>(r1, r1);", fast);
        Assert.Contains("FlatWriteRam32D<4>(r1, ctx->lr);", fast);
        Assert.Contains("FlatWriteRam32D<-8>(r1, r30);", fast);
        Assert.Contains("SetCRResident(cr, xer, 0, guard, 0);", fast);
        Assert.Contains("SetCRResident(cr, 0u, 0, guard, 0);",
            Emit(contract with { GuardedReturn = contract.GuardedReturn! with { SummaryOverflowClear = true } }, tail: tail).Code);
        Assert.Contains("r0 = ctx->lr;", fast);
        Assert.Contains("r3 = 0x8122FFF0u;", fast);
        Assert.DoesNotContain("ctx->gpr[22] =", code[..fallback]);
        var dispatch = code.IndexOf(Dispatch, StringComparison.Ordinal);
        Assert.Contains("ctx->gpr[22] = r22;", code[fallback..dispatch]);
        Assert.Contains("ctx->gpr[30] = r30;", code[fallback..dispatch]);
        Assert.Contains("r22 = ctx->gpr[22];", code[dispatch..]);
        Assert.Contains("ctx->gpr[22] = r22;", code[dispatch..]);
        Assert.Contains("ctx->gpr[0] = r0;", code[dispatch..]);
        Assert.Contains("ctx->gpr[3] = r3;", code[dispatch..]);
        Assert.Contains("ctx->cr = cr;", code[dispatch..]);
        Assert.Equal(!tail, code[..check].Contains("ctx->lr = ", StringComparison.Ordinal));
    }

    [Fact]
    public void NarrowColdCallKeepsItsOwnSyncAndRequiresAllGuardInputs()
    {
        var contract = Accessor(7, 0x48000085); // bl to another guest body
        Assert.False(contract.HasFullSynchronizationFence);
        var code = Emit(contract).Code;
        Assert.Contains("ProbeStackGuard8", code);
        var dispatch = code.IndexOf(Dispatch, StringComparison.Ordinal);
        Assert.Contains("ctx->gpr[30] = r30;", code[..dispatch]);
        Assert.DoesNotContain("ctx->gpr[22] = r22;", code[..dispatch]);
        Assert.DoesNotContain("r22 = ctx->gpr[22];", code[dispatch..]);
        Assert.Contains("ctx->gpr[22] = r22;", code[dispatch..]);
        Assert.DoesNotContain("ProbeStackGuard8", Emit(contract with { ReadsXerBeforeWrite = false }).Code);
        Assert.DoesNotContain("ProbeStackGuard8", Emit(contract with { ReadsLrBeforeWrite = false }).Code);
        Assert.DoesNotContain("ProbeStackGuard8", Emit(contract with
        {
            GprReadBeforeWriteMask = contract.GprReadBeforeWriteMask & ~(1u << 13)
        }).Code);
    }

    [Fact]
    public void UnknownPatchedRelocatedAndResumableCallsKeepTheFence()
    {
        var contract = Accessor();
        foreach (var result in new[]
                 {
                     Emit(null), Emit(contract, patched: true), Emit(contract, relocated: true),
                     Emit(contract, resumes: true)
                 })
        {
            Assert.DoesNotContain("ProbeStackGuard8", result.Code);
            Assert.Contains(Dispatch, result.Code);
        }
    }

    [Theory]
    [InlineData(2, 0x90010018u)] // overlapping spills
    [InlineData(3, 0x93C10000u)] // back chain overwritten
    [InlineData(4, 0x8801FFD4u)] // base changed by push
    [InlineData(5, 0x7C000774u)] // flag write missing
    [InlineData(6, 0x41820008u)] // zero takes the return
    [InlineData(6, 0x40860008u)] // different CR field
    [InlineData(6, 0x4082000Cu)] // skips the restore
    [InlineData(8, 0x83C1001Cu)] // different spill
    [InlineData(8, 0x83E10018u)] // different GPR
    [InlineData(10, 0x80010020u)] // different LR slot
    [InlineData(11, 0x3864FFF0u)] // result depends on another register
    [InlineData(12, 0x7FC803A6u)] // LR set from another register
    [InlineData(13, 0x38210010u)] // unbalanced frame
    public void UnprovenReturnArmIsNotSpecialized(int index, uint word)
    {
        var code = Emit(Accessor(index, word)).Code;
        Assert.DoesNotContain("ProbeStackGuard8", code);
        Assert.Contains(Dispatch, code);
    }
}
