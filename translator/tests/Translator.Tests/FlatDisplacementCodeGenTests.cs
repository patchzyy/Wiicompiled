using System;
using System.Collections.Generic;
using Translator.Core.Analysis.Representation;
using Translator.Core.Analysis.Ssa;
using Translator.Core.CodeGen;
using Translator.Core.Ir;
using Translator.Core.Representation;
using Xunit;

namespace Translator.Tests;

/// <summary>
/// A flat access whose address is a guest register plus a nonzero signed 16-bit displacement is
/// emitted as <c>HelperD&lt;d&gt;(base, ...)</c> so the host compiler can fold d into the
/// addressing mode. The runtime's wrap aliases cover exactly that displacement range, so every
/// other address shape (no displacement, a wider offset, a non-register base, a non-flat helper)
/// must keep the plain helper with the 32-bit-wrapped address.
/// </summary>
public class FlatDisplacementCodeGenTests
{
    private static string Emit(params IrInstruction[] instructions)
    {
        var function = new IrFunction("flat_displacement", "entry",
            new[] { new IrBasicBlock("entry", instructions) });
        var types = new RepresentationEnvironment(new Dictionary<string, ValueRepresentation>
        {
            ["r1"] = ValueRepresentation.UInt32,
            ["r3"] = ValueRepresentation.UInt32,
            ["r4"] = ValueRepresentation.UInt32,
            ["r5"] = ValueRepresentation.UInt32,
            ["f1"] = ValueRepresentation.Float64,
            ["f2"] = ValueRepresentation.Float64,
            ["f8"] = ValueRepresentation.Float64
        });
        return new CxxLinearCodeGenerator().Emit(
            0x80001000u,
            new SsaTransformer().Convert(function),
            new FunctionAbiClassification(function.Name, ValueRepresentation.Void),
            types);
    }

    [Theory]
    [InlineData("r1", "FlatWriteRam64")]
    [InlineData("r3", "FlatWrite64")]
    public void WideImmediateKeepsItsUpperWord(string register, string helper)
    {
        var code = Emit(
            new IrStore(new IrAddress(register, -8), IrValue.Imm(0x0123456789ABCDEF), 8),
            new IrReturn(null));
        Assert.Contains($"MemoryInline::{helper}D<-8>({register}, static_cast<uint64_t>(81985529216486895));", code);
    }

    [Theory]
    [InlineData("r1")]
    [InlineData("r4")]
    public void RejectsAnIntegerStoreWithoutAFlatMemoryHelper(string register)
    {
        var error = Assert.Throws<InvalidOperationException>(() => Emit(
            new IrStore(new IrAddress(register, 8), IrValue.Register("r3"), 3),
            new IrReturn(null)));
        Assert.Contains("unsupported integer store width 3", error.Message);
    }

    [Fact]
    public void EveryLoadWidthUsesTheDisplacementHelper()
    {
        var code = Emit(
            new IrLoad("r3", new IrAddress("r4", 1), 1),
            new IrLoad("r5", new IrAddress("r4", 2), 2),
            new IrLoad("r3", new IrAddress("r4", -4), 4),
            new IrLoad("f1", new IrAddress("r4", 8), 4),
            new IrLoad("f2", new IrAddress("r4", -16), 8),
            new IrReturn(null));

        Assert.Contains("MemoryInline::FlatRead8D<1>(r4)", code, StringComparison.Ordinal);
        Assert.Contains("MemoryInline::FlatRead16D<2>(r4)", code, StringComparison.Ordinal);
        Assert.Contains("MemoryInline::FlatRead32D<-4>(r4)", code, StringComparison.Ordinal);
        Assert.Contains("f1.d = MemoryInline::FlatReadFloat32D<8>(r4);", code, StringComparison.Ordinal);
        Assert.Contains("f2.d = MemoryInline::FlatReadFloat64D<-16>(r4);", code, StringComparison.Ordinal);
        Assert.DoesNotContain("(r4 + ", code, StringComparison.Ordinal);
    }

