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
/// A store that repeats the exact address of an earlier integer flat load in the same block skips
/// the MMIO test (FlatWriteAfterRead*), and only then. Every other shape keeps FlatWrite*.
/// </summary>
public class FlatReadStoreProofCodeGenTests
{
    private static string Emit(params IrInstruction[] instructions) =>
        Emit(new[] { new IrBasicBlock("entry", instructions) });

    private static string Emit(IrBasicBlock[] blocks)
    {
        var function = new IrFunction("flat_read_store_proof", blocks[0].Label, blocks);
        var types = new RepresentationEnvironment(new Dictionary<string, ValueRepresentation>
        {
            ["r3"] = ValueRepresentation.UInt32,
            ["r4"] = ValueRepresentation.UInt32,
            ["r5"] = ValueRepresentation.UInt32,
            ["f1"] = ValueRepresentation.Float64,
            ["f2"] = ValueRepresentation.Float64
        });
        return new CxxLinearCodeGenerator().Emit(
            0x80001000u,
            new SsaTransformer().Convert(function),
            new FunctionAbiClassification(function.Name, ValueRepresentation.Void),
            types);
    }

    [Fact]
    public void ReadModifyWriteOfTheSameAddressSkipsTheMmioTest()
    {
        var code = Emit(
            new IrLoad("r5", new IrAddress("r4", 8), 4),
            new IrBinary("r5", IrValue.Register("r5"), IrValue.Imm(1), "add"),
            new IrStore(new IrAddress("r4", 8), IrValue.Register("r5"), 4),
            new IrReturn(null));

        Assert.Contains(
            "r5 = MemoryInline::FlatRead32D<8>(r4);\r\n    MemoryInline::FlatReadWitness(r5);".Replace("\r\n", Environment.NewLine),
            code, StringComparison.Ordinal);
        Assert.Contains("MemoryInline::FlatWriteAfterRead32D<8>(r4, r5);", code, StringComparison.Ordinal);
        Assert.DoesNotContain("MemoryInline::FlatWrite32(", code, StringComparison.Ordinal);
    }

    [Fact]
    public void EveryStoreWidthUsesTheMatchingAfterReadHelper()
    {
        var code = Emit(
            new IrLoad("r5", new IrAddress("r4", 0), 1),
            new IrStore(new IrAddress("r4", 0), IrValue.Register("r3"), 1),
            new IrStore(new IrAddress("r4", 0), IrValue.Register("r3"), 2),
            new IrStore(new IrAddress("r4", 0), IrValue.Register("r3"), 4),
            new IrStore(new IrAddress("r4", 0), IrValue.Register("f1"), 4),
            new IrStore(new IrAddress("r4", 0), IrValue.Register("f2"), 8),
            new IrReturn(null));

        Assert.Contains("MemoryInline::FlatWriteAfterRead8(r4, static_cast<uint8_t>(r3));", code, StringComparison.Ordinal);
        Assert.Contains("MemoryInline::FlatWriteAfterRead16(r4, static_cast<uint16_t>(r3));", code, StringComparison.Ordinal);
        Assert.Contains("MemoryInline::FlatWriteAfterRead32(r4, r3);", code, StringComparison.Ordinal);
        Assert.Contains("MemoryInline::FlatWriteAfterReadFloat32(r4, f1.d);", code, StringComparison.Ordinal);
        Assert.Contains("MemoryInline::FlatWriteAfterReadFloat64(r4, f2.d);", code, StringComparison.Ordinal);
        Assert.Contains("MemoryInline::FlatReadWitness(r5);", code, StringComparison.Ordinal);
    }

    [Fact]
    public void ADifferentOffsetIsNotProven()
    {
        // 8(r4) not being MMIO says nothing about 12(r4) when r4 + 8 sits just below 0xCC000000.
        var code = Emit(
            new IrLoad("r5", new IrAddress("r4", 8), 4),
            new IrStore(new IrAddress("r4", 12), IrValue.Register("r5"), 4),
            new IrReturn(null));

        Assert.Contains("MemoryInline::FlatWrite32D<12>(r4, r5);", code, StringComparison.Ordinal);
        Assert.DoesNotContain("FlatReadWitness", code, StringComparison.Ordinal);
    }

