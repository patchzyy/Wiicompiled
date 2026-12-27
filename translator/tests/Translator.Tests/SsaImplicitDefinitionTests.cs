using System;
using System.Collections.Generic;
using System.Linq;
using Translator.Core.Analysis.Representation;
using Translator.Core.Analysis.Ssa;
using Translator.Core.CodeGen;
using Translator.Core.Ir;
using Translator.Core.Representation;
using Xunit;

namespace Translator.Tests;

public class SsaImplicitDefinitionTests
{
    private const string Callee = "0x80002000";
    private static readonly long GatherPipeBase = unchecked((int)0xCC010000);

    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public void StoreThroughCallResultDoesNotReuseConstantArgument(bool indirect)
    {
        var function = Function(
            Block("entry",
                new IrAssign("r3", IrValue.Imm(GatherPipeBase)),
                Call(indirect),
                new IrStore(new IrAddress("r3", -32768), IrValue.Register("r31"), 1),
                new IrReturn(null)));

        Assert.DoesNotContain("GX_HLE_FIFO_Write8(", Emit(function), StringComparison.Ordinal);
    }

    [Fact]
    public void StoreThroughCallResultIsNotTreatedAsStack()
    {
        var function = Function(
            Block("entry",
                new IrBinary("r3", IrValue.Register("r1"), IrValue.Imm(8), "add"),
                Call(),
                new IrStore(new IrAddress("r3", 4), IrValue.Register("r31"), 4),
                new IrReturn(null)));

        Assert.DoesNotContain("FlatWriteRam32", Emit(function), StringComparison.Ordinal);
    }

    [Fact]
    public void ConstantInNonvolatileRegisterSurvivesCall()
    {
        var function = Function(
            Block("entry",
                new IrAssign("r31", IrValue.Imm(GatherPipeBase)),
                Call(),
                new IrStore(new IrAddress("r31", -32768), IrValue.Register("r30"), 1),
                new IrReturn(null)));

        Assert.Contains("GX_HLE_FIFO_Write8(", Emit(function), StringComparison.Ordinal);
    }

    [Fact]
    public void HelperRegisterWritesStartNewVersions()
    {
        var ssa = Convert(
            Block("entry",
                new IrAssign("r5", IrValue.Imm(1)),
                new IrAssign("r6", IrValue.Imm(2)),
                new IrCall(string.Empty, "PPC_Lswi",
                    new[] { IrValue.Imm(5), IrValue.Register("r4"), IrValue.Imm(4) }),
                new IrStore(new IrAddress("r5", 0), IrValue.Register("r6"), 4),
                new IrReturn(null)));

        var instructions = ssa.Function.Blocks[0].Instructions;
        var store = Assert.IsType<IrStore>(instructions[3]);
        Assert.NotEqual(Assert.IsType<IrAssign>(instructions[0]).Destination, store.Address.Base);
        Assert.Equal(Assert.IsType<IrAssign>(instructions[1]).Destination, store.Source.RegisterName);
    }

    [Fact]
    public void JoinAfterCallOnOnePathDoesNotUseEitherIncomingVersion()
    {
        var ssa = Convert(
            Block("entry",
                new IrAssign("r3", IrValue.Imm(GatherPipeBase)),
                new IrBranch("bne", "call", "merge")),
            Block("call", Call(), new IrJump("merge")),
            Block("merge",
                new IrStore(new IrAddress("r3", -32768), IrValue.Register("r31"), 1),
                new IrReturn(null)));

        AssertUndefinedBase(ssa, "merge");
    }

    [Fact]
    public void LoopHeaderDoesNotUsePreheaderVersionWhenBodyCalls()
    {
        var ssa = Convert(
            Block("entry", new IrAssign("r3", IrValue.Imm(GatherPipeBase)), new IrJump("loop")),
            Block("loop",
                new IrStore(new IrAddress("r3", -32768), IrValue.Register("r31"), 1),
                Call(),
                new IrBranch("bne", "loop", "exit")),
            Block("exit", new IrReturn(null)));

        AssertUndefinedBase(ssa, "loop");
    }

