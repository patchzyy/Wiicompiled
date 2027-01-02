using Translator.Core.Analysis.Representation;
using Translator.Core.Analysis.Ssa;
using Translator.Core.CodeGen;
using Translator.Core.Ir;
using Translator.Core.Representation;
using Xunit;

namespace Translator.Tests;

public sealed class StackSlotAliasCodeGenTests
{
    private static IrValue Reg(string name) => IrValue.Register(name);
    private static IrBinary ConvertWord(string op = "fctiwz") => new("f0", Reg("f1"), IrValue.Imm(0), op);
    private static IrStore Spill(int offset = -16) => new(new IrAddress("r1", offset), Reg("f0"), 8);
    private static IrLoad Reload(string destination = "r3", int offset = -12) => new(destination, new IrAddress("r1", offset), 4);

    private static string Emit(params IrInstruction[] instructions) =>
        EmitBlocks(new IrBasicBlock("entry", [.. instructions, new IrReturn(null)]));

    private static string EmitBlocks(params IrBasicBlock[] blocks)
    {
        var function = new IrFunction("stack_slot", "entry", blocks);
        return new CxxLinearCodeGenerator().Emit(0x80001000, new SsaTransformer().Convert(function),
            new FunctionAbiClassification(function.Name, ValueRepresentation.Void),
            new RepresentationEnvironment(), enableLeafAbiSpillElision: true);
    }

    [Theory]
    [InlineData("fctiw")]
    [InlineData("fctiwz")]
    public void SingleLoadReinterpretsTheStoredBits(string op)
    {
        var code = Emit(ConvertWord(op), Spill(), Reload("f2"));

        Assert.DoesNotContain("PPC_FprLowWordInline", code);
        Assert.Contains("FlatWriteRamFloat64D<-16>", code);
        Assert.Contains("FlatReadFloat32D<-12>", code);
    }

    [Theory]
    [InlineData(-16, 4, -12)]
    [InlineData(-12, 4, -16)]
    [InlineData(-13, 1, -12)]
    public void PartialOverwriteLeavesTheOtherWordVisibleOnASuccessor(int offset, int size, int read)
    {
        var code = EmitBlocks(
            new IrBasicBlock("entry", [ConvertWord(), Spill(), Reload(), new IrBranch("beq", "write", "exit")]),
            new IrBasicBlock("write", [new IrStore(new IrAddress("r1", offset), Reg("r4"), size), new IrJump("read")]),
            new IrBasicBlock("read", [Reload("r5", read), new IrReturn(null)]),
            new IrBasicBlock("exit", [new IrReturn(null)]));

        Assert.Contains("PPC_FprLowWordInline", code);
        Assert.Contains("FlatWriteRamFloat64D<-16>", code);
    }

    [Fact]
    public void QuantizedPairCanWriteJustTwoBytes()
    {
        var code = Emit(ConvertWord(), Spill(), Reload(),
            new IrBinary("slot", Reg("r1"), IrValue.Imm(-16), "add"),
            new IrCall("", "PPC_PsqSt", [Reg("slot"), Reg("f2"), IrValue.Imm(0), IrValue.Imm(3)]),
            Reload("r5"));

        Assert.Contains("FlatWriteRamFloat64D<-16>", code);
    }

    [Fact]
    public void CompleteOverwriteEndsTheOriginalSlotLifetime()
    {
        var code = Emit(ConvertWord(), Spill(), Reload(), new IrStore(new IrAddress("r1", -16), Reg("f2"), 8),
            Reload("r5"));

        Assert.Contains("PPC_FprLowWordInline", code);
        Assert.DoesNotContain("FlatWriteRamFloat64D<-16>(r1, f0.d)", code);
        Assert.Contains("FlatWriteRamFloat64D<-16>(r1, f2.d)", code);
    }

    [Fact]
    public void CallsCanChangeTheWordBeforeReload()
    {
        foreach (var instruction in new IrInstruction[]
        {
            new IrCall("", "PPC_Stfiwx", [Reg("r1"), Reg("f2")]),
            new IrCall("", "func_80002000", []),
            new IrIndirectCall("", Reg("ctr"), [])
        })
        {
            var code = Emit(ConvertWord(), Spill(), instruction, Reload());

            Assert.DoesNotContain("PPC_FprLowWordInline", code);
            Assert.Contains("FlatWriteRamFloat64D<-16>", code);
            Assert.Contains("FlatRead32D<-12>", code);
        }
    }