    [Fact]
    public void RedefiningTheBaseBetweenLoadAndStoreEndsTheProof()
    {
        var code = Emit(
            new IrLoad("r5", new IrAddress("r4", 0), 4),
            new IrBinary("r4", IrValue.Register("r4"), IrValue.Imm(4), "add"),
            new IrStore(new IrAddress("r4", 0), IrValue.Register("r5"), 4),
            new IrReturn(null));

        Assert.Contains("MemoryInline::FlatWrite32(r4, r5);", code, StringComparison.Ordinal);
        Assert.DoesNotContain("FlatWriteAfterRead", code, StringComparison.Ordinal);
    }

    [Fact]
    public void ALoadIntoItsOwnBaseProvesNothing()
    {
        var code = Emit(
            new IrLoad("r4", new IrAddress("r4", 0), 4),
            new IrStore(new IrAddress("r4", 0), IrValue.Register("r5"), 4),
            new IrReturn(null));

        Assert.Contains("MemoryInline::FlatWrite32(r4, r5);", code, StringComparison.Ordinal);
        Assert.DoesNotContain("FlatWriteAfterRead", code, StringComparison.Ordinal);
    }

    [Fact]
    public void ACallBetweenLoadAndStoreEndsTheProof()
    {
        var code = Emit(
            new IrLoad("r5", new IrAddress("r4", 0), 4),
            new IrCall(string.Empty, "0x80002000", Array.Empty<IrValue>()),
            new IrStore(new IrAddress("r4", 0), IrValue.Register("r5"), 4),
            new IrReturn(null));

        Assert.DoesNotContain("FlatWriteAfterRead", code, StringComparison.Ordinal);
        Assert.DoesNotContain("FlatReadWitness", code, StringComparison.Ordinal);
    }

    [Fact]
    public void AFloatLoadIsNotAWitness()
    {
        var code = Emit(
            new IrLoad("f1", new IrAddress("r4", 0), 4),
            new IrStore(new IrAddress("r4", 0), IrValue.Register("r5"), 4),
            new IrReturn(null));

        Assert.Contains("MemoryInline::FlatWrite32(r4, r5);", code, StringComparison.Ordinal);
        Assert.DoesNotContain("FlatWriteAfterRead", code, StringComparison.Ordinal);
    }

    [Fact]
    public void TheProofDoesNotCrossABlockEdge()
    {
        var code = Emit(new[]
        {
            new IrBasicBlock("entry", new IrInstruction[]
            {
                new IrLoad("r5", new IrAddress("r4", 0), 4),
                new IrJump("next")
            }),
            new IrBasicBlock("next", new IrInstruction[]
            {
                new IrStore(new IrAddress("r4", 0), IrValue.Register("r5"), 4),
                new IrReturn(null)
            })
        });

        Assert.Contains("MemoryInline::FlatWrite32(r4, r5);", code, StringComparison.Ordinal);
        Assert.DoesNotContain("FlatWriteAfterRead", code, StringComparison.Ordinal);
    }

    [Theory]
    [InlineData(1)]
    [InlineData(2)]
    [InlineData(4)]
    public void IndexedMmioReadsDoNotProveStoresSafe(int size)
    {
        var code = Emit(
            new IrAssign("r4", IrValue.Imm(0xCD000000)),
            new IrBinary("r4", IrValue.Register("r4"), IrValue.Imm(0x6800), "add"),
            new IrBinary("r4", IrValue.Register("r3"), IrValue.Register("r4"), "add"),
            new IrLoad("r5", new IrAddress("r4", 12), size),
            new IrStore(new IrAddress("r4", 12), IrValue.Register("r5"), size),
            new IrReturn(null));

        Assert.Contains($"Memory::Read{size * 8}(", code, StringComparison.Ordinal);
        Assert.Contains($"MemoryInline::FlatWrite{size * 8}D<12>(", code, StringComparison.Ordinal);
        Assert.DoesNotContain("FlatReadWitness", code, StringComparison.Ordinal);
    }

