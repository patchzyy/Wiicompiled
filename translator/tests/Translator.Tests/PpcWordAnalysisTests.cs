using Translator.Core.Disassembly;
using Xunit;

namespace Translator.Tests;

public sealed class PpcWordAnalysisTests
{
    [Fact]
    public void BranchPatternsPreserveLinkAbsoluteAndConditionalDistinctions()
    {
        const uint address = 0x80000100u;

        Assert.True(PpcControlFlow.IsRelativeUnlinkedBranch(0x48000008u));
        Assert.True(PpcControlFlow.TryDecodeRelativeBranchTarget(address, 0x48000008u, out var forward));
        Assert.Equal(0x80000108u, forward);

        Assert.True(PpcControlFlow.IsRelativeLinkedBranch(0x48000001u));
        Assert.True(PpcControlFlow.TryDecodeRelativeBranchLinkTarget(address, 0x48000001u, out var linked));
        Assert.Equal(address, linked);

        Assert.False(PpcControlFlow.IsRelativeUnlinkedBranch(0x48000002u)); // absolute b
        Assert.False(PpcControlFlow.TryDecodeRelativeBranchTarget(address, 0x48000001u, out _)); // bl

        Assert.True(PpcControlFlow.TryDecodeConditionalRelativeBranchTarget(address, 0x4182FFFCu, out var conditional));
        Assert.Equal(0x800000FCu, conditional);
        Assert.True(PpcControlFlow.MayChangeControlFlow(0x4182FFFCu));
        Assert.True(PpcControlFlow.MayChangeControlFlow(0x48000000u));
        Assert.True(PpcControlFlow.MayChangeControlFlow(0x4E800020u));
        Assert.False(PpcControlFlow.MayChangeControlFlow(0x398CFFF0u));
    }

    [Fact]
    public void ConservativeWritePolicyUsesTheArchitecturalDestinationRegister()
    {
        // ori RA, RS, UIMM writes RA. Two of the three scanners used to key this
        // on RS, so they evicted the source and kept a stale value in the
        // register the instruction actually overwrote.
        var ori = EncodeImmediate(24, source: 3, destination: 4, immediate: 1);
        Assert.True(PpcRegisterEffects.MayWriteGpr(ori, 4));
        Assert.False(PpcRegisterEffects.MayWriteGpr(ori, 3));

        // addi RT, RA, SIMM writes RT, which this encoder puts in the source field.
        var addi = EncodeImmediate(14, source: 5, destination: 6, immediate: 8);
        Assert.True(PpcRegisterEffects.MayWriteGpr(addi, 5));
        Assert.False(PpcRegisterEffects.MayWriteGpr(addi, 6));

        // lwzu RT, d(RA) writes both RT and the RA base.
        var lwzu = EncodeImmediate(33, source: 7, destination: 8, immediate: 4);
        Assert.True(PpcRegisterEffects.MayWriteGpr(lwzu, 7));
        Assert.True(PpcRegisterEffects.MayWriteGpr(lwzu, 8));

        // stwu RS, d(RA) writes the RA base back; stw writes no register.
        var stwu = EncodeImmediate(37, source: 1, destination: 1, immediate: 0xFFF0);
        Assert.True(PpcRegisterEffects.MayWriteGpr(stwu, 1));
        var stw = EncodeImmediate(36, source: 9, destination: 10, immediate: 0);
        Assert.False(PpcRegisterEffects.MayWriteGpr(stw, 9));
        Assert.False(PpcRegisterEffects.MayWriteGpr(stw, 10));

        // lfd writes an FPR, so no GPR dies; lfdu still writes its RA base.
        var lfd = EncodeImmediate(50, source: 11, destination: 12, immediate: 0);
        Assert.False(PpcRegisterEffects.MayWriteGpr(lfd, 11));
        Assert.False(PpcRegisterEffects.MayWriteGpr(lfd, 12));
        var lfdu = EncodeImmediate(51, source: 11, destination: 12, immediate: 8);
        Assert.True(PpcRegisterEffects.MayWriteGpr(lfdu, 12));

        // cmpi writes a CR field, not a GPR.
        var cmpi = EncodeImmediate(11, source: 0, destination: 13, immediate: 0);
        Assert.False(PpcRegisterEffects.MayWriteGpr(cmpi, 0));
        Assert.False(PpcRegisterEffects.MayWriteGpr(cmpi, 13));

        // X-form is treated as clobbering either candidate: `add r5,r5,r6` and
        // `or r5,r6,r6` share a primary opcode but not a destination field.
        var xform = EncodeImmediate(31, source: 14, destination: 15, immediate: 0);
        Assert.True(PpcRegisterEffects.MayWriteGpr(xform, 14));
        Assert.True(PpcRegisterEffects.MayWriteGpr(xform, 15));
    }

    private static uint EncodeImmediate(int opcode, int source, int destination, int immediate) =>
        ((uint)opcode << 26) |
        ((uint)source << 21) |
        ((uint)destination << 16) |
        (uint)(immediate & 0xFFFF);
}