    [Fact]
    public void OtherPointersCannotReachAPrivateFrame()
    {
        var code = Emit(new IrStore(new IrAddress("r1", -32), Reg("f31"), 8), ConvertWord(), Spill(),
            new IrStore(new IrAddress("r4", 0), Reg("r5"), 4), Reload(),
            new IrLoad("r5", new IrAddress("r4", 0), 4), new IrAssign("f31", Reg("f1")),
            new IrLoad("f31", new IrAddress("r1", -32), 8));

        Assert.Contains("PPC_FprLowWordInline", code);
        Assert.DoesNotContain("FlatWriteRamFloat64D<-16>", code);
        Assert.Contains("leaf_stack_saved_f31_entry", code);
    }

    [Fact]
    public void HelpersOnlyReachTheFrameThroughTheirArguments()
    {
        IrInstruction[] Around(IrCall helper) =>
        [
            new IrStore(new IrAddress("r1", -16), Reg("f31"), 8), new IrAssign("f31", Reg("f1")), helper,
            new IrLoad("f31", new IrAddress("r1", -16), 8)
        ];

        Assert.Contains("leaf_stack_saved_f31_entry", Emit(Around(new IrCall("f0", "PPC_Frsqrte", [Reg("f1")]))));
        Assert.DoesNotContain("leaf_stack_saved_f31_entry",
            Emit(Around(new IrCall("", "PPC_Stfiwx", [Reg("r1"), Reg("f1")]))));
        Assert.DoesNotContain("leaf_stack_saved_f31_entry", Emit(Around(new IrCall("", "PPC_NotInTheCatalog", []))));
    }

    public static TheoryData<IrInstruction[]> EscapingFrames => new()
    {
        new IrInstruction[] { new IrStore(new IrAddress("r6", 0), Reg("r1"), 4) },
        new IrInstruction[] { new IrBinary("r4", Reg("r1"), Reg("r6"), "add") },
        new IrInstruction[] { new IrBinary("r4", Reg("r6"), Reg("r1"), "add") },
        new IrInstruction[] { new IrBinary("r4", Reg("r1"), IrValue.Imm(0xFFFF), "and") },
        new IrInstruction[] { new IrBinary("r4", Reg("r1"), IrValue.Imm(0x100000), "add") },
        new IrInstruction[]
        {
            new IrStore(new IrAddress("r1", -48), Reg("r1"), 4), new IrLoad("r4", new IrAddress("r1", -48), 4)
        }
    };

    [Theory]
    [MemberData(nameof(EscapingFrames))]
    public void PointersMadeFromAnEscapedFrameCanReachTheSpill(IrInstruction[] escape)
    {
        var code = Emit([.. escape, ConvertWord(), Spill(), new IrStore(new IrAddress("r4", 0), Reg("r5"), 4), Reload()]);

        Assert.DoesNotContain("PPC_FprLowWordInline", code);
        Assert.Contains("FlatWriteRamFloat64D<-16>", code);
    }

    [Fact]
    public void CallThatReceivesAFrameAddressCanPublishIt()
    {
        foreach (var register in new[] { "r3", "r11" })
        {
            var code = Emit(new IrBinary(register, Reg("r1"), IrValue.Imm(-16), "add"),
                new IrCall("lr", "0x80002000", []), ConvertWord(), Spill(),
                new IrStore(new IrAddress("r4", 0), Reg("r5"), 4), Reload());

            Assert.Equal(register == "r11", code.Contains("PPC_FprLowWordInline", StringComparison.Ordinal));
        }

        var stackArgument = Emit(new IrBinary("r11", Reg("r1"), IrValue.Imm(-16), "add"),
            new IrStore(new IrAddress("r1", -40), Reg("r11"), 4), new IrCall("lr", "0x80002000", []),
            ConvertWord(), Spill(), new IrStore(new IrAddress("r4", 0), Reg("r5"), 4), Reload());
        Assert.DoesNotContain("PPC_FprLowWordInline", stackArgument);
    }