    [Fact]
    public void EveryStoreWidthUsesTheDisplacementHelper()
    {
        var code = Emit(
            new IrStore(new IrAddress("r4", 1), IrValue.Register("r3"), 1),
            new IrStore(new IrAddress("r4", 2), IrValue.Register("r3"), 2),
            new IrStore(new IrAddress("r4", 4), IrValue.Register("r3"), 4),
            new IrStore(new IrAddress("r4", 8), IrValue.Register("f1"), 4),
            new IrStore(new IrAddress("r4", 16), IrValue.Register("f2"), 8),
            new IrReturn(null));

        Assert.Contains("MemoryInline::FlatWrite8D<1>(r4, static_cast<uint8_t>(r3));", code, StringComparison.Ordinal);
        Assert.Contains("MemoryInline::FlatWrite16D<2>(r4, static_cast<uint16_t>(r3));", code, StringComparison.Ordinal);
        Assert.Contains("MemoryInline::FlatWrite32D<4>(r4, r3);", code, StringComparison.Ordinal);
        Assert.Contains("MemoryInline::FlatWriteFloat32D<8>(r4, f1.d);", code, StringComparison.Ordinal);
        Assert.Contains("MemoryInline::FlatWriteFloat64D<16>(r4, f2.d);", code, StringComparison.Ordinal);
    }

    [Fact]
    public void TheDisplacementRangeEndsAtTheSigned16BitLimits()
    {
        var code = Emit(
            new IrStore(new IrAddress("r4", 32767), IrValue.Register("r3"), 4),
            new IrStore(new IrAddress("r4", -32768), IrValue.Register("r3"), 4),
            new IrLoad("r3", new IrAddress("r4", 32767), 4),
            new IrLoad("r5", new IrAddress("r4", -32768), 4),
            new IrReturn(null));

        Assert.Contains("MemoryInline::FlatRead32D<32767>(r4)", code, StringComparison.Ordinal);
        Assert.Contains("MemoryInline::FlatRead32D<-32768>(r4)", code, StringComparison.Ordinal);
        Assert.Contains("MemoryInline::FlatWrite32D<32767>(r4, r3);", code, StringComparison.Ordinal);
        Assert.Contains("MemoryInline::FlatWrite32D<-32768>(r4, r3);", code, StringComparison.Ordinal);
    }

    [Fact]
    public void AnOffsetBeyondTheWrapAliasesKeepsTheWrappedAddress()
    {
        // The runtime aliases only cover a 16-bit displacement; a wider offset (a folded addi)
        // could wrap further than an alias reaches, so it must add in 32 bits first.
        var code = Emit(
            new IrStore(new IrAddress("r4", 0x10000), IrValue.Register("r3"), 4),
            new IrLoad("r3", new IrAddress("r4", 32768), 4),
            new IrLoad("r5", new IrAddress("r4", -32769), 4),
            new IrReturn(null));

        Assert.Contains("MemoryInline::FlatRead32((r4 + 32768))", code, StringComparison.Ordinal);
        Assert.Contains("MemoryInline::FlatRead32((r4 + -32769))", code, StringComparison.Ordinal);
        Assert.Contains("MemoryInline::FlatWrite32((r4 + 65536), r3);", code, StringComparison.Ordinal);
        Assert.DoesNotContain("D<", code, StringComparison.Ordinal);
    }

    [Fact]
    public void AZeroDisplacementKeepsThePlainHelper()
    {
        var code = Emit(
            new IrLoad("r3", new IrAddress("r4", 0), 4),
            new IrStore(new IrAddress("r4", 0), IrValue.Register("r5"), 4),
            new IrReturn(null));

        Assert.Contains("MemoryInline::FlatRead32(r4)", code, StringComparison.Ordinal);
        Assert.Contains("MemoryInline::FlatWrite", code, StringComparison.Ordinal);
        Assert.DoesNotContain("D<", code, StringComparison.Ordinal);
    }

