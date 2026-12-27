using System;
using System.Collections.Generic;
using Translator.Core.Analysis.Representation;
using Translator.Core.Analysis.Ssa;
using Translator.Core.CodeGen;
using Translator.Core.Ir;
using Translator.Core.Representation;
using Xunit;

namespace Translator.Tests;

/// <summary>Reads that may reach a hardware register stay checked when a call hides the base's value.</summary>
public class MmioReadAfterCallJoinCodeGenTests
{
    private const long HardwareBase = 0xCD000000;
    private const long RamBase = 0x80400000;

    [Theory]
    [InlineData(HardwareBase, true)]
    [InlineData(RamBase, false)]
    public void ReadAfterACallOnOnePathIsCheckedOnlyForAHardwareBase(long value, bool isChecked)
    {
        var code = Emit(CallOnOnePath(value,
            new IrLoad("r5", new IrAddress("r3", 0xC0), 4),
            new IrReturn(null)));

        AssertRead(code, isChecked);
    }

    [Fact]
    public void CopyAndAdditionCanFormAHardwareAddressAfterAJoin()
    {
        AssertRead(Emit(CallOnOnePath(0x80000000,
            new IrAssign("r6", IrValue.Register("r3")),
            new IrBinary("r4", IrValue.Register("r6"), IrValue.Imm(0x4D000000), "add"),
            new IrLoad("r5", new IrAddress("r4", 0xC0), 4), new IrReturn(null))), true);
    }

    [Fact]
    public void AlignedAddressIsStillCheckedAfterAJoin()
    {
        AssertRead(Emit(CallOnOnePath(HardwareBase + 0xC1,
            new IrBinary("r4", IrValue.Register("r3"), IrValue.Imm(-4), "and"),
            new IrLoad("r5", new IrAddress("r4", 0), 4), new IrReturn(null))), true);
    }

    [Fact]
    public void DisplacementCanCrossIntoHardwareAfterAJoin()
    {
        AssertRead(Emit(CallOnOnePath(0xCBFFFFF0,
            new IrLoad("r5", new IrAddress("r3", 0x2010), 4), new IrReturn(null))), true);
    }

    [Fact]
    public void HighHalfOrCanSetHardwareBitsAfterAJoin()
    {
        AssertRead(Emit(CallOnOnePath(0,
            new IrBinary("r4", IrValue.Register("r3"), IrValue.Imm(HardwareBase), "or"),
            new IrLoad("r5", new IrAddress("r4", 0xC0), 4), new IrReturn(null))), true);
    }

    [Fact]
    public void CheckedReadAfterTheJoinDoesNotProveAStore()
    {
        var code = Emit(CallOnOnePath(HardwareBase,
            new IrLoad("r5", new IrAddress("r3", 0xC0), 4),
            new IrStore(new IrAddress("r3", 0xC0), IrValue.Register("r5"), 4),
            new IrReturn(null)));

        AssertRead(code, isChecked: true);
        Assert.Contains("MemoryInline::FlatWrite32", code, StringComparison.Ordinal);
        Assert.DoesNotContain("FlatWriteRam", code, StringComparison.Ordinal);
        Assert.DoesNotContain("FlatWriteAfterRead", code, StringComparison.Ordinal);
        Assert.DoesNotContain("FlatReadWitness", code, StringComparison.Ordinal);
    }

    [Fact]
    public void AddressDerivedFromTheJoinIsChecked()
    {
        var code = Emit(CallOnOnePath(HardwareBase,
            new IrBinary("r4", IrValue.Register("r3"), IrValue.Imm(0xC0), "add"),
            new IrLoad("r5", new IrAddress("r4", 0), 4),
            new IrReturn(null)));

        AssertRead(code, isChecked: true);
    }

    [Fact]
    public void LoopReadBeforeACallIsChecked()
    {
        var code = Emit(
            Block("entry", new IrAssign("r3", IrValue.Imm(HardwareBase)), new IrJump("loop")),
            Block("loop",
                new IrLoad("r5", new IrAddress("r3", 0xC0), 4),
                Call(),
                new IrBranch("bne", "loop", "exit")),
            Block("exit", new IrReturn(null)));

        AssertRead(code, isChecked: true);
    }

    [Fact]
    public void RegisterReplacedBeforeTheJoinIsNotChecked()
    {
        var code = Emit(
            Block("entry",
                new IrAssign("r3", IrValue.Imm(HardwareBase)),
                new IrAssign("r3", IrValue.Imm(RamBase)),
                new IrBranch("bne", "call", "merge")),
            Block("call", Call(), new IrJump("merge")),
            Block("merge",
                new IrLoad("r5", new IrAddress("r3", 0xC0), 4),
                new IrReturn(null)));

        AssertRead(code, isChecked: false);
    }

    private static void AssertRead(string code, bool isChecked)
    {
        Assert.Contains(isChecked ? "= Memory::Read32(" : "MemoryInline::FlatRead32", code, StringComparison.Ordinal);
        Assert.DoesNotContain(isChecked ? "MemoryInline::FlatRead32" : "= Memory::Read32(", code, StringComparison.Ordinal);
    }

    private static IrBasicBlock[] CallOnOnePath(long value, params IrInstruction[] merge) => new[]
    {
        Block("entry",
            new IrAssign("r3", IrValue.Imm(value)),
            new IrBranch("bne", "call", "merge")),
        Block("call", Call(), new IrJump("merge")),
        Block("merge", merge)
    };

    private static IrInstruction Call() => new IrCall(string.Empty, "0x80002000", Array.Empty<IrValue>());

    private static IrBasicBlock Block(string label, params IrInstruction[] instructions) => new(label, instructions);

    private static string Emit(params IrBasicBlock[] blocks)
    {
        var ssa = new SsaTransformer().Convert(new IrFunction("mmio_read_after_call_join", blocks[0].Label, blocks));
        ssa.ValidateUseDef();
        return new CxxLinearCodeGenerator().Emit(
            0x80001000,
            ssa,
            new FunctionAbiClassification("mmio_read_after_call_join", ValueRepresentation.Void),
            new RepresentationEnvironment(new Dictionary<string, ValueRepresentation>()));
    }
}