    private static IrStore StoreWord(string register, int offset) => new(new IrAddress("r1", offset), Reg(register), 4);
    private static IrLoad LoadDouble(int offset = -16) => new("f2", new IrAddress("r1", offset), 8);

    [Fact]
    public void DoubleBuiltFromTwoStoredWordsComesFromTheRegisters()
    {
        var code = Emit(StoreWord("r5", -16), StoreWord("r6", -12), new IrAssign("r6", Reg("r7")), LoadDouble());

        Assert.Contains("stackword0 = r5;", code);
        Assert.Contains("stackword1 = r6;", code);
        Assert.True(code.IndexOf("stackword1 = r6;", StringComparison.Ordinal) <
                    code.IndexOf("r6 = r7;", StringComparison.Ordinal), code);
        Assert.Contains("f2.d = PpcPackPairedBitsInline(stackword0, stackword1);", code);
        Assert.Contains("FlatWriteRam32D<-16>(r1, r5)", code);
        Assert.Contains("FlatWriteRam32D<-12>(r1, r6)", code);
        Assert.DoesNotContain("FlatReadFloat64D", code);
    }

    [Theory]
    [InlineData(-16, 0, -12, 1)]
    [InlineData(-12, 1, -16, 0)]
    public void WordStoredElsewhereIsReadOnItsOwn(int stored, int storedWord, int read, int readWord)
    {
        var code = Emit(StoreWord("r5", stored), LoadDouble());

        Assert.Contains($"stackword{storedWord} = r5;", code);
        Assert.Contains($"stackword{readWord} = MemoryInline::FlatRead32D<{read}>(r1);", code);
        Assert.Contains("f2.d = PpcPackPairedBitsInline(stackword0, stackword1);", code);
        Assert.DoesNotContain("FlatReadFloat64D", code);
    }

    [Fact]
    public void ReusedWordIsSavedOnce()
    {
        var code = Emit(StoreWord("r5", -16), StoreWord("r6", -12), LoadDouble(),
            StoreWord("r7", -12), new IrLoad("f3", new IrAddress("r1", -16), 8));

        Assert.Contains("f2.d = PpcPackPairedBitsInline(stackword0, stackword1);", code);
        Assert.Contains("f3.d = PpcPackPairedBitsInline(stackword0, stackword2);", code);
        Assert.Contains("stackword2 = r7;", code);
    }

    [Fact]
    public void OverwrittenWordsAreNotForwarded()
    {
        foreach (var write in new IrInstruction[]
        {
            new IrStore(new IrAddress("r1", -13), Reg("r7"), 1),
            new IrStore(new IrAddress("r1", -14), Reg("r7"), 4),
            new IrStore(new IrAddress("r1", -16), Reg("f3"), 8),
            new IrStore(new IrAddress("r1", -16), Reg("f3"), 4)
        })
        {
            var code = Emit(StoreWord("r5", -16), write, LoadDouble());

            Assert.DoesNotContain("PpcPackPairedBitsInline", code);
            Assert.Contains("FlatReadFloat64D<-16>", code);
        }
    }

    [Fact]
    public void AnythingThatMayWriteTheStackEndsForwarding()
    {
        foreach (var instruction in new IrInstruction[]
        {
            new IrCall("", "func_80002000", []),
            new IrIndirectCall("", Reg("ctr"), []),
            new IrCall("", "PPC_Stfiwx", [Reg("r1"), Reg("f3")]),
            new IrStore(new IrAddress("r6", 0), Reg("r1"), 4)
        })
        {
            var code = Emit(StoreWord("r5", -16), StoreWord("r5", -12), instruction, LoadDouble());

            Assert.DoesNotContain("PpcPackPairedBitsInline", code);
            Assert.Contains("FlatReadFloat64D<-16>", code);
        }
    }