    [Fact]
    public void ANonRegisterBaseKeepsThePlainHelper()
    {
        var code = Emit(
            new IrAssign("ea_tmp", IrValue.Register("r4")),
            new IrLoad("r3", new IrAddress("ea_tmp", 8), 4),
            new IrReturn(null));

        Assert.DoesNotContain("FlatRead32D<", code, StringComparison.Ordinal);
        Assert.Contains("MemoryInline::FlatRead32(", code, StringComparison.Ordinal);
    }

    [Fact]
    public void StackSlotsUseTheProvenRamDisplacementHelpers()
    {
        var code = Emit(
            new IrStore(new IrAddress("r1", -16), IrValue.Register("r1"), 4),
            new IrBinary("r1", IrValue.Register("r1"), IrValue.Imm(unchecked((uint)-16)), "add"),
            new IrStore(new IrAddress("r1", 8), IrValue.Register("r3"), 4),
            new IrStore(new IrAddress("r1", 12), IrValue.Register("f2"), 8),
            new IrLoad("r5", new IrAddress("r1", 8), 4),
            new IrReturn(null));

        Assert.Contains("MemoryInline::FlatWriteRam32D<8>(r1, r3);", code, StringComparison.Ordinal);
        Assert.Contains("MemoryInline::FlatWriteRamFloat64D<12>(r1, f2.d);", code, StringComparison.Ordinal);
        Assert.Contains("MemoryInline::FlatRead32D<8>(r1)", code, StringComparison.Ordinal);
    }

    [Fact]
    public void AStoreAfterReadKeepsItsProofInTheDisplacementForm()
    {
        var code = Emit(
            new IrLoad("r5", new IrAddress("r4", 8), 4),
            new IrStore(new IrAddress("r4", 8), IrValue.Register("r3"), 2),
            new IrReturn(null));

        Assert.Contains("r5 = MemoryInline::FlatRead32D<8>(r4);", code, StringComparison.Ordinal);
        Assert.Contains("MemoryInline::FlatReadWitness(r5);", code, StringComparison.Ordinal);
        Assert.Contains("MemoryInline::FlatWriteAfterRead16D<8>(r4, static_cast<uint16_t>(r3));", code, StringComparison.Ordinal);
    }

    [Fact]
    public void AKnownSingleStoreKeepsItsSuffixBeforeTheDisplacementMarker()
    {
        var code = Emit(
            new IrBinary("f8", IrValue.Register("f1"), IrValue.Imm(0), "frsp"),
            new IrStore(new IrAddress("r4", 12), IrValue.Register("f8"), 4),
            new IrReturn(null));

        Assert.Contains("MemoryInline::FlatWriteFloat32NativeD<12>(r4, fpr_single_8);", code, StringComparison.Ordinal);
    }

    [Fact]
    public void AKnownMmioLoadKeepsTheCheckedHelperAndItsWrappedAddress()
    {
        // The checked Memory::Read* path is not a flat helper and has no displacement form.
        var code = Emit(
            new IrAssign("r4", IrValue.Imm(0xCD006000)),
            new IrLoad("r5", new IrAddress("r4", 8), 4),
            new IrReturn(null));

        Assert.Contains("Memory::Read32(", code, StringComparison.Ordinal);
        Assert.DoesNotContain("Read32D<", code, StringComparison.Ordinal);
    }

    [Fact]
    public void InlinedDeviceHelpersCallTheirNative()
    {
        var code = Emit(
            new IrAssign("r4", IrValue.Imm(0xCC000000)),
            new IrLoad("r5", new IrAddress("r4", 0x500A), 2),
            new IrStore(new IrAddress("r4", 0x500A), IrValue.Register("r5"), 2),
            new IrReturn(null));

        Assert.Contains("DSP_HLE_ReadControl();", code, StringComparison.Ordinal);
        Assert.Contains("DSP_HLE_WriteControl(", code, StringComparison.Ordinal);
        Assert.DoesNotContain("Memory", code, StringComparison.Ordinal);
    }
}