    [Fact]
    public void IndexedUpdateKeepsTheHardwareBaseOnTheLoopBackEdge()
    {
        var code = Emit(new[]
        {
            new IrBasicBlock("entry", new IrInstruction[]
            {
                new IrAssign("r4", IrValue.Imm(0xCD006800)),
                new IrJump("loop")
            }),
            new IrBasicBlock("loop", new IrInstruction[]
            {
                new IrBinary("r4_addr", IrValue.Register("r4"), IrValue.Register("r3"), "add"),
                new IrLoad("r5", new IrAddress("r4_addr", 0), 4),
                new IrAssign("r4", IrValue.Register("r4_addr")),
                new IrBranch("beq", "loop", "exit")
            }),
            new IrBasicBlock("exit", new IrInstruction[] { new IrReturn(null) })
        });

        Assert.Contains("Memory::Read32(", code, StringComparison.Ordinal);
    }

    [Fact]
    public void IndexedRamReadsStillProveStoresSafe()
    {
        var code = Emit(
            new IrAssign("r4", IrValue.Imm(0x80400000)),
            new IrBinary("r4", IrValue.Register("r4"), IrValue.Register("r3"), "add"),
            new IrLoad("r5", new IrAddress("r4", 0), 4),
            new IrStore(new IrAddress("r4", 0), IrValue.Register("r5"), 4),
            new IrReturn(null));

        Assert.Contains("MemoryInline::FlatRead32(", code, StringComparison.Ordinal);
        Assert.Contains("MemoryInline::FlatWriteAfterRead32(", code, StringComparison.Ordinal);
    }

    [Theory]
    [InlineData(0xCC002000u, "Memory::Read32(")]
    [InlineData(0x80400000u, "MemoryInline::FlatRead32(")]
    public void OnlyHardwareInputsCarryAnIndexedBaseAcrossAPhi(uint otherBase, string helper)
    {
        var code = Emit(new[]
        {
            new IrBasicBlock("entry", new IrInstruction[] { new IrBranch("beq", "a", "b") }),
            new IrBasicBlock("a", new IrInstruction[]
            {
                new IrBinary("r4", IrValue.Imm(0xCD000000), IrValue.Register("r3"), "add"),
                new IrJump("join")
            }),
            new IrBasicBlock("b", new IrInstruction[]
            {
                new IrAssign("r4", IrValue.Imm(otherBase)),
                new IrJump("join")
            }),
            new IrBasicBlock("join", new IrInstruction[]
            {
                new IrAssign("r5", IrValue.Register("r4")),
                new IrBinary("r4", IrValue.Register("r5"), IrValue.Imm(4), "or"),
                new IrLoad("r3", new IrAddress("r4", 0), 4),
                new IrReturn(null)
            })
        });

        Assert.Contains(helper, code, StringComparison.Ordinal);
    }

    [Fact]
    public void AKnownMmioAddressKeepsTheCheckedLoadAndTheGuardedStore()
    {
        // The checked MMIO load can answer a hardware register, so it is no proof.
        var code = Emit(
            new IrAssign("r4", IrValue.Imm(0xCD006000)),
            new IrLoad("r5", new IrAddress("r4", 0), 4),
            new IrStore(new IrAddress("r4", 0), IrValue.Register("r5"), 4),
            new IrReturn(null));

        Assert.Contains("Memory::Read32(", code, StringComparison.Ordinal);
        Assert.Contains("MemoryInline::FlatWrite32(", code, StringComparison.Ordinal);
        Assert.DoesNotContain("FlatWriteAfterRead", code, StringComparison.Ordinal);
        Assert.DoesNotContain("FlatReadWitness", code, StringComparison.Ordinal);
    }
}