    [Fact]
    public void OnlyStoresThroughAnEscapedFrameEndForwarding()
    {
        IrInstruction[] Around(IrInstruction access) =>
        [
            new IrStore(new IrAddress("r6", 0), Reg("r1"), 4), StoreWord("r5", -16), StoreWord("r5", -12),
            access, LoadDouble()
        ];

        Assert.Contains("PpcPackPairedBitsInline", Emit(Around(new IrLoad("r7", new IrAddress("r4", 0), 4))));
        Assert.DoesNotContain("PpcPackPairedBitsInline", Emit(Around(new IrStore(new IrAddress("r4", 0), Reg("r7"), 4))));
    }

    [Fact]
    public void CallerOwnedWordsAreReadFromTheStack()
    {
        var code = Emit(StoreWord("r5", 8), StoreWord("r6", 12), LoadDouble(8));

        Assert.DoesNotContain("PpcPackPairedBitsInline", code);
        Assert.Contains("FlatReadFloat64D<8>", code);
    }

    [Fact]
    public void WordsFromAnotherBlockAreReadFromTheStack()
    {
        var code = EmitBlocks(
            new IrBasicBlock("entry", [StoreWord("r5", -16), StoreWord("r6", -12), new IrJump("next")]),
            new IrBasicBlock("next", [LoadDouble(), new IrReturn(null)]));

        Assert.DoesNotContain("PpcPackPairedBitsInline", code);
        Assert.Contains("FlatReadFloat64D<-16>", code);
    }

    [Fact]
    public void EqualDisplacementsInDifferentFramesDoNotNameTheSameWord()
    {
        var code = Emit(ConvertWord(), Spill(), new IrBinary("r1", Reg("r1"), IrValue.Imm(-32), "add"), Reload());

        Assert.DoesNotContain("PPC_FprLowWordInline", code);
        Assert.Contains("FlatRead32D<-12>", code);
    }

    [Fact]
    public void CopyOfTheIncomingStackPointerCanAliasTheNewFrame()
    {
        var code = Emit(new IrAssign("r4", Reg("r1")), new IrBinary("r1", Reg("r1"), IrValue.Imm(-32), "add"),
            ConvertWord(), Spill(16), new IrStore(new IrAddress("r4", -12), Reg("r5"), 4), Reload("r3", 20));

        Assert.DoesNotContain("PPC_FprLowWordInline", code);
        Assert.Contains("FlatRead32D<20>", code);
    }

    [Fact]
    public void DirectAndCopiedPointersToTheSamePrivateSlotStillForward()
    {
        var code = Emit(new IrStore(new IrAddress("r1", -32), Reg("r1"), 4),
            new IrBinary("r1", Reg("r1"), IrValue.Imm(-32), "add"),
            new IrAssign("r4", Reg("r1")), ConvertWord(), Spill(16),
            new IrLoad("r3", new IrAddress("r4", 20), 4),
            new IrBinary("r1", Reg("r1"), IrValue.Imm(32), "add"));

        Assert.Contains("PPC_FprLowWordInline", code);
        Assert.DoesNotContain("FlatWriteRamFloat64", code);
        Assert.DoesNotContain("FlatRead32D<20>", code);
    }

    [Fact]
    public void ReplacingR1BeforeItsFirstReadDoesNotProveAPrivateSlot()
    {
        var code = Emit(new IrAssign("r1", Reg("r4")), ConvertWord(), Spill(), Reload());

        Assert.Contains("FlatWriteRamFloat64D<-16>", code);
    }

    [Fact]
    public void EntryLoopCanReadThePreviousStackFrame()
    {
        var code = EmitBlocks(
            new IrBasicBlock("entry", [
                new IrStore(new IrAddress("r1", -32), Reg("r1"), 4),
                new IrBinary("r1", Reg("r1"), IrValue.Imm(-32), "add"),
                ConvertWord(), Spill(16), Reload("r3", 20),
                new IrBinary("ctr", Reg("ctr"), IrValue.Imm(-1), "add"),
                new IrBranch("bdnz", "entry", "exit", "ctr")
            ]),
            new IrBasicBlock("exit", [
                Reload("r5", 52), new IrBinary("r1", Reg("r1"), IrValue.Imm(64), "add"), new IrReturn(null)
            ]));

        Assert.Contains("FlatWriteRamFloat64D<16>", code);
    }