    [Fact]
    public void EntryLoopHeaderKeepsUnknownIncomingValue()
    {
        var ssa = Convert(
            Block("entry",
                new IrStore(new IrAddress("r3", -32768), IrValue.Register("r31"), 1),
                new IrBranch("bne", "left", "right")),
            Block("left", new IrAssign("r3", IrValue.Imm(GatherPipeBase)), new IrJump("entry")),
            Block("right",
                new IrAssign("r3", IrValue.Imm(GatherPipeBase)),
                new IrBranch("bne", "entry", "exit")),
            Block("exit", new IrReturn(null)));

        AssertUndefinedBase(ssa, "entry");
    }

    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public void UnreachablePredecessorDoesNotLeaveBlockUnrenamed(bool cyclic)
    {
        // The orphan stands in for a block only an unresolved indirect jump enters.
        var function = Function(
            Block("entry", new IrJump("merge")),
            Block("orphan", new IrBranch("bne", "merge", cyclic ? "orphan" : "merge")),
            Block("merge",
                new IrAssign("r5", IrValue.Imm(GatherPipeBase)),
                new IrLoad("r5", new IrAddress("r4", 0), 4),
                new IrStore(new IrAddress("r5", -32768), IrValue.Register("r31"), 1),
                new IrReturn(null)));

        var merge = new SsaTransformer().Convert(function).Function.Blocks.Single(block => block.Label == "merge");
        var constant = merge.Instructions.OfType<IrAssign>().Single().Destination;
        var loaded = merge.Instructions.OfType<IrLoad>().Single().Destination;
        Assert.NotEqual(constant, loaded);
        Assert.Equal(loaded, merge.Instructions.OfType<IrStore>().Single().Address.Base);
        Assert.DoesNotContain("GX_HLE_FIFO_Write8(", Emit(function), StringComparison.Ordinal);
    }

    [Fact]
    public void UnreachableBlockIsRenamed()
    {
        var function = Function(
            Block("entry", new IrReturn(null)),
            Block("orphan",
                new IrAssign("r5", IrValue.Imm(GatherPipeBase)),
                new IrLoad("r5", new IrAddress("r4", 0), 4),
                new IrStore(new IrAddress("r5", -32768), IrValue.Register("r31"), 1),
                new IrReturn(null)));

        Assert.DoesNotContain("GX_HLE_FIFO_Write8(", Emit(function), StringComparison.Ordinal);
    }

    private static void AssertUndefinedBase(SsaResult ssa, string label)
    {
        var block = ssa.Function.Blocks.Single(candidate => candidate.Label == label);
        Assert.DoesNotContain(block.Instructions, instruction => instruction is IrPhi);
        var address = block.Instructions.OfType<IrStore>().Single().Address.Base;
        Assert.StartsWith("r3_", address, StringComparison.Ordinal);
        Assert.DoesNotContain(address, ssa.Function.Blocks
            .SelectMany(candidate => candidate.Instructions)
            .OfType<IrAssign>()
            .Select(assign => assign.Destination));
    }

    private static IrInstruction Call(bool indirect = false) => indirect
        ? new IrIndirectCall(string.Empty, IrValue.Register("ctr"), Array.Empty<IrValue>())
        : new IrCall(string.Empty, Callee, Array.Empty<IrValue>());

    private static IrBasicBlock Block(string label, params IrInstruction[] instructions) => new(label, instructions);

    private static IrFunction Function(params IrBasicBlock[] blocks) =>
        new("ssa_implicit_definitions", blocks[0].Label, blocks);

    private static SsaResult Convert(params IrBasicBlock[] blocks)
    {
        var ssa = new SsaTransformer().Convert(Function(blocks));
        ssa.ValidateUseDef();
        return ssa;
    }

    private static string Emit(IrFunction function)
    {
        var ssa = new SsaTransformer().Convert(function);
        ssa.ValidateUseDef();
        return new CxxLinearCodeGenerator().Emit(
            0x80001000,
            ssa,
            new FunctionAbiClassification("ssa_implicit_definitions", ValueRepresentation.Void),
            new RepresentationEnvironment(new Dictionary<string, ValueRepresentation>()));
    }
}