    [Fact]
    public void RepeatedEntrySaveDoesNotProveTheIncomingFprIsRestored()
    {
        var code = EmitBlocks(
            new IrBasicBlock("entry", [
                new IrStore(new IrAddress("r1", -16), Reg("f31"), 8),
                new IrAssign("f31", Reg("f1")), new IrBinary("ctr", Reg("ctr"), IrValue.Imm(-1), "add"),
                new IrBranch("bdnz", "entry", "exit", "ctr")
            ]),
            new IrBasicBlock("exit", [new IrLoad("f31", new IrAddress("r1", -16), 8), new IrReturn(null)]));

        Assert.DoesNotContain("leaf_stack_saved_f31_entry", code);
        Assert.Contains("preserves=false fpr_mask=0x80000000", code);
    }

    [Fact]
    public void GuestCodeAfterTheReloadCanReadTheSpill()
    {
        var indirectExit = EmitBlocks(new IrBasicBlock("entry", [
            ConvertWord(), Spill(), Reload(), new IrIndirectJump(Reg("ctr"))
        ]));
        var guestCall = Emit(ConvertWord(), Spill(), Reload(), new IrCall("", "func_80002000", []));

        Assert.Contains("FlatWriteRamFloat64D<-16>", indirectExit);
        Assert.Contains("FlatWriteRamFloat64D<-16>", guestCall);
    }

    [Fact]
    public void CallerOwnedSlotRemainsVisibleAfterReturn()
    {
        var code = Emit(ConvertWord(), Spill(8), Reload("r3", 12));

        Assert.Contains("PPC_FprLowWordInline", code);
        Assert.Contains("FlatWriteRamFloat64D<8>", code);
    }

    [Fact]
    public void EscapedFrameCanModifyANonvolatileSpillBeforeItsRestore()
    {
        var code = Emit(new IrStore(new IrAddress("r1", -16), Reg("f31"), 8),
            new IrStore(new IrAddress("r6", 0), Reg("r1"), 4),
            new IrStore(new IrAddress("r4", 0), Reg("r5"), 4), new IrLoad("f31", new IrAddress("r1", -16), 8));

        Assert.DoesNotContain("leaf_stack_saved_f31_entry", code);
        Assert.Contains("FlatReadFloat64D<-16>", code);
    }

    [Fact]
    public void WriteAfterTheRestoreIsStillReportedToCallers()
    {
        var code = Emit(new IrStore(new IrAddress("r1", -16), Reg("f31"), 8),
            new IrLoad("f31", new IrAddress("r1", -16), 8), new IrAssign("f31", Reg("f1")));

        Assert.Contains("preserves=false fpr_mask=0x80000000", code);
    }

    [Fact]
    public void RemovingAnOverwrittenPsqLoadPreservesItsAddressInTheReturnRegister()
    {
        var code = Emit(new IrBinary("r3", Reg("r1"), IrValue.Imm(120), "add"),
            new IrCall("f31", "PPC_PsqL", [Reg("r3"), IrValue.Imm(0), IrValue.Imm(0)]),
            new IrLoad("f31", new IrAddress("r1", 112), 8));

        Assert.DoesNotContain("PPC_PsqL", code);
        Assert.Contains("r3 = (r1 + 120);", code);
        Assert.Contains("ctx->gpr[3] = r3;", code);
    }

    [Theory]
    [InlineData(true, 120)]
    [InlineData(false, 32768)]
    public void OverwrittenPsqLoadStillReadsAnUnprovenAddress(bool replaceStack, int displacement)
    {
        var code = Emit(replaceStack ? new IrAssign("r1", Reg("r4")) : new IrComment("entry"),
            new IrBinary("r5", Reg("r1"), IrValue.Imm(displacement - 8), "add"),
            new IrBinary("slot", Reg("r5"), IrValue.Imm(8), "add"),
            new IrCall("f31", "PPC_PsqL", [Reg("slot"), IrValue.Imm(0), IrValue.Imm(0)]),
            new IrLoad("f31", new IrAddress("r1", displacement - 8), 8));

        Assert.Contains("PPC_PsqL", code);
    }
}
